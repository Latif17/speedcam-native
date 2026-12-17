"""Offline OSM Overpass, TfL CSV/JSON, and baseline seed ingestion.

Produces canonical intermediate records (RoadWay, RawCamera, RawZone) while
explicitly filtering non-enforcement CCTV/JamCams and disambiguating 180-degree
OSM camera-facing direction tags against oneway=yes carriageway tangents.
"""

from __future__ import annotations

import csv
from dataclasses import dataclass, field
import io
import json
import math
from pathlib import Path
import re
from typing import Any, Dict, List, Optional, Sequence, Tuple

if __package__:
    from . import tcdb_format as fmt
else:
    import tcdb_format as fmt


_CARDINAL_BEARINGS = {
    "N": 0,
    "NNE": 22,
    "NE": 45,
    "ENE": 67,
    "E": 90,
    "ESE": 112,
    "SE": 135,
    "SSE": 157,
    "S": 180,
    "SSW": 202,
    "SW": 225,
    "WSW": 247,
    "W": 270,
    "WNW": 292,
    "NW": 315,
    "NNW": 337,
}


@dataclass
class RoadWay:
    way_id: str
    ref: str
    name: str
    oneway: bool
    maxspeed_mph: int
    coords: List[Tuple[float, float]]
    carriageway: str = ""
    is_slip: bool = False
    dual_carriageway: bool = False
    authority_hint: str = ""


@dataclass
class RawCamera:
    source_id: str
    source: str
    lat: float
    lon: float
    bearing_deg: Optional[int]
    bearing_tol_deg: Optional[int]
    cam_type: int
    speed_limit_mph: int
    road_ref: str = ""
    zone_key: Optional[str] = None
    gantry_seq: Optional[int] = None
    authority_id: int = fmt.AUTH_UNKNOWN
    confidence: int = 80
    flags: int = 0
    provenance: str = "verified"
    notes: str = ""
    tags: Dict[str, Any] = field(default_factory=dict)
    link_dist_m: Optional[int] = None
    is_slip: bool = False
    add_override: bool = False
    way_maxspeed_override: bool = False
    disambiguated_180: bool = False
    allow_unmapped_way: bool = False
    region: str = "UK"
    source_tier: int = 0


@dataclass
class RawZone:
    zone_key: str
    zone_id: int
    name: str
    authority_id: int
    zone_limit_mph: int
    direction: str = ""
    waypoints: List[Dict[str, Any]] = field(default_factory=list)
    flags: int = 0
    provenance: str = "verified"
    notes: str = ""


@dataclass
class IngestDataset:
    ways: List[RoadWay] = field(default_factory=list)
    cameras: List[RawCamera] = field(default_factory=list)
    zones: List[RawZone] = field(default_factory=list)
    rejected_cctv: List[Dict[str, Any]] = field(default_factory=list)
    flipped_180_osm_directions: List[Dict[str, Any]] = field(default_factory=list)


