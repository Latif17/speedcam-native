"""Tests for offline TCDB v2 builder, QA validator, overrides, and A13 ground truth."""

from __future__ import annotations

import hashlib
import importlib
import json
from pathlib import Path
import struct
import subprocess
import sys

import pytest

# Clean package imports via pyproject.toml pythonpath=["."] (zero sys.path hacks)
fmt = importlib.import_module("tools.speedcam-native.tcdb_format")
ing = importlib.import_module("tools.speedcam-native.ingest_osm")
srcs = importlib.import_module("tools.speedcam-native.ingest_sources")
ovr = importlib.import_module("tools.speedcam-native.overrides")
qa = importlib.import_module("tools.speedcam-native.qa_validator")
builder = importlib.import_module("tools.speedcam-native.build_tcdb")

REPO_ROOT = Path(__file__).resolve().parents[3]
DATA_DIR = REPO_ROOT / "plugins" / "speedcam-native" / "data"
SEED_PATH = DATA_DIR / "sources" / "a13_corridor_baseline.json"
_TFL_API_CANDIDATES = (
    REPO_ROOT / "supporting" / "speedcam" / "SpeedCam,RedLightCam,RedLightAndSpeedCam.json",
    REPO_ROOT / "supporting" / "SpeedCam,RedLightCam,RedLightAndSpeedCam.json",
)
TFL_API_PATH = next((p for p in _TFL_API_CANDIDATES if p.is_file()), _TFL_API_CANDIDATES[0])
OVERRIDES_PATH = DATA_DIR / "overrides" / "uk_cameras_overrides.json"
UK_TCDB_PATH = DATA_DIR / "uk.tcdb"
UK_TCDB_SHA_PATH = DATA_DIR / "uk.tcdb.sha256"


# ---------------------------------------------------------------------------
# Mandatory A13 WB regression assertion helpers
# ---------------------------------------------------------------------------

def assert_m25_j30_wb(parsed: fmt.ParsedTcdb) -> None:
    """M25 J30 WB (51.4943, 0.2602) is Essex 50 mph AVERAGE_SPEED_ENTRY, distinct from TfL."""
    hits = parsed.query_radius(51.4943, 0.2602, 50.0)
    assert len(hits) == 1
    cam = hits[0]
    assert cam.cam_type == fmt.CAM_AVERAGE_SPEED_ENTRY
    assert cam.authority_id == fmt.AUTH_ESSEX
    assert cam.speed_limit_mph == 50
    assert fmt.angular_diff_deg(cam.bearing_deg, 251.0) <= 5.0
    assert cam.flags & fmt.FLAG_OVERRIDE_APPLIED
    assert not (cam.flags & fmt.FLAG_UNVERIFIED)
    assert cam.zone_idx != fmt.TCDB_INVALID_ZONE_IDX

    essex_zone = parsed.zones[cam.zone_idx]
    assert essex_zone.authority_id == fmt.AUTH_ESSEX
    assert essex_zone.zone_limit_mph == 50
    assert essex_zone.zone_id == 1001

    tfl_wb_zones = [z for z in parsed.zones if z.authority_id == fmt.AUTH_TFL and "WB" in z.name]
    assert tfl_wb_zones
    for tz in tfl_wb_zones:
        assert tz.zone_id != essex_zone.zone_id

    # Exit gantry near A1306 Wennington must be marked UNVERIFIED (0x80)
    chain = parsed.traverse_zone_chain(cam.zone_idx)
    assert len(chain) == 2
    assert chain[-1].cam_type == fmt.CAM_AVERAGE_SPEED_EXIT
    assert chain[-1].flags & fmt.FLAG_UNVERIFIED


def assert_no_phantom_aveley_wb(parsed: fmt.ParsedTcdb) -> None:
    """Phantom WB camera west of M25 J30 (51.4912, 0.2455) must be tombstoned."""
    hits = parsed.query_radius(51.4912, 0.2455, 100.0)
    wb_hits = [
        c for c in hits
        if c.bearing_deg != fmt.TCDB_BIDIR_BEARING and fmt.angular_diff_deg(c.bearing_deg, 251.0) <= 45.0
    ]
    assert wb_hits == []


def assert_lodge_ave_flyover_30mph(parsed: fmt.ParsedTcdb) -> None:
    """Lodge Ave Flyover (51.5327,0.1153 -> 51.5311,0.0993) must be 30 mph on cams and path nodes."""
    tfl_wb = next(z for z in parsed.zones if z.zone_id == 2001)
    nodes = parsed.zone_paths[tfl_wb.path_first : tfl_wb.path_first + tfl_wb.path_count]
    flyover_nodes = [
        n for n in nodes
        if 0.0993 < n.lon < 0.1153 and 51.5305 <= n.lat <= 51.5335
    ]
    assert len(flyover_nodes) >= 10
    for n in flyover_nodes:
        assert n.speed_limit_mph == 30, f"Expected 30 mph on Lodge Ave Flyover node, got {n.speed_limit_mph}"

    # Any camera inside the flyover span must also be 30 mph (never 40)
    flyover_cams = [
        c for c in parsed.traverse_zone_chain(tfl_wb.index)
        if 0.0993 <= c.lon <= 0.1153
    ]
    assert len(flyover_cams) >= 1
    for c in flyover_cams:
        assert c.speed_limit_mph == 30
        assert c.flags & fmt.FLAG_OVERRIDE_APPLIED


def assert_a13_wb_corridor_coverage(parsed: fmt.ParsedTcdb) -> None:
    """Verify TfL A13 WB sites, unverified tags, zero EB bleed, zero JamCam, zero Marsh Way gap SPECS."""
    tfl_wb = next(z for z in parsed.zones if z.zone_id == 2001)
    assert tfl_wb.authority_id == fmt.AUTH_TFL
    wb_chain = parsed.traverse_zone_chain(tfl_wb.index)
    assert len(wb_chain) == 13  # 12 Dec 2019 WB sites + 1 Lodge Ave placeholder checkpoint

    # Exact OSGB36->WGS84 WB sites (W12..W24) must be present and NOT UNVERIFIED
    exact_wb_sites = [
        (51.52595, 0.07625),  # W12
        (51.52415, 0.07083),  # W13
        (51.52081, 0.06154),  # W14
        (51.51937, 0.05596),  # W15
        (51.51738, 0.03515),  # W18
        (51.51684, 0.02843),  # W19
        (51.51668, 0.01538),  # W24
    ]
    for lat, lon in exact_wb_sites:
        hits = [c for c in parsed.query_radius(lat, lon, 10.0) if c.zone_idx == tfl_wb.index]
        assert len(hits) == 1, f"Missing exact TfL WB site ({lat}, {lon})"
        assert not (hits[0].flags & fmt.FLAG_UNVERIFIED)
        assert hits[0].flags & fmt.FLAG_HIGH_CONFIDENCE

    # Approximated 16/739526..29 & 16/739534 WB rows must carry FLAG_UNVERIFIED (0x80)
    approx_wb_sites = [
        (51.5285, 0.1655),  # 16/739526 Kent Ave
        (51.5297, 0.1555),  # 16/739527 Pooles Ln off-slip
        (51.5310, 0.1450),  # 16/739528 Morrison Rd on-slip
        (51.5322, 0.1325),  # 16/739529 Scrattons Terr
        (51.5328, 0.1200),  # 16/739534 W5A
    ]
    for lat, lon in approx_wb_sites:
        hits = [c for c in parsed.query_radius(lat, lon, 15.0) if c.zone_idx == tfl_wb.index]
        assert len(hits) == 1, f"Missing approx TfL WB site ({lat}, {lon})"
        assert hits[0].flags & fmt.FLAG_UNVERIFIED

    # Zero EB bleed: E13 (51.52653, 0.07622) and 16/739514..16, 19, 23, 25 are in UK_TFL_A13_EB with EB bearings
    tfl_eb = next(z for z in parsed.zones if z.zone_id == 2002)
    eb_chain = parsed.traverse_zone_chain(tfl_eb.index)
    assert len(eb_chain) == 7
    e13_hits = parsed.query_radius(51.52653, 0.07622, 10.0)
    assert len(e13_hits) == 1
    assert e13_hits[0].zone_idx == tfl_eb.index
    assert not (e13_hits[0].flags & fmt.FLAG_UNVERIFIED)
    for eb_cam in eb_chain:
        assert eb_cam.zone_idx != tfl_wb.index
        assert fmt.angular_diff_deg(eb_cam.bearing_deg, 85.0) <= 30.0
        assert fmt.angular_diff_deg(eb_cam.bearing_deg, 260.0) > 120.0

    # Zero Beckton Roundabout JamCam CCTV (51.52578, 0.07349)
    jamcam_hits = parsed.query_radius(51.52578, 0.07349, 100.0)
    assert jamcam_hits == []

    # Zero Marsh Way - Wennington SPECS bridge (lon 0.175 .. 0.215)
    a13_hash = fmt.fnv1a_32("A13")
    for cam in parsed.cams:
        is_specs = cam.cam_type in (
            fmt.CAM_AVERAGE_SPEED_ENTRY,
            fmt.CAM_AVERAGE_SPEED_CHECKPOINT,
            fmt.CAM_AVERAGE_SPEED_EXIT,
        )
        if is_specs or cam.road_ref_hash == a13_hash:
            assert not (0.175 <= cam.lon <= 0.215 and 51.498 <= cam.lat <= 51.527)


# ---------------------------------------------------------------------------
# Binary Contract & Offset Verification
# ---------------------------------------------------------------------------

