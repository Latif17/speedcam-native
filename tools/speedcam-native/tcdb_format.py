"""Frozen TCDB v2 binary format packer, verifier, and geometry helpers.

Must match plugins/speedcam-native/core/tcdb.h byte-for-byte:
  - TcdbHeader:       128 bytes (<4sHHQHHHHIIIIiiiIIIIII20s32s)
  - CSR grid index:   (grid_rows * grid_cols + 1) * uint32 (<I)
  - TcdbCamRecord:     32 bytes (<iiIIHHHHBBBBBBH)
  - TcdbZoneRecord:    32 bytes (<IIIIHBBBBHII)
  - TcdbZonePathNode:  16 bytes (<iiIHBB)
  - String pool:       NUL-terminated UTF-8 strings (offset 0 = empty), 4-byte padded
"""

from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
import math
import struct
from typing import Dict, Iterable, List, Optional, Sequence, Tuple

TCDB_MAGIC = b"TCDB"
TCDB_FORMAT_VERSION = 2
TCDB_HEADER_SIZE = 128
TCDB_ENDIAN_MAGIC = 0x1234

GRID_LAT_MIN_E6 = 49_800_000   # 49.80 N
GRID_LON_MIN_E6 = -8_200_000   # -8.20 E
GRID_CELL_SIZE_E6 = 50_000     # 0.05 deg
GRID_ROWS = 223                # 49.80 .. 60.95 N
GRID_COLS = 200                # -8.20 .. +1.80 E

TCDB_INVALID_CAM_IDX = 0xFFFFFFFF
TCDB_INVALID_ZONE_IDX = 0xFFFF
TCDB_BIDIR_BEARING = 65535

HEADER_STRUCT = struct.Struct("<4sHHQHHHHIIIIiiiIIIIII20s32s")
CELL_OFFSET_STRUCT = struct.Struct("<I")
CAM_STRUCT = struct.Struct("<iiIIHHHHBBBBBBH")
ZONE_STRUCT = struct.Struct("<IIIIHBBBBHII")
ZONE_PATH_STRUCT = struct.Struct("<iiIHBB")

assert HEADER_STRUCT.size == 128
assert CAM_STRUCT.size == 32
assert ZONE_STRUCT.size == 32
assert ZONE_PATH_STRUCT.size == 16

# Camera types (uint8)
CAM_UNKNOWN = 0
CAM_FIXED = 1
CAM_RED_LIGHT = 2
CAM_RED_LIGHT_SPEED = 3
CAM_AVERAGE_SPEED_ENTRY = 4
CAM_AVERAGE_SPEED_CHECKPOINT = 5
CAM_AVERAGE_SPEED_EXIT = 6
CAM_VARIABLE = 7
CAM_MOBILE_SPEED = 8
CAM_MOBILE_ZONE_BEGIN = 9
CAM_MOBILE_ZONE_END = 10
CAM_DANGER_ZONE = 11
CAM_DANGER_ZONE_BEGIN = 12
CAM_DANGER_ZONE_END = 13
CAM_AVERAGE_SPEED_ZONE = 14

CAM_TYPE_NAMES = {
    "UNKNOWN": CAM_UNKNOWN,
    "FIXED": CAM_FIXED,
    "RED_LIGHT": CAM_RED_LIGHT,
    "RED_LIGHT_SPEED": CAM_RED_LIGHT_SPEED,
    "AVERAGE_SPEED_ENTRY": CAM_AVERAGE_SPEED_ENTRY,
    "AVERAGE_SPEED_CHECKPOINT": CAM_AVERAGE_SPEED_CHECKPOINT,
    "AVERAGE_SPEED_EXIT": CAM_AVERAGE_SPEED_EXIT,
    "VARIABLE": CAM_VARIABLE,
    "MOBILE_SPEED": CAM_MOBILE_SPEED,
    "MOBILE_ZONE_BEGIN": CAM_MOBILE_ZONE_BEGIN,
    "MOBILE_ZONE_END": CAM_MOBILE_ZONE_END,
    "DANGER_ZONE": CAM_DANGER_ZONE,
    "DANGER_ZONE_BEGIN": CAM_DANGER_ZONE_BEGIN,
    "DANGER_ZONE_END": CAM_DANGER_ZONE_END,
    "AVERAGE_SPEED_ZONE": CAM_AVERAGE_SPEED_ZONE,
}
CAM_TYPE_LABELS = {v: k for k, v in CAM_TYPE_NAMES.items()}

# Camera flags (uint16)
FLAG_DUAL_CARRIAGEWAY = 0x01
FLAG_BIDIRECTIONAL = 0x02
FLAG_SLIP_ROAD = 0x04
FLAG_VARIABLE_LIMIT = 0x08
FLAG_OVERRIDE_APPLIED = 0x10
FLAG_HIGH_CONFIDENCE = 0x20
FLAG_SPEED_INHERITED_FROM_WAY = 0x40
FLAG_UNVERIFIED = 0x80

