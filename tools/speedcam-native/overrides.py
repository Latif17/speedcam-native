"""Deterministic TOMBSTONE / PATCH / ADD override processor.

Enforces mandatory provenance fields (reason, evidence_ref, verified_date) on
every override record and emits an audit log of applied/matched operations.
"""

from __future__ import annotations

from dataclasses import dataclass, field
import json
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

if __package__:
    from . import ingest_osm as ing
    from . import tcdb_format as fmt
else:
    import ingest_osm as ing
    import tcdb_format as fmt


class OverrideValidationError(ValueError):
    """Raised when an override file or entry violates schema requirements."""


_REQUIRED_META_FIELDS = ("reason", "evidence_ref", "verified_date")
_VALID_OPS = {"TOMBSTONE", "PATCH", "ADD", "EXCLUDE_CCTV"}


@dataclass
class OverrideAuditEntry:
    op: str
    target_desc: str
    matched_count: int
    reason: str
    evidence_ref: str
    verified_date: str


@dataclass
class OverrideResult:
    dataset: ing.IngestDataset
    audit: List[OverrideAuditEntry] = field(default_factory=list)


def load_overrides_file(path: Path) -> List[Dict[str, Any]]:
    """Load and validate an overrides JSON (or YAML if PyYAML available) file."""
    p = Path(path)
    text = p.read_text(encoding="utf-8")
    suffix = p.suffix.lower()
    if suffix in (".yaml", ".yml"):
        try:
            import yaml  # type: ignore
        except ImportError as exc:
            raise OverrideValidationError(
                f"Cannot load YAML override file {p}: PyYAML is not installed; use JSON."
            ) from exc
        raw = yaml.safe_load(text)
    else:
        raw = json.loads(text)

    if isinstance(raw, dict):
        entries = raw.get("overrides")
        if entries is None:
            raise OverrideValidationError(f"Override object in {p} missing 'overrides' list")
    elif isinstance(raw, list):
        entries = raw
    else:
        raise OverrideValidationError(f"Invalid override payload type in {p}")

    validate_overrides(entries)
    return entries


def validate_overrides(entries: List[Dict[str, Any]]) -> None:
    """Validate that every override entry has valid op and provenance metadata."""
    for idx, entry in enumerate(entries):
        if not isinstance(entry, dict):
            raise OverrideValidationError(f"Override #{idx} must be a dict")
        op = str(entry.get("op", "")).strip().upper()
        if op not in _VALID_OPS:
            raise OverrideValidationError(f"Override #{idx} invalid op: {entry.get('op')!r}")
        for req in _REQUIRED_META_FIELDS:
            val = entry.get(req)
            if not isinstance(val, str) or not val.strip():
                raise OverrideValidationError(
                    f"Override #{idx} ({op}) missing required non-empty field '{req}'"
                )


def _camera_matches_selector(cam: ing.RawCamera, entry: Dict[str, Any]) -> bool:
    if entry.get("source_id") and cam.source_id == str(entry["source_id"]):
        return True
    if "lat" not in entry or "lon" not in entry:
        return False
    t_lat = float(entry["lat"])
    t_lon = float(entry["lon"])
    radius_m = float(entry.get("radius_m", 50.0))
    if fmt.haversine_m(cam.lat, cam.lon, t_lat, t_lon) > radius_m:
        return False
    if entry.get("road_ref") and cam.road_ref.upper() != str(entry["road_ref"]).upper():
        return False
    if entry.get("bearing_deg") is not None and cam.bearing_deg is not None:
        if cam.bearing_deg == fmt.TCDB_BIDIR_BEARING:
            return False
        b_tol = float(entry.get("bearing_tol_deg", 40.0))
        if fmt.angular_diff_deg(cam.bearing_deg, float(entry["bearing_deg"])) > b_tol:
            return False
    return True


