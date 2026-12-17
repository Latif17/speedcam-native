"""Modular offline importers for external camera sources (host-only).

Supports:
  1. TfL Unified API Place JSON (--tfl-api) [OGL]
  2. MapAtlas Camera Index GeoJSON (--mapatlas-geojson) [CC BY 4.0]
  3. Lufop API JSON (--lufop-json, offline payload only; no API keys) [ODbL 1.0]
  4. Open-GATSO-POI Garmin/VAG CSV (--open-gatso-csv) [MIT]
"""

from __future__ import annotations

import csv
import io
import json
import math
from pathlib import Path
import re
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple
import zipfile

if __package__:
    from . import ingest_osm as ing
    from . import tcdb_format as fmt
else:
    import ingest_osm as ing
    import tcdb_format as fmt


_UK_ROAD_RE = re.compile(r"\b([AMB]\d{1,4})\b", re.IGNORECASE)
_NON_CAMERA_POI_KEYWORDS = (
    "fuel",
    "petrol",
    "diesel",
    "shell",
    "bp ",
    "esso",
    "texaco",
    "services",
    "rest area",
    "parking",
    "layby",
    "supercharger",
    "charger",
    "cafe",
    "hotel",
)


def _extract_uk_road_ref(text: str) -> str:
    m = _UK_ROAD_RE.search(text or "")
    return m.group(1).upper() if m else ""


def _map_tfl_authority(raw: str) -> int:
    s = (raw or "").strip().lower()
    if not s:
        return fmt.AUTH_UNKNOWN
    if "transport for london" in s or s == "tfl":
        return fmt.AUTH_TFL
    if "highways agency" in s or "national highways" in s:
        return fmt.AUTH_NATIONAL_HIGHWAYS
    if "met police" in s or "metropolitan police" in s:
        return fmt.AUTH_MET_POLICE
    if "essex" in s:
        return fmt.AUTH_ESSEX
    return fmt.AUTH_OTHER_UK


def _parse_speed_with_unit(
    props: Dict[str, Any],
    default_unit: str = "mph",
) -> Tuple[int, bool]:
    """Parse speed limit from heterogeneous property dicts, converting km/h -> mph."""
    if props.get("variable") is True or str(props.get("maxspeed", "")).lower() == "variable":
        return 0, True

    if props.get("speed_limit_mph") is not None:
        return int(round(float(props["speed_limit_mph"]))), False

    if props.get("speed_limit_kmh") is not None:
        kmh = float(props["speed_limit_kmh"])
        return (0, False) if kmh <= 0 else (int(round(kmh * 0.621371)), False)

    raw_val = None
    for key in ("maxspeed", "speed_limit", "speedLimit", "speed", "vitesse", "limite"):
        if props.get(key) is not None and str(props.get(key)).strip() != "":
            raw_val = props[key]
            break
    if raw_val is None:
        return 0, False

    if isinstance(raw_val, str):
        s = raw_val.strip().lower()
        if "var" in s:
            return 0, True
        if "km" in s or "kph" in s:
            m = re.search(r"(\d+(?:\.\d+)?)", s)
            if m:
                return int(round(float(m.group(1)) * 0.621371)), False
        if "mph" in s:
            m = re.search(r"(\d+(?:\.\d+)?)", s)
            if m:
                return int(round(float(m.group(1)))), False

    unit = str(props.get("speed_unit") or props.get("speedUnit") or props.get("unit") or default_unit).lower()
    num = float(re.search(r"(\d+(?:\.\d+)?)", str(raw_val)).group(1)) if re.search(r"(\d+(?:\.\d+)?)", str(raw_val)) else 0.0
    if num <= 0:
        return 0, False
    if "km" in unit or "kph" in unit:
        return int(round(num * 0.621371)), False
    return int(round(num)), False