def is_jamcam_or_cctv(
    source_id: str = "",
    notes: str = "",
    tags: Optional[Dict[str, Any]] = None,
    cam_type_str: str = "",
) -> Optional[str]:
    """Return rejection reason if record represents non-enforcement CCTV/JamCam/ALPR/ULEZ, else None."""
    t = {str(k).lower(): str(v).lower() for k, v in (tags or {}).items()}
    blob = " ".join(
        [
            source_id.lower(),
            notes.lower(),
            cam_type_str.lower(),
            t.get("name", ""),
            t.get("operator", ""),
            t.get("description", ""),
            t.get("note", ""),
            t.get("surveillance", ""),
            t.get("surveillance:type", ""),
            t.get("surveillance:purpose", ""),
            t.get("man_made", ""),
            t.get("camera:type", ""),
            t.get("enforcement", ""),
        ]
    )
    enf = t.get("enforcement", "").strip()
    cam_t = t.get("camera:type", "").strip()
    surv = t.get("surveillance", "").strip()
    surv_t = t.get("surveillance:type", "").strip()
    surv_p = t.get("surveillance:purpose", "").strip()

    if "jamcam" in blob or "jam_cam" in blob or "jam-cam" in blob:
        return "TfL JamCam non-enforcement traffic camera excluded"
    if cam_t in ("dome", "panning"):
        return f"Non-enforcement panning/dome CCTV camera:type={cam_t} excluded"
    if surv_t in ("alpr", "anpr"):
        return f"Non-enforcement ALPR/ANPR surveillance:type={surv_t} excluded"
    if surv_p and "speed" not in surv_p and any(
        k in surv_p for k in ("lez", "ulez", "caz", "clean_air", "congestion", "bus", "parking", "security", "traffic")
    ):
        return f"Non-speed surveillance:purpose={surv_p} excluded"
    if enf in (
        "anpr", "alpr", "bus_lane", "ulez", "lez", "low_emission_zone",
        "congestion_charge", "box_junction", "yellow_box", "toll", "parking", "weight",
    ):
        return f"Non-speed enforcement={enf} excluded"
    if any(k in t for k in ("disused:highway", "removed:highway", "abandoned:highway")) and t.get("highway") != "speed_camera":
        return "Disused/removed camera excluded"
    if surv in ("traffic", "webcam", "public", "outdoor", "camera") and enf not in ("maxspeed", "average_speed"):
        return f"Non-enforcement surveillance={surv} excluded"
    if t.get("man_made") == "surveillance" and t.get("highway") != "speed_camera":
        if "enforcement" not in t and enf != "maxspeed":
            return "OSM surveillance/traffic camera without enforcement role excluded"
    if any(
        kw in blob
        for kw in (
            "cctv",
            "alpr",
            "anpr",
            "ulez",
            "low emission zone",
            "clean air zone",
            "congestion charge",
            "bus lane",
            "yellow box",
            "box junction",
            "traffic monitoring",
            "dummy camera",
        )
    ) and enf not in ("maxspeed", "average_speed"):
        return "Non-speed CCTV/ULEZ/ANPR/traffic monitoring camera excluded"
    if cam_type_str.upper() in ("CCTV", "JAMCAM", "SURVEILLANCE", "ANPR", "ALPR", "ULEZ"):
        return f"Explicit non-enforcement type {cam_type_str} excluded"
    return None


def parse_cam_type(val: Any) -> int:
    if isinstance(val, int):
        return val
    s = str(val or "UNKNOWN").strip().upper()
    return fmt.CAM_TYPE_NAMES.get(s, fmt.CAM_UNKNOWN)


def parse_authority_id(val: Any) -> int:
    if isinstance(val, int):
        return val
    s = str(val or "UNKNOWN").strip().upper()
    return fmt.AUTHORITY_NAMES.get(s, fmt.AUTH_UNKNOWN)


def parse_maxspeed_mph(raw: Any) -> Tuple[int, bool]:
    """Parse OSM/CSV maxspeed into (mph, is_variable)."""
    if raw is None:
        return 0, False
    if isinstance(raw, (int, float)):
        return int(round(raw)), False
    s = str(raw).strip().lower()
    if not s or s in ("none", "unknown"):
        return 0, False
    if "variable" in s or "signals" in s:
        return 0, True
    if s in ("nsl", "gb:nsl_dual"):
        return 70, False
    if s == "gb:nsl_single":
        return 60, False
    m = re.search(r"(\d+)\s*mph", s)
    if m:
        return int(m.group(1)), False
    m_num = re.fullmatch(r"(\d+)", s)
    if m_num:
        return int(m_num.group(1)), False
    m_kmh = re.search(r"(\d+)\s*km/?h", s)
    if m_kmh:
        return int(round(int(m_kmh.group(1)) * 0.621371)), False
    return 0, False