def test_binary_struct_sizes_and_offsets() -> None:
    assert fmt.HEADER_STRUCT.size == 128
    assert fmt.CAM_STRUCT.size == 32
    assert fmt.ZONE_STRUCT.size == 32
    assert fmt.ZONE_PATH_STRUCT.size == 16

    # Check exact field offsets by packing sentinel values
    hdr = fmt.HEADER_STRUCT.pack(
        b"TCDB", 2, 128, 0x1122334455667788,
        0x1234, 223, 200, 0,
        10, 2, 50, 16,
        49800000, -8200000, 50000, 0,
        128, 178532, 178852, 178916, 179716,
        b"\x00" * 20, b"\xAA" * 32,
    )
    assert len(hdr) == 128
    assert hdr[0x00:0x04] == b"TCDB"
    assert struct.unpack_from("<H", hdr, 0x04)[0] == 2
    assert struct.unpack_from("<H", hdr, 0x06)[0] == 128
    assert struct.unpack_from("<Q", hdr, 0x08)[0] == 0x1122334455667788
    assert struct.unpack_from("<H", hdr, 0x10)[0] == 0x1234
    assert hdr[0x60:0x80] == b"\xAA" * 32

    # Check ZoneRecord offsets: path_count at 0x16, path_first at 0x18
    z_bytes = fmt.ZONE_STRUCT.pack(
        0x01020304, 1234, 5, 16,
        3, 50, 2, 1, 0,
        0xABCD, 0x12345678, 0,
    )
    assert len(z_bytes) == 32
    assert struct.unpack_from("<H", z_bytes, 0x16)[0] == 0xABCD
    assert struct.unpack_from("<I", z_bytes, 0x18)[0] == 0x12345678


def test_deterministic_rebuild_byte_identical(tmp_path: Path) -> None:
    out1 = tmp_path / "a.tcdb"
    out2 = tmp_path / "b.tcdb"
    r1 = builder.build_database(
        input_path=SEED_PATH,
        overrides_path=OVERRIDES_PATH,
        output_path=out1,
        timestamp_utc=1733695500,
    )
    r2 = builder.build_database(
        input_path=SEED_PATH,
        overrides_path=OVERRIDES_PATH,
        output_path=out2,
        timestamp_utc=1733695500,
    )
    assert out1.read_bytes() == out2.read_bytes()
    assert r1["file_sha256"] == r2["file_sha256"]
    assert r1["payload_sha256"] == r2["payload_sha256"]


# ---------------------------------------------------------------------------
# Live Committed Artifact Verification & A13 Ground Truth
# ---------------------------------------------------------------------------

def test_generated_uk_tcdb_integrity_and_a13_ground_truth(tmp_path: Path) -> None:
    assert UK_TCDB_PATH.exists(), "Run build_tcdb.py to generate plugins/speedcam-native/data/uk.tcdb"
    assert UK_TCDB_SHA_PATH.exists()

    blob = UK_TCDB_PATH.read_bytes()
    expected_sha = UK_TCDB_SHA_PATH.read_text(encoding="utf-8").strip().split()[0]
    assert hashlib.sha256(blob).hexdigest() == expected_sha

    assert len(blob) < 1_000_000
    parsed = fmt.read_and_verify_tcdb(blob)
    assert parsed.header.cam_count == 8378
    assert parsed.header.zone_count == 237
    assert parsed.header.grid_rows == 223
    assert parsed.header.grid_cols == 200
    assert parsed.header.cell_size_e6 == 50_000

    # Verify post-sort linked chains and entry bearing alignment for all zones
    valid_uk_limits = {0, 20, 30, 40, 50, 60, 70}
    for cam in parsed.cams:
        assert cam.speed_limit_mph in valid_uk_limits, f"Invalid UK limit {cam.speed_limit_mph} on {cam}"
    for z_idx, zone in enumerate(parsed.zones):
        chain = parsed.traverse_zone_chain(z_idx)
        assert len(chain) == zone.gantry_count
        assert chain[-1].next_cam_idx == fmt.TCDB_INVALID_CAM_IDX
        paths = parsed.zone_paths[zone.path_first : zone.path_first + zone.path_count]
        tang = fmt.initial_bearing_deg(
            paths[0].lat_e6 / 1e6, paths[0].lon_e6 / 1e6, paths[1].lat_e6 / 1e6, paths[1].lon_e6 / 1e6
        )
        assert fmt.angular_diff_deg(chain[0].bearing_deg, tang) <= 35.0

    # Mandatory A13 WB assertions
    assert_m25_j30_wb(parsed)
    assert_no_phantom_aveley_wb(parsed)
    assert_lodge_ave_flyover_30mph(parsed)
    assert_a13_wb_corridor_coverage(parsed)

    # UK-only high-accuracy coverage checks (excludes EU Paris/Berlin & CCTV/ALPR/uncorroborated MapAtlas ghosts)
    non_zone_cams = [c for c in parsed.cams if c.zone_idx == fmt.TCDB_INVALID_ZONE_IDX]
    assert len(non_zone_cams) == 7643
    assert sum(1 for c in non_zone_cams if c.cam_type == fmt.CAM_FIXED) == 5235
    assert sum(1 for c in non_zone_cams if c.cam_type == fmt.CAM_RED_LIGHT) == 491
    assert sum(1 for c in non_zone_cams if c.cam_type == fmt.CAM_RED_LIGHT_SPEED) == 259
    assert sum(1 for c in non_zone_cams if c.cam_type == fmt.CAM_VARIABLE) == 761
    assert sum(1 for c in non_zone_cams if c.cam_type == fmt.CAM_MOBILE_SPEED) == 756
    assert sum(1 for c in non_zone_cams if c.cam_type == fmt.CAM_AVERAGE_SPEED_ZONE) == 141

    # M60 smart-motorway VARIABLE & linked SPECS zones preserved
    m60_cams = [
        c
        for c in parsed.cams
        if 53.39 <= (c.lat_e6 / 1e6) <= 53.57 and -2.42 <= (c.lon_e6 / 1e6) <= -2.08
    ]
    assert sum(1 for c in m60_cams if c.cam_type == fmt.CAM_VARIABLE) >= 14
    assert sum(1 for c in m60_cams if c.zone_idx != fmt.TCDB_INVALID_ZONE_IDX) >= 3
    assert parsed.query_radius(48.8566, 2.3522, 5000.0) == []
    assert parsed.query_radius(52.5200, 13.4050, 5000.0) == []
    # Confirmed London CCTV/ALPR/ULEZ false positives must remain excluded
    for fp_lat, fp_lon in [
        (51.48277, -0.50165),   # National Highways panning traffic CCTV
        (51.48587, -0.31942),   # London LEZ ALPR gantry
        (51.45364, -0.01624),   # Uncorroborated MapAtlas CCTV node
        (51.52578, 0.07349),    # Beckton JamCam
    ]:
        assert parsed.query_radius(fp_lat, fp_lon, 35.0) == [], f"CCTV/ALPR leaked at ({fp_lat}, {fp_lon})"

    # Verify legacy A13 LscpCams SpeedCams (171..173, 179..183) were tombstoned (no bogus FIXED alerts)
    for lat, lon in [
        (51.5289, 0.086166),   # LscpCams_171
        (51.5325, 0.118242),   # LscpCams_172
        (51.5314, 0.130676),   # LscpCams_173
        (51.5168, 0.015347),   # LscpCams_179
        (51.5185, 0.037807),   # LscpCams_180
        (51.5200, 0.048125),   # LscpCams_181
        (51.5215, 0.062071),   # LscpCams_182
        (51.5268, 0.077621),   # LscpCams_183
    ]:
        fixed_hits = [
            c for c in parsed.query_radius(lat, lon, 25.0)
            if c.cam_type == fmt.CAM_FIXED
        ]
        assert fixed_hits == [], f"Legacy A13 FIXED camera leaked at ({lat}, {lon})"

    # Cross-check with real C tcdb_inspect tool if core sources are present
    core_dir = REPO_ROOT / "plugins" / "speedcam-native" / "core"
    if (core_dir / "tcdb_inspect.c").exists():
        bin_path = tmp_path / "tcdb_inspect"
        res = subprocess.run(
            [
                "cc", "-std=c11", "-O2", "-I", str(core_dir),
                str(core_dir / "tcdb_inspect.c"),
                str(core_dir / "tcdb_reader.c"),
                str(core_dir / "sha256.c"),
                "-lm", "-o", str(bin_path),
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        assert res.returncode == 0
        run = subprocess.run(
            [str(bin_path), str(UK_TCDB_PATH)],
            capture_output=True,
            text=True,
            check=True,
        )
        assert "cams=8378" in run.stdout
        assert "zones=237" in run.stdout
        assert "AVERAGE_SPEED_ZONE=141" in run.stdout


def test_cli_invocation_roundtrip(tmp_path: Path) -> None:
    out1 = tmp_path / "cli1.tcdb"
    out2 = tmp_path / "cli2.tcdb"
    rep = tmp_path / "cli_report.json"
    for out in (out1, out2):
        proc = subprocess.run(
            [
                sys.executable,
                str(REPO_ROOT / "tools" / "speedcam-native" / "build_tcdb.py"),
                "--input", str(SEED_PATH),
                "--tfl-api", str(TFL_API_PATH),
                "--overrides", str(OVERRIDES_PATH),
                "--output", str(out),
                "--timestamp", "1733695500",
                "--report", str(rep),
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        assert "[TCDB BUILD OK]" in proc.stdout
    assert out1.read_bytes() == out2.read_bytes()
    parsed = fmt.read_and_verify_tcdb(out1.read_bytes())
    assert parsed.header.cam_count == 791
    assert parsed.header.cell_size_e6 == fmt.GRID_CELL_SIZE_E6
    rep_json = json.loads(rep.read_text(encoding="utf-8"))
    assert rep_json["cam_count"] == 791
    assert rep_json["qa"]["unverified_camera_count"] == 782


# ---------------------------------------------------------------------------
# Negative Tests for ALL QA Rules & Binary Corruption
# ---------------------------------------------------------------------------

def _make_way(
    way_id: str = "w1",
    coords: list[tuple[float, float]] | None = None,
    oneway: bool = True,
    maxspeed_mph: int = 50,
) -> ing.RoadWay:
    return ing.RoadWay(
        way_id=way_id,
        ref="A13",
        name="Test Road",
        oneway=oneway,
        maxspeed_mph=maxspeed_mph,
        coords=coords or [(51.5000, 0.1000), (51.5000, 0.0800)],
        dual_carriageway=oneway,
    )


def _make_cam(
    source_id: str = "c1",
    lat: float = 51.5000,
    lon: float = 0.0900,
    bearing_deg: int | None = 270,
    cam_type: int = fmt.CAM_FIXED,
    speed_limit_mph: int = 50,
    flags: int = fmt.FLAG_DUAL_CARRIAGEWAY,
    authority_id: int = fmt.AUTH_TFL,
    zone_key: str | None = None,
    gantry_seq: int | None = None,
    link_dist_m: int | None = None,
) -> ing.RawCamera:
    return ing.RawCamera(
        source_id=source_id,
        source="test",
        lat=lat,
        lon=lon,
        bearing_deg=bearing_deg,
        bearing_tol_deg=35,
        cam_type=cam_type,
        speed_limit_mph=speed_limit_mph,
        road_ref="A13",
        zone_key=zone_key,
        gantry_seq=gantry_seq,
        authority_id=authority_id,
        flags=flags,
        link_dist_m=link_dist_m,
    )


def test_qa_rejects_unsnapped_camera_over_15m() -> None:
    ds = ing.IngestDataset(
        ways=[_make_way()],
        cameras=[_make_cam(lat=51.5003, lon=0.0900)],  # ~33 m north
    )
    with pytest.raises(qa.QAValidationError, match="Rule 1"):
        qa.validate_and_prepare(ds)

    # Explicit ADD override bypasses 15 m snap requirement
    ds.cameras[0].add_override = True
    ds.cameras[0].flags |= fmt.FLAG_OVERRIDE_APPLIED
    prep = qa.validate_and_prepare(ds)
    assert len(prep.packed_cams) == 1


def test_qa_rejects_bidirectional_on_oneway_and_bad_bearing() -> None:
    ds_bidir = ing.IngestDataset(
        ways=[_make_way(oneway=True)],
        cameras=[_make_cam(bearing_deg=fmt.TCDB_BIDIR_BEARING, flags=fmt.FLAG_BIDIRECTIONAL)],
    )
    with pytest.raises(qa.QAValidationError, match="Rule 2"):
        qa.validate_and_prepare(ds_bidir)

    # Bearing > 20 deg off tangent (way is 270 deg, camera is 235 deg -> 35 deg off)
    ds_bad_brg = ing.IngestDataset(
        ways=[_make_way(oneway=True)],
        cameras=[_make_cam(bearing_deg=235)],
    )
    with pytest.raises(qa.QAValidationError, match="Rule 2"):
        qa.validate_and_prepare(ds_bad_brg)


def test_qa_rejects_undirected_node_within_60m_of_opposite_oneway() -> None:
    wb_way = _make_way("wb", [(51.5000, 0.1000), (51.5000, 0.0800)], oneway=True)
    eb_way = _make_way("eb", [(51.5003, 0.0800), (51.5003, 0.1000)], oneway=True)
    local_way = _make_way("loc", [(51.50015, 0.1000), (51.50015, 0.0800)], oneway=False)
    ds = ing.IngestDataset(
        ways=[wb_way, eb_way, local_way],
        cameras=[_make_cam(lat=51.50015, lon=0.0900, bearing_deg=None, flags=0)],
    )
    with pytest.raises(qa.QAValidationError, match="Rule 2"):
        qa.validate_and_prepare(ds)


def test_osm_180_direction_disambiguation_against_oneway() -> None:
    overpass = {
        "elements": [
            {
                "type": "way",
                "id": 100,
                "tags": {"highway": "trunk", "ref": "A13", "oneway": "yes", "maxspeed": "50 mph"},
                "geometry": [{"lat": 51.5000, "lon": 0.1000}, {"lat": 51.5000, "lon": 0.0800}],
            },
            {
                "type": "node",
                "id": 200,
                "lat": 51.5000,
                "lon": 0.0900,
                "tags": {"highway": "speed_camera", "direction": "90"},  # Camera faces oncoming WB traffic (east=90)
            },
        ]
    }
    ds = ing.parse_osm_overpass(overpass)
    assert len(ds.cameras) == 1
    assert ds.cameras[0].bearing_deg == 270
    assert ds.cameras[0].disambiguated_180 is True
    assert len(ds.flipped_180_osm_directions) == 1
    prep = qa.validate_and_prepare(ds)
    assert prep.packed_cams[0].bearing_deg == 270


def test_qa_rejects_specs_topology_errors() -> None:
    # 1. Cross-authority Essex + TfL merge rejected
    z = ing.RawZone(
        zone_key="Z_MIX",
        zone_id=99,
        name="Mixed Zone",
        authority_id=fmt.AUTH_TFL,
        zone_limit_mph=40,
    )
    c0 = _make_cam("g0", 51.5000, 0.0900, 270, fmt.CAM_AVERAGE_SPEED_ENTRY, 40, authority_id=fmt.AUTH_TFL, zone_key="Z_MIX", gantry_seq=0)
    c1 = _make_cam("g1", 51.5000, 0.0800, 270, fmt.CAM_AVERAGE_SPEED_EXIT, 40, authority_id=fmt.AUTH_ESSEX, zone_key="Z_MIX", gantry_seq=1)
    with pytest.raises(qa.QAValidationError, match="cross-authority"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))

    # 2. Non-contiguous gantry_seq rejected
    c1.authority_id = fmt.AUTH_TFL
    c1.gantry_seq = 2
    with pytest.raises(qa.QAValidationError, match="non-contiguous"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))

    # 3. link_dist_m < 150, > 15000, > 65535 rejected
    c1.gantry_seq = 1
    c1.link_dist_m = 100
    with pytest.raises(qa.QAValidationError, match="outside \\[150, 15000\\]"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))

    c1.link_dist_m = 15500
    with pytest.raises(qa.QAValidationError, match="outside \\[150, 15000\\]"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))

    c1.link_dist_m = 70000
    with pytest.raises(qa.QAValidationError, match="> 65535"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))

    # 4. link_dist_m < 0.98 * haversine rejected (0.0900->0.0800 at 51.5N is ~693 m)
    c1.link_dist_m = 500
    with pytest.raises(qa.QAValidationError, match="0.98 \\* haversine"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))


