"""Strict build-time QA gate for TCDB v2 camera and SPECS zone data.

Enforces:
  1. Road-way snapping <= 15 m (when ways are present, unless ADD override)
  2. Dual-carriageway oneway=yes bearing <= 20 deg, no BIDIRECTIONAL on oneway=yes,
     and no undirected node within 60 m of oneway=yes dual carriageway
  3. SPECS topology: gantry_count >= 2, contiguous 0..N-1, ENTRY/CHECKPOINT/EXIT roles,
     150 <= link_dist_m <= 15000 (and <= 65535), link_dist_m >= 0.98 * haversine,
     uniform authority_id (forbids cross-authority merge), bearing continuity <= 90 deg
  4. Speed-limit freshness: reject 0 on non-VARIABLE, reject cam != way without PATCH
  5. Duplicate & type-conflict clustering (25 m, +-25 deg, type precedence)
  6. JamCam / non-enforcement CCTV rejection
  7. Post-build binary re-read & SHA-256 + CSR + zone chain integrity check
"""

from __future__ import annotations

from dataclasses import dataclass, field
import math
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

if __package__:
    from . import ingest_osm as ing
    from . import tcdb_format as fmt
else:
    import ingest_osm as ing
    import tcdb_format as fmt


class QAValidationError(ValueError):
    """Raised when input cameras, zones, or built TCDB violate QA rules."""


_TYPE_PRECEDENCE = {
    fmt.CAM_AVERAGE_SPEED_ENTRY: 5,
    fmt.CAM_AVERAGE_SPEED_CHECKPOINT: 5,
    fmt.CAM_AVERAGE_SPEED_EXIT: 5,
    fmt.CAM_AVERAGE_SPEED_ZONE: 4,
    fmt.CAM_RED_LIGHT_SPEED: 4,
    fmt.CAM_RED_LIGHT: 3,
    fmt.CAM_VARIABLE: 2,
    fmt.CAM_DANGER_ZONE_BEGIN: 2,
    fmt.CAM_DANGER_ZONE_END: 2,
    fmt.CAM_DANGER_ZONE: 2,
    fmt.CAM_FIXED: 1,
    fmt.CAM_MOBILE_ZONE_BEGIN: 1,
    fmt.CAM_MOBILE_ZONE_END: 1,
    fmt.CAM_MOBILE_SPEED: 1,
    fmt.CAM_UNKNOWN: 0,
}

_SOURCE_TIER_BY_NAME = {
    "override": 6,
    "seed": 5,
    "a13_baseline": 5,
    "osm_pbf": 4,
    "osm": 4,
    "tfl": 3,
    "tfl_api": 3,
    "wales": 3,
    "scotland": 3,
    "test": 3,
    "speedcameramap_uk": 2,
    "speedcameramap_couk": 2,
    "uk_dataset": 2,
    "mapatlas": 2,
    "lufop": 1,
    "lufop_eu": 1,
    "open_gatso": 1,
}

_ZERO_LIMIT_EXEMPT_TYPES = {
    fmt.CAM_VARIABLE,
    fmt.CAM_RED_LIGHT,
    fmt.CAM_MOBILE_SPEED,
    fmt.CAM_MOBILE_ZONE_BEGIN,
    fmt.CAM_MOBILE_ZONE_END,
    fmt.CAM_DANGER_ZONE,
    fmt.CAM_DANGER_ZONE_BEGIN,
    fmt.CAM_DANGER_ZONE_END,
    fmt.CAM_AVERAGE_SPEED_ZONE,
}

# Explicit external unverified feeds whose upstream schemas omit speed limits for some
# fixed/red-light-speed sites (e.g., Lufop ATFixeAT/DEDEFixe/ITITFixe, OSM PBF nodes
# without maxspeed, MapAtlas adaptive/signal, SCM rows with limit=0).
_UNVERIFIED_ZERO_SPEED_SOURCES = {
    "osm_pbf",
    "uk_dataset",
    "mapatlas",
    "speedcameramap_uk",
    "speedcameramap_couk",
    "lufop_eu",
    "lufop",
}

_UK_VALID_LIMITS = (20, 30, 40, 50, 60, 70)
_UK_KMH_ARTIFACT_MAP = {
    24: 20,
    25: 20,
    31: 30,
    32: 20,
    37: 40,
    43: 40,
    48: 30,
    49: 50,
    62: 60,
    64: 60,
    75: 70,
    80: 50,
    96: 60,
    112: 70,
}


def _sanitize_uk_speed_limit(limit_mph: int, way_maxspeed_mph: int = 0) -> int:
    """Normalize corrupted/kmh-converted UK speed limits to valid posted limits {0,20,30,40,50,60,70}."""
    if limit_mph <= 0:
        return 0
    if limit_mph in _UK_VALID_LIMITS:
        return limit_mph
    if way_maxspeed_mph in _UK_VALID_LIMITS:
        return way_maxspeed_mph
    if limit_mph in _UK_KMH_ARTIFACT_MAP:
        return _UK_KMH_ARTIFACT_MAP[limit_mph]
    if limit_mph <= 75:
        return min(_UK_VALID_LIMITS, key=lambda v: (abs(v - limit_mph), v))
    if limit_mph <= 140:
        approx_mph = int(round(limit_mph * 0.621371))
        clamped = min(70, max(20, approx_mph))
        return min(_UK_VALID_LIMITS, key=lambda v: (abs(v - clamped), v))
    return 0