def parse_osm_direction(raw: Any) -> Tuple[Optional[int], bool]:
    """Parse OSM direction tag. Returns (bearing_deg, is_bidirectional)."""
    if raw is None:
        return None, False
    if isinstance(raw, (int, float)):
        v = int(round(float(raw)))
        if v == fmt.TCDB_BIDIR_BEARING:
            return fmt.TCDB_BIDIR_BEARING, True
        return v % 360, False
    s = str(raw).strip().upper()
    if not s:
        return None, False
    if s in ("BOTH", "ALL", "BIDIR", "BIDIRECTIONAL"):
        return fmt.TCDB_BIDIR_BEARING, True
    if s in _CARDINAL_BEARINGS:
        return _CARDINAL_BEARINGS[s], False
    m = re.match(r"^(-?\d+(?:\.\d+)?)", s)
    if m:
        return int(round(float(m.group(1)))) % 360, False
    return None, False


def osgb36_to_wgs84(easting: float, northing: float) -> Tuple[float, float]:
    """Convert OSGB36 (Airy 1830 / EPSG:27700) Easting/Northing to WGS84 (lat, lon)."""
    # Airy 1830 ellipsoid
    a = 6377563.396
    b = 6356256.909
    F0 = 0.9996012717
    lat0 = math.radians(49.0)
    lon0 = math.radians(-2.0)
    N0 = -100000.0
    E0 = 400000.0
    e2 = 1.0 - (b * b) / (a * a)
    n = (a - b) / (a + b)
    n2 = n * n
    n3 = n * n * n

    lat = lat0
    M = 0.0
    while True:
        lat = (northing - N0 - M) / (a * F0) + lat
        Ma = (1.0 + n + (5.0 / 4.0) * n2 + (5.0 / 4.0) * n3) * (lat - lat0)
        Mb = (3.0 * n + 3.0 * n2 + (21.0 / 8.0) * n3) * math.sin(lat - lat0) * math.cos(lat + lat0)
        Mc = ((15.0 / 8.0) * n2 + (15.0 / 8.0) * n3) * math.sin(2.0 * (lat - lat0)) * math.cos(2.0 * (lat + lat0))
        Md = (35.0 / 24.0) * n3 * math.sin(3.0 * (lat - lat0)) * math.cos(3.0 * (lat + lat0))
        M = b * F0 * (Ma - Mb + Mc - Md)
        if abs(northing - N0 - M) < 1e-5:
            break

    cos_lat = math.cos(lat)
    sin_lat = math.sin(lat)
    nu = a * F0 / math.sqrt(1.0 - e2 * sin_lat * sin_lat)
    rho = a * F0 * (1.0 - e2) / ((1.0 - e2 * sin_lat * sin_lat) ** 1.5)
    eta2 = nu / rho - 1.0
    tan_lat = math.tan(lat)
    tan2 = tan_lat * tan_lat
    tan4 = tan2 * tan2
    sec_lat = 1.0 / cos_lat

    VII = tan_lat / (2.0 * rho * nu)
    VIII = tan_lat / (24.0 * rho * nu ** 3) * (5.0 + 3.0 * tan2 + eta2 - 9.0 * tan2 * eta2)
    IX = tan_lat / (720.0 * rho * nu ** 5) * (61.0 + 90.0 * tan2 + 45.0 * tan4)
    X = sec_lat / nu
    XI = sec_lat / (6.0 * nu ** 3) * (nu / rho + 2.0 * tan2)
    XII = sec_lat / (120.0 * nu ** 5) * (5.0 + 28.0 * tan2 + 24.0 * tan4)
    XIIA = sec_lat / (5040.0 * nu ** 7) * (61.0 + 662.0 * tan2 + 1320.0 * tan4 + 720.0 * tan4 * tan2)

    dE = easting - E0
    lat_osgb = lat - VII * dE ** 2 + VIII * dE ** 4 - IX * dE ** 6
    lon_osgb = lon0 + X * dE - XI * dE ** 3 + XII * dE ** 5 - XIIA * dE ** 7

    # Cartesian OSGB36 -> Helmert -> WGS84
    sin_lo = math.sin(lat_osgb)
    cos_lo = math.cos(lat_osgb)
    nu_o = a / math.sqrt(1.0 - e2 * sin_lo * sin_lo)
    x1 = nu_o * cos_lo * math.cos(lon_osgb)
    y1 = nu_o * cos_lo * math.sin(lon_osgb)
    z1 = (1.0 - e2) * nu_o * sin_lo

    tx, ty, tz = 446.448, -125.157, 542.060
    s = -20.4894 * 1e-6
    rx = math.radians(0.1502 / 3600.0)
    ry = math.radians(0.2470 / 3600.0)
    rz = math.radians(0.8421 / 3600.0)

    x2 = tx + (1.0 + s) * x1 - rz * y1 + ry * z1
    y2 = ty + rz * x1 + (1.0 + s) * y1 - rx * z1
    z2 = tz - ry * x1 + rx * y1 + (1.0 + s) * z1

    a_w = 6378137.000
    b_w = 6356752.3141
    e2_w = 1.0 - (b_w * b_w) / (a_w * a_w)
    p = math.hypot(x2, y2)
    lat_w = math.atan2(z2, p * (1.0 - e2_w))
    for _ in range(8):
        nu_w = a_w / math.sqrt(1.0 - e2_w * math.sin(lat_w) ** 2)
        lat_w = math.atan2(z2 + e2_w * nu_w * math.sin(lat_w), p)
    lon_w = math.atan2(y2, x2)
    return math.degrees(lat_w), math.degrees(lon_w)