def test_qa_rejects_stale_speed_and_zero_non_variable() -> None:
    ds_zero = ing.IngestDataset(cameras=[_make_cam(speed_limit_mph=0, cam_type=fmt.CAM_FIXED)])
    with pytest.raises(qa.QAValidationError, match="speed_limit_mph == 0"):
        qa.validate_and_prepare(ds_zero)

    ds_stale = ing.IngestDataset(
        ways=[_make_way(maxspeed_mph=30)],
        cameras=[_make_cam(speed_limit_mph=40)],
    )
    with pytest.raises(qa.QAValidationError, match="without PATCH override"):
        qa.validate_and_prepare(ds_stale)

    # Non-speed PATCH (FLAG_OVERRIDE_APPLIED without way_maxspeed_override) must still be rejected
    ds_stale.cameras[0].flags |= fmt.FLAG_OVERRIDE_APPLIED
    with pytest.raises(qa.QAValidationError, match="without PATCH override"):
        qa.validate_and_prepare(ds_stale)

    # Explicit speed PATCH (way_maxspeed_override=True) is allowed
    ds_stale.cameras[0].way_maxspeed_override = True
    prep = qa.validate_and_prepare(ds_stale)
    assert prep.packed_cams[0].speed_limit_mph == 40


def test_qa_rejects_specs_bearing_reversal_and_checks_tfl_csv() -> None:
    z = ing.RawZone(
        zone_key="Z_BRG",
        zone_id=101,
        name="Bearing Jump Zone",
        authority_id=fmt.AUTH_TFL,
        zone_limit_mph=40,
    )
    c0 = _make_cam("g0", 51.5000, 0.0900, 270, fmt.CAM_AVERAGE_SPEED_ENTRY, 40, zone_key="Z_BRG", gantry_seq=0)
    c1 = _make_cam("g1", 51.5000, 0.0800, 140, fmt.CAM_AVERAGE_SPEED_EXIT, 40, zone_key="Z_BRG", gantry_seq=1)
    with pytest.raises(qa.QAValidationError, match="bearing jump"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[c0, c1], zones=[z]))

    csv_text = (
        "site_id,easting,northing,bearing,speed_limit,cam_type,provenance,location\n"
        "17/739537,544099,182818,250,40,AVERAGE_SPEED_CHECKPOINT,verified,W12\n"
        "cam_decoy,543900,182800,250,40,FIXED,verified,TfL JamCam Beckton\n"
    )
    ds_csv = ing.parse_tfl_csv(csv_text)
    assert len(ds_csv.cameras) == 1
    assert abs(ds_csv.cameras[0].lat - 51.52595) < 0.001
    assert abs(ds_csv.cameras[0].lon - 0.07625) < 0.001
    assert len(ds_csv.rejected_cctv) == 1


def test_qa_duplicate_clustering_precedence() -> None:
    c_fixed = _make_cam("osm_fixed", 51.5000, 0.0900, 270, fmt.CAM_FIXED, 50)
    c_rls = _make_cam("tfl_rls", 51.50005, 0.0901, 272, fmt.CAM_RED_LIGHT_SPEED, 50)
    prep = qa.validate_and_prepare(ing.IngestDataset(cameras=[c_fixed, c_rls]))
    assert len(prep.packed_cams) == 1
    assert prep.packed_cams[0].cam_type == fmt.CAM_RED_LIGHT_SPEED
    assert prep.qa_report["deduplicated_count"] == 1