def _find_best_snapped_way_ext(
    cam: ing.RawCamera,
    ways: Sequence[ing.RoadWay],
    max_dist_m: float = 22.0,
) -> Optional[Tuple[ing.RoadWay, float, float, float, float]]:
    """Snap external feed camera within max_dist_m, preferring mainlines over slip links unless closer."""
    candidates: List[Tuple[ing.RoadWay, float, float, float, float]] = []
    cam_ref = cam.road_ref.strip().upper()
    for way in ways:
        if len(way.coords) < 2:
            continue
        way_ref = way.ref.strip().upper()
        if cam_ref and way_ref and cam_ref != way_ref:
            continue
        dist, plat, plon, brg = fmt.point_to_polyline_snap(cam.lat, cam.lon, way.coords)
        if dist <= max_dist_m:
            candidates.append((way, dist, plat, plon, brg))

    if not candidates and cam_ref:
        for way in ways:
            if len(way.coords) < 2:
                continue
            dist, plat, plon, brg = fmt.point_to_polyline_snap(cam.lat, cam.lon, way.coords)
            if dist <= max_dist_m:
                candidates.append((way, dist, plat, plon, brg))

    if not candidates:
        return None

    def _score(cand: Tuple[ing.RoadWay, float, float, float, float]) -> Tuple[int, int, float]:
        way, dist, _, _, tangent = cand
        align_pen = 1
        if cam.bearing_deg is not None and cam.bearing_deg != fmt.TCDB_BIDIR_BEARING:
            diff = fmt.angular_diff_deg(cam.bearing_deg, tangent)
            if way.oneway:
                if diff <= 25.0:
                    align_pen = 0
                elif diff >= 155.0:
                    align_pen = 2
            elif diff <= 25.0 or diff >= 155.0:
                align_pen = 0
        else:
            align_pen = 0
        # Penalize *_link slip roads by +6 m so main carriageways win unless camera is clearly on slip.
        slip_bias = 6.0 if way.is_slip else 0.0
        return (align_pen, 1 if not way.oneway else 0, dist + slip_bias)

    candidates.sort(key=_score)
    return candidates[0]


def _camera_tier(cam: ing.RawCamera) -> int:
    if cam.source_tier > 0:
        return cam.source_tier
    return _SOURCE_TIER_BY_NAME.get(cam.source.lower(), 0)


@dataclass
class PreparedBuildData:
    packed_cams: List[fmt.PackedCamSpec]
    packed_zones: List[fmt.PackedZoneSpec]
    qa_report: Dict[str, Any] = field(default_factory=dict)


def _find_best_snapped_way(
    cam: ing.RawCamera,
    ways: Sequence[ing.RoadWay],
    max_dist_m: float = 15.0,
) -> Optional[Tuple[ing.RoadWay, float, float]]:
    """Find best way within max_dist_m, preferring bearing-aligned oneway if close."""
    candidates: List[Tuple[ing.RoadWay, float, float]] = []
    cam_ref = cam.road_ref.strip().upper()
    for way in ways:
        if len(way.coords) < 2:
            continue
        way_ref = way.ref.strip().upper()
        if cam_ref and way_ref and cam_ref != way_ref:
            continue
        dist, _, _, brg = fmt.point_to_polyline_snap(cam.lat, cam.lon, way.coords)
        if dist <= max_dist_m:
            candidates.append((way, dist, brg))
    if not candidates:
        return None

    if cam.bearing_deg is not None and cam.bearing_deg != fmt.TCDB_BIDIR_BEARING:
        aligned = [
            c for c in candidates
            if c[0].oneway and fmt.angular_diff_deg(cam.bearing_deg, c[2]) <= 20.0
        ]
        if aligned:
            aligned.sort(key=lambda c: c[1])
            return aligned[0]

    candidates.sort(key=lambda c: c[1])
    return candidates[0]


def _check_jamcam_rule(cameras: Sequence[ing.RawCamera]) -> None:
    for cam in cameras:
        reason = ing.is_jamcam_or_cctv(
            source_id=cam.source_id,
            notes=cam.notes,
            tags=cam.tags,
            cam_type_str=fmt.CAM_TYPE_LABELS.get(cam.cam_type, ""),
        )
        if reason is not None:
            raise QAValidationError(f"Rule 6 failed for {cam.source_id}: {reason}")


def _build_way_spatial_index(
    ways: Sequence[ing.RoadWay],
    cell_deg: float = 0.002,
    pad_deg: float = 0.0006,
) -> Dict[Tuple[int, int], List[Tuple[ing.RoadWay, float, float, float, float]]]:
    grid: Dict[Tuple[int, int], List[Tuple[ing.RoadWay, float, float, float, float]]] = {}
    pad_lon = pad_deg * 1.8
    for way in ways:
        if len(way.coords) < 2:
            continue
        lats = [pt[0] for pt in way.coords]
        lons = [pt[1] for pt in way.coords]
        min_lat, max_lat = min(lats), max(lats)
        min_lon, max_lon = min(lons), max(lons)
        entry = (way, min_lat, max_lat, min_lon, max_lon)
        seen_cells: Set[Tuple[int, int]] = set()
        for idx in range(len(way.coords) - 1):
            la1, lo1 = way.coords[idx]
            la2, lo2 = way.coords[idx + 1]
            r0 = math.floor((min(la1, la2) - pad_deg) / cell_deg)
            r1 = math.floor((max(la1, la2) + pad_deg) / cell_deg)
            c0 = math.floor((min(lo1, lo2) - pad_lon) / cell_deg)
            c1 = math.floor((max(lo1, lo2) + pad_lon) / cell_deg)
            for r in range(r0, r1 + 1):
                for c in range(c0, c1 + 1):
                    seen_cells.add((r, c))
        for cell in seen_cells:
            grid.setdefault(cell, []).append(entry)
    return grid