def _snap_oneway_tangent(
    lat: float,
    lon: float,
    ways: Sequence[RoadWay],
    max_dist_m: float = 15.0,
) -> Optional[Tuple[RoadWay, float, float]]:
    best: Optional[Tuple[RoadWay, float, float]] = None
    for way in ways:
        if not way.oneway or len(way.coords) < 2:
            continue
        dist, _, _, brg = fmt.point_to_polyline_snap(lat, lon, way.coords)
        if dist <= max_dist_m and (best is None or dist < best[1]):
            best = (way, dist, brg)
    return best


def _snap_any_way(
    lat: float,
    lon: float,
    ways: Sequence[RoadWay],
    max_dist_m: float = 15.0,
) -> Optional[Tuple[RoadWay, float, float]]:
    best: Optional[Tuple[RoadWay, float, float]] = None
    for way in ways:
        if len(way.coords) < 2:
            continue
        dist, _, _, brg = fmt.point_to_polyline_snap(lat, lon, way.coords)
        if dist <= max_dist_m and (best is None or dist < best[1]):
            best = (way, dist, brg)
    return best


def parse_osm_overpass(data: Dict[str, Any]) -> IngestDataset:
    """Parse an OSM Overpass API JSON document into an IngestDataset."""
    elements = data.get("elements", [])
    nodes_by_id: Dict[int, Dict[str, Any]] = {}
    ways: List[RoadWay] = []
    cam_nodes: List[Dict[str, Any]] = []
    relations: List[Dict[str, Any]] = []

    # Pass 1: index all nodes first so way/relation refs resolve regardless of element order
    for el in elements:
        if el.get("type") == "node":
            nodes_by_id[int(el["id"])] = el
            tags = el.get("tags", {})
            if tags:
                cam_nodes.append(el)

    # Pass 2: resolve ways and enforcement relations
    for el in elements:
        etype = el.get("type")
        if etype == "way":
            tags = el.get("tags", {})
            coords: List[Tuple[float, float]] = []
            if "geometry" in el:
                coords = [(float(pt["lat"]), float(pt["lon"])) for pt in el["geometry"]]
            elif "nodes" in el:
                for nid in el["nodes"]:
                    nd = nodes_by_id.get(int(nid))
                    if nd is not None:
                        coords.append((float(nd["lat"]), float(nd["lon"])))
            if len(coords) >= 2:
                maxspeed_mph, _ = parse_maxspeed_mph(tags.get("maxspeed"))
                oneway_raw = str(tags.get("oneway", "")).strip().lower()
                is_oneway = oneway_raw in ("yes", "1", "true", "-1")
                if oneway_raw == "-1":
                    coords = list(reversed(coords))
                hw = str(tags.get("highway", "")).lower()
                is_slip = hw.endswith("_link")
                dual = is_oneway or str(tags.get("dual_carriageway", "")).lower() in ("yes", "1", "true")
                ways.append(
                    RoadWay(
                        way_id=f"osm_way:{el['id']}",
                        ref=str(tags.get("ref", "")).strip(),
                        name=str(tags.get("name", "")).strip(),
                        oneway=is_oneway,
                        maxspeed_mph=maxspeed_mph,
                        coords=coords,
                        is_slip=is_slip,
                        dual_carriageway=dual,
                    )
                )
        elif etype == "relation":
            if el.get("tags", {}).get("type") == "enforcement":
                relations.append(el)

    dataset = IngestDataset(ways=ways)

    # Map enforcement relations -> zone hints
    node_zone_role: Dict[int, Tuple[str, int, int, str]] = {}
    for rel in relations:
        rtags = rel.get("tags", {})
        enf = str(rtags.get("enforcement", "")).lower()
        if enf != "average_speed":
            continue
        zkey = f"OSM_REL_{rel['id']}"
        zlimit, _ = parse_maxspeed_mph(rtags.get("maxspeed"))
        members = rel.get("members", [])
        ordered_devs: List[int] = []
        for m in members:
            if m.get("type") == "node" and m.get("role") in ("from", "device", "to"):
                ordered_devs.append(int(m["ref"]))
        if len(ordered_devs) >= 2:
            for seq, nid in enumerate(ordered_devs):
                if seq == 0:
                    ctype = fmt.CAM_AVERAGE_SPEED_ENTRY
                elif seq == len(ordered_devs) - 1:
                    ctype = fmt.CAM_AVERAGE_SPEED_EXIT
                else:
                    ctype = fmt.CAM_AVERAGE_SPEED_CHECKPOINT
                node_zone_role[nid] = (zkey, seq, ctype, str(rtags.get("name", zkey)))
            waypoints = []
            for nid in ordered_devs:
                nd = nodes_by_id.get(nid)
                if nd is not None:
                    waypoints.append({"lat": float(nd["lat"]), "lon": float(nd["lon"]), "speed_limit_mph": zlimit})
            if len(waypoints) >= 2:
                dataset.zones.append(
                    RawZone(
                        zone_key=zkey,
                        zone_id=int(rel["id"]) & 0xFFFFFFFF,
                        name=str(rtags.get("name", zkey)),
                        authority_id=parse_authority_id(rtags.get("operator", "OTHER_UK")),
                        zone_limit_mph=zlimit,
                        waypoints=waypoints,
                        provenance="unverified",
                    )
                )

    for nd in cam_nodes:
        nid = int(nd["id"])
        tags = nd.get("tags", {})
        source_id = f"osm_node:{nid}"
        reason = is_jamcam_or_cctv(source_id=source_id, tags=tags)
        if reason is not None:
            dataset.rejected_cctv.append({"source_id": source_id, "lat": nd["lat"], "lon": nd["lon"], "reason": reason})
            continue
        if tags.get("highway") != "speed_camera" and nid not in node_zone_role:
            continue

        lat = float(nd["lat"])
        lon = float(nd["lon"])
        bearing, is_bidir = parse_osm_direction(tags.get("direction"))
        speed_mph, is_var = parse_maxspeed_mph(tags.get("maxspeed"))

        flags = 0
        if is_var or tags.get("enforcement") == "variable_speed":
            flags |= fmt.FLAG_VARIABLE_LIMIT
        if is_bidir:
            flags |= fmt.FLAG_BIDIRECTIONAL

        snap_ow = _snap_oneway_tangent(lat, lon, ways, max_dist_m=15.0)
        disambiguated = False
        if snap_ow is not None and bearing is not None and not is_bidir:
            way, _, tangent = snap_ow
            flags |= fmt.FLAG_DUAL_CARRIAGEWAY
            if way.is_slip:
                flags |= fmt.FLAG_SLIP_ROAD
            diff_direct = fmt.angular_diff_deg(bearing, tangent)
            diff_flipped = fmt.angular_diff_deg((bearing + 180) % 360, tangent)
            if diff_direct > 20.0 and diff_flipped <= 20.0:
                orig = bearing
                bearing = (bearing + 180) % 360
                disambiguated = True
                dataset.flipped_180_osm_directions.append(
                    {
                        "source_id": source_id,
                        "original_direction": orig,
                        "corrected_bearing": bearing,
                        "way_id": way.way_id,
                        "way_tangent": round(tangent, 2),
                    }
                )

        snap_any = snap_ow or _snap_any_way(lat, lon, ways, max_dist_m=15.0)
        road_ref = str(tags.get("ref", "")).strip()
        if not road_ref and snap_any is not None:
            road_ref = snap_any[0].ref
        if speed_mph == 0 and not is_var and snap_any is not None and snap_any[0].maxspeed_mph > 0:
            speed_mph = snap_any[0].maxspeed_mph
            flags |= fmt.FLAG_SPEED_INHERITED_FROM_WAY

        zkey = None
        gseq = None
        ctype = fmt.CAM_VARIABLE if is_var else fmt.CAM_FIXED
        if nid in node_zone_role:
            zkey, gseq, ctype, _ = node_zone_role[nid]

        prov = str(tags.get("provenance", "unverified")).lower()
        if prov != "verified":
            flags |= fmt.FLAG_UNVERIFIED
        else:
            flags |= fmt.FLAG_HIGH_CONFIDENCE

        dataset.cameras.append(
            RawCamera(
                source_id=source_id,
                source="osm",
                lat=lat,
                lon=lon,
                bearing_deg=bearing,
                bearing_tol_deg=(180 if is_bidir else (35 if (flags & fmt.FLAG_DUAL_CARRIAGEWAY) else 45)),
                cam_type=ctype,
                speed_limit_mph=speed_mph,
                road_ref=road_ref,
                zone_key=zkey,
                gantry_seq=gseq,
                authority_id=parse_authority_id(tags.get("authority_id", "UNKNOWN")),
                confidence=int(tags.get("confidence", 85 if prov == "verified" else 65)),
                flags=flags,
                provenance=prov,
                notes=str(tags.get("note", "")),
                tags=dict(tags),
                disambiguated_180=disambiguated,
                source_tier=4,
            )
        )

    return dataset