def test_qa_and_ingest_reject_jamcam_cctv() -> None:
    overpass = {
        "elements": [
            {
                "type": "node",
                "id": 999,
                "lat": 51.52578,
                "lon": 0.07349,
                "tags": {"man_made": "surveillance", "surveillance": "traffic", "name": "TfL JamCam Beckton"},
            }
        ]
    }
    ds = ing.parse_osm_overpass(overpass)
    assert ds.cameras == []
    assert len(ds.rejected_cctv) == 1

    # Direct feed into qa_validator also raises
    raw_jamcam = _make_cam("jamcam_1", 51.52578, 0.07349)
    raw_jamcam.tags = {"operator": "TfL JamCam", "man_made": "surveillance"}
    with pytest.raises(qa.QAValidationError, match="Rule 6"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[raw_jamcam]))

    # Mistagged highway=speed_camera nodes with ALPR/ULEZ/bus-lane/panning/dome/public surveillance must also be rejected
    for tags in [
        {"highway": "speed_camera", "surveillance": "public", "surveillance:type": "ALPR", "maxspeed": "50 mph"},
        {"highway": "speed_camera", "camera:type": "panning", "maxspeed": "30 mph"},
        {"highway": "speed_camera", "camera:type": "dome"},
        {"highway": "speed_camera", "surveillance:purpose": "London_LEZ"},
        {"highway": "speed_camera", "enforcement": "bus_lane"},
        {"highway": "speed_camera", "description": "ULEZ ANPR camera"},
    ]:
        assert ing.is_jamcam_or_cctv(tags=tags) is not None, f"Failed to reject {tags}"


def test_malformed_override_missing_evidence_ref_rejected(tmp_path: Path) -> None:
    bad_ovr = tmp_path / "bad_overrides.json"
    bad_ovr.write_text(
        json.dumps(
            {
                "overrides": [
                    {
                        "op": "TOMBSTONE",
                        "lat": 51.4912,
                        "lon": 0.2455,
                        "reason": "Phantom camera",
                        "verified_date": "2026-12-08",
                    }
                ]
            }
        ),
        encoding="utf-8",
    )
    with pytest.raises(ovr.OverrideValidationError, match="evidence_ref"):
        ovr.load_overrides_file(bad_ovr)


def test_corrupted_tcdb_fails_sha256_and_csr_checks() -> None:
    blob = bytearray(UK_TCDB_PATH.read_bytes())
    # Flip a payload byte near the end
    blob[-10] ^= 0xFF
    with pytest.raises(ValueError, match="SHA-256 mismatch"):
        fmt.read_and_verify_tcdb(bytes(blob))

    # Flip a byte and recompute payload_sha256, corrupting CSR cell_offsets[0]
    blob2 = bytearray(UK_TCDB_PATH.read_bytes())
    struct.pack_into("<I", blob2, 128, 999)
    new_sha = hashlib.sha256(blob2[0x80:]).digest()
    blob2[0x60:0x80] = new_sha
    with pytest.raises(ValueError, match="CSR"):
        fmt.read_and_verify_tcdb(bytes(blob2))


def test_curved_zone_segment_patch_matches_cameras_along_polyline() -> None:
    # Curved corridor bowing ~220 m north of the straight chord between start and end
    z = ing.RawZone(
        zone_key="Z_CURVE",
        zone_id=303,
        name="Curved Flyover Zone",
        authority_id=fmt.AUTH_TFL,
        zone_limit_mph=40,
        waypoints=[
            {"lat": 51.5300, "lon": 0.1200, "speed_limit_mph": 50, "flags": 0},
            {"lat": 51.5300, "lon": 0.1150, "speed_limit_mph": 40, "flags": 0},
            {"lat": 51.5320, "lon": 0.1075, "speed_limit_mph": 40, "flags": 0},
            {"lat": 51.5300, "lon": 0.1000, "speed_limit_mph": 40, "flags": 0},
            {"lat": 51.5300, "lon": 0.0900, "speed_limit_mph": 40, "flags": 0},
        ],
    )
    c0 = _make_cam("g0", 51.5300, 0.1200, 270, fmt.CAM_AVERAGE_SPEED_ENTRY, 50, zone_key="Z_CURVE", gantry_seq=0)
    c_mid = _make_cam("g_curve", 51.5320, 0.1075, 270, fmt.CAM_AVERAGE_SPEED_CHECKPOINT, 40, zone_key="Z_CURVE", gantry_seq=1)
    c2 = _make_cam("g2", 51.5300, 0.0900, 270, fmt.CAM_AVERAGE_SPEED_EXIT, 40, zone_key="Z_CURVE", gantry_seq=2)

    ds = ing.IngestDataset(cameras=[c0, c_mid, c2], zones=[z])
    entries = [
        {
            "op": "PATCH",
            "target_type": "zone_segment",
            "zone_key": "Z_CURVE",
            "lat_start": 51.5300,
            "lon_start": 0.1150,
            "lat_end": 51.5300,
            "lon_end": 0.1000,
            "speed_limit_mph": 30,
            "post_segment_limit_mph": 40,
            "reason": "Curved flyover 30 mph order",
            "evidence_ref": "test-curved-flyover",
            "verified_date": "2026-12-08",
        }
    ]
    res = ovr.apply_overrides(ds, entries)
    cams_by_id = {c.source_id: c for c in res.dataset.cameras}
    assert cams_by_id["g0"].speed_limit_mph == 50
    assert cams_by_id["g_curve"].speed_limit_mph == 30
    assert cams_by_id["g_curve"].way_maxspeed_override is True
    assert cams_by_id["g2"].speed_limit_mph == 40


def test_qa_rejects_bidirectional_near_opposing_oneway_without_override() -> None:
    wb_way = _make_way("wb", [(51.5000, 0.1000), (51.5000, 0.0800)], oneway=True)
    eb_way = _make_way("eb", [(51.5003, 0.0800), (51.5003, 0.1000)], oneway=True)
    local_way = _make_way("loc", [(51.50015, 0.1000), (51.50015, 0.0800)], oneway=False, maxspeed_mph=50)
    cam_bidir = _make_cam(
        "bidir_near_dual",
        lat=51.50015,
        lon=0.0900,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        flags=fmt.FLAG_BIDIRECTIONAL,
        speed_limit_mph=50,
    )
    ds = ing.IngestDataset(ways=[wb_way, eb_way, local_way], cameras=[cam_bidir])
    with pytest.raises(qa.QAValidationError, match="BIDIRECTIONAL node within 60 m"):
        qa.validate_and_prepare(ds)

    # Explicit verified override allows BIDIRECTIONAL on the oneway=no local road
    cam_bidir.flags |= fmt.FLAG_OVERRIDE_APPLIED
    prep = qa.validate_and_prepare(ds)
    assert len(prep.packed_cams) == 1


def test_overpass_two_pass_order_and_patch_null_guards() -> None:
    # Ways and relations appear BEFORE nodes in elements list
    overpass = {
        "elements": [
            {
                "type": "way",
                "id": 100,
                "tags": {"highway": "trunk", "ref": "A13", "oneway": "yes", "maxspeed": "50 mph"},
                "nodes": [1, 2],
            },
            {
                "type": "relation",
                "id": 500,
                "tags": {"type": "enforcement", "enforcement": "average_speed", "maxspeed": "50 mph"},
                "members": [
                    {"type": "node", "ref": 1, "role": "from"},
                    {"type": "node", "ref": 2, "role": "to"},
                ],
            },
            {"type": "node", "id": 1, "lat": 51.5000, "lon": 0.1000, "tags": {"highway": "speed_camera", "direction": "270"}},
            {"type": "node", "id": 2, "lat": 51.5000, "lon": 0.0800, "tags": {"highway": "speed_camera", "direction": "270"}},
        ]
    }
    ds = ing.parse_osm_overpass(overpass)
    assert len(ds.ways) == 1
    assert len(ds.zones) == 1
    assert len(ds.cameras) == 2
    assert ds.cameras[0].cam_type == fmt.CAM_AVERAGE_SPEED_ENTRY
    assert ds.cameras[1].cam_type == fmt.CAM_AVERAGE_SPEED_EXIT

    # Null guard on optional int fields in PATCH vs required int fields
    res = ovr.apply_overrides(
        ds,
        [
            {
                "op": "PATCH",
                "source_id": "osm_node:1",
                "set": {"gantry_seq": None, "bearing_deg": None},
                "reason": "Clear gantry seq test",
                "evidence_ref": "test-null-guard",
                "verified_date": "2026-12-08",
            }
        ],
    )
    assert res.dataset.cameras[0].gantry_seq is None
    assert res.dataset.cameras[0].bearing_deg is None

    with pytest.raises(ovr.OverrideValidationError, match="speed_limit_mph cannot be null"):
        ovr.apply_overrides(
            ds,
            [
                {
                    "op": "PATCH",
                    "source_id": "osm_node:1",
                    "set": {"speed_limit_mph": None},
                    "reason": "Invalid null speed",
                    "evidence_ref": "test-null-speed",
                    "verified_date": "2026-12-08",
                }
            ],
        )


def test_tfl_api_importer_jamcam_and_malformed() -> None:
    raw_tfl = json.loads(TFL_API_PATH.read_text(encoding="utf-8"))
    ds = srcs.parse_tfl_api_json(raw_tfl)
    assert len(ds.cameras) == 782
    assert sum(1 for c in ds.cameras if c.cam_type == fmt.CAM_FIXED) == 526
    assert sum(1 for c in ds.cameras if c.cam_type == fmt.CAM_RED_LIGHT) == 254
    assert sum(1 for c in ds.cameras if c.cam_type == fmt.CAM_RED_LIGHT_SPEED) == 2

    # JamCam and non-enforcement placeTypes rejected
    ds_jam = srcs.parse_tfl_api_json(
        [
            {
                "id": "JamCam_1",
                "placeType": "JamCam",
                "commonName": "Beckton JamCam",
                "lat": 51.52578,
                "lon": 0.07349,
                "additionalProperties": [{"key": "lscpType", "value": "CCTV"}],
            },
            {
                "id": "LscpCams_test",
                "placeType": "RedLightAndSpeedCam",
                "commonName": "A40 Test",
                "lat": 51.51,
                "lon": -0.20,
                "additionalProperties": [
                    {"key": "speedLimit", "value": "40"},
                    {"key": "authority", "value": "Croydon"},
                ],
            },
        ]
    )
    assert len(ds_jam.rejected_cctv) == 1
    assert len(ds_jam.cameras) == 1
    assert ds_jam.cameras[0].cam_type == fmt.CAM_RED_LIGHT_SPEED
    assert ds_jam.cameras[0].authority_id == fmt.AUTH_OTHER_UK

    with pytest.raises(ValueError, match="missing lat/lon"):
        srcs.parse_tfl_api_json([{"id": "bad", "placeType": "SpeedCam", "additionalProperties": []}])