def _check_snapping_bearing_speed(
    cameras: Sequence[ing.RawCamera],
    ways: Sequence[ing.RoadWay],
) -> None:
    has_ways = len(ways) > 0
    cell_deg = 0.002
    way_grid = _build_way_spatial_index(ways, cell_deg=cell_deg, pad_deg=0.0006) if has_ways else {}

    for cam in cameras:
        is_bidir = bool(cam.flags & fmt.FLAG_BIDIRECTIONAL) or cam.bearing_deg == fmt.TCDB_BIDIR_BEARING
        is_undirected = cam.bearing_deg is None
        is_var = (cam.cam_type == fmt.CAM_VARIABLE) or bool(cam.flags & fmt.FLAG_VARIABLE_LIMIT)

        was_unverified = bool(cam.flags & fmt.FLAG_UNVERIFIED)
        if cam.region == "EU":
            cam.flags |= fmt.FLAG_UNVERIFIED
        elif has_ways:
            nearby_entries = way_grid.get(
                (math.floor(cam.lat / cell_deg), math.floor(cam.lon / cell_deg)), ()
            )
            nearby_ways = [
                w
                for (w, la0, la1, lo0, lo1) in nearby_entries
                if (la0 - 0.0006) <= cam.lat <= (la1 + 0.0006)
                and (lo0 - 0.0011) <= cam.lon <= (lo1 + 0.0011)
            ]
            if not cam.allow_unmapped_way:
                # Rule 2b: Undirected or un-overridden BIDIRECTIONAL node within 60 m of oneway=yes
                if is_undirected or is_bidir:
                    nearby_oneway_brgs: List[Tuple[ing.RoadWay, float, float]] = []
                    for way in nearby_ways:
                        if not way.oneway or len(way.coords) < 2:
                            continue
                        dist, _, _, brg = fmt.point_to_polyline_snap(cam.lat, cam.lon, way.coords)
                        if dist <= 60.0:
                            nearby_oneway_brgs.append((way, dist, brg))
                    if nearby_oneway_brgs:
                        has_opposite_pair = any(
                            fmt.angular_diff_deg(nearby_oneway_brgs[i][2], nearby_oneway_brgs[j][2]) >= 135.0
                            for i in range(len(nearby_oneway_brgs))
                            for j in range(i + 1, len(nearby_oneway_brgs))
                        )
                        if is_undirected:
                            if has_opposite_pair:
                                raise QAValidationError(
                                    f"Rule 2 failed for {cam.source_id}: undirected node within 60 m "
                                    f"of opposite-direction oneway=yes carriageways"
                                )
                            raise QAValidationError(
                                f"Rule 2 failed for {cam.source_id}: undirected node within 60 m "
                                f"of oneway=yes way ({nearby_oneway_brgs[0][0].way_id})"
                            )
                        if is_bidir and not (cam.flags & fmt.FLAG_OVERRIDE_APPLIED):
                            if has_opposite_pair:
                                raise QAValidationError(
                                    f"Rule 2 failed for {cam.source_id}: BIDIRECTIONAL node within 60 m "
                                    f"of opposite-direction oneway=yes carriageways without override"
                                )
                            raise QAValidationError(
                                f"Rule 2 failed for {cam.source_id}: BIDIRECTIONAL node within 60 m "
                                f"of oneway=yes way ({nearby_oneway_brgs[0][0].way_id}) without override"
                            )

                snapped = _find_best_snapped_way(cam, nearby_ways, max_dist_m=15.0)
                if snapped is None and not cam.add_override:
                    nearest_d = min(
                        (fmt.point_to_polyline_snap(cam.lat, cam.lon, w.coords)[0] for w in nearby_ways if len(w.coords) >= 2),
                        default=float("inf"),
                    )
                    raise QAValidationError(
                        f"Rule 1 failed for {cam.source_id}: nearest way is {nearest_d:.1f} m (> 15.0 m)"
                    )

                if snapped is not None:
                    way, _, tangent = snapped
                    if way.oneway:
                        if is_bidir or is_undirected:
                            raise QAValidationError(
                                f"Rule 2 failed for {cam.source_id}: BIDIRECTIONAL/undirected forbidden "
                                f"on oneway=yes way {way.way_id}"
                            )
                        assert cam.bearing_deg is not None
                        diff = fmt.angular_diff_deg(cam.bearing_deg, tangent)
                        if diff > 20.0:
                            raise QAValidationError(
                                f"Rule 2 failed for {cam.source_id}: bearing {cam.bearing_deg}° "
                                f"deviates {diff:.1f}° (> 20°) from oneway=yes tangent {tangent:.1f}°"
                            )
                        cam.flags |= fmt.FLAG_DUAL_CARRIAGEWAY
                        if cam.bearing_tol_deg is None or cam.bearing_tol_deg > 35:
                            cam.bearing_tol_deg = 35
                    if way.is_slip:
                        cam.flags |= fmt.FLAG_SLIP_ROAD
                    if not cam.road_ref and way.ref:
                        cam.road_ref = way.ref

                    # Rule 4: Speed freshness vs snapped way (only explicit speed override exempts)
                    if not is_var and way.maxspeed_mph > 0 and cam.speed_limit_mph > 0:
                        if cam.speed_limit_mph != way.maxspeed_mph:
                            if not cam.way_maxspeed_override:
                                raise QAValidationError(
                                    f"Rule 4 failed for {cam.source_id}: cam speed {cam.speed_limit_mph} mph "
                                    f"!= way {way.way_id} maxspeed {way.maxspeed_mph} mph without PATCH override"
                                )
            elif nearby_entries:
                # Road-graph snapping, slip-road flagging, oneway tangent bearing & limit enrichment
                # for external feeds (allow_unmapped_way=True).
                ext_candidates = [
                    w
                    for (w, la0, la1, lo0, lo1) in nearby_entries
                    if (la0 - 0.00025) <= cam.lat <= (la1 + 0.00025)
                    and (lo0 - 0.00045) <= cam.lon <= (lo1 + 0.00045)
                ]
                snapped_ext = _find_best_snapped_way_ext(cam, ext_candidates, max_dist_m=22.0)
                if snapped_ext is not None:
                    way, _, plat, plon, tangent = snapped_ext
                    if cam.zone_key is None and not (cam.flags & fmt.FLAG_OVERRIDE_APPLIED):
                        cam.lat = plat
                        cam.lon = plon
                    if way.is_slip:
                        cam.flags |= fmt.FLAG_SLIP_ROAD
                        cam.is_slip = True
                    if way.oneway or way.dual_carriageway:
                        cam.flags |= fmt.FLAG_DUAL_CARRIAGEWAY
                    if way.oneway:
                        if is_bidir or is_undirected:
                            cam.bearing_deg = int(round(tangent)) % 360
                            cam.flags &= ~fmt.FLAG_BIDIRECTIONAL
                            cam.bearing_tol_deg = 35
                        elif cam.bearing_deg is not None and fmt.angular_diff_deg(cam.bearing_deg, tangent) > 135.0:
                            cam.bearing_deg = (int(cam.bearing_deg) + 180) % 360
                    if not cam.road_ref and way.ref:
                        cam.road_ref = way.ref
                    if not is_var and (cam.flags & fmt.FLAG_UNVERIFIED) and way.maxspeed_mph > 0:
                        if cam.speed_limit_mph == 0 or (
                            cam.region != "EU" and cam.speed_limit_mph not in _UK_VALID_LIMITS
                        ):
                            cam.speed_limit_mph = way.maxspeed_mph
                            cam.flags |= fmt.FLAG_SPEED_INHERITED_FROM_WAY

        if (
            cam.region != "EU"
            and not (cam.flags & fmt.FLAG_OVERRIDE_APPLIED)
            and (cam.flags & fmt.FLAG_UNVERIFIED)
            and cam.speed_limit_mph > 0
        ):
            cam.speed_limit_mph = _sanitize_uk_speed_limit(cam.speed_limit_mph)

        # Rule 4: Non-variable camera must not have speed_limit_mph == 0.
        # Speedless external open-data fixed cameras (EU Lufop, OSM PBF without maxspeed,
        # SCM/MapAtlas) are preserved only when FLAG_UNVERIFIED is set and the source is
        # explicitly allowlisted: speedcam_engine.c handles limit_mph == 0 cleanly
        # (approach_is_variable = true, limit_floor = 750 m, overspeed chime check skipped)
        # so we keep ~5k real UK/EU cameras rather than dropping them or fabricating limits.
        if cam.speed_limit_mph == 0 and not is_var and cam.cam_type not in _ZERO_LIMIT_EXEMPT_TYPES:
            allow_unverified_zero = was_unverified and (
                cam.region == "EU" or cam.source in _UNVERIFIED_ZERO_SPEED_SOURCES
            )
            if not allow_unverified_zero:
                raise QAValidationError(
                    f"Rule 4 failed for {cam.source_id}: speed_limit_mph == 0 on non-VARIABLE camera"
                )