def parse_tfl_csv(csv_text: str) -> IngestDataset:
    """Parse a TfL speed camera CSV extract (WGS84 lat/lon or OSGB36 Easting/Northing)."""
    dataset = IngestDataset()
    reader = csv.DictReader(io.StringIO(csv_text))
    for idx, row in enumerate(reader):
        norm = {k.strip().lower(): (v or "").strip() for k, v in row.items() if k}
        sid = norm.get("site_id") or norm.get("camera_id") or norm.get("id") or f"tfl_row:{idx}"
        notes = norm.get("location") or norm.get("description") or norm.get("notes") or ""
        reason = is_jamcam_or_cctv(source_id=sid, notes=notes, cam_type_str=norm.get("type", ""))
        if reason is not None:
            dataset.rejected_cctv.append({"source_id": sid, "reason": reason})
            continue

        if "lat" in norm and "lon" in norm and norm["lat"] and norm["lon"]:
            lat = float(norm["lat"])
            lon = float(norm["lon"])
        elif "easting" in norm and "northing" in norm and norm["easting"] and norm["northing"]:
            lat, lon = osgb36_to_wgs84(float(norm["easting"]), float(norm["northing"]))
        else:
            raise ValueError(f"TfL CSV row {sid} missing lat/lon and easting/northing")

        bearing, is_bidir = parse_osm_direction(norm.get("bearing") or norm.get("direction"))
        speed_mph, is_var = parse_maxspeed_mph(norm.get("speed_limit_mph") or norm.get("speed_limit"))
        prov = norm.get("provenance", "unverified").lower()
        flags = fmt.FLAG_DUAL_CARRIAGEWAY if norm.get("dual_carriageway", "1") in ("1", "true", "yes") else 0
        if is_bidir:
            flags |= fmt.FLAG_BIDIRECTIONAL
        if is_var:
            flags |= fmt.FLAG_VARIABLE_LIMIT
        if prov != "verified":
            flags |= fmt.FLAG_UNVERIFIED
        else:
            flags |= fmt.FLAG_HIGH_CONFIDENCE

        dataset.cameras.append(
            RawCamera(
                source_id=sid,
                source="tfl",
                lat=lat,
                lon=lon,
                bearing_deg=bearing,
                bearing_tol_deg=(180 if is_bidir else (35 if (flags & fmt.FLAG_DUAL_CARRIAGEWAY) else 45)),
                cam_type=parse_cam_type(norm.get("cam_type", "FIXED")),
                speed_limit_mph=speed_mph,
                road_ref=norm.get("road_ref", ""),
                zone_key=norm.get("zone_key") or None,
                gantry_seq=int(norm["gantry_seq"]) if norm.get("gantry_seq") else None,
                authority_id=parse_authority_id(norm.get("authority_id", "TFL")),
                confidence=int(norm.get("confidence", 90 if prov == "verified" else 60)),
                flags=flags,
                provenance=prov,
                notes=notes,
                source_tier=3,
            )
        )
    return dataset