def _apply_zone_segment_patch(
    zone: ing.RawZone, entry: Dict[str, Any]
) -> Tuple[int, List[Tuple[float, float]], float, float]:
    """Patch speed_limit_mph along a zone polyline span [start -> end]."""
    if len(zone.waypoints) < 2:
        return 0, [], 0.0, 0.0
    s_lat = float(entry["lat_start"])
    s_lon = float(entry["lon_start"])
    e_lat = float(entry["lat_end"])
    e_lon = float(entry["lon_end"])
    new_limit = int(entry["speed_limit_mph"])
    add_flag = int(entry.get("path_flags_set", fmt.PATH_FLAG_FLYOVER))

    coords = [(float(wp["lat"]), float(wp["lon"])) for wp in zone.waypoints]
    cum = fmt.polyline_cum_distances(coords)
    s_start, _ = fmt.project_point_along_polyline_m(s_lat, s_lon, coords)
    s_end, _ = fmt.project_point_along_polyline_m(e_lat, e_lon, coords)
    if s_end < s_start:
        s_start, s_end = s_end, s_start

    # Build updated waypoint list inserting exact transition breakpoints if needed
    new_wps: List[Dict[str, Any]] = []
    inserted_start = False
    inserted_end = False

    for idx, wp in enumerate(zone.waypoints):
        d = cum[idx]
        if not inserted_start and d > s_start + 1.0:
            prev_wp = zone.waypoints[idx - 1]
            new_wps.append(
                {
                    "lat": s_lat,
                    "lon": s_lon,
                    "speed_limit_mph": new_limit,
                    "flags": int(prev_wp.get("flags", 0)) | add_flag,
                }
            )
            inserted_start = True
        elif abs(d - s_start) <= 1.0:
            inserted_start = True

        if not inserted_end and d > s_end + 1.0:
            # Exiting flyover span: restore the speed limit of the preceding waypoint before patching
            restore_limit = int(zone.waypoints[idx - 1].get("speed_limit_mph", zone.zone_limit_mph))
            if entry.get("post_segment_limit_mph") is not None:
                restore_limit = int(entry["post_segment_limit_mph"])
            new_wps.append(
                {
                    "lat": e_lat,
                    "lon": e_lon,
                    "speed_limit_mph": restore_limit,
                    "flags": int(wp.get("flags", 0)) & ~add_flag,
                }
            )
            inserted_end = True
        elif abs(d - s_end) <= 1.0:
            inserted_end = True

        wp_copy = dict(wp)
        if s_start - 1.0 <= d < s_end - 1.0:
            wp_copy["speed_limit_mph"] = new_limit
            wp_copy["flags"] = int(wp_copy.get("flags", 0)) | add_flag
        new_wps.append(wp_copy)

    zone.waypoints = new_wps
    zone.flags |= fmt.ZONE_FLAG_MULTI_LIMIT
    updated_coords = [(float(wp["lat"]), float(wp["lon"])) for wp in zone.waypoints]
    return 1, updated_coords, s_start, s_end