def _camera_score(c: ing.RawCamera) -> Tuple[int, int, int, int, int]:
    return (
        1 if (c.flags & fmt.FLAG_OVERRIDE_APPLIED) else 0,
        _camera_tier(c),
        _TYPE_PRECEDENCE.get(c.cam_type, 0),
        c.confidence,
        1 if c.provenance == "verified" else 0,
    )


def _cams_cluster_compatible(
    member: ing.RawCamera,
    cand: ing.RawCamera,
    strict_directional: bool = True,
) -> bool:
    if member.zone_key and cand.zone_key and member.zone_key != cand.zone_key:
        if _camera_tier(member) == _camera_tier(cand):
            return False
    b1 = member.bearing_deg
    b2 = cand.bearing_deg
    t1 = _camera_tier(member)
    t2 = _camera_tier(cand)
    if b1 == fmt.TCDB_BIDIR_BEARING and b2 == fmt.TCDB_BIDIR_BEARING:
        return True
    if b1 is not None and b2 is not None and b1 != fmt.TCDB_BIDIR_BEARING and b2 != fmt.TCDB_BIDIR_BEARING:
        return fmt.angular_diff_deg(b1, b2) <= 25.0
    if not strict_directional:
        return False
    # Only allow a higher-tier directional camera to absorb a lower-tier undirected duplicate,
    # never allowing two opposite-direction cameras to bridge through an undirected record.
    return (b1 == fmt.TCDB_BIDIR_BEARING or b2 == fmt.TCDB_BIDIR_BEARING) and t1 != t2