def test_mapatlas_geojson_importer_and_kmh_conversion() -> None:
    geojson = {
        "type": "FeatureCollection",
        "features": [
            {
                "type": "Feature",
                "id": "ma_1",
                "geometry": {"type": "Point", "coordinates": [-0.12, 51.51]},
                "properties": {
                    "category": "fixed",
                    "speed_limit": 80,
                    "speed_unit": "km/h",
                    "bearing": 180,
                    "active_hours": "07:00-19:00",
                    "authority": "Transport for London",
                    "road_name": "A40 Westway",
                },
            },
            {
                "type": "Feature",
                "id": "ma_cctv",
                "geometry": {"type": "Point", "coordinates": [-0.13, 51.52]},
                "properties": {"category": "cctv", "name": "TfL JamCam"},
            },
            {
                "type": "Feature",
                "id": "ma_zone",
                "geometry": {
                    "type": "LineString",
                    "coordinates": [[-0.20, 51.50], [-0.22, 51.50]],
                },
                "properties": {
                    "name": "M4 Average Speed",
                    "speed_limit_mph": 50,
                    "authority": "National Highways",
                },
            },
        ],
    }
    ds = srcs.parse_mapatlas_geojson(geojson)
    assert len(ds.rejected_cctv) == 1
    assert len(ds.zones) == 1
    assert len(ds.cameras) == 3  # 1 Point + 2 LineString gantries
    assert ds.cameras[0].speed_limit_mph == 50  # 80 km/h -> 50 mph
    assert "active_hours=07:00-19:00" in ds.cameras[0].notes
    assert ds.cameras[1].cam_type == fmt.CAM_AVERAGE_SPEED_ENTRY
    assert ds.cameras[2].cam_type == fmt.CAM_AVERAGE_SPEED_EXIT
    prep = qa.validate_and_prepare(ds)
    assert len(prep.packed_zones) == 1

    with pytest.raises(ValueError, match="FeatureCollection"):
        srcs.parse_mapatlas_geojson({"type": "Point", "features": []})


def test_lufop_json_importer_and_malformed() -> None:
    payload = {
        "radars": [
            {"id": "lf1", "lat": 51.51, "lng": -0.10, "type": "F", "vitesse": 80, "azimut": 90, "flash": "R"},
            {"id": "lf2", "lat": 51.52, "lng": -0.11, "type": "FRS", "speed": 40, "unit": "mph", "flash": "C"},
            {"id": "lf_cctv", "lat": 51.53, "lng": -0.12, "type": "CCTV"},
        ]
    }
    ds = srcs.parse_lufop_json(payload)
    assert len(ds.rejected_cctv) == 1
    assert len(ds.cameras) == 2
    assert ds.cameras[0].speed_limit_mph == 50  # 80 km/h -> 50 mph
    assert ds.cameras[0].bearing_deg == 90
    assert ds.cameras[1].cam_type == fmt.CAM_RED_LIGHT_SPEED
    assert ds.cameras[1].flags & fmt.FLAG_BIDIRECTIONAL

    with pytest.raises(ValueError, match="missing lat/lng"):
        srcs.parse_lufop_json([{"id": "bad", "lat": 51.5}])


def test_open_gatso_csv_importer_and_poi_rejection() -> None:
    csv_text = (
        "lon,lat,name,comment\n"
        "-0.0919,51.5107,\"GATSO @30\",\"A3211 Fixed 30mph 270 deg\"\n"
        "-0.1500,51.5200,\"HADECS Variable\",\"M25 variable\"\n"
        "-0.1600,51.5300,\"Shell Fuel Station\",\"Petrol & Diesel\"\n"
        "-0.1700,51.5400,\"TfL JamCam\",\"Traffic CCTV\"\n"
    )
    ds = srcs.parse_open_gatso_csv(csv_text)
    assert len(ds.rejected_cctv) == 2
    assert len(ds.cameras) == 2
    assert ds.cameras[0].speed_limit_mph == 30
    assert ds.cameras[0].bearing_deg == 270
    assert ds.cameras[0].road_ref == "A3211"
    assert ds.cameras[1].cam_type == fmt.CAM_VARIABLE
    assert ds.cameras[1].flags & fmt.FLAG_VARIABLE_LIMIT

    with pytest.raises(ValueError, match="fewer than 3 columns"):
        srcs.parse_open_gatso_csv("-0.1,51.5\n")


# ---------------------------------------------------------------------------
# Task 9: Extended Cam Types (8..14), EU Auto-Grid, Lufop EU Zip, Dedup Tiers
# ---------------------------------------------------------------------------

def test_pack_and_verify_extended_cam_types_8_to_14_with_eu_auto_grid() -> None:
    expected_types = {
        "MOBILE_SPEED": 8,
        "MOBILE_ZONE_BEGIN": 9,
        "MOBILE_ZONE_END": 10,
        "DANGER_ZONE": 11,
        "DANGER_ZONE_BEGIN": 12,
        "DANGER_ZONE_END": 13,
        "AVERAGE_SPEED_ZONE": 14,
    }
    for name, val in expected_types.items():
        assert fmt.CAM_TYPE_NAMES[name] == val
        assert fmt.CAM_TYPE_LABELS[val] == name

    kmh_130_to_mph = int(round(130.0 / 1.609344))
    assert kmh_130_to_mph == 81

    cams = [
        fmt.PackedCamSpec(
            lat_e6=51_510_000,
            lon_e6=10_000,
            road_ref_hash=0,
            bearing_deg=fmt.TCDB_BIDIR_BEARING,
            flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_HIGH_CONFIDENCE,
            zone_idx=fmt.TCDB_INVALID_ZONE_IDX,
            link_dist_m=0,
            cam_type=fmt.CAM_FIXED,
            speed_limit_mph=30,
            bearing_tol_deg=180,
            gantry_seq=0,
            confidence=90,
            authority_id=fmt.AUTH_TFL,
            source_id="uk_london",
        ),
        fmt.PackedCamSpec(
            lat_e6=48_850_000,
            lon_e6=2_350_000,
            road_ref_hash=0,
            bearing_deg=fmt.TCDB_BIDIR_BEARING,
            flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
            zone_idx=fmt.TCDB_INVALID_ZONE_IDX,
            link_dist_m=0,
            cam_type=fmt.CAM_TYPE_NAMES["DANGER_ZONE_BEGIN"],
            speed_limit_mph=kmh_130_to_mph,
            bearing_tol_deg=180,
            gantry_seq=0,
            confidence=70,
            authority_id=fmt.AUTH_OTHER_UK,
            source_id="fr_paris",
        ),
        fmt.PackedCamSpec(
            lat_e6=48_860_000,
            lon_e6=2_360_000,
            road_ref_hash=0,
            bearing_deg=fmt.TCDB_BIDIR_BEARING,
            flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
            zone_idx=fmt.TCDB_INVALID_ZONE_IDX,
            link_dist_m=0,
            cam_type=fmt.CAM_TYPE_NAMES["MOBILE_SPEED"],
            speed_limit_mph=0,
            bearing_tol_deg=180,
            gantry_seq=0,
            confidence=70,
            authority_id=fmt.AUTH_OTHER_UK,
            source_id="fr_mobile",
        ),
        fmt.PackedCamSpec(
            lat_e6=48_870_000,
            lon_e6=2_370_000,
            road_ref_hash=0,
            bearing_deg=fmt.TCDB_BIDIR_BEARING,
            flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
            zone_idx=fmt.TCDB_INVALID_ZONE_IDX,
            link_dist_m=0,
            cam_type=fmt.CAM_TYPE_NAMES["AVERAGE_SPEED_ZONE"],
            speed_limit_mph=0,
            bearing_tol_deg=180,
            gantry_seq=0,
            confidence=70,
            authority_id=fmt.AUTH_OTHER_UK,
            source_id="eu_avg_zone",
        ),
    ]
    lat_min_e6, lon_min_e6, cell_size_e6, grid_rows, grid_cols = fmt.compute_auto_grid(
        cams, cell_size_e6=100_000
    )
    assert cell_size_e6 == 100_000
    assert 1 <= grid_rows <= 65535
    assert 1 <= grid_cols <= 65535

    blob = fmt.pack_tcdb(
        cams=cams,
        zones=[],
        build_timestamp_utc=1765285200,
        lat_min_e6=lat_min_e6,
        lon_min_e6=lon_min_e6,
        cell_size_e6=cell_size_e6,
        grid_rows=grid_rows,
        grid_cols=grid_cols,
    )
    parsed = fmt.read_and_verify_tcdb(blob)
    assert parsed.header.cam_count == 4
    london_hits = parsed.query_radius(51.51, 0.01, 50.0)
    assert len(london_hits) == 1
    assert london_hits[0].cam_type == fmt.CAM_FIXED

    paris_hits = parsed.query_radius(48.85, 2.35, 50.0)
    assert len(paris_hits) == 1
    assert paris_hits[0].cam_type == 12
    assert paris_hits[0].speed_limit_mph == 81