# Authority IDs (uint8)
AUTH_UNKNOWN = 0
AUTH_TFL = 1
AUTH_ESSEX = 2
AUTH_NATIONAL_HIGHWAYS = 3
AUTH_MET_POLICE = 4
AUTH_OTHER_UK = 5

AUTHORITY_NAMES = {
    "UNKNOWN": AUTH_UNKNOWN,
    "TFL": AUTH_TFL,
    "ESSEX": AUTH_ESSEX,
    "NATIONAL_HIGHWAYS": AUTH_NATIONAL_HIGHWAYS,
    "MET_POLICE": AUTH_MET_POLICE,
    "OTHER_UK": AUTH_OTHER_UK,
}
AUTHORITY_LABELS = {v: k for k, v in AUTHORITY_NAMES.items()}

# Zone flags (uint8)
ZONE_FLAG_MULTI_LIMIT = 0x01
ZONE_FLAG_UNVERIFIED = 0x80

# Zone path node flags (uint8)
PATH_FLAG_VARIABLE = 0x01
PATH_FLAG_FLYOVER = 0x02
PATH_FLAG_UNVERIFIED = 0x80

EARTH_RADIUS_M = 6_371_000.0


def fnv1a_32(text: str) -> int:
    """Compute FNV-1a 32-bit hash of normalized road reference (0 if empty)."""
    norm = text.strip().upper()
    if not norm:
        return 0
    h = 0x811C9DC5
    for b in norm.encode("utf-8"):
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def haversine_m(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    """Return great-circle distance in metres between two WGS84 points."""
    phi1 = math.radians(lat1)
    phi2 = math.radians(lat2)
    dphi = math.radians(lat2 - lat1)
    dlam = math.radians(lon2 - lon1)
    a = math.sin(dphi * 0.5) ** 2 + math.cos(phi1) * math.cos(phi2) * math.sin(dlam * 0.5) ** 2
    return 2.0 * EARTH_RADIUS_M * math.asin(min(1.0, math.sqrt(a)))


def initial_bearing_deg(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    """Return initial forward azimuth in degrees [0.0, 360.0)."""
    if lat1 == lat2 and lon1 == lon2:
        return 0.0
    phi1 = math.radians(lat1)
    phi2 = math.radians(lat2)
    dlam = math.radians(lon2 - lon1)
    y = math.sin(dlam) * math.cos(phi2)
    x = math.cos(phi1) * math.sin(phi2) - math.sin(phi1) * math.cos(phi2) * math.cos(dlam)
    return (math.degrees(math.atan2(y, x)) + 360.0) % 360.0


def angular_diff_deg(a: float, b: float) -> float:
    """Return smallest angular difference in degrees [0.0, 180.0]."""
    diff = (a - b + 180.0) % 360.0 - 180.0
    return abs(diff)


def point_to_segment_projection(
    lat: float,
    lon: float,
    lat1: float,
    lon1: float,
    lat2: float,
    lon2: float,
) -> Tuple[float, float, float, float, float]:
    """Project (lat, lon) onto segment (lat1, lon1)->(lat2, lon2) in local metres.

    Returns (dist_m, proj_lat, proj_lon, seg_bearing_deg, t_clamped).
    """
    ref_lat = math.radians(0.5 * (lat1 + lat2))
    m_per_deg_lat = 111_132.92 - 559.82 * math.cos(2.0 * ref_lat)
    m_per_deg_lon = 111_412.84 * math.cos(ref_lat)

    dx = (lon2 - lon1) * m_per_deg_lon
    dy = (lat2 - lat1) * m_per_deg_lat
    px = (lon - lon1) * m_per_deg_lon
    py = (lat - lat1) * m_per_deg_lat

    seg_len2 = dx * dx + dy * dy
    if seg_len2 <= 1e-9:
        dist = math.hypot(px, py)
        return dist, lat1, lon1, 0.0, 0.0

    t = max(0.0, min(1.0, (px * dx + py * dy) / seg_len2))
    proj_x = t * dx
    proj_y = t * dy
    dist = math.hypot(px - proj_x, py - proj_y)
    proj_lat = lat1 + t * (lat2 - lat1)
    proj_lon = lon1 + t * (lon2 - lon1)
    seg_bearing = initial_bearing_deg(lat1, lon1, lat2, lon2)
    return dist, proj_lat, proj_lon, seg_bearing, t


def point_to_polyline_snap(
    lat: float,
    lon: float,
    coords: Sequence[Tuple[float, float]],
) -> Tuple[float, float, float, float]:
    """Return (min_dist_m, proj_lat, proj_lon, seg_bearing_deg) for a polyline."""
    best: Optional[Tuple[float, float, float, float]] = None
    for i in range(len(coords) - 1):
        lat1, lon1 = coords[i]
        lat2, lon2 = coords[i + 1]
        d, plat, plon, brg, _ = point_to_segment_projection(lat, lon, lat1, lon1, lat2, lon2)
        if best is None or d < best[0]:
            best = (d, plat, plon, brg)
    if best is None:
        if len(coords) == 1:
            d = haversine_m(lat, lon, coords[0][0], coords[0][1])
            return d, coords[0][0], coords[0][1], 0.0
        return float("inf"), lat, lon, 0.0
    return best


def polyline_cum_distances(coords: Sequence[Tuple[float, float]]) -> List[float]:
    """Return cumulative haversine distances in metres along a polyline."""
    if not coords:
        return []
    cum = [0.0]
    for i in range(1, len(coords)):
        d = haversine_m(coords[i - 1][0], coords[i - 1][1], coords[i][0], coords[i][1])
        cum.append(cum[-1] + d)
    return cum


def project_point_along_polyline_m(
    lat: float,
    lon: float,
    coords: Sequence[Tuple[float, float]],
) -> Tuple[float, float]:
    """Return (dist_along_polyline_m, lateral_dist_m) for (lat, lon) on coords."""
    if len(coords) < 2:
        if len(coords) == 1:
            return 0.0, haversine_m(lat, lon, coords[0][0], coords[0][1])
        return 0.0, float("inf")
    cum = polyline_cum_distances(coords)
    best_lat_d = float("inf")
    best_s = 0.0
    for i in range(len(coords) - 1):
        lat1, lon1 = coords[i]
        lat2, lon2 = coords[i + 1]
        d, _, _, _, t = point_to_segment_projection(lat, lon, lat1, lon1, lat2, lon2)
        if d < best_lat_d:
            best_lat_d = d
            seg_len = cum[i + 1] - cum[i]
            best_s = cum[i] + t * seg_len
    return best_s, best_lat_d


@dataclass
class ZonePathNodeSpec:
    lat: float
    lon: float
    cum_dist_m: int
    bearing_deg: int
    speed_limit_mph: int
    flags: int = 0

    @property
    def lat_e6(self) -> int:
        return int(round(self.lat * 1_000_000))

    @property
    def lon_e6(self) -> int:
        return int(round(self.lon * 1_000_000))


def densify_zone_path(
    waypoints: Sequence[Dict[str, object]],
    spacing_m: float = 25.0,
) -> List[ZonePathNodeSpec]:
    """Densify a sequence of zone waypoints to ~spacing_m intervals.

    Each waypoint dict has: lat, lon, optional speed_limit_mph (int), flags (int).
    Preserves exact waypoint coordinates (speed transition boundaries, gantries).
    """
    if len(waypoints) < 2:
        raise ValueError("Zone path requires at least 2 waypoints")

    nodes: List[ZonePathNodeSpec] = []
    cum_m = 0.0

    for idx in range(len(waypoints) - 1):
        w0 = waypoints[idx]
        w1 = waypoints[idx + 1]
        lat0, lon0 = float(w0["lat"]), float(w0["lon"])
        lat1, lon1 = float(w1["lat"]), float(w1["lon"])
        seg_limit = int(w0.get("speed_limit_mph", 0))
        seg_flags = int(w0.get("flags", 0))
        seg_len = haversine_m(lat0, lon0, lat1, lon1)
        brg = int(round(initial_bearing_deg(lat0, lon0, lat1, lon1))) % 360

        n_steps = max(1, int(math.ceil(seg_len / spacing_m)))
        for s in range(n_steps):
            frac = s / n_steps
            n_lat = lat0 + frac * (lat1 - lat0)
            n_lon = lon0 + frac * (lon1 - lon0)
            node_cum = int(round(cum_m + frac * seg_len))
            if nodes and node_cum < nodes[-1].cum_dist_m:
                node_cum = nodes[-1].cum_dist_m
            # Avoid zero-distance duplicate node if consecutive waypoints overlap
            if nodes and abs(n_lat - nodes[-1].lat) < 1e-8 and abs(n_lon - nodes[-1].lon) < 1e-8:
                continue
            nodes.append(
                ZonePathNodeSpec(
                    lat=n_lat,
                    lon=n_lon,
                    cum_dist_m=node_cum,
                    bearing_deg=brg,
                    speed_limit_mph=seg_limit,
                    flags=seg_flags,
                )
            )
        cum_m += seg_len

    last_wp = waypoints[-1]
    prev_wp = waypoints[-2]
    last_brg = int(
        round(
            initial_bearing_deg(
                float(prev_wp["lat"]),
                float(prev_wp["lon"]),
                float(last_wp["lat"]),
                float(last_wp["lon"]),
            )
        )
    ) % 360
    end_cum = int(round(cum_m))
    if nodes and end_cum < nodes[-1].cum_dist_m:
        end_cum = nodes[-1].cum_dist_m
    nodes.append(
        ZonePathNodeSpec(
            lat=float(last_wp["lat"]),
            lon=float(last_wp["lon"]),
            cum_dist_m=end_cum,
            bearing_deg=last_brg,
            speed_limit_mph=int(last_wp.get("speed_limit_mph", waypoints[-2].get("speed_limit_mph", 0))),
            flags=int(last_wp.get("flags", 0)),
        )
    )
    return nodes


@dataclass
class PackedCamSpec:
    lat_e6: int
    lon_e6: int
    road_ref_hash: int
    bearing_deg: int
    flags: int
    zone_idx: int
    link_dist_m: int
    cam_type: int
    speed_limit_mph: int
    bearing_tol_deg: int
    gantry_seq: int
    confidence: int
    authority_id: int
    source_id: str = ""


@dataclass
class PackedZoneSpec:
    zone_id: int
    name: str
    total_length_m: int
    gantry_count: int
    zone_limit_mph: int
    authority_id: int
    flags: int
    path_nodes: List[ZonePathNodeSpec] = field(default_factory=list)


@dataclass
class ParsedHeader:
    magic: bytes
    format_version: int
    header_size: int
    build_timestamp_utc: int
    endian_magic: int
    grid_rows: int
    grid_cols: int
    reserved0: int
    cam_count: int
    zone_count: int
    zone_path_count: int
    strpool_size: int
    lat_min_e6: int
    lon_min_e6: int
    cell_size_e6: int
    flags: int
    off_grid: int
    off_cams: int
    off_zones: int
    off_zone_paths: int
    off_strpool: int
    reserved: bytes
    payload_sha256: bytes


@dataclass
class ParsedCam:
    index: int
    lat_e6: int
    lon_e6: int
    road_ref_hash: int
    next_cam_idx: int
    bearing_deg: int
    flags: int
    zone_idx: int
    link_dist_m: int
    cam_type: int
    speed_limit_mph: int
    bearing_tol_deg: int
    gantry_seq: int
    confidence: int
    authority_id: int
    reserved: int

    @property
    def lat(self) -> float:
        return self.lat_e6 / 1_000_000.0

    @property
    def lon(self) -> float:
        return self.lon_e6 / 1_000_000.0


@dataclass
class ParsedZone:
    index: int
    zone_id: int
    total_length_m: int
    first_cam_idx: int
    name_offset: int
    name: str
    gantry_count: int
    zone_limit_mph: int
    authority_id: int
    flags: int
    reserved0: int
    path_count: int
    path_first: int
    reserved1: int


@dataclass
class ParsedZonePathNode:
    lat_e6: int
    lon_e6: int
    cum_dist_m: int
    bearing_deg: int
    speed_limit_mph: int
    flags: int

    @property
    def lat(self) -> float:
        return self.lat_e6 / 1_000_000.0

    @property
    def lon(self) -> float:
        return self.lon_e6 / 1_000_000.0


@dataclass
class ParsedTcdb:
    header: ParsedHeader
    cell_offsets: List[int]
    cams: List[ParsedCam]
    zones: List[ParsedZone]
    zone_paths: List[ParsedZonePathNode]
    strpool: bytes

    def read_str(self, offset: int) -> str:
        if offset < 0 or offset >= len(self.strpool):
            raise ValueError(f"String pool offset out of range: {offset}")
        end = self.strpool.find(b"\x00", offset)
        if end < 0:
            raise ValueError(f"Unterminated string at offset {offset}")
        return self.strpool[offset:end].decode("utf-8")

    def query_radius(self, lat: float, lon: float, radius_m: float) -> List[ParsedCam]:
        """Query cameras within radius_m using the CSR grid index."""
        h = self.header
        lat_e6 = int(round(lat * 1_000_000))
        lon_e6 = int(round(lon * 1_000_000))
        dlat_e6 = int(math.ceil((radius_m / 111_000.0) * 1_000_000))
        cos_lat = max(0.2, math.cos(math.radians(lat)))
        dlon_e6 = int(math.ceil((radius_m / (111_000.0 * cos_lat)) * 1_000_000))

        r_min = max(0, (lat_e6 - dlat_e6 - h.lat_min_e6) // h.cell_size_e6)
        r_max = min(h.grid_rows - 1, (lat_e6 + dlat_e6 - h.lat_min_e6) // h.cell_size_e6)
        c_min = max(0, (lon_e6 - dlon_e6 - h.lon_min_e6) // h.cell_size_e6)
        c_max = min(h.grid_cols - 1, (lon_e6 + dlon_e6 - h.lon_min_e6) // h.cell_size_e6)

        hits: List[ParsedCam] = []
        for r in range(r_min, r_max + 1):
            row_base = r * h.grid_cols
            start_idx = self.cell_offsets[row_base + c_min]
            end_idx = self.cell_offsets[row_base + c_max + 1]
            for idx in range(start_idx, end_idx):
                cam = self.cams[idx]
                if haversine_m(lat, lon, cam.lat, cam.lon) <= radius_m:
                    hits.append(cam)
        return hits

    def traverse_zone_chain(self, zone_idx: int) -> List[ParsedCam]:
        """Follow ZoneRecord.first_cam_idx -> CamRecord.next_cam_idx chain."""
        zone = self.zones[zone_idx]
        chain: List[ParsedCam] = []
        idx = zone.first_cam_idx
        visited = set()
        while idx != TCDB_INVALID_CAM_IDX:
            if idx >= len(self.cams):
                raise ValueError(f"Zone {zone.zone_id} next_cam_idx {idx} out of bounds")
            if idx in visited:
                raise ValueError(f"Cycle detected in zone {zone.zone_id} cam chain at {idx}")
            visited.add(idx)
            cam = self.cams[idx]
            chain.append(cam)
            idx = cam.next_cam_idx
        return chain


def compute_auto_grid(
    cams: Sequence[PackedCamSpec],
    cell_size_e6: Optional[int] = None,
) -> Tuple[int, int, int, int, int]:
    """Compute (lat_min_e6, lon_min_e6, cell_size_e6, grid_rows, grid_cols) with 1-cell margin."""
    if not cams:
        cs = int(cell_size_e6) if cell_size_e6 is not None else GRID_CELL_SIZE_E6
        if cs <= 0:
            raise ValueError(f"cell_size_e6 must be > 0, got {cs}")
        return GRID_LAT_MIN_E6, GRID_LON_MIN_E6, cs, GRID_ROWS, GRID_COLS

    min_lat = min(c.lat_e6 for c in cams)
    max_lat = max(c.lat_e6 for c in cams)
    min_lon = min(c.lon_e6 for c in cams)
    max_lon = max(c.lon_e6 for c in cams)

    if cell_size_e6 is None:
        lat_span_deg = (max_lat - min_lat) / 1_000_000.0
        lon_span_deg = (max_lon - min_lon) / 1_000_000.0
        cs = 100_000 if (lat_span_deg > 12.0 or lon_span_deg > 12.0) else GRID_CELL_SIZE_E6
    else:
        cs = int(cell_size_e6)

    if cs <= 0:
        raise ValueError(f"cell_size_e6 must be > 0, got {cs}")

    r_lo = math.floor(min_lat / cs) - 1
    r_hi = math.floor(max_lat / cs) + 1
    c_lo = math.floor(min_lon / cs) - 1
    c_hi = math.floor(max_lon / cs) + 1

    grid_rows = (r_hi - r_lo) + 1
    grid_cols = (c_hi - c_lo) + 1
    if grid_rows <= 0 or grid_cols <= 0 or grid_rows > 65535 or grid_cols > 65535:
        raise ValueError(
            f"Auto-grid dimensions {grid_rows}x{grid_cols} exceed uint16 bounds (1..65535)"
        )
    return r_lo * cs, c_lo * cs, cs, grid_rows, grid_cols


def _cell_coords(
    lat_e6: int,
    lon_e6: int,
    lat_min_e6: int,
    lon_min_e6: int,
    cell_size_e6: int,
    grid_rows: int,
    grid_cols: int,
) -> Tuple[int, int, int]:
    row = (lat_e6 - lat_min_e6) // cell_size_e6
    col = (lon_e6 - lon_min_e6) // cell_size_e6
    if not (0 <= row < grid_rows and 0 <= col < grid_cols):
        raise ValueError(
            f"Coordinate ({lat_e6}, {lon_e6}) outside grid "
            f"[{lat_min_e6}, {lat_min_e6 + grid_rows * cell_size_e6}) x "
            f"[{lon_min_e6}, {lon_min_e6 + grid_cols * cell_size_e6})"
        )
    return row, col, row * grid_cols + col


def pack_tcdb(
    cams: Sequence[PackedCamSpec],
    zones: Sequence[PackedZoneSpec],
    build_timestamp_utc: int = 0,
    flags: int = 0,
    lat_min_e6: int = GRID_LAT_MIN_E6,
    lon_min_e6: int = GRID_LON_MIN_E6,
    cell_size_e6: int = GRID_CELL_SIZE_E6,
    grid_rows: int = GRID_ROWS,
    grid_cols: int = GRID_COLS,
) -> bytes:
    """Pack canonical camera and zone specs into deterministic TCDB v2 bytes."""
    total_cells = grid_rows * grid_cols

    # 1. Assign cell_id and sort cameras deterministically by cell_id
    indexed_cams: List[Tuple[int, Tuple[int, int, int, int, int, int, int], int, PackedCamSpec]] = []
    for orig_idx, cam in enumerate(cams):
        _, _, cell_id = _cell_coords(
            cam.lat_e6, cam.lon_e6, lat_min_e6, lon_min_e6, cell_size_e6, grid_rows, grid_cols
        )
        sort_key = (
            cell_id,
            cam.lat_e6,
            cam.lon_e6,
            cam.cam_type,
            cam.bearing_deg,
            cam.zone_idx,
            cam.gantry_seq,
        )
        indexed_cams.append((cell_id, sort_key, orig_idx, cam))

    indexed_cams.sort(key=lambda item: item[1])

    sorted_cams: List[PackedCamSpec] = [item[3] for item in indexed_cams]
    sorted_cell_ids: List[int] = [item[0] for item in indexed_cams]

    # 2. Build CSR cell_offsets
    cell_counts = [0] * total_cells
    for cid in sorted_cell_ids:
        cell_counts[cid] += 1

    cell_offsets = [0] * (total_cells + 1)
    acc = 0
    for c in range(total_cells):
        cell_offsets[c] = acc
        acc += cell_counts[c]
    cell_offsets[total_cells] = acc
    assert acc == len(sorted_cams)

    # 3. Map zone_idx -> sorted camera indices ordered by gantry_seq
    zone_members: Dict[int, List[Tuple[int, int]]] = {}
    for sorted_idx, cam in enumerate(sorted_cams):
        if cam.zone_idx != TCDB_INVALID_ZONE_IDX:
            zone_members.setdefault(cam.zone_idx, []).append((cam.gantry_seq, sorted_idx))

    next_cam_map: List[int] = [TCDB_INVALID_CAM_IDX] * len(sorted_cams)
    zone_first_cam: List[int] = [TCDB_INVALID_CAM_IDX] * len(zones)

    for z_idx, zone in enumerate(zones):
        members = sorted(zone_members.get(z_idx, []), key=lambda x: x[0])
        if len(members) != zone.gantry_count:
            raise ValueError(
                f"Zone {zone.zone_id} (idx={z_idx}) gantry_count={zone.gantry_count} "
                f"does not match linked cameras ({len(members)})"
            )
        if members:
            seqs = [m[0] for m in members]
            if seqs != list(range(len(members))):
                raise ValueError(f"Zone {zone.zone_id} gantry_seq not contiguous 0..N-1: {seqs}")
            zone_first_cam[z_idx] = members[0][1]
            for pos in range(len(members) - 1):
                cur_sorted_idx = members[pos][1]
                nxt_sorted_idx = members[pos + 1][1]
                next_cam_map[cur_sorted_idx] = nxt_sorted_idx

    # 4. Build string pool (offset 0 = empty NUL) and flatten ZonePathNodes
    strpool_buf = bytearray(b"\x00")
    str_offsets: Dict[str, int] = {"": 0}

    def intern_str(s: str) -> int:
        if s in str_offsets:
            return str_offsets[s]
        off = len(strpool_buf)
        str_offsets[s] = off
        strpool_buf.extend(s.encode("utf-8"))
        strpool_buf.append(0)
        return off

    all_path_nodes: List[ZonePathNodeSpec] = []
    zone_path_spans: List[Tuple[int, int]] = []
    for zone in zones:
        intern_str(zone.name)
        first = len(all_path_nodes)
        count = len(zone.path_nodes)
        all_path_nodes.extend(zone.path_nodes)
        zone_path_spans.append((first, count))

    while len(strpool_buf) % 4 != 0:
        strpool_buf.append(0)

    # 5. Pack sections
    grid_bytes = b"".join(CELL_OFFSET_STRUCT.pack(off) for off in cell_offsets)

    cam_chunks: List[bytes] = []
    for s_idx, cam in enumerate(sorted_cams):
        cam_chunks.append(
            CAM_STRUCT.pack(
                cam.lat_e6,
                cam.lon_e6,
                cam.road_ref_hash & 0xFFFFFFFF,
                next_cam_map[s_idx],
                cam.bearing_deg,
                cam.flags,
                cam.zone_idx,
                cam.link_dist_m,
                cam.cam_type,
                cam.speed_limit_mph,
                cam.bearing_tol_deg,
                cam.gantry_seq,
                cam.confidence,
                cam.authority_id,
                0,
            )
        )
    cam_bytes = b"".join(cam_chunks)

    zone_chunks: List[bytes] = []
    for z_idx, zone in enumerate(zones):
        p_first, p_count = zone_path_spans[z_idx]
        zone_chunks.append(
            ZONE_STRUCT.pack(
                zone.zone_id,
                zone.total_length_m,
                zone_first_cam[z_idx],
                intern_str(zone.name),
                zone.gantry_count,
                zone.zone_limit_mph,
                zone.authority_id,
                zone.flags,
                0,
                p_count,
                p_first,
                0,
            )
        )
    zone_bytes = b"".join(zone_chunks)

    path_bytes = b"".join(
        ZONE_PATH_STRUCT.pack(
            node.lat_e6,
            node.lon_e6,
            node.cum_dist_m,
            node.bearing_deg,
            node.speed_limit_mph,
            node.flags,
        )
        for node in all_path_nodes
    )

    strpool_bytes = bytes(strpool_buf)
    payload = grid_bytes + cam_bytes + zone_bytes + path_bytes + strpool_bytes

    off_grid = TCDB_HEADER_SIZE
    off_cams = off_grid + len(grid_bytes)
    off_zones = off_cams + len(cam_bytes)
    off_zone_paths = off_zones + len(zone_bytes)
    off_strpool = off_zone_paths + len(path_bytes)

    payload_sha256 = hashlib.sha256(payload).digest()

    header_bytes = HEADER_STRUCT.pack(
        TCDB_MAGIC,
        TCDB_FORMAT_VERSION,
        TCDB_HEADER_SIZE,
        int(build_timestamp_utc),
        TCDB_ENDIAN_MAGIC,
        grid_rows,
        grid_cols,
        0,
        len(sorted_cams),
        len(zones),
        len(all_path_nodes),
        len(strpool_bytes),
        lat_min_e6,
        lon_min_e6,
        cell_size_e6,
        flags,
        off_grid,
        off_cams,
        off_zones,
        off_zone_paths,
        off_strpool,
        b"\x00" * 20,
        payload_sha256,
    )
    return header_bytes + payload


def read_and_verify_tcdb(data: bytes) -> ParsedTcdb:
    """Parse and strictly verify a TCDB v2 binary image."""
    if len(data) < TCDB_HEADER_SIZE:
        raise ValueError(f"TCDB truncated: {len(data)} < {TCDB_HEADER_SIZE}")

    fields = HEADER_STRUCT.unpack_from(data, 0)
    header = ParsedHeader(*fields)

    if header.magic != TCDB_MAGIC:
        raise ValueError(f"Bad magic: {header.magic!r}")
    if header.format_version != TCDB_FORMAT_VERSION:
        raise ValueError(f"Unsupported format_version: {header.format_version}")
    if header.header_size != TCDB_HEADER_SIZE:
        raise ValueError(f"Unexpected header_size: {header.header_size}")
    if header.endian_magic != TCDB_ENDIAN_MAGIC:
        raise ValueError(f"Bad endian_magic: 0x{header.endian_magic:04x}")
    if header.grid_rows == 0 or header.grid_cols == 0 or header.cell_size_e6 <= 0:
        raise ValueError(
            f"Invalid grid geometry: rows={header.grid_rows}, cols={header.grid_cols}, "
            f"cell_size_e6={header.cell_size_e6}"
        )

    actual_sha = hashlib.sha256(data[TCDB_HEADER_SIZE:]).digest()
    if actual_sha != header.payload_sha256:
        raise ValueError(
            f"Payload SHA-256 mismatch: expected {header.payload_sha256.hex()}, "
            f"got {actual_sha.hex()}"
        )

    expected_grid_len = (header.grid_rows * header.grid_cols + 1) * 4
    expected_cams_len = header.cam_count * CAM_STRUCT.size
    expected_zones_len = header.zone_count * ZONE_STRUCT.size
    expected_paths_len = header.zone_path_count * ZONE_PATH_STRUCT.size

    if header.off_grid != TCDB_HEADER_SIZE:
        raise ValueError(f"Invalid off_grid: {header.off_grid}")
    if header.off_cams != header.off_grid + expected_grid_len:
        raise ValueError("off_cams does not match CSR grid size")
    if header.off_zones != header.off_cams + expected_cams_len:
        raise ValueError("off_zones does not match cam_count")
    if header.off_zone_paths != header.off_zones + expected_zones_len:
        raise ValueError("off_zone_paths does not match zone_count")
    if header.off_strpool != header.off_zone_paths + expected_paths_len:
        raise ValueError("off_strpool does not match zone_path_count")
    if header.strpool_size < 1 or (header.strpool_size % 4) != 0:
        raise ValueError(f"Invalid strpool_size: {header.strpool_size}")
    if header.off_strpool + header.strpool_size != len(data):
        raise ValueError("File length mismatch with off_strpool + strpool_size")

    for off_name, off_val in (
        ("off_grid", header.off_grid),
        ("off_cams", header.off_cams),
        ("off_zones", header.off_zones),
        ("off_zone_paths", header.off_zone_paths),
        ("off_strpool", header.off_strpool),
    ):
        if off_val % 4 != 0:
            raise ValueError(f"{off_name} ({off_val}) not 4-byte aligned")

    num_offsets = header.grid_rows * header.grid_cols + 1
    cell_offsets = [
        CELL_OFFSET_STRUCT.unpack_from(data, header.off_grid + i * 4)[0]
        for i in range(num_offsets)
    ]
    if cell_offsets[0] != 0:
        raise ValueError(f"CSR cell_offsets[0] != 0: {cell_offsets[0]}")
    if cell_offsets[-1] != header.cam_count:
        raise ValueError(f"CSR cell_offsets[-1] ({cell_offsets[-1]}) != cam_count ({header.cam_count})")
    for i in range(len(cell_offsets) - 1):
        if cell_offsets[i] > cell_offsets[i + 1]:
            raise ValueError(f"CSR non-monotonic at cell {i}: {cell_offsets[i]} > {cell_offsets[i+1]}")

    cams: List[ParsedCam] = []
    for i in range(header.cam_count):
        vals = CAM_STRUCT.unpack_from(data, header.off_cams + i * CAM_STRUCT.size)
        cam = ParsedCam(i, *vals)
        if cam.cam_type > CAM_AVERAGE_SPEED_ZONE:
            raise ValueError(f"Cam {i} has unsupported cam_type={cam.cam_type}")
        cams.append(cam)

    # Verify every camera lies in its CSR bucket
    for cell_id in range(header.grid_rows * header.grid_cols):
        lo = cell_offsets[cell_id]
        hi = cell_offsets[cell_id + 1]
        for idx in range(lo, hi):
            cam = cams[idx]
            _, _, actual_cid = _cell_coords(
                cam.lat_e6,
                cam.lon_e6,
                header.lat_min_e6,
                header.lon_min_e6,
                header.cell_size_e6,
                header.grid_rows,
                header.grid_cols,
            )
            if actual_cid != cell_id:
                raise ValueError(f"Cam {idx} in CSR cell {cell_id} actually maps to {actual_cid}")

    strpool = data[header.off_strpool : header.off_strpool + header.strpool_size]
    if strpool[0] != 0:
        raise ValueError("String pool byte 0 must be NUL")

    def read_str(off: int) -> str:
        if off >= len(strpool):
            raise ValueError(f"String offset {off} out of strpool bounds {len(strpool)}")
        end = strpool.find(b"\x00", off)
        if end < 0:
            raise ValueError(f"Unterminated string at {off}")
        return strpool[off:end].decode("utf-8")

    zones: List[ParsedZone] = []
    for i in range(header.zone_count):
        zvals = ZONE_STRUCT.unpack_from(data, header.off_zones + i * ZONE_STRUCT.size)
        z_name = read_str(zvals[3])
        zones.append(
            ParsedZone(
                index=i,
                zone_id=zvals[0],
                total_length_m=zvals[1],
                first_cam_idx=zvals[2],
                name_offset=zvals[3],
                name=z_name,
                gantry_count=zvals[4],
                zone_limit_mph=zvals[5],
                authority_id=zvals[6],
                flags=zvals[7],
                reserved0=zvals[8],
                path_count=zvals[9],
                path_first=zvals[10],
                reserved1=zvals[11],
            )
        )

    zone_paths: List[ParsedZonePathNode] = []
    for i in range(header.zone_path_count):
        pvals = ZONE_PATH_STRUCT.unpack_from(data, header.off_zone_paths + i * ZONE_PATH_STRUCT.size)
        zone_paths.append(ParsedZonePathNode(*pvals))

    parsed = ParsedTcdb(
        header=header,
        cell_offsets=cell_offsets,
        cams=cams,
        zones=zones,
        zone_paths=zone_paths,
        strpool=strpool,
    )

    # Verify zone linked chains and path spans
    for z_idx, zone in enumerate(zones):
        chain = parsed.traverse_zone_chain(z_idx)
        if len(chain) != zone.gantry_count:
            raise ValueError(
                f"Zone {zone.zone_id} chain len {len(chain)} != gantry_count {zone.gantry_count}"
            )
        for seq, cam in enumerate(chain):
            if cam.zone_idx != z_idx:
                raise ValueError(f"Cam {cam.index} zone_idx {cam.zone_idx} != {z_idx}")
            if cam.gantry_seq != seq:
                raise ValueError(f"Cam {cam.index} gantry_seq {cam.gantry_seq} != {seq}")
        if zone.path_first + zone.path_count > header.zone_path_count:
            raise ValueError(f"Zone {zone.zone_id} path span exceeds zone_path_count")
        prev_cum = 0
        for p_off in range(zone.path_count):
            node = zone_paths[zone.path_first + p_off]
            if node.cum_dist_m < prev_cum:
                raise ValueError(f"Zone {zone.zone_id} path cum_dist_m non-monotonic")
            prev_cum = node.cum_dist_m

    return parsed