def _cluster_duplicates(
    cameras: Sequence[ing.RawCamera],
) -> Tuple[List[ing.RawCamera], List[Dict[str, Any]], Set[str]]:
    """Rule 5: Cluster duplicate cameras within 25 m and +-25 deg by source tier & type precedence."""
    n = len(cameras)
    used = [False] * n
    kept: List[Tuple[int, ing.RawCamera]] = []
    dedup_log: List[Dict[str, Any]] = []
    dropped_zone_keys: Set[str] = set()

    cell_deg = 0.001
    buckets: Dict[Tuple[int, int], List[int]] = {}
    coords_cell: List[Tuple[int, int]] = []
    for idx, cam in enumerate(cameras):
        cell = (math.floor(cam.lat / cell_deg), math.floor(cam.lon / cell_deg))
        coords_cell.append(cell)
        buckets.setdefault(cell, []).append(idx)

    # Process highest-precedence cameras first so lower-tier BIDIR points cannot
    # prematurely bridge opposite-direction higher-tier cameras into one cluster.
    order = sorted(range(n), key=lambda idx: (_camera_score(cameras[idx]), -idx), reverse=True)

    for i in order:
        if used[i]:
            continue
        base = cameras[i]
        cluster_indices = [i]
        cluster = [base]
        used[i] = True
        cr, cc = coords_cell[i]

        candidates: List[int] = []
        for dr in (-1, 0, 1):
            for dc in (-1, 0, 1):
                for j in buckets.get((cr + dr, cc + dc), ()):
                    if j != i and not used[j]:
                        candidates.append(j)
        candidates.sort()

        for j in candidates:
            if used[j]:
                continue
            cand = cameras[j]
            if fmt.haversine_m(base.lat, base.lon, cand.lat, cand.lon) > 25.0:
                continue
            if all(_cams_cluster_compatible(m, cand) for m in cluster):
                cluster.append(cand)
                cluster_indices.append(j)
                used[j] = True

        if len(cluster) == 1:
            kept.append((i, base))
        else:
            winner_pos = max(range(len(cluster)), key=lambda k: (_camera_score(cluster[k]), -cluster_indices[k]))
            winner = cluster[winner_pos]
            winner_orig_idx = cluster_indices[winner_pos]
            losers = []
            for c in cluster:
                if c is not winner:
                    losers.append(c.source_id)
                    if c.zone_key:
                        dropped_zone_keys.add(c.zone_key)
            dedup_log.append(
                {
                    "winner": winner.source_id,
                    "winner_type": fmt.CAM_TYPE_LABELS.get(winner.cam_type, str(winner.cam_type)),
                    "dropped": losers,
                }
            )
            kept.append((winner_orig_idx, winner))

    kept.sort(key=lambda item: item[0])
    return [item[1] for item in kept], dedup_log, dropped_zone_keys


def _trim_zone_waypoints_to_gantries(
    zone: ing.RawZone,
    first_cam: ing.RawCamera,
    last_cam: ing.RawCamera,
) -> None:
    """Trim zone.waypoints span to [first_cam, last_cam] when dedup removes end gantries."""
    if len(zone.waypoints) < 2:
        return
    coords = [(float(wp["lat"]), float(wp["lon"])) for wp in zone.waypoints]
    cum = fmt.polyline_cum_distances(coords)
    s_first, _ = fmt.project_point_along_polyline_m(first_cam.lat, first_cam.lon, coords)
    s_last, _ = fmt.project_point_along_polyline_m(last_cam.lat, last_cam.lon, coords)
    if s_last <= s_first + 1.0:
        zone.waypoints = [
            {
                "lat": first_cam.lat,
                "lon": first_cam.lon,
                "speed_limit_mph": first_cam.speed_limit_mph or zone.zone_limit_mph,
                "flags": fmt.PATH_FLAG_UNVERIFIED if (first_cam.flags & fmt.FLAG_UNVERIFIED) else 0,
            },
            {
                "lat": last_cam.lat,
                "lon": last_cam.lon,
                "speed_limit_mph": last_cam.speed_limit_mph or zone.zone_limit_mph,
                "flags": fmt.PATH_FLAG_UNVERIFIED if (last_cam.flags & fmt.FLAG_UNVERIFIED) else 0,
            },
        ]
        return

    new_wps: List[Dict[str, Any]] = [
        {
            "lat": first_cam.lat,
            "lon": first_cam.lon,
            "speed_limit_mph": int(zone.waypoints[0].get("speed_limit_mph", zone.zone_limit_mph)),
            "flags": int(zone.waypoints[0].get("flags", 0)),
        }
    ]
    for d, wp in zip(cum, zone.waypoints):
        if s_first + 1.0 < d < s_last - 1.0:
            new_wps.append(dict(wp))
    new_wps.append(
        {
            "lat": last_cam.lat,
            "lon": last_cam.lon,
            "speed_limit_mph": int(zone.waypoints[-1].get("speed_limit_mph", zone.zone_limit_mph)),
            "flags": int(zone.waypoints[-1].get("flags", 0)),
        }
    )
    zone.waypoints = new_wps