def test_parse_lufop_eu_csv_zip_maps_danger_zone_and_kmh_to_mph(tmp_path: Path) -> None:
    import zipfile

    zip_path = tmp_path / "lufop_eu.zip"
    with zipfile.ZipFile(zip_path, "w") as zf:
        zf.writestr(
            "FRFixeFR130.csv",
            '2.3500, 48.8500, "FR Radar Fixe FR 130"\n'
            '1.74028, 50.8639, "FR Calais A16"\n'
            '1.07679, 49.90505, "FR Dieppe"\n',
        )
        zf.writestr("FRTronconDebutFR.csv", '2.4000, 48.9000, "FR Radar Troncon Debut FR"\n')
        zf.writestr("FRTronconFinFR.csv", '2.4500, 48.9200, "FR Radar Troncon Fin FR"\n')
        zf.writestr("DEFixeDE50.csv", '13.4000, 52.5200, "DE Radar Fixe DE 50"\n')
        zf.writestr("DEFixeDE60.csv", '-0.1200, 51.5000, "London stray row"\n')
        zf.writestr("GBFixeGB30.csv", '-0.1200, 51.5000, "GB Radar Fixe GB 30"\n')

    ds_eu = srcs.parse_lufop_eu_csv_zip(zip_path, exclude_uk_bbox=True)
    assert len(ds_eu.cameras) == 6
    assert any(abs(c.lat - 50.8639) < 1e-4 for c in ds_eu.cameras)
    assert any(abs(c.lat - 49.90505) < 1e-4 for c in ds_eu.cameras)
    assert not any(abs(c.lat - 51.5000) < 1e-4 for c in ds_eu.cameras)
    by_type = {c.cam_type: c for c in ds_eu.cameras}
    assert fmt.CAM_TYPE_NAMES["DANGER_ZONE"] in by_type
    assert fmt.CAM_TYPE_NAMES["DANGER_ZONE_BEGIN"] in by_type
    assert fmt.CAM_TYPE_NAMES["DANGER_ZONE_END"] in by_type
    assert fmt.CAM_FIXED in by_type

    fr_130 = by_type[fmt.CAM_TYPE_NAMES["DANGER_ZONE"]]
    assert fr_130.speed_limit_mph == 81
    assert fr_130.flags & fmt.FLAG_UNVERIFIED
    assert fr_130.region == "EU"

    de_50 = by_type[fmt.CAM_FIXED]
    assert de_50.speed_limit_mph == 31  # 50 km/h -> 31 mph
    assert de_50.flags & fmt.FLAG_UNVERIFIED

    ds_all = srcs.parse_lufop_eu_csv_zip(zip_path, exclude_uk_bbox=False)
    assert len(ds_all.cameras) == 8  # All 8 rows across DE, FR, and GB retained when exclude_uk_bbox=False

    bad_zip = tmp_path / "corrupt.zip"
    bad_zip.write_bytes(b"not-a-valid-zip")
    with pytest.raises(ValueError):
        srcs.parse_lufop_eu_csv_zip(bad_zip)


def test_dedup_precedence_keeps_higher_tier_coord() -> None:
    osm_cam = ing.RawCamera(
        source_id="osm_node:101",
        source="osm",
        lat=51.51000,
        lon=0.01000,
        bearing_deg=270,
        bearing_tol_deg=35,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=40,
        authority_id=fmt.AUTH_TFL,
        confidence=75,
        flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        source_tier=4,
    )
    mapatlas_dup = ing.RawCamera(
        source_id="mapatlas:202",
        source="mapatlas",
        lat=51.51008,
        lon=0.01005,
        bearing_deg=274,
        bearing_tol_deg=45,
        cam_type=fmt.CAM_RED_LIGHT_SPEED,
        speed_limit_mph=30,
        authority_id=fmt.AUTH_OTHER_UK,
        confidence=75,
        flags=fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        source_tier=2,
    )
    lufop_dup = ing.RawCamera(
        source_id="lufop:303",
        source="lufop",
        lat=51.51005,
        lon=0.01003,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        bearing_tol_deg=180,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=30,
        authority_id=fmt.AUTH_OTHER_UK,
        confidence=70,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        region="EU",
        source_tier=1,
    )
    prep = qa.validate_and_prepare(ing.IngestDataset(cameras=[lufop_dup, mapatlas_dup, osm_cam]))
    assert len(prep.packed_cams) == 1
    winner = prep.packed_cams[0]
    assert winner.lat_e6 == 51_510_000
    assert winner.lon_e6 == 10_000
    assert winner.speed_limit_mph == 40
    assert prep.qa_report["deduplicated_count"] == 1


def test_cluster_duplicates_bidir_between_opposite_directional_preserves_both() -> None:
    # Low-tier BIDIR precedes two opposite-direction higher-tier cameras within 25 m:
    # both 0 deg and 180 deg cameras must survive without bridging through BIDIR.
    low_bidir = ing.RawCamera(
        source_id="lufop:bidir",
        source="lufop_eu",
        lat=51.51000,
        lon=0.01000,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        bearing_tol_deg=180,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=40,
        authority_id=fmt.AUTH_OTHER_UK,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        source_tier=1,
    )
    nb_cam = ing.RawCamera(
        source_id="osm:nb",
        source="osm_pbf",
        lat=51.51004,
        lon=0.01004,
        bearing_deg=0,
        bearing_tol_deg=35,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=40,
        authority_id=fmt.AUTH_TFL,
        flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        source_tier=4,
    )
    sb_cam = ing.RawCamera(
        source_id="osm:sb",
        source="osm_pbf",
        lat=51.51002,
        lon=0.00998,
        bearing_deg=180,
        bearing_tol_deg=35,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=40,
        authority_id=fmt.AUTH_TFL,
        flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        source_tier=4,
    )
    prep = qa.validate_and_prepare(ing.IngestDataset(cameras=[low_bidir, nb_cam, sb_cam]))
    assert len(prep.packed_cams) == 2
    assert {c.bearing_deg for c in prep.packed_cams} == {0, 180}


def test_qa_allows_zero_limit_on_mobile_and_danger_zone() -> None:
    mobile_cam = _make_cam(
        "mob_0",
        cam_type=fmt.CAM_TYPE_NAMES["MOBILE_SPEED"],
        speed_limit_mph=0,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
    )
    danger_cam = _make_cam(
        "dz_0",
        lat=48.8500,
        lon=2.3500,
        cam_type=fmt.CAM_TYPE_NAMES["DANGER_ZONE_BEGIN"],
        speed_limit_mph=0,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
    )
    danger_cam.region = "EU"
    prep = qa.validate_and_prepare(ing.IngestDataset(cameras=[mobile_cam, danger_cam]))
    assert len(prep.packed_cams) == 2

    # Verified FIXED and RED_LIGHT_SPEED with speed_limit_mph == 0 fail Rule 4
    fixed_zero = _make_cam("fixed_0", cam_type=fmt.CAM_FIXED, speed_limit_mph=0)
    with pytest.raises(qa.QAValidationError, match="speed_limit_mph == 0"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[fixed_zero]))

    rls_zero = _make_cam("rls_0", cam_type=fmt.CAM_RED_LIGHT_SPEED, speed_limit_mph=0)
    with pytest.raises(qa.QAValidationError, match="speed_limit_mph == 0"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[rls_zero]))

    # Unverified TfL/Wales FIXED with speed_limit_mph == 0 (even with allow_unmapped_way) fails Rule 4
    for bad_src in ("tfl_api", "wales"):
        bad_cam = _make_cam(
            f"{bad_src}_0",
            cam_type=fmt.CAM_FIXED,
            speed_limit_mph=0,
            flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
        )
        bad_cam.source = bad_src
        bad_cam.allow_unmapped_way = True
        with pytest.raises(qa.QAValidationError, match="speed_limit_mph == 0"):
            qa.validate_and_prepare(ing.IngestDataset(cameras=[bad_cam]))

    # Explicit EU Lufop and osm_pbf speedless FIXED pass only with FLAG_UNVERIFIED set
    eu_fixed = _make_cam(
        "eu_fixed_0",
        lat=48.8500,
        lon=2.3500,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=0,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
    )
    eu_fixed.source = "lufop_eu"
    eu_fixed.region = "EU"
    osm_fixed = _make_cam(
        "osm_fixed_0",
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=0,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
    )
    osm_fixed.source = "osm_pbf"
    prep_ok = qa.validate_and_prepare(ing.IngestDataset(cameras=[eu_fixed, osm_fixed]))
    assert len(prep_ok.packed_cams) == 2

    # Same sources WITHOUT FLAG_UNVERIFIED must still fail Rule 4
    eu_fixed.flags &= ~fmt.FLAG_UNVERIFIED
    with pytest.raises(qa.QAValidationError, match="speed_limit_mph == 0"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[eu_fixed]))
    osm_fixed.flags &= ~fmt.FLAG_UNVERIFIED
    with pytest.raises(qa.QAValidationError, match="speed_limit_mph == 0"):
        qa.validate_and_prepare(ing.IngestDataset(cameras=[osm_fixed]))