def apply_overrides(
    dataset: ing.IngestDataset,
    entries: List[Dict[str, Any]],
) -> OverrideResult:
    """Apply validated TOMBSTONE / PATCH / ADD / EXCLUDE_CCTV overrides deterministically."""
    validate_overrides(entries)

    ways = list(dataset.ways)
    cameras = list(dataset.cameras)
    zones = list(dataset.zones)
    rejected_cctv = list(dataset.rejected_cctv)
    audit: List[OverrideAuditEntry] = []

    for entry in entries:
        op = str(entry["op"]).strip().upper()
        reason = str(entry["reason"]).strip()
        evidence_ref = str(entry["evidence_ref"]).strip()
        verified_date = str(entry["verified_date"]).strip()

        if op in ("TOMBSTONE", "EXCLUDE_CCTV"):
            kept: List[ing.RawCamera] = []
            removed = 0
            for cam in cameras:
                if _camera_matches_selector(cam, entry):
                    removed += 1
                    if op == "EXCLUDE_CCTV":
                        rejected_cctv.append(
                            {
                                "source_id": cam.source_id,
                                "lat": cam.lat,
                                "lon": cam.lon,
                                "reason": f"Override EXCLUDE_CCTV: {reason}",
                            }
                        )
                else:
                    kept.append(cam)
            cameras = kept
            desc = str(entry.get("source_id") or f"({entry.get('lat')}, {entry.get('lon')})")
            audit.append(
                OverrideAuditEntry(
                    op=op,
                    target_desc=desc,
                    matched_count=removed,
                    reason=reason,
                    evidence_ref=evidence_ref,
                    verified_date=verified_date,
                )
            )

        elif op == "PATCH":
            target_type = str(entry.get("target_type", "camera")).lower()
            matched = 0
            if target_type == "zone_segment":
                zkey = str(entry["zone_key"])
                lat_tol_m = float(entry.get("lateral_tol_m", 50.0))
                matched_spans: List[Tuple[List[Tuple[float, float]], float, float]] = []
                for zone in zones:
                    if zone.zone_key == zkey:
                        cnt, z_coords, s_start, s_end = _apply_zone_segment_patch(zone, entry)
                        matched += cnt
                        if cnt:
                            matched_spans.append((z_coords, s_start, s_end))
                # Match cameras in zone_key along the zone polyline span [s_start, s_end]
                for cam in cameras:
                    if cam.zone_key == zkey:
                        for z_coords, s_start, s_end in matched_spans:
                            s_cam, lat_d = fmt.project_point_along_polyline_m(
                                cam.lat, cam.lon, z_coords
                            )
                            if (s_start - 5.0) <= s_cam <= (s_end + 5.0) and lat_d <= lat_tol_m:
                                cam.speed_limit_mph = int(entry["speed_limit_mph"])
                                cam.flags |= fmt.FLAG_OVERRIDE_APPLIED
                                cam.way_maxspeed_override = True
                                matched += 1
                                break
                desc = f"zone_segment:{zkey}"
            elif target_type == "zone":
                zkey = str(entry["zone_key"])
                for zone in zones:
                    if zone.zone_key == zkey:
                        if "zone_limit_mph" in entry:
                            zone.zone_limit_mph = int(entry["zone_limit_mph"])
                        if "authority_id" in entry:
                            zone.authority_id = ing.parse_authority_id(entry["authority_id"])
                        if "provenance" in entry:
                            zone.provenance = str(entry["provenance"]).lower()
                            if zone.provenance == "verified":
                                zone.flags &= ~fmt.ZONE_FLAG_UNVERIFIED
                            else:
                                zone.flags |= fmt.ZONE_FLAG_UNVERIFIED
                        matched += 1
                desc = f"zone:{zkey}"
            else:
                patch_fields = dict(entry.get("set", {}))
                # Allow top-level convenience keys as well as nested "set"
                for key in (
                    "cam_type",
                    "speed_limit_mph",
                    "authority_id",
                    "zone_key",
                    "gantry_seq",
                    "bearing_deg",
                    "bearing_tol_deg",
                    "road_ref",
                    "provenance",
                    "confidence",
                    "way_maxspeed_override",
                ):
                    if key in entry and key not in patch_fields:
                        patch_fields[key] = entry[key]

                for cam in cameras:
                    if _camera_matches_selector(cam, entry):
                        matched += 1
                        if "cam_type" in patch_fields:
                            cam.cam_type = ing.parse_cam_type(patch_fields["cam_type"])
                        if "speed_limit_mph" in patch_fields:
                            if patch_fields["speed_limit_mph"] is None:
                                raise OverrideValidationError("PATCH speed_limit_mph cannot be null")
                            cam.speed_limit_mph = int(patch_fields["speed_limit_mph"])
                            cam.way_maxspeed_override = True
                        if "authority_id" in patch_fields:
                            cam.authority_id = ing.parse_authority_id(patch_fields["authority_id"])
                        if "zone_key" in patch_fields:
                            cam.zone_key = patch_fields["zone_key"]
                        if "gantry_seq" in patch_fields:
                            raw_seq = patch_fields["gantry_seq"]
                            cam.gantry_seq = None if raw_seq is None else int(raw_seq)
                        if "bearing_deg" in patch_fields:
                            raw_brg = patch_fields["bearing_deg"]
                            cam.bearing_deg = None if raw_brg is None else int(raw_brg)
                        if "bearing_tol_deg" in patch_fields:
                            raw_tol = patch_fields["bearing_tol_deg"]
                            cam.bearing_tol_deg = None if raw_tol is None else int(raw_tol)
                        if "road_ref" in patch_fields:
                            cam.road_ref = "" if patch_fields["road_ref"] is None else str(patch_fields["road_ref"])
                        if "confidence" in patch_fields:
                            if patch_fields["confidence"] is None:
                                raise OverrideValidationError("PATCH confidence cannot be null")
                            cam.confidence = int(patch_fields["confidence"])
                        if "way_maxspeed_override" in patch_fields:
                            cam.way_maxspeed_override = bool(patch_fields["way_maxspeed_override"])
                        if "provenance" in patch_fields:
                            cam.provenance = str(patch_fields["provenance"]).lower()
                            if cam.provenance == "verified":
                                cam.flags &= ~fmt.FLAG_UNVERIFIED
                                cam.flags |= fmt.FLAG_HIGH_CONFIDENCE
                            else:
                                cam.flags |= fmt.FLAG_UNVERIFIED
                        for f_set in entry.get("flags_set", []):
                            cam.flags |= int(f_set)
                        for f_clr in entry.get("flags_clear", []):
                            cam.flags &= ~int(f_clr)
                        cam.flags |= fmt.FLAG_OVERRIDE_APPLIED
                desc = str(entry.get("source_id") or f"({entry.get('lat')}, {entry.get('lon')})")

            audit.append(
                OverrideAuditEntry(
                    op=op,
                    target_desc=desc,
                    matched_count=matched,
                    reason=reason,
                    evidence_ref=evidence_ref,
                    verified_date=verified_date,
                )
            )

        elif op == "ADD":
            prov = str(entry.get("provenance", "verified")).lower()
            flags = int(entry.get("flags", 0)) | fmt.FLAG_OVERRIDE_APPLIED
            if entry.get("dual_carriageway", False):
                flags |= fmt.FLAG_DUAL_CARRIAGEWAY
            if entry.get("bidirectional", False):
                flags |= fmt.FLAG_BIDIRECTIONAL
            if prov != "verified":
                flags |= fmt.FLAG_UNVERIFIED
            else:
                flags |= fmt.FLAG_HIGH_CONFIDENCE
            brg_raw = entry.get("bearing_deg")
            brg = None if brg_raw is None else int(brg_raw)
            tol = int(
                entry.get(
                    "bearing_tol_deg",
                    180 if (flags & fmt.FLAG_BIDIRECTIONAL) else (35 if (flags & fmt.FLAG_DUAL_CARRIAGEWAY) else 45),
                )
            )
            cam = ing.RawCamera(
                source_id=str(entry.get("source_id", f"override_add:{len(cameras)}")),
                source="override",
                lat=float(entry["lat"]),
                lon=float(entry["lon"]),
                bearing_deg=brg,
                bearing_tol_deg=tol,
                cam_type=ing.parse_cam_type(entry.get("cam_type", "FIXED")),
                speed_limit_mph=int(entry.get("speed_limit_mph", 0)),
                road_ref=str(entry.get("road_ref", "")),
                zone_key=entry.get("zone_key"),
                gantry_seq=int(entry["gantry_seq"]) if entry.get("gantry_seq") is not None else None,
                authority_id=ing.parse_authority_id(entry.get("authority_id", "UNKNOWN")),
                confidence=int(entry.get("confidence", 95 if prov == "verified" else 65)),
                flags=flags,
                provenance=prov,
                notes=reason,
                add_override=True,
                way_maxspeed_override=bool(entry.get("way_maxspeed_override", False)),
            )
            cameras.append(cam)
            audit.append(
                OverrideAuditEntry(
                    op=op,
                    target_desc=cam.source_id,
                    matched_count=1,
                    reason=reason,
                    evidence_ref=evidence_ref,
                    verified_date=verified_date,
                )
            )

    new_ds = ing.IngestDataset(
        ways=ways,
        cameras=cameras,
        zones=zones,
        rejected_cctv=rejected_cctv,
        flipped_180_osm_directions=list(dataset.flipped_180_osm_directions),
    )
    return OverrideResult(dataset=new_ds, audit=audit)