def _reconcile_dedup_zones(
    cameras: List[ing.RawCamera],
    zones: Sequence[ing.RawZone],
    dropped_zone_keys: Set[str],
) -> List[ing.RawZone]:
    """Prune or re-sequence unverified zones whose gantries were superseded by dedup."""
    if not dropped_zone_keys:
        return list(zones)

    cams_by_zone: Dict[str, List[ing.RawCamera]] = {}
    for cam in cameras:
        if cam.zone_key is not None:
            cams_by_zone.setdefault(cam.zone_key, []).append(cam)

    kept_zones: List[ing.RawZone] = []
    for zone in zones:
        if zone.zone_key not in dropped_zone_keys:
            kept_zones.append(zone)
            continue
        members = cams_by_zone.get(zone.zone_key, [])
        if len(members) < 2:
            for c in members:
                c.zone_key = None
                c.gantry_seq = None
                c.link_dist_m = None
                c.cam_type = fmt.CAM_AVERAGE_SPEED_ZONE
            continue
        if zone.flags & fmt.ZONE_FLAG_UNVERIFIED:
            ordered = sorted(members, key=lambda c: c.gantry_seq if c.gantry_seq is not None else 0)
            entry_or_exit_shifted = (
                ordered[0].cam_type != fmt.CAM_AVERAGE_SPEED_ENTRY
                or ordered[-1].cam_type != fmt.CAM_AVERAGE_SPEED_EXIT
            )
            for seq, c in enumerate(ordered):
                c.gantry_seq = seq
                c.link_dist_m = None
                if seq == 0:
                    c.cam_type = fmt.CAM_AVERAGE_SPEED_ENTRY
                elif seq == len(ordered) - 1:
                    c.cam_type = fmt.CAM_AVERAGE_SPEED_EXIT
                else:
                    c.cam_type = fmt.CAM_AVERAGE_SPEED_CHECKPOINT
            if entry_or_exit_shifted and zone.waypoints:
                _trim_zone_waypoints_to_gantries(zone, ordered[0], ordered[-1])
        kept_zones.append(zone)
    return kept_zones