def test_wales_scotland_scm_and_osm_pbf_importers_and_negative_paths(tmp_path: Path) -> None:
    ds_wales = srcs.parse_wales_json(
        [
            ["A55, Bangor", "53.2200", "-4.1200", "Fixed", "", "Fixed", "Gwynedd", "101", "50"],
            ["A470, Cardiff", "51.5000", "-3.2000", "Mobile", "", "Mobile", "Cardiff", "102", ""],
        ]
    )
    assert len(ds_wales.cameras) == 2
    assert ds_wales.cameras[0].cam_type == fmt.CAM_FIXED
    assert ds_wales.cameras[1].cam_type == fmt.CAM_TYPE_NAMES["MOBILE_SPEED"]
    with pytest.raises(ValueError, match="Wales JSON payload must be a list"):
        srcs.parse_wales_json({"bad": 1})

    ds_scot = srcs.parse_scotland_json(
        [
            {
                "Enforcement Location Code": "SC1",
                "Description of Enforcement Location": "A90 Dundee",
                "Camera Type": "Fixed Speed",
                "Speed Limit": 70,
                "Latitude": 56.46,
                "Longitude": -2.97,
                "Start Latitude": "56.45",
                "Start Longitude": "-2.98",
                "End Latitude": "56.47",
                "End Longitude": "-2.96",
            },
            {
                "Enforcement Location Code": "SC2",
                "Description of Enforcement Location": "A9 Perth",
                "Camera Type": "Fixed Speed",
                "Speed Limit": 60,
                "Latitude": 56.40,
                "Longitude": -3.43,
                "Start Latitude": "56.40",
                "Start Longitude": None,
                "End Latitude": "56.41",
                "End Longitude": "-3.43",
            },
        ]
    )
    assert len(ds_scot.cameras) == 2
    assert ds_scot.cameras[0].cam_type == fmt.CAM_FIXED
    assert ds_scot.cameras[0].bearing_deg != fmt.TCDB_BIDIR_BEARING
    assert ds_scot.cameras[1].bearing_deg == fmt.TCDB_BIDIR_BEARING
    with pytest.raises(ValueError, match="missing Latitude/Longitude"):
        srcs.parse_scotland_json([{"Enforcement Location Code": "bad"}])

    ds_scm = srcs.parse_speedcameramap_uk(
        {
            "kinds": ["fixed", "average", "red_light", "mobile"],
            "rows": [[51.50, -0.10, 0, 30, 0, 0, 0, 1]],
            "roads": ["A40"],
            "streets": ["Westway"],
            "towns": ["London"],
        },
        sections_payload=None,
    )
    assert len(ds_scm.cameras) == 1
    assert ds_scm.cameras[0].cam_type == fmt.CAM_FIXED
    with pytest.raises(ValueError, match="rows"):
        srcs.parse_speedcameramap_uk({}, None)

    with pytest.raises(ValueError, match="OSM PBF file not found"):
        srcs.parse_osm_pbf(tmp_path / "missing.osm.pbf")

    with pytest.raises(ValueError, match="--cell-size-e6.*requires --auto-grid"):
        builder.build_database(
            input_path=SEED_PATH,
            output_path=tmp_path / "bad_grid.tcdb",
            auto_grid=False,
            cell_size_e6=100_000,
        )


def test_uk_limit_sanitization_external_snapping_slip_and_zone_alignment(tmp_path: Path) -> None:
    # 1. Valid UK limit sanitization (fixes km/h artifacts and corrupted values to {0,20,30,40,50,60,70})
    assert qa._sanitize_uk_speed_limit(0) == 0
    assert qa._sanitize_uk_speed_limit(31) == 30
    assert qa._sanitize_uk_speed_limit(37) == 40
    assert qa._sanitize_uk_speed_limit(62) == 60
    assert qa._sanitize_uk_speed_limit(75) == 70
    assert qa._sanitize_uk_speed_limit(96) == 60
    assert qa._sanitize_uk_speed_limit(37, way_maxspeed_mph=30) == 30

    # 2. External allow_unmapped_way camera snapping onto oneway slip & mainline carriageways:
    #    - sets FLAG_SLIP_ROAD on *_link, snaps coords, resolves BIDIR to oneway tangent, flips 180 deg opposite
    main_way = ing.RoadWay(
        way_id="osm_way:main_eb",
        ref="M25",
        name="M25",
        oneway=True,
        maxspeed_mph=70,
        coords=[(51.5000, 0.0000), (51.5000, 0.0100)],
        is_slip=False,
        dual_carriageway=True,
    )
    slip_way = ing.RoadWay(
        way_id="osm_way:slip_eb",
        ref="M25",
        name="M25 Slip",
        oneway=True,
        maxspeed_mph=50,
        coords=[(51.5020, 0.0000), (51.5020, 0.0100)],
        is_slip=True,
        dual_carriageway=True,
    )
    # Camera ~8 m off main_way with BIDIR bearing and corrupted km/h limit 96
    c_main = ing.RawCamera(
        source_id="scm:main",
        source="speedcameramap_uk",
        lat=51.50007,
        lon=0.0050,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        bearing_tol_deg=180,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=96,
        road_ref="M25",
        authority_id=fmt.AUTH_NATIONAL_HIGHWAYS,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        allow_unmapped_way=True,
    )
    # Camera ~4 m off slip_way with opposite bearing 270 -> should flip to 90 and get FLAG_SLIP_ROAD
    c_slip = ing.RawCamera(
        source_id="scm:slip",
        source="speedcameramap_uk",
        lat=51.50204,
        lon=0.0050,
        bearing_deg=270,
        bearing_tol_deg=45,
        cam_type=fmt.CAM_FIXED,
        speed_limit_mph=0,
        road_ref="M25",
        authority_id=fmt.AUTH_NATIONAL_HIGHWAYS,
        flags=fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        allow_unmapped_way=True,
    )
    prep = qa.validate_and_prepare(ing.IngestDataset(ways=[main_way, slip_way], cameras=[c_main, c_slip]))
    by_sid = {c.source_id: c for c in prep.packed_cams}
    assert by_sid["scm:main"].speed_limit_mph == 70
    assert (by_sid["scm:main"].flags & fmt.FLAG_SLIP_ROAD) == 0
    assert (by_sid["scm:main"].flags & fmt.FLAG_BIDIRECTIONAL) == 0
    assert fmt.angular_diff_deg(by_sid["scm:main"].bearing_deg, 90.0) <= 2.0
    assert abs(by_sid["scm:main"].lat_e6 - 51_500_000) <= 5

    assert by_sid["scm:slip"].speed_limit_mph == 50
    assert (by_sid["scm:slip"].flags & fmt.FLAG_SLIP_ROAD) != 0
    assert fmt.angular_diff_deg(by_sid["scm:slip"].bearing_deg, 90.0) <= 2.0

    # 3. Unverified SPECS zone gantry alignment aligns misaligned entry/exit bearings to polyline tangent
    zkey = "TEST_SPECS_ALIGN"
    z = ing.RawZone(
        zone_key=zkey,
        zone_id=9991,
        name="A40 Eastbound",
        authority_id=fmt.AUTH_TFL,
        zone_limit_mph=37,
        waypoints=[
            {"lat": 51.5100, "lon": 0.0000, "speed_limit_mph": 37},
            {"lat": 51.5100, "lon": 0.0200, "speed_limit_mph": 37},
        ],
        flags=fmt.ZONE_FLAG_UNVERIFIED,
        provenance="unverified",
    )
    g0 = ing.RawCamera(
        source_id="z_g0",
        source="osm_pbf",
        lat=51.5100,
        lon=0.0000,
        bearing_deg=270,  # opposite to eastbound ~90 deg path
        bearing_tol_deg=35,
        cam_type=fmt.CAM_AVERAGE_SPEED_ENTRY,
        speed_limit_mph=37,
        zone_key=zkey,
        gantry_seq=0,
        authority_id=fmt.AUTH_TFL,
        flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        allow_unmapped_way=True,
    )
    g1 = ing.RawCamera(
        source_id="z_g1",
        source="osm_pbf",
        lat=51.5100,
        lon=0.0200,
        bearing_deg=fmt.TCDB_BIDIR_BEARING,
        bearing_tol_deg=180,
        cam_type=fmt.CAM_AVERAGE_SPEED_EXIT,
        speed_limit_mph=37,
        zone_key=zkey,
        gantry_seq=1,
        authority_id=fmt.AUTH_TFL,
        flags=fmt.FLAG_BIDIRECTIONAL | fmt.FLAG_UNVERIFIED,
        provenance="unverified",
        allow_unmapped_way=True,
    )
    z_prep = qa.validate_and_prepare(ing.IngestDataset(cameras=[g0, g1], zones=[z]))
    assert z_prep.packed_zones[0].zone_limit_mph == 40
    for c in z_prep.packed_cams:
        assert c.speed_limit_mph == 40
        assert (c.flags & fmt.FLAG_BIDIRECTIONAL) == 0
        assert fmt.angular_diff_deg(c.bearing_deg, 90.0) <= 2.0

    # 4. --uk-only filters out EU cameras while retaining UK cameras
    lufop_path = tmp_path / "lufop.json"
    lufop_path.write_text(
        json.dumps([
            {"id": "uk_1", "lat": 51.5000, "lng": -0.1000, "vitesse": 50, "type": "fixed"},
            {"id": "fr_1", "lat": 48.8566, "lng": 2.3522, "vitesse": 50, "type": "fixed"},
        ]),
        encoding="utf-8",
    )
    out_uk = tmp_path / "uk_filtered.tcdb"
    builder.build_database(
        input_path=SEED_PATH,
        output_path=out_uk,
        lufop_json_path=lufop_path,
        uk_only=True,
        auto_grid=True,
        cell_size_e6=50_000,
    )
    parsed_uk = fmt.read_and_verify_tcdb(out_uk.read_bytes())
    assert parsed_uk.query_radius(48.8566, 2.3522, 5000.0) == []
    assert len(parsed_uk.query_radius(51.5000, -0.1000, 100.0)) >= 1