def load_seed_dataset(path: Path) -> IngestDataset:
    """Load structured JSON baseline dataset (ways, cameras, zones)."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if "elements" in data and "cameras" not in data:
        return parse_osm_overpass(data)

    dataset = IngestDataset()

    for w in data.get("ways", []):
        dataset.ways.append(
            RoadWay(
                way_id=str(w["way_id"]),
                ref=str(w.get("ref", "")),
                name=str(w.get("name", "")),
                oneway=bool(w.get("oneway", False)),
                maxspeed_mph=int(w.get("maxspeed_mph", 0)),
                coords=[(float(pt[0]), float(pt[1])) for pt in w["coords"]],
                carriageway=str(w.get("carriageway", "")),
                is_slip=bool(w.get("is_slip", False)),
                dual_carriageway=bool(w.get("dual_carriageway", w.get("oneway", False))),
                authority_hint=str(w.get("authority_hint", "")),
            )
        )

    for z in data.get("zones", []):
        z_flags = int(z.get("flags", 0))
        prov = str(z.get("provenance", "verified")).lower()
        if prov != "verified":
            z_flags |= fmt.ZONE_FLAG_UNVERIFIED
        dataset.zones.append(
            RawZone(
                zone_key=str(z["zone_key"]),
                zone_id=int(z["zone_id"]),
                name=str(z["name"]),
                authority_id=parse_authority_id(z["authority_id"]),
                zone_limit_mph=int(z["zone_limit_mph"]),
                direction=str(z.get("direction", "")),
                waypoints=list(z.get("waypoints", [])),
                flags=z_flags,
                provenance=prov,
                notes=str(z.get("notes", "")),
            )
        )

    for c in data.get("cameras", []):
        sid = str(c["source_id"])
        tags = dict(c.get("tags", {}))
        notes = str(c.get("notes", ""))
        reason = is_jamcam_or_cctv(
            source_id=sid,
            notes=notes,
            tags=tags,
            cam_type_str=str(c.get("cam_type", "")),
        )
        if reason is not None:
            dataset.rejected_cctv.append(
                {"source_id": sid, "lat": c.get("lat"), "lon": c.get("lon"), "reason": reason}
            )
            continue

        prov = str(c.get("provenance", "verified")).lower()
        flags = int(c.get("flags", 0))
        if c.get("dual_carriageway", False):
            flags |= fmt.FLAG_DUAL_CARRIAGEWAY
        if c.get("is_slip", False):
            flags |= fmt.FLAG_SLIP_ROAD
        if c.get("bidirectional", False):
            flags |= fmt.FLAG_BIDIRECTIONAL
        if c.get("variable_limit", False):
            flags |= fmt.FLAG_VARIABLE_LIMIT
        if prov != "verified":
            flags |= fmt.FLAG_UNVERIFIED
        else:
            flags |= fmt.FLAG_HIGH_CONFIDENCE

        raw_brg = c.get("bearing_deg")
        bearing = None if raw_brg is None else int(raw_brg)
        if bearing == fmt.TCDB_BIDIR_BEARING:
            flags |= fmt.FLAG_BIDIRECTIONAL

        # Support OSM 180-deg direction disambiguation when flagged as raw OSM camera
        disambiguated = False
        if (
            c.get("source") == "osm"
            and bearing is not None
            and bearing != fmt.TCDB_BIDIR_BEARING
            and dataset.ways
        ):
            snap_ow = _snap_oneway_tangent(float(c["lat"]), float(c["lon"]), dataset.ways, 15.0)
            if snap_ow is not None:
                way, _, tangent = snap_ow
                if fmt.angular_diff_deg(bearing, tangent) > 20.0 and fmt.angular_diff_deg((bearing + 180) % 360, tangent) <= 20.0:
                    orig = bearing
                    bearing = (bearing + 180) % 360
                    disambiguated = True
                    dataset.flipped_180_osm_directions.append(
                        {
                            "source_id": sid,
                            "original_direction": orig,
                            "corrected_bearing": bearing,
                            "way_id": way.way_id,
                            "way_tangent": round(tangent, 2),
                        }
                    )

        default_tol = 180 if (flags & fmt.FLAG_BIDIRECTIONAL) else (35 if (flags & fmt.FLAG_DUAL_CARRIAGEWAY) else 45)
        dataset.cameras.append(
            RawCamera(
                source_id=sid,
                source=str(c.get("source", "seed")),
                lat=float(c["lat"]),
                lon=float(c["lon"]),
                bearing_deg=bearing,
                bearing_tol_deg=(
                    int(c["bearing_tol_deg"]) if c.get("bearing_tol_deg") is not None else default_tol
                ),
                cam_type=parse_cam_type(c.get("cam_type", "FIXED")),
                speed_limit_mph=int(c.get("speed_limit_mph", 0)),
                road_ref=str(c.get("road_ref", "")),
                zone_key=c.get("zone_key"),
                gantry_seq=int(c["gantry_seq"]) if c.get("gantry_seq") is not None else None,
                authority_id=parse_authority_id(c.get("authority_id", "UNKNOWN")),
                confidence=int(c.get("confidence", 90 if prov == "verified" else 60)),
                flags=flags,
                provenance=prov,
                notes=notes,
                tags=tags,
                link_dist_m=int(c["link_dist_m"]) if c.get("link_dist_m") is not None else None,
                is_slip=bool(c.get("is_slip", False)),
                way_maxspeed_override=bool(c.get("way_maxspeed_override", False)),
                disambiguated_180=disambiguated,
                source_tier=5,
            )
        )

    return dataset


def merge_datasets(base: IngestDataset, extra: IngestDataset) -> IngestDataset:
    """Merge an additional dataset (e.g. OSM Overpass dump) into base."""
    return IngestDataset(
        ways=list(base.ways) + list(extra.ways),
        cameras=list(base.cameras) + list(extra.cameras),
        zones=list(base.zones) + list(extra.zones),
        rejected_cctv=list(base.rejected_cctv) + list(extra.rejected_cctv),
        flipped_180_osm_directions=list(base.flipped_180_osm_directions)
        + list(extra.flipped_180_osm_directions),
    )