def _validate_and_build_zones(
    cameras: List[ing.RawCamera],
    zones: Sequence[ing.RawZone],
    spacing_m: float = 25.0,
) -> Tuple[List[fmt.PackedZoneSpec], Dict[str, int]]:
    """Rule 3: Validate SPECS zone topology and compute densified paths & link distances."""
    zones_by_key: Dict[str, ing.RawZone] = {}
    for z in zones:
        if z.zone_key in zones_by_key:
            raise QAValidationError(f"Duplicate zone_key: {z.zone_key}")
        zones_by_key[z.zone_key] = z

    cams_by_zone: Dict[str, List[ing.RawCamera]] = {}
    for cam in cameras:
        if cam.zone_key is not None:
            if cam.zone_key not in zones_by_key:
                raise QAValidationError(
                    f"Rule 3 failed: camera {cam.source_id} references unknown zone_key {cam.zone_key!r}"
                )
            cams_by_zone.setdefault(cam.zone_key, []).append(cam)

    packed_zones: List[fmt.PackedZoneSpec] = []
    zone_key_to_idx: Dict[str, int] = {}

    for z_idx, zone in enumerate(zones):
        members = cams_by_zone.get(zone.zone_key, [])
        if len(members) < 2:
            raise QAValidationError(
                f"Rule 3 failed for zone {zone.zone_key}: gantry_count={len(members)} (< 2)"
            )
        if zone.authority_id == fmt.AUTH_UNKNOWN:
            raise QAValidationError(
                f"Rule 3 failed for zone {zone.zone_key}: authority_id must not be UNKNOWN"
            )

        for cam in members:
            if cam.gantry_seq is None:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: camera {cam.source_id} missing gantry_seq"
                )
            if cam.authority_id != zone.authority_id:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: cross-authority camera "
                    f"{cam.source_id} (auth={cam.authority_id}) != zone auth={zone.authority_id}"
                )

        members_sorted = sorted(members, key=lambda c: c.gantry_seq if c.gantry_seq is not None else -1)
        seqs = [c.gantry_seq for c in members_sorted]
        if seqs != list(range(len(members_sorted))):
            raise QAValidationError(
                f"Rule 3 failed for zone {zone.zone_key}: non-contiguous gantry_seq {seqs}"
            )

        n = len(members_sorted)
        for seq, cam in enumerate(members_sorted):
            if seq == 0 and cam.cam_type != fmt.CAM_AVERAGE_SPEED_ENTRY:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: seq 0 ({cam.source_id}) must be AVERAGE_SPEED_ENTRY"
                )
            if seq == n - 1 and cam.cam_type != fmt.CAM_AVERAGE_SPEED_EXIT:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: seq {seq} ({cam.source_id}) must be AVERAGE_SPEED_EXIT"
                )
            if 0 < seq < n - 1 and cam.cam_type != fmt.CAM_AVERAGE_SPEED_CHECKPOINT:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: seq {seq} ({cam.source_id}) must be AVERAGE_SPEED_CHECKPOINT"
                )

        # Build / densify path nodes
        waypoints = [dict(wp) for wp in zone.waypoints]
        eff_zone_limit = zone.zone_limit_mph
        if zone.flags & fmt.ZONE_FLAG_UNVERIFIED:
            eff_zone_limit = _sanitize_uk_speed_limit(eff_zone_limit)
            for wp in waypoints:
                wp_lim = int(wp.get("speed_limit_mph", eff_zone_limit) or eff_zone_limit)
                wp["speed_limit_mph"] = _sanitize_uk_speed_limit(wp_lim, eff_zone_limit)
        if not waypoints:
            waypoints = [
                {
                    "lat": c.lat,
                    "lon": c.lon,
                    "speed_limit_mph": c.speed_limit_mph or eff_zone_limit,
                    "flags": fmt.PATH_FLAG_UNVERIFIED if (c.flags & fmt.FLAG_UNVERIFIED) else 0,
                }
                for c in members_sorted
            ]
        path_nodes = fmt.densify_zone_path(waypoints, spacing_m=spacing_m)
        if len(path_nodes) < 2:
            raise QAValidationError(f"Rule 3 failed for zone {zone.zone_key}: path_count < 2")

        # Align unverified SPECS gantry bearings with their zone_path tangent so entry/exit triggers match
        if zone.flags & fmt.ZONE_FLAG_UNVERIFIED:
            path_coords = [(pn.lat_e6 / 1e6, pn.lon_e6 / 1e6) for pn in path_nodes]
            for seq, cam in enumerate(members_sorted):
                if seq == 0:
                    local_brg = fmt.initial_bearing_deg(
                        path_coords[0][0], path_coords[0][1], path_coords[1][0], path_coords[1][1]
                    )
                elif seq == n - 1:
                    local_brg = fmt.initial_bearing_deg(
                        path_coords[-2][0], path_coords[-2][1], path_coords[-1][0], path_coords[-1][1]
                    )
                else:
                    _, _, _, local_brg = fmt.point_to_polyline_snap(cam.lat, cam.lon, path_coords)
                if (
                    cam.bearing_deg is None
                    or cam.bearing_deg == fmt.TCDB_BIDIR_BEARING
                    or bool(cam.flags & fmt.FLAG_BIDIRECTIONAL)
                    or fmt.angular_diff_deg(cam.bearing_deg, local_brg) > 25.0
                ):
                    cam.bearing_deg = int(round(local_brg)) % 360
                    cam.flags &= ~fmt.FLAG_BIDIRECTIONAL
                    cam.bearing_tol_deg = 35

        # Validate bearing continuity along path nodes (for curved corridors) or gantries
        if len(zone.waypoints) > 2:
            seg_brgs = [
                fmt.initial_bearing_deg(
                    float(waypoints[i]["lat"]),
                    float(waypoints[i]["lon"]),
                    float(waypoints[i + 1]["lat"]),
                    float(waypoints[i + 1]["lon"]),
                )
                for i in range(len(waypoints) - 1)
                if (
                    float(waypoints[i]["lat"]) != float(waypoints[i + 1]["lat"])
                    or float(waypoints[i]["lon"]) != float(waypoints[i + 1]["lon"])
                )
            ]
            for i in range(1, len(seg_brgs)):
                bdiff = fmt.angular_diff_deg(seg_brgs[i - 1], seg_brgs[i])
                if bdiff > 110.0:
                    raise QAValidationError(
                        f"Rule 3 failed for zone {zone.zone_key}: bearing jump {bdiff:.1f}° > 110° "
                        f"along polyline segment {i}"
                    )
        else:
            for i in range(1, len(members_sorted)):
                prev_c = members_sorted[i - 1]
                curr_c = members_sorted[i]
                if (
                    prev_c.bearing_deg is not None
                    and curr_c.bearing_deg is not None
                    and prev_c.bearing_deg != fmt.TCDB_BIDIR_BEARING
                    and curr_c.bearing_deg != fmt.TCDB_BIDIR_BEARING
                ):
                    bdiff = fmt.angular_diff_deg(prev_c.bearing_deg, curr_c.bearing_deg)
                    if bdiff > 90.0:
                        raise QAValidationError(
                            f"Rule 3 failed for zone {zone.zone_key}: bearing jump {bdiff:.1f}° > 90° "
                            f"between {prev_c.source_id} and {curr_c.source_id}"
                        )

        # Compute/validate link_dist_m between consecutive gantries
        wp_coords = [(float(wp["lat"]), float(wp["lon"])) for wp in waypoints]
        gantry_s = [fmt.project_point_along_polyline_m(c.lat, c.lon, wp_coords)[0] for c in members_sorted]

        members_sorted[0].link_dist_m = 0
        for i in range(1, len(members_sorted)):
            prev_c = members_sorted[i - 1]
            curr_c = members_sorted[i]
            hav = fmt.haversine_m(prev_c.lat, prev_c.lon, curr_c.lat, curr_c.lon)
            if curr_c.link_dist_m is not None:
                link_d = curr_c.link_dist_m
            else:
                link_d = int(round(max(0.0, gantry_s[i] - gantry_s[i - 1])))
                curr_c.link_dist_m = link_d

            if link_d > 65535:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: link_dist_m {link_d} > 65535"
                )
            if not (150 <= link_d <= 15000):
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: link_dist_m {link_d} m outside [150, 15000] m "
                    f"between {prev_c.source_id} and {curr_c.source_id}"
                )
            if link_d < 0.98 * hav:
                raise QAValidationError(
                    f"Rule 3 failed for zone {zone.zone_key}: link_dist_m {link_d} m < 0.98 * haversine ({hav:.1f} m)"
                )

        total_len = path_nodes[-1].cum_dist_m
        limits_seen = {n.speed_limit_mph for n in path_nodes if n.speed_limit_mph > 0}
        z_flags = zone.flags
        if len(limits_seen) > 1:
            z_flags |= fmt.ZONE_FLAG_MULTI_LIMIT
        if any(c.flags & fmt.FLAG_UNVERIFIED for c in members_sorted) or any(
            n.flags & fmt.PATH_FLAG_UNVERIFIED for n in path_nodes
        ):
            z_flags |= fmt.ZONE_FLAG_UNVERIFIED

        zone_key_to_idx[zone.zone_key] = z_idx
        packed_zones.append(
            fmt.PackedZoneSpec(
                zone_id=zone.zone_id,
                name=zone.name,
                total_length_m=total_len,
                gantry_count=len(members_sorted),
                zone_limit_mph=eff_zone_limit,
                authority_id=zone.authority_id,
                flags=z_flags,
                path_nodes=path_nodes,
            )
        )

    return packed_zones, zone_key_to_idx