def test_couk_ukds_zones_mapatlas_variable_and_zone_dedup(tmp_path: Path) -> None:
    """Verify speedcameramap.co.uk, uk_dataset zone linking, MapAtlas VARIABLE exemption, and zone dedup."""
    # 1. parse_speedcameramap_couk_json: M60-style SC/SCM/SCE grouping, >15km split, >90deg U-turn split,
    #    <150m pruning, BK skip, GA/A/G/variable types
    couk_payload = {
        "rows": [
            # M60 East SPECS 50 zone (base_id=13245: SC + SCM + SCE, ~1.5 km)
            [13245, 53.43597, -2.12858, "50", "SC"],
            [1013245000, 53.42794, -2.12531, "50", "SCM"],
            [1013245001, 53.42300, -2.12711, "50", "SCE"],
            # Too-close checkpoint < 150 m from SC (demoted, does not break zone)
            [1099900001, 53.50000, -2.20000, "50", "SCM"],
            [1099900002, 53.50040, -2.20000, "50", "SCM"],  # ~44 m
            [1099900003, 53.50500, -2.20000, "50", "SCM"],  # ~556 m from first
            # > 15 km split on base_id=500 -> splits into singleton (demoted) + 2-gantry run
            [1005000001, 53.60000, -2.20000, "60", "SCM"],
            [1005000002, 53.78000, -2.20000, "60", "SCM"],  # ~20 km north
            [1005000003, 53.79000, -2.20000, "60", "SCM"],  # ~1.1 km north
            # > 90 deg U-turn split on base_id=600 (northbound then immediate southbound reversal)
            [1006000001, 53.85000, -2.20000, "40", "SCM"],
            [1006000002, 53.86000, -2.20000, "40", "SCM"],  # north
            [1006000003, 53.85100, -2.20050, "40", "SCM"],  # ~1 km back south (>90 deg turn)
            # BK bus lane skipped, GA red-light+speed, A red-light, G variable, G fixed
            [7001, 53.50000, -2.10000, "30", "BK"],
            [7002, 53.51000, -2.10000, "40", "GA"],
            [7003, 53.52000, -2.10000, "n/a", "A"],
            [7004, 53.53000, -2.10000, "variable", "G"],
            [7005, 53.54000, -2.10000, "70", "G"],
        ]
    }
    ds_couk = srcs.parse_speedcameramap_couk_json(couk_payload)
    by_sid = {c.source_id: c for c in ds_couk.cameras}
    assert not any("7001" in s for s in by_sid)
    assert by_sid["scm_couk:7002:13"].cam_type == fmt.CAM_RED_LIGHT_SPEED
    assert by_sid["scm_couk:7003:14"].cam_type == fmt.CAM_RED_LIGHT
    assert by_sid["scm_couk:7004:15"].cam_type == fmt.CAM_VARIABLE
    assert (by_sid["scm_couk:7004:15"].flags & fmt.FLAG_VARIABLE_LIMIT) != 0
    assert by_sid["scm_couk:7005:16"].cam_type == fmt.CAM_FIXED
    # Zones: 13245 (3 gantries), 999000 (2 gantries), 500 (2 gantries), 600 (2 gantries)
    assert len(ds_couk.zones) == 4
    z13245 = next(z for z in ds_couk.zones if "13245" in z.zone_key)
    assert z13245.zone_limit_mph == 50
    z13245_cams = [c for c in ds_couk.cameras if c.zone_key == z13245.zone_key]
    assert [c.cam_type for c in sorted(z13245_cams, key=lambda c: c.gantry_seq or 0)] == [
        fmt.CAM_AVERAGE_SPEED_ENTRY,
        fmt.CAM_AVERAGE_SPEED_CHECKPOINT,
        fmt.CAM_AVERAGE_SPEED_EXIT,
    ]
    qa.validate_and_prepare(ds_couk)

    ds_couk_zo = srcs.parse_speedcameramap_couk_json(couk_payload, zones_only=True)
    by_sid_zo = {c.source_id: c for c in ds_couk_zo.cameras}
    assert len(ds_couk_zo.zones) == 4
    assert "scm_couk:7004:15" in by_sid_zo  # variable G kept
    assert "scm_couk:7002:13" not in by_sid_zo  # GA skipped
    assert "scm_couk:7003:14" not in by_sid_zo  # A skipped
    assert "scm_couk:7005:16" not in by_sid_zo  # fixed G skipped

    # 2. parse_uk_cameras_dataset_json: linked zone_id -> RawZone + ENTRY/EXIT; singleton -> CAM_AVERAGE_SPEED_ZONE
    ukds_payload = [
        {"id": "u1", "latitude": 54.1000, "longitude": -2.7000, "camera_type": 8, "speed_limit_mph": 50, "zone_id": 42, "zone_role": 1, "road": "M6"},
        {"id": "u2", "latitude": 54.1200, "longitude": -2.7000, "camera_type": 8, "speed_limit_mph": 50, "zone_id": 42, "zone_role": 2, "road": "M6"},
        {"id": "u3", "latitude": 54.2000, "longitude": -2.7000, "camera_type": 8, "speed_limit_mph": 60, "zone_id": 0, "zone_role": 0, "road": "M6"},
    ]
    ds_ukds = srcs.parse_uk_cameras_dataset_json(ukds_payload)
    assert len(ds_ukds.zones) == 1
    assert ds_ukds.zones[0].zone_limit_mph == 50
    ukds_by_sid = {c.source_id: c for c in ds_ukds.cameras}
    assert ukds_by_sid["u1"].cam_type == fmt.CAM_AVERAGE_SPEED_ENTRY
    assert ukds_by_sid["u2"].cam_type == fmt.CAM_AVERAGE_SPEED_EXIT
    assert ukds_by_sid["u3"].cam_type == fmt.CAM_AVERAGE_SPEED_ZONE
    assert ukds_by_sid["u3"].zone_key is None
    qa.validate_and_prepare(ds_ukds)

    # 3. --corroborate-mapatlas keeps uncorroborated adaptive (CAM_VARIABLE) while dropping uncorroborated spot (CAM_FIXED)
    ma_path = tmp_path / "ma.geojson"
    ma_path.write_text(
        json.dumps(
            {
                "type": "FeatureCollection",
                "features": [
                    {
                        "type": "Feature",
                        "id": "ma_var_m60",
                        "geometry": {"type": "Point", "coordinates": [-2.3500, 53.5200]},
                        "properties": {"class": "adaptive", "facingDeg": 90},
                    },
                    {
                        "type": "Feature",
                        "id": "ma_spot_noise",
                        "geometry": {"type": "Point", "coordinates": [-2.3600, 53.5300]},
                        "properties": {"class": "spot", "speed_limit_mph": 30},
                    },
                ],
            }
        ),
        encoding="utf-8",
    )
    out_ma = tmp_path / "ma_corrob.tcdb"
    rep_ma = builder.build_database(
        input_path=SEED_PATH,
        output_path=out_ma,
        mapatlas_geojson_path=ma_path,
        corroborate_mapatlas=True,
        uk_only=True,
        auto_grid=True,
        cell_size_e6=50_000,
    )
    assert rep_ma["dropped_uncorroborated_mapatlas"] == 1
    parsed_ma = fmt.read_and_verify_tcdb(out_ma.read_bytes())
    assert len(parsed_ma.query_radius(53.5200, -2.3500, 100.0)) == 1
    assert parsed_ma.query_radius(53.5300, -2.3600, 100.0) == []

    # 4. Overlapping unverified zones: higher-priority speedcameramap_uk wins over speedcameramap_couk/uk_dataset
    ds_overlap = ing.IngestDataset(
        zones=[
            ing.RawZone(
                zone_key="UKDS_DUP",
                zone_id=101,
                name="ukds_low",
                authority_id=fmt.AUTH_OTHER_UK,
                zone_limit_mph=50,
                waypoints=[{"lat": 53.5000, "lon": -2.2000, "speed_limit_mph": 50}, {"lat": 53.5100, "lon": -2.2000, "speed_limit_mph": 50}],
                flags=fmt.ZONE_FLAG_UNVERIFIED,
            ),
            ing.RawZone(
                zone_key="SCM_UK_HIGH",
                zone_id=102,
                name="scm_uk_high",
                authority_id=fmt.AUTH_OTHER_UK,
                zone_limit_mph=50,
                waypoints=[{"lat": 53.5002, "lon": -2.2000, "speed_limit_mph": 50}, {"lat": 53.5102, "lon": -2.2000, "speed_limit_mph": 50}],
                flags=fmt.ZONE_FLAG_UNVERIFIED,
            ),
        ],
        cameras=[
            ing.RawCamera(source_id="u_e", source="uk_dataset", lat=53.5000, lon=-2.2000, bearing_deg=0, bearing_tol_deg=35, cam_type=fmt.CAM_AVERAGE_SPEED_ENTRY, speed_limit_mph=50, zone_key="UKDS_DUP", gantry_seq=0, authority_id=fmt.AUTH_OTHER_UK, flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED, allow_unmapped_way=True),
            ing.RawCamera(source_id="u_x", source="uk_dataset", lat=53.5100, lon=-2.2000, bearing_deg=0, bearing_tol_deg=35, cam_type=fmt.CAM_AVERAGE_SPEED_EXIT, speed_limit_mph=50, zone_key="UKDS_DUP", gantry_seq=1, authority_id=fmt.AUTH_OTHER_UK, flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED, allow_unmapped_way=True),
            ing.RawCamera(source_id="s_e", source="speedcameramap_uk", lat=53.5002, lon=-2.2000, bearing_deg=0, bearing_tol_deg=35, cam_type=fmt.CAM_AVERAGE_SPEED_ENTRY, speed_limit_mph=50, zone_key="SCM_UK_HIGH", gantry_seq=0, authority_id=fmt.AUTH_OTHER_UK, flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED, allow_unmapped_way=True),
            ing.RawCamera(source_id="s_x", source="speedcameramap_uk", lat=53.5102, lon=-2.2000, bearing_deg=0, bearing_tol_deg=35, cam_type=fmt.CAM_AVERAGE_SPEED_EXIT, speed_limit_mph=50, zone_key="SCM_UK_HIGH", gantry_seq=1, authority_id=fmt.AUTH_OTHER_UK, flags=fmt.FLAG_DUAL_CARRIAGEWAY | fmt.FLAG_UNVERIFIED, allow_unmapped_way=True),
        ],
    )
    dropped_cnt = builder._dedup_overlapping_unverified_zones(ds_overlap)
    assert dropped_cnt == 1
    assert [z.zone_key for z in ds_overlap.zones] == ["SCM_UK_HIGH"]
    assert {c.source_id for c in ds_overlap.cameras} == {"s_e", "s_x"}