def parse_tfl_api_json(
    data: Any,
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse TfL Unified API Place JSON (SpeedCam, RedLightCam, RedLightAndSpeedCam)."""
    if isinstance(data, dict) and isinstance(data.get("places"), list):
        records = data["places"]
    elif isinstance(data, list):
        records = data
    else:
        raise ValueError("TfL Unified API JSON must be a list of Place objects")

    dataset = IngestDatasetCompat()
    place_map = {
        "SpeedCam": fmt.CAM_FIXED,
        "RedLightCam": fmt.CAM_RED_LIGHT,
        "RedLightAndSpeedCam": fmt.CAM_RED_LIGHT_SPEED,
    }

    for idx, item in enumerate(records):
        if not isinstance(item, dict):
            raise ValueError(f"TfL API record #{idx} must be a dict")
        sid = str(item.get("id") or f"tfl_api:{idx}")
        place_type = str(item.get("placeType", "")).strip()
        common_name = str(item.get("commonName", "")).strip()
        ap = {
            str(p.get("key")): str(p.get("value", "")).strip()
            for p in item.get("additionalProperties", [])
            if isinstance(p, dict) and p.get("key")
        }
        lscp_type = ap.get("lscpType", "")

        cctv_reason = ing.is_jamcam_or_cctv(
            source_id=sid,
            notes=f"{common_name} {lscp_type}",
            tags={"placeType": place_type, "lscpType": lscp_type},
            cam_type_str=place_type,
        )
        if cctv_reason is not None or place_type not in place_map:
            dataset.rejected_cctv.append(
                {
                    "source_id": sid,
                    "lat": item.get("lat"),
                    "lon": item.get("lon"),
                    "reason": cctv_reason or f"Unsupported non-enforcement TfL placeType={place_type!r}",
                }
            )
            continue

        if "lat" not in item or "lon" not in item:
            raise ValueError(f"TfL API record {sid} missing lat/lon")
        lat = float(item["lat"])
        lon = float(item["lon"])
        if not (math.isfinite(lat) and math.isfinite(lon)):
            raise ValueError(f"TfL API record {sid} has non-finite coordinates")

        cam_type = place_map[place_type]
        raw_limit = ap.get("speedLimit", "0")
        speed_mph, is_var = ing.parse_maxspeed_mph(raw_limit)
        auth_id = _map_tfl_authority(ap.get("authority", "Transport for London"))
        road_ref = _extract_uk_road_ref(ap.get("road1", "")) or _extract_uk_road_ref(common_name)

        flags = fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED
        if is_var:
            flags |= fmt.FLAG_VARIABLE_LIMIT

        dataset.cameras.append(
            ing.RawCamera(
                source_id=sid,
                source="tfl_api",
                lat=lat,
                lon=lon,
                bearing_deg=fmt.TCDB_BIDIR_BEARING,
                bearing_tol_deg=180,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref=road_ref,
                authority_id=auth_id,
                confidence=75,
                flags=flags,
                provenance="unverified",
                notes=f"{common_name} [{lscp_type}; borough={ap.get('borough', '')}]",
                tags={"placeType": place_type, **ap},
                allow_unmapped_way=allow_unmapped_way,
                source_tier=3,
            )
        )

    return dataset


def _map_generic_cam_type(raw_type: str, speed_mph: int = 0) -> Tuple[int, bool]:
    s = (raw_type or "").strip().lower()
    if any(k in s for k in ("jamcam", "cctv", "webcam", "surveillance")):
        return fmt.CAM_UNKNOWN, True
    if s in ("frs",) or ("red" in s and "speed" in s):
        return fmt.CAM_RED_LIGHT_SPEED, False
    if s in ("fr", "signal") or "red" in s or "traffic_light" in s:
        if s == "signal" and speed_mph > 0:
            return fmt.CAM_RED_LIGHT_SPEED, False
        return fmt.CAM_RED_LIGHT, False
    if s in ("v", "adaptive") or "var" in s or "hadecs" in s:
        return fmt.CAM_VARIABLE, False
    if s in ("m",) or "mobile" in s:
        return fmt.CAM_MOBILE_SPEED, False
    if s in ("t", "corridor") or "avg" in s or "average" in s or "specs" in s or "section" in s or "troncon" in s:
        return fmt.CAM_AVERAGE_SPEED_CHECKPOINT, False
    if "fixed" in s or "speed" in s or "gatso" in s or "truvelo" in s or s in ("f", "1", "spot"):
        return fmt.CAM_FIXED, False
    return fmt.CAM_FIXED, False


def parse_mapatlas_geojson(
    data: Dict[str, Any],
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse MapAtlas Camera Index GeoJSON FeatureCollection (CC BY 4.0)."""
    if not isinstance(data, dict) or data.get("type") != "FeatureCollection":
        raise ValueError("MapAtlas GeoJSON must be a FeatureCollection")
    features = data.get("features")
    if not isinstance(features, list):
        raise ValueError("MapAtlas GeoJSON missing 'features' list")

    dataset = IngestDatasetCompat()
    zone_seq_counter = 5000

    for idx, feat in enumerate(features):
        if not isinstance(feat, dict):
            raise ValueError(f"MapAtlas feature #{idx} must be a dict")
        props = dict(feat.get("properties") or {})
        geom = feat.get("geometry") or {}
        gtype = str(geom.get("type", ""))
        coords = geom.get("coordinates")
        sid = str(feat.get("id") or props.get("ref") or props.get("id") or f"mapatlas:{idx}")

        cat = str(
            props.get("class")
            or props.get("category")
            or props.get("camera_type")
            or props.get("type")
            or "fixed"
        )
        cctv_reason = ing.is_jamcam_or_cctv(
            source_id=sid,
            notes=str(props.get("name", "")),
            tags=props,
            cam_type_str=cat,
        )

        def _extract_ma_speed(lat_v: float, lon_v: float) -> Tuple[int, bool]:
            if props.get("limitKph") is not None:
                raw_kph = int(round(float(props["limitKph"])))
                if raw_kph <= 0 or raw_kph >= 140:
                    return 0, False
                ref_s = str(props.get("ref", ""))
                if ref_s.startswith("MCI-GB-") or (
                    49.8 <= lat_v <= 60.9 and -8.2 <= lon_v <= 1.8 and raw_kph in (20, 30, 40, 50, 60, 70)
                ):
                    return raw_kph, False
                return int(round(raw_kph / 1.609344)), False
            return _parse_speed_with_unit(props, default_unit="mph")

        road_ref = str(props.get("road_ref") or _extract_uk_road_ref(str(props.get("road_name", ""))))
        auth_id = _map_tfl_authority(str(props.get("authority", "")))
        if auth_id == fmt.AUTH_UNKNOWN and props.get("authority_id"):
            auth_id = ing.parse_authority_id(props["authority_id"])
        if auth_id == fmt.AUTH_UNKNOWN:
            auth_id = fmt.AUTH_OTHER_UK

        note_parts = [str(props.get("name", "")).strip()]
        active_hours = str(props.get("active_hours") or props.get("schedule") or "").strip()
        if active_hours:
            note_parts.append(f"active_hours={active_hours}")
        notes = "; ".join(p for p in note_parts if p)

        if gtype == "Point":
            if not isinstance(coords, list) or len(coords) < 2:
                raise ValueError(f"MapAtlas Point {sid} has invalid coordinates")
            lon, lat = float(coords[0]), float(coords[1])
            speed_mph, is_var = _extract_ma_speed(lat, lon)
            cam_type, is_cctv = _map_generic_cam_type(cat, speed_mph=speed_mph)
            if is_cctv or cctv_reason is not None:
                dataset.rejected_cctv.append(
                    {"source_id": sid, "reason": cctv_reason or f"MapAtlas non-enforcement category={cat!r}"}
                )
                continue
            if cat.strip().lower() == "corridor" or cam_type == fmt.CAM_AVERAGE_SPEED_CHECKPOINT:
                # Standalone GeoJSON corridor point without companion line: treat as FIXED point
                cam_type = fmt.CAM_FIXED

            approach_raw = str(props.get("approach") or "").strip().lower()
            if approach_raw in ("both", "all", "bidir", "bidirectional"):
                brg, is_bidir = fmt.TCDB_BIDIR_BEARING, True
            else:
                raw_dir = props.get("facingDeg")
                if raw_dir is None:
                    raw_dir = props.get("bearing") if props.get("bearing") is not None else (
                        props.get("direction") if props.get("direction") is not None else props.get("approach")
                    )
                brg, is_bidir = ing.parse_osm_direction(raw_dir)
            flags = fmt.FLAG_UNVERIFIED
            if is_var or cam_type == fmt.CAM_VARIABLE:
                flags |= fmt.FLAG_VARIABLE_LIMIT
            if brg is None or is_bidir:
                brg = fmt.TCDB_BIDIR_BEARING
                flags |= fmt.FLAG_BIDIRECTIONAL
                tol = 180
            else:
                tol = 45
            dataset.cameras.append(
                ing.RawCamera(
                    source_id=sid,
                    source="mapatlas",
                    lat=lat,
                    lon=lon,
                    bearing_deg=brg,
                    bearing_tol_deg=tol,
                    cam_type=cam_type,
                    speed_limit_mph=speed_mph,
                    road_ref=road_ref,
                    authority_id=auth_id,
                    confidence=75,
                    flags=flags,
                    provenance="unverified",
                    notes=notes,
                    tags=props,
                    allow_unmapped_way=allow_unmapped_way,
                    source_tier=2,
                )
            )
        elif gtype in ("LineString", "MultiPoint"):
            if not isinstance(coords, list) or len(coords) < 2:
                raise ValueError(f"MapAtlas {gtype} {sid} requires >= 2 coordinates")
            pts = [(float(pt[1]), float(pt[0])) for pt in coords]
            speed_mph, is_var = _extract_ma_speed(pts[0][0], pts[0][1])
            _, is_cctv = _map_generic_cam_type(cat, speed_mph=speed_mph)
            if is_cctv or cctv_reason is not None:
                dataset.rejected_cctv.append(
                    {"source_id": sid, "reason": cctv_reason or f"MapAtlas non-enforcement category={cat!r}"}
                )
                continue
            zone_seq_counter += 1
            zkey = f"MAPATLAS_{sid}"
            waypoints = [
                {
                    "lat": lat,
                    "lon": lon,
                    "speed_limit_mph": speed_mph,
                    "flags": fmt.PATH_FLAG_UNVERIFIED,
                }
                for lat, lon in pts
            ]
            dataset.zones.append(
                ing.RawZone(
                    zone_key=zkey,
                    zone_id=int(props.get("zone_id", zone_seq_counter)),
                    name=str(props.get("name") or zkey),
                    authority_id=auth_id,
                    zone_limit_mph=speed_mph,
                    waypoints=waypoints,
                    flags=fmt.ZONE_FLAG_UNVERIFIED,
                    provenance="unverified",
                    notes=notes,
                )
            )
            n_pts = len(pts)
            for seq, (lat, lon) in enumerate(pts):
                if seq == 0:
                    ctype = fmt.CAM_AVERAGE_SPEED_ENTRY
                    brg = int(round(fmt.initial_bearing_deg(pts[0][0], pts[0][1], pts[1][0], pts[1][1]))) % 360
                elif seq == n_pts - 1:
                    ctype = fmt.CAM_AVERAGE_SPEED_EXIT
                    brg = int(round(fmt.initial_bearing_deg(pts[seq - 1][0], pts[seq - 1][1], pts[seq][0], pts[seq][1]))) % 360
                else:
                    ctype = fmt.CAM_AVERAGE_SPEED_CHECKPOINT
                    brg = int(round(fmt.initial_bearing_deg(pts[seq][0], pts[seq][1], pts[seq + 1][0], pts[seq + 1][1]))) % 360
                dataset.cameras.append(
                    ing.RawCamera(
                        source_id=f"{sid}_g{seq}",
                        source="mapatlas",
                        lat=lat,
                        lon=lon,
                        bearing_deg=brg,
                        bearing_tol_deg=35,
                        cam_type=ctype,
                        speed_limit_mph=speed_mph,
                        road_ref=road_ref,
                        zone_key=zkey,
                        gantry_seq=seq,
                        authority_id=auth_id,
                        confidence=75,
                        flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
                        provenance="unverified",
                        notes=notes,
                        tags=props,
                        allow_unmapped_way=allow_unmapped_way,
                        source_tier=2,
                    )
                )
        else:
            raise ValueError(f"MapAtlas feature {sid} unsupported geometry type {gtype!r}")

    return dataset


def parse_lufop_json(
    data: Any,
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse offline Lufop API JSON payload (ODbL 1.0). Never embeds API credentials."""
    if isinstance(data, dict):
        if isinstance(data.get("radars"), list):
            rows = data["radars"]
        elif isinstance(data.get("data"), list):
            rows = data["data"]
        else:
            raise ValueError("Lufop JSON object must contain 'radars' or 'data' list")
    elif isinstance(data, list):
        rows = data
    else:
        raise ValueError("Lufop JSON must be a list or object with 'radars'/'data'")

    dataset = IngestDatasetCompat()
    for idx, row in enumerate(rows):
        if not isinstance(row, dict):
            raise ValueError(f"Lufop record #{idx} must be a dict")
        sid = str(row.get("id") or f"lufop:{idx}")
        raw_type = str(row.get("type") or row.get("categorie") or "fixed")
        cam_type, is_cctv = _map_generic_cam_type(raw_type)
        cctv_reason = ing.is_jamcam_or_cctv(
            source_id=sid,
            notes=str(row.get("flash", "")),
            tags=row,
            cam_type_str=raw_type,
        )
        if is_cctv or cctv_reason is not None:
            dataset.rejected_cctv.append(
                {"source_id": sid, "reason": cctv_reason or f"Lufop non-enforcement type={raw_type!r}"}
            )
            continue

        lat_raw = row.get("lat")
        lon_raw = row.get("lng") if row.get("lng") is not None else row.get("lon")
        if lat_raw is None or lon_raw is None:
            raise ValueError(f"Lufop record {sid} missing lat/lng")
        lat, lon = float(lat_raw), float(lon_raw)

        default_unit = "kmh" if "vitesse" in row or "limite" in row else "mph"
        speed_mph, is_var = _parse_speed_with_unit(row, default_unit=default_unit)

        dir_raw = (
            row.get("azimut")
            if row.get("azimut") is not None
            else (row.get("azimuth") if row.get("azimuth") is not None else row.get("direction"))
        )
        brg, is_bidir = ing.parse_osm_direction(dir_raw)
        flash = str(row.get("flash", "")).strip().upper()

        flags = fmt.FLAG_UNVERIFIED
        if is_var or cam_type == fmt.CAM_VARIABLE:
            flags |= fmt.FLAG_VARIABLE_LIMIT
        if brg is None or is_bidir:
            brg = fmt.TCDB_BIDIR_BEARING
            flags |= fmt.FLAG_BIDIRECTIONAL
            tol = 180
        else:
            tol = 45

        road_ref = str(row.get("road") or _extract_uk_road_ref(str(row.get("voie", ""))))
        dataset.cameras.append(
            ing.RawCamera(
                source_id=sid,
                source="lufop",
                lat=lat,
                lon=lon,
                bearing_deg=brg,
                bearing_tol_deg=tol,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref=road_ref,
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=70,
                flags=flags,
                provenance="unverified",
                notes=f"lufop type={raw_type} flash={flash}".strip(),
                tags=row,
                allow_unmapped_way=allow_unmapped_way,
                source_tier=1,
            )
        )
    return dataset


def parse_open_gatso_csv(
    csv_text: str,
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse Open-GATSO-POI Garmin/VAG CSV (lon, lat, name, [comment]) [MIT]."""
    dataset = IngestDatasetCompat()
    reader = csv.reader(io.StringIO(csv_text))
    for idx, row in enumerate(reader):
        if not row or all(not c.strip() for c in row):
            continue
        if idx == 0 and any(h in row[0].strip().lower() for h in ("lon", "lng", "x")):
            continue
        if len(row) < 3:
            raise ValueError(f"Open-GATSO CSV line {idx + 1} has fewer than 3 columns")

        lon = float(row[0].strip())
        lat = float(row[1].strip())
        name = row[2].strip()
        comment = row[3].strip() if len(row) > 3 else ""
        blob = f"{name} {comment}".lower()
        sid = f"gatso:{idx + 1}"

        cctv_reason = ing.is_jamcam_or_cctv(source_id=sid, notes=f"{name} {comment}")
        if cctv_reason is not None or any(kw in blob for kw in _NON_CAMERA_POI_KEYWORDS):
            dataset.rejected_cctv.append(
                {
                    "source_id": sid,
                    "lat": lat,
                    "lon": lon,
                    "reason": cctv_reason or f"Open-GATSO non-camera POI excluded: {name!r}",
                }
            )
            continue

        cam_type, _ = _map_generic_cam_type(blob)
        is_var = "variable" in blob or "hadecs" in blob
        speed_mph = 0
        m_spd = re.search(r"(?:@|\b)(\d{2})\s*(?:mph)?\b", blob)
        if m_spd and not is_var:
            speed_mph = int(m_spd.group(1))
        elif "km/h" in blob or "kph" in blob:
            m_kmh = re.search(r"(\d{2,3})\s*(?:km/?h|kph)", blob)
            if m_kmh:
                speed_mph = int(round(int(m_kmh.group(1)) * 0.621371))

        brg = fmt.TCDB_BIDIR_BEARING
        tol = 180
        flags = fmt.FLAG_UNVERIFIED | fmt.FLAG_BIDIRECTIONAL
        m_deg = re.search(r"\b(\d{1,3})\s*deg\b", blob)
        if m_deg:
            brg = int(m_deg.group(1)) % 360
            tol = 45
            flags &= ~fmt.FLAG_BIDIRECTIONAL
        if is_var or cam_type == fmt.CAM_VARIABLE:
            flags |= fmt.FLAG_VARIABLE_LIMIT
            cam_type = fmt.CAM_VARIABLE

        dataset.cameras.append(
            ing.RawCamera(
                source_id=sid,
                source="open_gatso",
                lat=lat,
                lon=lon,
                bearing_deg=brg,
                bearing_tol_deg=tol,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref=_extract_uk_road_ref(f"{name} {comment}"),
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=70,
                flags=flags,
                provenance="unverified",
                notes=f"{name}; {comment}".strip("; "),
                allow_unmapped_way=allow_unmapped_way,
                source_tier=1,
            )
        )
    return dataset


def _in_uk_bbox(lat: float, lon: float) -> bool:
    if not (math.isfinite(lat) and math.isfinite(lon) and 49.8 <= lat <= 60.9 and -8.2 <= lon <= 1.8):
        return False
    # Exclude Republic of Ireland while retaining Northern Ireland and Great Britain.
    if 51.4 <= lat <= 55.4 and ((lon <= -6.0) or (lat >= 54.0 and lon <= -5.5)):
        return False
    # Exclude French Normandy / Picardy / Pas-de-Calais coast across the English Channel
    # (e.g., Dieppe 49.91, 1.08; Boulogne 50.70, 1.62; Calais 50.86, 1.74).
    if lat < 50.7 and lon > 0.4:
        return False
    if lat < 51.1 and lon > 1.4:
        return False
    return True


def _in_europe_bbox(lat: float, lon: float) -> bool:
    return math.isfinite(lat) and math.isfinite(lon) and 27.0 <= lat <= 72.0 and -25.0 <= lon <= 45.0


def parse_wales_json(
    payload: Any,
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse GoSafe Wales raw JSON array."""
    if not isinstance(payload, list):
        raise ValueError("Wales JSON payload must be a list")

    dataset = IngestDatasetCompat()
    coords_with_speed: Set[Tuple[int, int]] = set()
    pending_rows: List[Tuple[int, str, float, float, int, int, str]] = []
    for idx, row in enumerate(payload):
        if not isinstance(row, (list, tuple)) or len(row) < 4:
            raise ValueError(f"Wales record #{idx} must be a list with >= 4 elements")
        title = str(row[0]).strip()
        lat = float(row[1])
        lon = float(row[2])
        if not (math.isfinite(lat) and math.isfinite(lon)):
            raise ValueError(f"Wales record #{idx} has non-finite coordinates")
        raw_kind = str(row[3]).strip()
        county = str(row[6]).strip() if len(row) > 6 else "Wales"
        site_id = str(row[7]).strip() if len(row) > 7 and str(row[7]).strip() else str(idx + 1)
        raw_limit = str(row[8]).strip() if len(row) > 8 else ""
        speed_mph = int(raw_limit) if raw_limit.isdigit() else 0

        lk = raw_kind.lower()
        if "fixed" in lk:
            cam_type = fmt.CAM_FIXED
        elif "mobile" in lk or "exceptional" in lk:
            cam_type = fmt.CAM_MOBILE_SPEED
        elif "average" in lk:
            cam_type = fmt.CAM_AVERAGE_SPEED_ZONE
        elif "speed on green" in lk:
            cam_type = fmt.CAM_RED_LIGHT_SPEED if speed_mph > 0 else fmt.CAM_RED_LIGHT
        elif "red" in lk:
            cam_type = fmt.CAM_RED_LIGHT
        elif not lk:
            cam_type = fmt.CAM_MOBILE_SPEED if speed_mph == 0 else fmt.CAM_FIXED
        else:
            cam_type = fmt.CAM_FIXED

        if speed_mph > 0:
            coords_with_speed.add((int(round(lat * 1_000_000)), int(round(lon * 1_000_000))))
        pending_rows.append((idx, site_id, lat, lon, cam_type, speed_mph, f"{title} ({county})".strip()))

    for _, site_id, lat, lon, cam_type, speed_mph, notes in pending_rows:
        # Skip incomplete speedless FIXED duplicate when another Wales row at exact coords has speed
        if (
            cam_type == fmt.CAM_FIXED
            and speed_mph == 0
            and (int(round(lat * 1_000_000)), int(round(lon * 1_000_000))) in coords_with_speed
        ):
            continue
        dataset.cameras.append(
            ing.RawCamera(
                source_id=f"wales:{site_id}",
                source="wales",
                lat=lat,
                lon=lon,
                bearing_deg=fmt.TCDB_BIDIR_BEARING,
                bearing_tol_deg=180,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref=_extract_uk_road_ref(notes),
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=75,
                flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
                provenance="unverified",
                notes=notes,
                allow_unmapped_way=allow_unmapped_way,
                source_tier=3,
            )
        )
    return dataset


def parse_scotland_json(
    payload: Any,
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse Safety Cameras Scotland raw JSON list."""
    if not isinstance(payload, list):
        raise ValueError("Scotland JSON payload must be a list")

    dataset = IngestDatasetCompat()
    for idx, site in enumerate(payload):
        if not isinstance(site, dict):
            raise ValueError(f"Scotland record #{idx} must be a dict")
        code = str(site.get("Enforcement Location Code") or idx + 1).strip()
        desc = str(site.get("Description of Enforcement Location", "")).strip()
        raw_type = str(site.get("Camera Type", "Fixed Speed")).strip()
        speed_mph = int(site.get("Speed Limit") or 0)
        if "Latitude" not in site or "Longitude" not in site:
            raise ValueError(f"Scotland record {code} missing Latitude/Longitude")
        lat = float(site["Latitude"])
        lon = float(site["Longitude"])
        if not (math.isfinite(lat) and math.isfinite(lon)):
            raise ValueError(f"Scotland record {code} has non-finite coordinates")

        brg = fmt.TCDB_BIDIR_BEARING
        tol = 180
        flags = fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED
        s_lat, s_lon = site.get("Start Latitude"), site.get("Start Longitude")
        e_lat, e_lon = site.get("End Latitude"), site.get("End Longitude")
        if s_lat not in (None, "", "n/a") and e_lat not in (None, "", "n/a"):
            try:
                sl, slo, el, elo = float(s_lat), float(s_lon), float(e_lat), float(e_lon)
                if fmt.haversine_m(sl, slo, el, elo) >= 10.0:
                    brg = int(round(fmt.initial_bearing_deg(sl, slo, el, elo))) % 360
                    tol = 45
                    flags &= ~fmt.FLAG_BIDIRECTIONAL
            except (TypeError, ValueError):
                pass

        lt = raw_type.lower()
        if "fixed" in lt:
            cam_type = fmt.CAM_FIXED
        elif "mobile" in lt:
            cam_type = fmt.CAM_MOBILE_SPEED
        elif "dual" in lt:
            cam_type = fmt.CAM_RED_LIGHT_SPEED if speed_mph > 0 else fmt.CAM_RED_LIGHT
        elif "red" in lt:
            cam_type = fmt.CAM_RED_LIGHT
        else:
            cam_type = fmt.CAM_FIXED

        authority = str(site.get("Local Authority", "Scotland")).strip()
        dataset.cameras.append(
            ing.RawCamera(
                source_id=f"scotland:{code}",
                source="scotland",
                lat=lat,
                lon=lon,
                bearing_deg=brg,
                bearing_tol_deg=tol,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref=_extract_uk_road_ref(desc),
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=75,
                flags=flags,
                provenance="unverified",
                notes=f"{desc} [{authority}]".strip(),
                allow_unmapped_way=allow_unmapped_way,
                source_tier=3,
            )
        )
    return dataset


def _decode_polyline(encoded: str) -> List[Tuple[float, float]]:
    """Decode a Google Encoded Polyline string into (lat, lon) tuples."""
    coords: List[Tuple[float, float]] = []
    idx = 0
    lat = 0
    lon = 0
    length = len(encoded)
    while idx < length:
        for is_lon in (False, True):
            shift = 0
            result = 0
            while idx < length:
                b = ord(encoded[idx]) - 63
                idx += 1
                result |= (b & 0x1F) << shift
                shift += 5
                if b < 0x20:
                    break
            delta = ~(result >> 1) if (result & 1) else (result >> 1)
            if is_lon:
                lon += delta
            else:
                lat += delta
        coords.append((lat / 1e5, lon / 1e5))
    return coords


def parse_speedcameramap_uk(
    cameras_payload: Any,
    sections_payload: Optional[Any],
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse speedcameramap.uk cameras.json + optional sections.json into IngestDataset."""
    if not isinstance(cameras_payload, dict) or not isinstance(cameras_payload.get("rows"), list):
        raise ValueError("speedcameramap.uk cameras payload must be a dict with 'rows' list")

    kinds = list(cameras_payload.get("kinds") or ["fixed", "average", "red_light", "mobile"])
    roads = list(cameras_payload.get("roads") or [])
    streets = list(cameras_payload.get("streets") or [])
    towns = list(cameras_payload.get("towns") or [])

    parsed_sections: List[Dict[str, Any]] = []
    if sections_payload is not None:
        if not isinstance(sections_payload, dict) or not isinstance(sections_payload.get("sections"), list):
            raise ValueError("speedcameramap.uk sections payload must be a dict with 'sections' list")
        for idx, sec in enumerate(sections_payload["sections"]):
            enc = sec.get("g")
            if not enc:
                continue
            coords = _decode_polyline(enc)
            if len(coords) < 2:
                continue
            cum = fmt.polyline_cum_distances(coords)
            poly_len = cum[-1] if cum else 0.0
            raw_len = float(sec.get("lengthM") or poly_len)
            if not (150.0 <= poly_len <= 15000.0 and 150.0 <= raw_len <= 15000.0):
                continue
            seg_brgs = [
                fmt.initial_bearing_deg(coords[i][0], coords[i][1], coords[i + 1][0], coords[i + 1][1])
                for i in range(len(coords) - 1)
                if coords[i] != coords[i + 1]
            ]
            if any(fmt.angular_diff_deg(seg_brgs[i - 1], seg_brgs[i]) > 110.0 for i in range(1, len(seg_brgs))):
                continue
            sec_id = int(sec.get("id") or (idx + 1)) & 0xFFFFFFFF
            entry_brg = int(round(fmt.initial_bearing_deg(coords[0][0], coords[0][1], coords[1][0], coords[1][1]))) % 360
            exit_brg = int(round(fmt.initial_bearing_deg(coords[-2][0], coords[-2][1], coords[-1][0], coords[-1][1]))) % 360
            parsed_sections.append(
                {
                    "zone_key": f"SCM_SEC_{idx + 1}_{sec_id}",
                    "zone_id": sec_id or (idx + 1),
                    "name": str(sec.get("scheme") or sec.get("road") or f"SCM_{sec_id}"),
                    "road": str(sec.get("road") or ""),
                    "street": str(sec.get("street") or ""),
                    "limit": int(sec.get("limit") or 0),
                    "coords": coords,
                    "entry_bearing": entry_brg,
                    "exit_bearing": exit_brg,
                    "matched": [],
                }
            )

    dataset = IngestDatasetCompat()
    unmatched_avg: List[Tuple[int, float, float, int, str, str]] = []

    for idx, r in enumerate(cameras_payload["rows"]):
        lat = float(r[0])
        lon = float(r[1])
        kind_idx = int(r[2])
        kind_name = kinds[kind_idx] if 0 <= kind_idx < len(kinds) else "fixed"
        speed_mph = int(r[3])
        road_name = roads[int(r[4])] if 0 <= int(r[4]) < len(roads) else ""
        street_name = streets[int(r[5])] if 0 <= int(r[5]) < len(streets) else ""
        town_name = towns[int(r[6])] if 0 <= int(r[6]) < len(towns) else ""
        road_ref = _extract_uk_road_ref(f"{road_name} {street_name}")
        notes = ", ".join(p for p in (road_name, street_name, town_name) if p)

        cctv_reason = ing.is_jamcam_or_cctv(
            source_id=f"scm_uk:{idx + 1}",
            notes=notes,
            cam_type_str=kind_name,
        )
        if cctv_reason is not None or kind_name not in ("fixed", "average", "red_light", "mobile"):
            dataset.rejected_cctv.append(
                {
                    "source_id": f"scm_uk:{idx + 1}",
                    "lat": lat,
                    "lon": lon,
                    "reason": cctv_reason or f"Unsupported non-enforcement kind={kind_name!r}",
                }
            )
            continue

        if kind_name == "average":
            best_sec: Optional[Dict[str, Any]] = None
            best_dist = float("inf")
            best_s = 0.0
            for s in parsed_sections:
                s_pos, lat_d = fmt.project_point_along_polyline_m(lat, lon, s["coords"])
                if lat_d <= 40.0 and lat_d < best_dist:
                    best_dist = lat_d
                    best_sec = s
                    best_s = s_pos
            if best_sec is not None:
                best_sec["matched"].append((best_s, idx, lat, lon, speed_mph, road_ref, notes))
            else:
                unmatched_avg.append((idx, lat, lon, speed_mph, road_ref, notes))
            continue

        if kind_name == "red_light":
            cam_type = fmt.CAM_RED_LIGHT_SPEED if speed_mph > 0 else fmt.CAM_RED_LIGHT
        elif kind_name == "mobile":
            cam_type = fmt.CAM_MOBILE_SPEED
        else:
            cam_type = fmt.CAM_FIXED

        dataset.cameras.append(
            ing.RawCamera(
                source_id=f"scm_uk:{idx + 1}",
                source="speedcameramap_uk",
                lat=lat,
                lon=lon,
                bearing_deg=fmt.TCDB_BIDIR_BEARING,
                bearing_tol_deg=180,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref=road_ref,
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=70,
                flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
                provenance="unverified",
                notes=notes,
                allow_unmapped_way=allow_unmapped_way,
                source_tier=2,
            )
        )

    for idx, lat, lon, speed_mph, road_ref, notes in unmatched_avg:
        dataset.cameras.append(
            ing.RawCamera(
                source_id=f"scm_uk_avg:{idx + 1}",
                source="speedcameramap_uk",
                lat=lat,
                lon=lon,
                bearing_deg=fmt.TCDB_BIDIR_BEARING,
                bearing_tol_deg=180,
                cam_type=fmt.CAM_AVERAGE_SPEED_ZONE,
                speed_limit_mph=speed_mph,
                road_ref=road_ref,
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=70,
                flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
                provenance="unverified",
                notes=notes,
                allow_unmapped_way=allow_unmapped_way,
                source_tier=2,
            )
        )

    for sec in parsed_sections:
        coords = sec["coords"]
        zkey = sec["zone_key"]
        zlimit = sec["limit"]
        road_ref = _extract_uk_road_ref(sec["road"])
        waypoints = [
            {
                "lat": pt[0],
                "lon": pt[1],
                "speed_limit_mph": zlimit,
                "flags": fmt.PATH_FLAG_UNVERIFIED,
            }
            for pt in coords
        ]
        cum = fmt.polyline_cum_distances(coords)
        total_m = cum[-1]

        # Build clean gantry chain >= 150 m spacing along polyline
        raw_pts = sorted(sec["matched"], key=lambda m: m[0])
        selected: List[Tuple[float, str, float, float, int, int, str]] = []
        # Entry at start (snap matched start within 250 m or synthesize)
        if raw_pts and raw_pts[0][0] <= 250.0:
            s0, m_idx, la, lo, spd, rref, mnotes = raw_pts[0]
            selected.append((s0, f"scm_uk:{m_idx + 1}", la, lo, spd or zlimit, sec["entry_bearing"], mnotes))
            mid_candidates = raw_pts[1:]
        else:
            selected.append((0.0, f"{zkey}:entry", coords[0][0], coords[0][1], zlimit, sec["entry_bearing"], sec["road"]))
            mid_candidates = raw_pts

        # Check if we have a matched exit within 250 m of end
        if mid_candidates and (total_m - mid_candidates[-1][0]) <= 250.0 and (mid_candidates[-1][0] - selected[0][0]) >= 150.0:
            s_end, m_idx, la, lo, spd, rref, mnotes = mid_candidates[-1]
            exit_item = (s_end, f"scm_uk:{m_idx + 1}", la, lo, spd or zlimit, sec["exit_bearing"], mnotes)
            mid_candidates = mid_candidates[:-1]
        else:
            exit_item = (total_m, f"{zkey}:exit", coords[-1][0], coords[-1][1], zlimit, sec["exit_bearing"], sec["road"])

        entry_exit_hav = fmt.haversine_m(selected[0][2], selected[0][3], exit_item[2], exit_item[3])
        if (exit_item[0] - selected[0][0]) < 150.0 or (exit_item[0] - selected[0][0]) < 0.98 * entry_exit_hav:
            # Fallback to exact polyline endpoints if matched endpoints violate geometry constraints
            selected = [(0.0, f"{zkey}:entry", coords[0][0], coords[0][1], zlimit, sec["entry_bearing"], sec["road"])]
            exit_item = (total_m, f"{zkey}:exit", coords[-1][0], coords[-1][1], zlimit, sec["exit_bearing"], sec["road"])
            mid_candidates = []

        for s_pos, m_idx, la, lo, spd, _, mnotes in mid_candidates:
            hav_prev = fmt.haversine_m(selected[-1][2], selected[-1][3], la, lo)
            hav_exit = fmt.haversine_m(la, lo, exit_item[2], exit_item[3])
            ds_prev = s_pos - selected[-1][0]
            ds_exit = exit_item[0] - s_pos
            if ds_prev >= 150.0 and ds_exit >= 150.0 and ds_prev >= 0.98 * hav_prev and ds_exit >= 0.98 * hav_exit:
                # Local tangent bearing near s_pos
                best_seg = 0
                best_d = float("inf")
                for si in range(len(coords) - 1):
                    d, _, _, _, _ = fmt.point_to_segment_projection(
                        la, lo, coords[si][0], coords[si][1], coords[si + 1][0], coords[si + 1][1]
                    )
                    if d < best_d:
                        best_d = d
                        best_seg = si
                seg_brg = int(round(fmt.initial_bearing_deg(
                    coords[best_seg][0], coords[best_seg][1],
                    coords[best_seg + 1][0], coords[best_seg + 1][1],
                ))) % 360
                selected.append((s_pos, f"scm_uk:{m_idx + 1}", la, lo, spd or zlimit, seg_brg, mnotes))
            else:
                # Too close to entry/exit: demote extra point as standalone point alert
                dataset.cameras.append(
                    ing.RawCamera(
                        source_id=f"scm_uk_avg:{m_idx + 1}",
                        source="speedcameramap_uk",
                        lat=la,
                        lon=lo,
                        bearing_deg=fmt.TCDB_BIDIR_BEARING,
                        bearing_tol_deg=180,
                        cam_type=fmt.CAM_AVERAGE_SPEED_ZONE,
                        speed_limit_mph=spd or zlimit,
                        road_ref=road_ref,
                        authority_id=fmt.AUTH_OTHER_UK,
                        confidence=70,
                        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
                        provenance="unverified",
                        notes=mnotes,
                        allow_unmapped_way=allow_unmapped_way,
                        source_tier=2,
                    )
                )
        selected.append(exit_item)

        dataset.zones.append(
            ing.RawZone(
                zone_key=zkey,
                zone_id=sec["zone_id"],
                name=sec["name"],
                authority_id=fmt.AUTH_OTHER_UK,
                zone_limit_mph=zlimit,
                waypoints=waypoints,
                flags=fmt.ZONE_FLAG_UNVERIFIED,
                provenance="unverified",
                notes=sec["street"],
            )
        )
        n_sel = len(selected)
        for seq, (_, sid, la, lo, spd, brg, gnotes) in enumerate(selected):
            if seq == 0:
                ctype = fmt.CAM_AVERAGE_SPEED_ENTRY
            elif seq == n_sel - 1:
                ctype = fmt.CAM_AVERAGE_SPEED_EXIT
            else:
                ctype = fmt.CAM_AVERAGE_SPEED_CHECKPOINT
            dataset.cameras.append(
                ing.RawCamera(
                    source_id=sid,
                    source="speedcameramap_uk",
                    lat=la,
                    lon=lo,
                    bearing_deg=brg,
                    bearing_tol_deg=35,
                    cam_type=ctype,
                    speed_limit_mph=spd,
                    road_ref=road_ref,
                    zone_key=zkey,
                    gantry_seq=seq,
                    authority_id=fmt.AUTH_OTHER_UK,
                    confidence=70,
                    flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
                    provenance="unverified",
                    notes=gnotes,
                    allow_unmapped_way=allow_unmapped_way,
                    source_tier=2,
                )
            )

    return dataset


def parse_lufop_eu_csv_zip(
    zip_path: Path,
    exclude_uk_bbox: bool = True,
) -> ing.IngestDataset:
    """Parse Lufop EU CSV zip archive into canonical non-UK European RawCameras."""
    zp = Path(zip_path)
    dataset = IngestDatasetCompat()
    seen: Set[Tuple[int, int, int, int]] = set()

    try:
        zf_ctx = zipfile.ZipFile(zp, "r")
    except (zipfile.BadZipFile, OSError) as exc:
        raise ValueError(f"Invalid Lufop zip archive {zp}: {exc}") from exc

    with zf_ctx as zf:
        for info in sorted(zf.infolist(), key=lambda i: i.filename):
            if info.is_dir():
                continue
            base = Path(info.filename).name
            upper = base.upper()
            if not upper.endswith(".CSV"):
                continue
            if exclude_uk_bbox and upper.startswith(("GB", "UK")):
                continue

            stem_low = Path(base).stem.lower()
            m_spd = re.search(r"(\d+)\s*$", stem_low)
            kmh = int(m_spd.group(1)) if m_spd else 0
            speed_mph = max(0, min(255, int(round(kmh / 1.609344)))) if kmh > 0 else 0

            if upper.startswith("FR"):
                if "troncondebut" in stem_low:
                    cam_type = fmt.CAM_DANGER_ZONE_BEGIN
                elif "tronconfin" in stem_low:
                    cam_type = fmt.CAM_DANGER_ZONE_END
                else:
                    cam_type = fmt.CAM_DANGER_ZONE
            elif "feurouge" in stem_low or "feu_rouge" in stem_low:
                cam_type = fmt.CAM_RED_LIGHT_SPEED if speed_mph > 0 else fmt.CAM_RED_LIGHT
            elif "mobile" in stem_low:
                cam_type = fmt.CAM_MOBILE_SPEED
            elif "troncon" in stem_low:
                cam_type = fmt.CAM_AVERAGE_SPEED_ZONE
            else:
                cam_type = fmt.CAM_FIXED

            raw_bytes = zf.read(info.filename)
            try:
                text = raw_bytes.decode("utf-8")
            except UnicodeDecodeError:
                text = raw_bytes.decode("latin-1")

            for row_idx, row in enumerate(csv.reader(io.StringIO(text)), start=1):
                if not row or len(row) < 2:
                    continue
                try:
                    lon = float(row[0].strip())
                    lat = float(row[1].strip())
                except ValueError:
                    continue
                if not _in_europe_bbox(lat, lon):
                    continue
                if exclude_uk_bbox and _in_uk_bbox(lat, lon):
                    continue

                desc = row[2].strip() if len(row) > 2 else Path(base).stem
                key = (int(round(lat * 1_000_000)), int(round(lon * 1_000_000)), cam_type, speed_mph)
                if key in seen:
                    continue
                seen.add(key)

                dataset.cameras.append(
                    ing.RawCamera(
                        source_id=f"lufop_eu:{Path(base).stem}:{row_idx}",
                        source="lufop_eu",
                        lat=lat,
                        lon=lon,
                        bearing_deg=fmt.TCDB_BIDIR_BEARING,
                        bearing_tol_deg=180,
                        cam_type=cam_type,
                        speed_limit_mph=speed_mph,
                        authority_id=fmt.AUTH_OTHER_UK,
                        confidence=65,
                        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
                        provenance="unverified",
                        notes=desc,
                        allow_unmapped_way=True,
                        region="EU",
                        source_tier=1,
                    )
                )

    return dataset


def _emit_specs_zone_runs(
    dataset: ing.IngestDataset,
    base_zkey: str,
    base_zone_id: int,
    zone_name: str,
    ordered_items: Sequence[Dict[str, Any]],
    source: str,
    source_tier: int,
    allow_unmapped_way: bool,
    used_zone_ids: Set[int],
) -> None:
    """Split an ordered gantry chain into Rule-3 compliant SPECS RawZones, demoting singletons."""
    runs: List[List[Dict[str, Any]]] = []
    demoted: List[Dict[str, Any]] = []
    cur_run: List[Dict[str, Any]] = []
    prev_seg_brg: Optional[float] = None

    for item in ordered_items:
        if not cur_run:
            cur_run.append(item)
            continue
        prev = cur_run[-1]
        d_m = fmt.haversine_m(prev["lat"], prev["lon"], item["lat"], item["lon"])
        if d_m < 150.0:
            if d_m >= 25.0:
                demoted.append(item)
            continue
        if d_m > 15000.0:
            runs.append(cur_run)
            cur_run = [item]
            prev_seg_brg = None
            continue
        seg_brg = fmt.initial_bearing_deg(prev["lat"], prev["lon"], item["lat"], item["lon"])
        if prev_seg_brg is not None and fmt.angular_diff_deg(prev_seg_brg, seg_brg) > 90.0:
            runs.append(cur_run)
            cur_run = [item]
            prev_seg_brg = None
        else:
            cur_run.append(item)
            prev_seg_brg = seg_brg

    if cur_run:
        runs.append(cur_run)

    for run_idx, run in enumerate(runs):
        if len(run) < 2:
            demoted.extend(run)
            continue
        pos_limits = [int(p["speed_mph"]) for p in run if int(p["speed_mph"]) > 0]
        zlimit = pos_limits[0] if pos_limits else 50
        zid = (base_zone_id + run_idx) & 0xFFFFFFFF
        while zid == 0 or zid in used_zone_ids:
            zid = (zid + 1) & 0xFFFFFFFF
        used_zone_ids.add(zid)

        zkey = f"{base_zkey}_{run_idx}"
        waypoints = [
            {
                "lat": float(p["lat"]),
                "lon": float(p["lon"]),
                "speed_limit_mph": int(p["speed_mph"]) or zlimit,
                "flags": fmt.PATH_FLAG_UNVERIFIED,
            }
            for p in run
        ]
        dataset.zones.append(
            ing.RawZone(
                zone_key=zkey,
                zone_id=zid,
                name=zone_name or str(run[0].get("road_ref") or zkey),
                authority_id=fmt.AUTH_OTHER_UK,
                zone_limit_mph=zlimit,
                waypoints=waypoints,
                flags=fmt.ZONE_FLAG_UNVERIFIED,
                provenance="unverified",
                notes=str(run[0].get("notes") or ""),
            )
        )
        n_run = len(run)
        for seq, p in enumerate(run):
            if seq == 0:
                ctype = fmt.CAM_AVERAGE_SPEED_ENTRY
                seg_brg = fmt.initial_bearing_deg(run[0]["lat"], run[0]["lon"], run[1]["lat"], run[1]["lon"])
            elif seq == n_run - 1:
                ctype = fmt.CAM_AVERAGE_SPEED_EXIT
                seg_brg = fmt.initial_bearing_deg(
                    run[seq - 1]["lat"], run[seq - 1]["lon"], run[seq]["lat"], run[seq]["lon"]
                )
            else:
                ctype = fmt.CAM_AVERAGE_SPEED_CHECKPOINT
                seg_brg = fmt.initial_bearing_deg(
                    run[seq]["lat"], run[seq]["lon"], run[seq + 1]["lat"], run[seq + 1]["lon"]
                )
            dataset.cameras.append(
                ing.RawCamera(
                    source_id=str(p["source_id"]),
                    source=source,
                    lat=float(p["lat"]),
                    lon=float(p["lon"]),
                    bearing_deg=int(round(seg_brg)) % 360,
                    bearing_tol_deg=35,
                    cam_type=ctype,
                    speed_limit_mph=int(p["speed_mph"]) or zlimit,
                    road_ref=str(p.get("road_ref") or ""),
                    zone_key=zkey,
                    gantry_seq=seq,
                    authority_id=fmt.AUTH_OTHER_UK,
                    confidence=75,
                    flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
                    provenance="unverified",
                    notes=str(p.get("notes") or ""),
                    allow_unmapped_way=allow_unmapped_way,
                    source_tier=source_tier,
                )
            )

    for p in demoted:
        dataset.cameras.append(
            ing.RawCamera(
                source_id=str(p["source_id"]),
                source=source,
                lat=float(p["lat"]),
                lon=float(p["lon"]),
                bearing_deg=fmt.TCDB_BIDIR_BEARING,
                bearing_tol_deg=180,
                cam_type=fmt.CAM_AVERAGE_SPEED_ZONE,
                speed_limit_mph=max(0, int(p["speed_mph"])),
                road_ref=str(p.get("road_ref") or ""),
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=75,
                flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
                provenance="unverified",
                notes=str(p.get("notes") or ""),
                allow_unmapped_way=allow_unmapped_way,
                source_tier=source_tier,
            )
        )


def parse_speedcameramap_couk_json(
    payload: Any,
    allow_unmapped_way: bool = True,
    include_bus_lane: bool = False,
    zones_only: bool = False,
) -> ing.IngestDataset:
    """Parse speedcameramap.co.uk tile dump JSON (`{'rows': [[id, lat, lon, limit, code], ...]}`)."""
    if isinstance(payload, dict) and isinstance(payload.get("rows"), list):
        raw_rows = payload["rows"]
    elif isinstance(payload, list):
        raw_rows = payload
    else:
        raise ValueError("speedcameramap.co.uk payload must be a dict with 'rows' list or a list")

    dataset = IngestDatasetCompat()
    seen_ids: Set[int] = set()
    specs_groups: Dict[int, List[Tuple[Tuple[int, int, int], Dict[str, Any]]]] = {}
    used_zone_ids: Set[int] = set()

    for idx, row in enumerate(raw_rows):
        if not isinstance(row, (list, tuple)) or len(row) < 5:
            continue
        try:
            raw_id = int(row[0])
            lat = float(row[1])
            lon = float(row[2])
        except (TypeError, ValueError):
            continue
        if not (math.isfinite(lat) and math.isfinite(lon)) or not _in_uk_bbox(lat, lon):
            continue
        if raw_id in seen_ids:
            continue
        seen_ids.add(raw_id)

        code = str(row[4] or "").strip().upper()
        if code == "BK" and not include_bus_lane:
            continue

        sid = f"scm_couk:{raw_id}:{idx}"
        limit_str = "" if row[3] is None else str(row[3]).strip().lower()
        is_var = "var" in limit_str
        speed_mph = 0
        if not is_var and limit_str and limit_str != "n/a":
            m_lim = re.search(r"(\d+)", limit_str)
            if m_lim:
                val = int(m_lim.group(1))
                if 1 <= val <= 120:
                    speed_mph = val

        if code in ("SC", "SCM", "SCE"):
            if raw_id >= 1_000_000_000:
                offset = raw_id - 1_000_000_000
                base_id = offset // 1000
                sort_key = (0, offset % 1000, raw_id)
            elif code == "SC":
                base_id = raw_id
                sort_key = (-1, raw_id, raw_id)
            elif code == "SCM":
                base_id = raw_id
                sort_key = (0, raw_id, raw_id)
            else:
                base_id = raw_id
                sort_key = (1, raw_id, raw_id)
            specs_groups.setdefault(base_id, []).append(
                (
                    sort_key,
                    {
                        "source_id": sid,
                        "lat": lat,
                        "lon": lon,
                        "speed_mph": speed_mph,
                        "road_ref": "",
                        "notes": f"scm_couk {code} group={base_id}",
                    },
                )
            )
            continue

        if code == "GA":
            cam_type = fmt.CAM_RED_LIGHT_SPEED
        elif code == "A":
            cam_type = fmt.CAM_RED_LIGHT
        elif code in ("G", "GK") and is_var:
            cam_type = fmt.CAM_VARIABLE
        else:
            cam_type = fmt.CAM_FIXED

        if zones_only and cam_type != fmt.CAM_VARIABLE:
            continue

        flags = fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED
        if cam_type == fmt.CAM_VARIABLE or is_var:
            flags |= fmt.FLAG_VARIABLE_LIMIT

        dataset.cameras.append(
            ing.RawCamera(
                source_id=sid,
                source="speedcameramap_couk",
                lat=lat,
                lon=lon,
                bearing_deg=fmt.TCDB_BIDIR_BEARING,
                bearing_tol_deg=180,
                cam_type=cam_type,
                speed_limit_mph=speed_mph,
                road_ref="",
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=72,
                flags=flags,
                provenance="unverified",
                notes=f"scm_couk code={code}",
                allow_unmapped_way=allow_unmapped_way,
                source_tier=2,
            )
        )

    for base_id in sorted(specs_groups):
        ordered = [item[1] for item in sorted(specs_groups[base_id], key=lambda item: item[0])]
        base_zid = 800_000_000 + (base_id % 10_000_000) * 10
        _emit_specs_zone_runs(
            dataset=dataset,
            base_zkey=f"SCM_COUK_{base_id}",
            base_zone_id=base_zid,
            zone_name=f"SCM_COUK_{base_id}",
            ordered_items=ordered,
            source="speedcameramap_couk",
            source_tier=2,
            allow_unmapped_way=allow_unmapped_way,
            used_zone_ids=used_zone_ids,
        )

    return dataset


def parse_uk_cameras_dataset_json(
    payload: Any,
    allow_unmapped_way: bool = True,
) -> ing.IngestDataset:
    """Parse curated UK cameras dataset JSON array (tests/fixtures/speedcam/uk_cameras_dataset.json)."""
    if not isinstance(payload, list):
        raise ValueError("UK dataset JSON payload must be a list")

    from tools.speedcam.fetch_uk_camera_dataset import (
        ROAD_OBJECT_AVERAGE,
        ROAD_OBJECT_MOBILE,
        ROAD_OBJECT_RED_LIGHT,
        ROAD_OBJECT_RED_LIGHT_SPEED,
        ROAD_OBJECT_VARIABLE,
    )

    dataset = IngestDatasetCompat()
    zone_groups: Dict[int, List[Dict[str, Any]]] = {}
    used_zone_ids: Set[int] = set()

    for idx, row in enumerate(payload):
        if not isinstance(row, dict):
            raise ValueError(f"UK dataset record #{idx} must be a dict")
        lat_raw = row.get("latitude")
        lon_raw = row.get("longitude")
        if lat_raw is None or lon_raw is None:
            raise ValueError(f"UK dataset record #{idx} missing latitude/longitude")
        lat, lon = float(lat_raw), float(lon_raw)
        if not _in_uk_bbox(lat, lon):
            continue

        sid = str(row.get("id") or f"ukds:{idx}")
        notes = str(row.get("street") or row.get("road") or "")
        reason = ing.is_jamcam_or_cctv(source_id=sid, notes=notes, tags=row)
        if reason is not None:
            dataset.rejected_cctv.append({"source_id": sid, "lat": lat, "lon": lon, "reason": reason})
            continue

        raw_ct = int(row.get("camera_type") or row.get("road_object_type") or 0)
        zid = int(row.get("zone_id") or 0)
        if raw_ct == ROAD_OBJECT_AVERAGE and zid > 0:
            zone_groups.setdefault(zid, []).append(
                {
                    "source_id": sid,
                    "lat": lat,
                    "lon": lon,
                    "speed_mph": max(0, int(row.get("speed_limit_mph") or 0)),
                    "zone_role": int(row.get("zone_role") or 0),
                    "road_ref": _extract_uk_road_ref(str(row.get("road") or notes)),
                    "notes": notes,
                    "idx": idx,
                }
            )
            continue

        if raw_ct == ROAD_OBJECT_RED_LIGHT_SPEED:
            cam_type = fmt.CAM_RED_LIGHT_SPEED
        elif raw_ct == ROAD_OBJECT_RED_LIGHT:
            cam_type = fmt.CAM_RED_LIGHT
        elif raw_ct == ROAD_OBJECT_VARIABLE:
            cam_type = fmt.CAM_VARIABLE
        elif raw_ct == ROAD_OBJECT_MOBILE:
            cam_type = fmt.CAM_MOBILE_SPEED
        elif raw_ct == ROAD_OBJECT_AVERAGE:
            cam_type = fmt.CAM_AVERAGE_SPEED_ZONE
        else:
            cam_type = fmt.CAM_FIXED

        raw_brg = int(row.get("bearing_deg") if row.get("bearing_deg") is not None else fmt.TCDB_BIDIR_BEARING)
        is_bidir = raw_brg == fmt.TCDB_BIDIR_BEARING or raw_brg < 0
        brg = fmt.TCDB_BIDIR_BEARING if is_bidir else (raw_brg % 360)
        flags = fmt.FLAG_UNVERIFIED
        if is_bidir:
            flags |= fmt.FLAG_BIDIRECTIONAL
        if cam_type == fmt.CAM_VARIABLE:
            flags |= fmt.FLAG_VARIABLE_LIMIT

        road_ref = _extract_uk_road_ref(str(row.get("road") or notes))
        dataset.cameras.append(
            ing.RawCamera(
                source_id=sid,
                source="uk_dataset",
                lat=lat,
                lon=lon,
                bearing_deg=brg,
                bearing_tol_deg=180 if is_bidir else 35,
                cam_type=cam_type,
                speed_limit_mph=max(0, int(row.get("speed_limit_mph") or 0)),
                road_ref=road_ref,
                authority_id=_map_tfl_authority(str(row.get("source") or "OTHER_UK")),
                confidence=75,
                flags=flags,
                provenance="unverified",
                notes=notes,
                allow_unmapped_way=allow_unmapped_way,
                source_tier=3,
            )
        )

    role_order = {1: 0, 3: 1, 2: 2}
    for zid in sorted(zone_groups):
        members = zone_groups[zid]
        begins = [m for m in members if m["zone_role"] == 1]
        ends = [m for m in members if m["zone_role"] == 2]
        origin = begins[0] if begins else members[0]
        dest = ends[-1] if ends else members[-1]
        lat0, lon0 = float(origin["lat"]), float(origin["lon"])
        lat1, lon1 = float(dest["lat"]), float(dest["lon"])
        cos_lat = max(0.1, math.cos(math.radians(0.5 * (lat0 + lat1))))
        dlat, dlon = lat1 - lat0, (lon1 - lon0) * cos_lat

        def _ukds_sort_key(m: Dict[str, Any]) -> Tuple[int, float, int]:
            prio = role_order.get(int(m["zone_role"]), 1)
            proj = (float(m["lat"]) - lat0) * dlat + (float(m["lon"]) - lon0) * cos_lat * dlon
            return (prio, proj, int(m["idx"]))

        ordered = sorted(members, key=_ukds_sort_key)
        zname = str(ordered[0].get("road_ref") or ordered[0].get("notes") or f"UKDS_Z_{zid}")
        base_zid = 900_000_000 + (zid % 10_000_000) * 10
        _emit_specs_zone_runs(
            dataset=dataset,
            base_zkey=f"UKDS_Z_{zid}",
            base_zone_id=base_zid,
            zone_name=zname,
            ordered_items=ordered,
            source="uk_dataset",
            source_tier=2,
            allow_unmapped_way=allow_unmapped_way,
            used_zone_ids=used_zone_ids,
        )

    return dataset


def parse_osm_pbf(
    pbf_path: Path,
    extra_snap_coords: Optional[Sequence[Tuple[float, float]]] = None,
) -> ing.IngestDataset:
    """Extract UK speed cameras, enforcement zones, and snapped ways from an .osm.pbf."""
    from tools.speedcam.compile_camera_db import OMNIDIRECTIONAL_BEARING
    from tools.speedcam.extract_osm_pbf import extract_cameras_from_pbf, parse_osm_maxspeed
    from tools.speedcam.fetch_uk_camera_dataset import (
        ROAD_OBJECT_AVERAGE,
        ROAD_OBJECT_FIXED,
        ROAD_OBJECT_MOBILE,
        ROAD_OBJECT_RED_LIGHT,
        ROAD_OBJECT_RED_LIGHT_SPEED,
        ROAD_OBJECT_VARIABLE,
        ZoneRole,
    )

    pbf = Path(pbf_path)
    if not pbf.is_file():
        raise ValueError(f"OSM PBF file not found: {pbf}")

    snap_targets = None
    if extra_snap_coords:
        seen_cells: Set[Tuple[int, int]] = set()
        dedup_targets: List[Dict[str, float]] = []
        for lat, lon in extra_snap_coords:
            cell = (math.floor(float(lat) / 0.005), math.floor(float(lon) / 0.005))
            if cell not in seen_cells:
                seen_cells.add(cell)
                dedup_targets.append({"latitude": float(lat), "longitude": float(lon)})
        if dedup_targets:
            snap_targets = [dedup_targets]

    raw_ways: Dict[int, Dict[str, Any]] = {}
    records = extract_cameras_from_pbf(pbf, snap_targets=snap_targets, out_ways=raw_ways)

    dataset = IngestDatasetCompat()
    for wid, w in sorted(raw_ways.items()):
        coords = w.get("coords") or []
        if len(coords) < 2:
            continue
        ow_raw = str(w.get("oneway", "")).strip().lower()
        is_oneway = ow_raw in ("yes", "1", "true", "-1") or w.get("highway") in ("motorway", "motorway_link")
        way_coords = list(reversed(coords)) if ow_raw == "-1" else list(coords)
        hw = str(w.get("highway", "")).lower()
        dataset.ways.append(
            ing.RoadWay(
                way_id=f"osm_way:{wid}",
                ref=str(w.get("ref", "")).strip(),
                name=str(w.get("name", "")).strip(),
                oneway=is_oneway,
                maxspeed_mph=parse_osm_maxspeed(w.get("maxspeed"), highway=hw),
                coords=way_coords,
                is_slip=hw.endswith("_link"),
                dual_carriageway=is_oneway,
            )
        )

    zone_groups: Dict[int, List[Dict[str, Any]]] = {}
    for rec in records:
        zid = int(rec.get("zone_id") or 0)
        if zid != 0 and rec.get("camera_type") == ROAD_OBJECT_AVERAGE:
            zone_groups.setdefault(zid, []).append(rec)
            continue

        raw_ct = int(rec.get("camera_type") or ROAD_OBJECT_FIXED)
        if raw_ct == ROAD_OBJECT_RED_LIGHT_SPEED:
            cam_type = fmt.CAM_RED_LIGHT_SPEED
        elif raw_ct == ROAD_OBJECT_RED_LIGHT:
            cam_type = fmt.CAM_RED_LIGHT
        elif raw_ct == ROAD_OBJECT_VARIABLE:
            cam_type = fmt.CAM_VARIABLE
        elif raw_ct == ROAD_OBJECT_MOBILE:
            cam_type = fmt.CAM_MOBILE_SPEED
        elif raw_ct == ROAD_OBJECT_AVERAGE:
            cam_type = fmt.CAM_AVERAGE_SPEED_ZONE
        else:
            cam_type = fmt.CAM_FIXED

        raw_brg = int(rec.get("bearing_deg", OMNIDIRECTIONAL_BEARING))
        is_bidir = raw_brg == OMNIDIRECTIONAL_BEARING or raw_brg == fmt.TCDB_BIDIR_BEARING
        brg = fmt.TCDB_BIDIR_BEARING if is_bidir else (raw_brg % 360)
        flags = fmt.FLAG_UNVERIFIED
        if is_bidir:
            flags |= fmt.FLAG_BIDIRECTIONAL
        if cam_type == fmt.CAM_VARIABLE:
            flags |= fmt.FLAG_VARIABLE_LIMIT

        dataset.cameras.append(
            ing.RawCamera(
                source_id=str(rec.get("id") or f"osm_node:{rec.get('osm_id')}"),
                source="osm_pbf",
                lat=float(rec["latitude"]),
                lon=float(rec["longitude"]),
                bearing_deg=brg,
                bearing_tol_deg=180 if is_bidir else 35,
                cam_type=cam_type,
                speed_limit_mph=int(rec.get("speed_limit_mph") or 0),
                road_ref=_extract_uk_road_ref(str(rec.get("road") or "")),
                authority_id=fmt.AUTH_OTHER_UK,
                confidence=80,
                flags=flags,
                provenance="unverified",
                notes=str(rec.get("street") or rec.get("road") or ""),
                allow_unmapped_way=True,
                source_tier=4,
            )
        )

    role_order = {int(ZoneRole.BEGIN): 0, int(ZoneRole.CHECKPOINT): 1, int(ZoneRole.END): 2}
    for zid, members in sorted(zone_groups.items()):
        begins = [m for m in members if int(m.get("zone_role") or 0) == int(ZoneRole.BEGIN)]
        ends = [m for m in members if int(m.get("zone_role") or 0) == int(ZoneRole.END)]
        origin = begins[0] if begins else members[0]
        dest = ends[-1] if ends else members[-1]
        lat0, lon0 = float(origin["latitude"]), float(origin["longitude"])
        lat1, lon1 = float(dest["latitude"]), float(dest["longitude"])
        cos_lat = max(0.1, math.cos(math.radians(0.5 * (lat0 + lat1))))
        dlat, dlon = lat1 - lat0, (lon1 - lon0) * cos_lat

        def _zone_sort_key(m: Dict[str, Any]) -> Tuple[int, float, int]:
            prio = role_order.get(int(m.get("zone_role") or 0), 1)
            proj = (float(m["latitude"]) - lat0) * dlat + (float(m["longitude"]) - lon0) * cos_lat * dlon
            return (prio, proj, int(m.get("osm_id") or 0))

        ordered = sorted(members, key=_zone_sort_key)
        # Keep only gantries spaced >= 150 m and <= 15000 m with bearing & polyline continuity <= 90 deg
        kept: List[Dict[str, Any]] = []
        prev_seg_brg: Optional[float] = None
        for m in ordered:
            if not kept:
                kept.append(m)
                continue
            prev = kept[-1]
            d_m = fmt.haversine_m(prev["latitude"], prev["longitude"], m["latitude"], m["longitude"])
            seg_brg = fmt.initial_bearing_deg(prev["latitude"], prev["longitude"], m["latitude"], m["longitude"])
            b1 = prev.get("bearing_deg", OMNIDIRECTIONAL_BEARING)
            b2 = m.get("bearing_deg", OMNIDIRECTIONAL_BEARING)
            b_ok = True
            if b1 != OMNIDIRECTIONAL_BEARING and b2 != OMNIDIRECTIONAL_BEARING:
                b_ok = fmt.angular_diff_deg(b1, b2) <= 90.0
            if prev_seg_brg is not None and fmt.angular_diff_deg(prev_seg_brg, seg_brg) > 90.0:
                b_ok = False
            if 150.0 <= d_m <= 15000.0 and b_ok:
                kept.append(m)
                prev_seg_brg = seg_brg

        if len(kept) < 2:
            for m in ordered:
                raw_brg = int(m.get("bearing_deg", OMNIDIRECTIONAL_BEARING))
                is_bidir = raw_brg == OMNIDIRECTIONAL_BEARING
                dataset.cameras.append(
                    ing.RawCamera(
                        source_id=str(m.get("id") or f"osm_node:{m.get('osm_id')}"),
                        source="osm_pbf",
                        lat=float(m["latitude"]),
                        lon=float(m["longitude"]),
                        bearing_deg=fmt.TCDB_BIDIR_BEARING if is_bidir else (raw_brg % 360),
                        bearing_tol_deg=180 if is_bidir else 35,
                        cam_type=fmt.CAM_AVERAGE_SPEED_ZONE,
                        speed_limit_mph=int(m.get("speed_limit_mph") or 0),
                        road_ref=_extract_uk_road_ref(str(m.get("road") or "")),
                        authority_id=fmt.AUTH_OTHER_UK,
                        confidence=80,
                        flags=(fmt.FLAG_BIDIRECTIONAL if is_bidir else 0) | fmt.FLAG_UNVERIFIED,
                        provenance="unverified",
                        notes=str(m.get("street") or m.get("road") or ""),
                        allow_unmapped_way=True,
                        source_tier=4,
                    )
                )
            continue

        zkey = f"OSM_PBF_ZONE_{zid}"
        zlimit = max((int(m.get("speed_limit_mph") or 0) for m in kept), default=0)
        zname = str(kept[0].get("road") or kept[0].get("street") or zkey)
        waypoints = [
            {
                "lat": float(m["latitude"]),
                "lon": float(m["longitude"]),
                "speed_limit_mph": int(m.get("speed_limit_mph") or zlimit),
                "flags": fmt.PATH_FLAG_UNVERIFIED,
            }
            for m in kept
        ]
        dataset.zones.append(
            ing.RawZone(
                zone_key=zkey,
                zone_id=int(zid) & 0xFFFFFFFF,
                name=zname,
                authority_id=fmt.AUTH_OTHER_UK,
                zone_limit_mph=zlimit,
                waypoints=waypoints,
                flags=fmt.ZONE_FLAG_UNVERIFIED,
                provenance="unverified",
                notes="OSM PBF average_speed zone",
            )
        )
        for seq, m in enumerate(kept):
            if seq == 0:
                ctype = fmt.CAM_AVERAGE_SPEED_ENTRY
                seg_brg = int(round(fmt.initial_bearing_deg(
                    kept[0]["latitude"], kept[0]["longitude"], kept[1]["latitude"], kept[1]["longitude"]
                ))) % 360
            elif seq == len(kept) - 1:
                ctype = fmt.CAM_AVERAGE_SPEED_EXIT
                seg_brg = int(round(fmt.initial_bearing_deg(
                    kept[seq - 1]["latitude"], kept[seq - 1]["longitude"], kept[seq]["latitude"], kept[seq]["longitude"]
                ))) % 360
            else:
                ctype = fmt.CAM_AVERAGE_SPEED_CHECKPOINT
                seg_brg = int(round(fmt.initial_bearing_deg(
                    kept[seq]["latitude"], kept[seq]["longitude"], kept[seq + 1]["latitude"], kept[seq + 1]["longitude"]
                ))) % 360
            raw_brg = int(m.get("bearing_deg", OMNIDIRECTIONAL_BEARING))
            is_bidir = raw_brg == OMNIDIRECTIONAL_BEARING
            brg_val = seg_brg if is_bidir else (raw_brg % 360)
            dataset.cameras.append(
                ing.RawCamera(
                    source_id=str(m.get("id") or f"osm_node:{m.get('osm_id')}"),
                    source="osm_pbf",
                    lat=float(m["latitude"]),
                    lon=float(m["longitude"]),
                    bearing_deg=brg_val,
                    bearing_tol_deg=35,
                    cam_type=ctype,
                    speed_limit_mph=int(m.get("speed_limit_mph") or zlimit),
                    road_ref=_extract_uk_road_ref(str(m.get("road") or "")),
                    zone_key=zkey,
                    gantry_seq=seq,
                    authority_id=fmt.AUTH_OTHER_UK,
                    confidence=80,
                    flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
                    provenance="unverified",
                    notes=str(m.get("street") or m.get("road") or ""),
                    allow_unmapped_way=True,
                    source_tier=4,
                )
            )

    return dataset


def extract_osm_surveillance_nodes(
    pbf_path: Path,
) -> List[Tuple[float, float, Dict[str, str]]]:
    """Return non-enforcement man_made=surveillance CCTV/ALPR/panning nodes from an .osm.pbf."""
    import osmium
    import osmium.filter

    pbf = Path(pbf_path)
    if not pbf.is_file():
        return []

    class _SurvCollector(osmium.SimpleHandler):
        def __init__(self) -> None:
            super().__init__()
            self.nodes: List[Tuple[float, float, Dict[str, str]]] = []

        def node(self, n: osmium.osm.Node) -> None:
            if not n.location.valid():
                return
            tags = {t.k.lower(): t.v.lower() for t in n.tags}
            if tags.get("highway") == "speed_camera":
                return
            enf = tags.get("enforcement", "")
            if enf in ("maxspeed", "average_speed", "traffic_signals", "speed_camera", "red_light"):
                return
            surv_t = tags.get("surveillance:type", "")
            cam_t = tags.get("camera:type", "")
            surv = tags.get("surveillance", "")
            surv_z = tags.get("surveillance:zone", "")
            surv_p = tags.get("surveillance:purpose", "")
            if (
                surv_t in ("alpr", "anpr")
                or cam_t in ("panning", "dome")
                or surv in ("traffic", "public", "webcam")
                or surv_z == "traffic"
                or any(k in surv_p for k in ("lez", "ulez", "caz", "congestion", "bus", "traffic"))
            ):
                self.nodes.append((float(n.location.lat), float(n.location.lon), tags))

    handler = _SurvCollector()
    handler.apply_file(
        str(pbf),
        locations=True,
        filters=[osmium.filter.TagFilter(("man_made", "surveillance"))],
    )
    return handler.nodes


def IngestDatasetCompat() -> ing.IngestDataset:
    return ing.IngestDataset()