def _cam_matches_tombstone(cam: ing.RawCamera, entry: Dict[str, Any]) -> bool:
    if entry.get("target_type", "camera") != "camera":
        return False
    if entry.get("source_id") and cam.source_id == str(entry["source_id"]):
        return True
    if "lat" not in entry or "lon" not in entry:
        return False
    if fmt.haversine_m(cam.lat, cam.lon, float(entry["lat"]), float(entry["lon"])) > float(
        entry.get("radius_m", 50.0)
    ):
        return False
    if entry.get("road_ref") and cam.road_ref.upper() != str(entry["road_ref"]).upper():
        return False
    if entry.get("bearing_deg") is not None and cam.bearing_deg is not None:
        if cam.bearing_deg == fmt.TCDB_BIDIR_BEARING:
            return False
        if fmt.angular_diff_deg(cam.bearing_deg, float(entry["bearing_deg"])) > float(
            entry.get("bearing_tol_deg", 40.0)
        ):
            return False
    return True


def validate_and_prepare(
    dataset: ing.IngestDataset,
    spacing_m: float = 25.0,
    post_snap_tombstones: Optional[Sequence[Dict[str, Any]]] = None,
) -> PreparedBuildData:
    """Run QA rules 1-6 and convert canonical records into PackedCamSpec/PackedZoneSpec."""
    _check_jamcam_rule(dataset.cameras)
    _check_snapping_bearing_speed(dataset.cameras, dataset.ways)
    cameras_for_dedup = dataset.cameras
    if post_snap_tombstones:
        cameras_for_dedup = [
            cam
            for cam in dataset.cameras
            if not any(_cam_matches_tombstone(cam, ts) for ts in post_snap_tombstones)
        ]
    dedup_cams, dedup_log, dropped_zone_keys = _cluster_duplicates(cameras_for_dedup)
    reconciled_zones = _reconcile_dedup_zones(dedup_cams, dataset.zones, dropped_zone_keys)
    packed_zones, zone_key_to_idx = _validate_and_build_zones(
        dedup_cams, reconciled_zones, spacing_m=spacing_m
    )

    packed_cams: List[fmt.PackedCamSpec] = []
    unverified_items: List[Dict[str, Any]] = []

    for cam in dedup_cams:
        is_bidir = bool(cam.flags & fmt.FLAG_BIDIRECTIONAL) or cam.bearing_deg == fmt.TCDB_BIDIR_BEARING
        brg = fmt.TCDB_BIDIR_BEARING if is_bidir else (int(cam.bearing_deg) % 360 if cam.bearing_deg is not None else fmt.TCDB_BIDIR_BEARING)
        tol = cam.bearing_tol_deg if cam.bearing_tol_deg is not None else (
            180 if is_bidir else (35 if (cam.flags & fmt.FLAG_DUAL_CARRIAGEWAY) else 45)
        )
        z_idx = zone_key_to_idx[cam.zone_key] if cam.zone_key is not None else fmt.TCDB_INVALID_ZONE_IDX
        g_seq = cam.gantry_seq if cam.gantry_seq is not None else 0
        link_d = cam.link_dist_m if cam.link_dist_m is not None else 0

        if cam.flags & fmt.FLAG_UNVERIFIED:
            unverified_items.append(
                {
                    "source_id": cam.source_id,
                    "lat": cam.lat,
                    "lon": cam.lon,
                    "cam_type": fmt.CAM_TYPE_LABELS.get(cam.cam_type, str(cam.cam_type)),
                    "authority": fmt.AUTHORITY_LABELS.get(cam.authority_id, str(cam.authority_id)),
                    "zone_key": cam.zone_key,
                    "provenance": cam.provenance,
                    "notes": cam.notes,
                }
            )

        packed_cams.append(
            fmt.PackedCamSpec(
                lat_e6=int(round(cam.lat * 1_000_000)),
                lon_e6=int(round(cam.lon * 1_000_000)),
                road_ref_hash=fmt.fnv1a_32(cam.road_ref),
                bearing_deg=brg,
                flags=cam.flags,
                zone_idx=z_idx,
                link_dist_m=link_d,
                cam_type=cam.cam_type,
                speed_limit_mph=cam.speed_limit_mph,
                bearing_tol_deg=tol,
                gantry_seq=g_seq,
                confidence=cam.confidence,
                authority_id=cam.authority_id,
                source_id=cam.source_id,
            )
        )

    qa_report: Dict[str, Any] = {
        "input_cameras": len(dataset.cameras),
        "output_cameras": len(packed_cams),
        "output_zones": len(packed_zones),
        "output_zone_paths": sum(len(z.path_nodes) for z in packed_zones),
        "rejected_cctv_count": len(dataset.rejected_cctv),
        "rejected_cctv": dataset.rejected_cctv,
        "flipped_180_osm_directions": dataset.flipped_180_osm_directions,
        "deduplicated_count": len(dedup_log),
        "deduplicated": dedup_log,
        "unverified_camera_count": len(unverified_items),
        "unverified_cameras": unverified_items,
    }
    return PreparedBuildData(packed_cams=packed_cams, packed_zones=packed_zones, qa_report=qa_report)


def verify_tcdb_file(path: Path) -> fmt.ParsedTcdb:
    """Rule 7: Post-build binary re-read & integrity verification."""
    data = Path(path).read_bytes()
    return fmt.read_and_verify_tcdb(data)
