#!/usr/bin/env python3
"""Deterministic CLI builder for TCDB v2 camera databases."""

from __future__ import annotations

import argparse
from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import sys
from typing import Any, Dict, List, Optional, Sequence

if __package__:
    from . import ingest_osm as ing
    from . import ingest_sources as srcs
    from . import overrides as ovr
    from . import qa_validator as qa
    from . import tcdb_format as fmt
else:
    import ingest_osm as ing
    import ingest_sources as srcs
    import overrides as ovr
    import qa_validator as qa
    import tcdb_format as fmt


def _dedup_overlapping_unverified_zones(dataset: ing.IngestDataset) -> int:
    """Keep highest-priority zone when unverified zones overlap within 100 m & 45 deg."""
    cams_by_zkey: Dict[str, List[ing.RawCamera]] = {}
    for c in dataset.cameras:
        if c.zone_key is not None:
            cams_by_zkey.setdefault(c.zone_key, []).append(c)

    def _source_rank(z: ing.RawZone, members: Sequence[ing.RawCamera]) -> int:
        srcs_set = {m.source.lower() for m in members}
        if (
            srcs_set & {"override", "seed", "a13_baseline", "tfl", "tfl_api", "wales", "scotland"}
            or z.authority_id in (fmt.AUTH_TFL, fmt.AUTH_ESSEX, fmt.AUTH_NATIONAL_HIGHWAYS)
        ):
            return 5
        if srcs_set & {"osm_pbf", "osm"}:
            return 4
        if "speedcameramap_uk" in srcs_set:
            return 3
        if "speedcameramap_couk" in srcs_set:
            return 2
        return 1

    ranked: List[Tuple[Tuple[int, int, int, int], ing.RawZone, List[ing.RawCamera]]] = []
    for idx, z in enumerate(dataset.zones):
        members = cams_by_zkey.get(z.zone_key, [])
        if len(members) < 2 or z.authority_id == fmt.AUTH_UNKNOWN:
            continue
        if any(m.authority_id != z.authority_id for m in members):
            continue
        is_verified = 1 if not (z.flags & fmt.ZONE_FLAG_UNVERIFIED) else 0
        srank = 6 if is_verified else _source_rank(z, members)
        ranked.append(((is_verified, srank, len(members), -idx), z, members))

    ranked.sort(key=lambda item: item[0], reverse=True)

    cell_deg = 0.005
    accepted_grid: Dict[Tuple[int, int], List[Tuple[float, float, Optional[int], bool]]] = {}
    accepted_zone_ids: set = set()
    kept_zkeys: set = set()
    dropped_zones = 0

    def _register_members(members: Sequence[ing.RawCamera]) -> None:
        for m in members:
            is_bidir = m.bearing_deg is None or m.bearing_deg == fmt.TCDB_BIDIR_BEARING or bool(
                m.flags & fmt.FLAG_BIDIRECTIONAL
            )
            cell = (int(m.lat / cell_deg), int(m.lon / cell_deg))
            accepted_grid.setdefault(cell, []).append((m.lat, m.lon, m.bearing_deg, is_bidir))

    def _overlaps_accepted(members: Sequence[ing.RawCamera]) -> bool:
        for m in members:
            is_bidir = m.bearing_deg is None or m.bearing_deg == fmt.TCDB_BIDIR_BEARING or bool(
                m.flags & fmt.FLAG_BIDIRECTIONAL
            )
            cy, cx = int(m.lat / cell_deg), int(m.lon / cell_deg)
            for dy in (-1, 0, 1):
                for dx in (-1, 0, 1):
                    for alat, alon, abrg, abidir in accepted_grid.get((cy + dy, cx + dx), ()):
                        if fmt.haversine_m(m.lat, m.lon, alat, alon) <= 100.0:
                            if is_bidir or abidir or m.bearing_deg is None or abrg is None:
                                return True
                            if fmt.angular_diff_deg(m.bearing_deg, abrg) <= 45.0:
                                return True
        return False

    for (is_verified, _, _, _), z, members in ranked:
        if not is_verified and _overlaps_accepted(members):
            dropped_zones += 1
            continue
        zid = z.zone_id & 0xFFFFFFFF
        while zid == 0 or zid in accepted_zone_ids:
            zid = (zid + 1) & 0xFFFFFFFF
        z.zone_id = zid
        accepted_zone_ids.add(zid)
        kept_zkeys.add(z.zone_key)
        _register_members(members)

    dropped_zones += sum(1 for z in dataset.zones if z.zone_key not in kept_zkeys) - dropped_zones
    dataset.zones = [z for z in dataset.zones if z.zone_key in kept_zkeys]
    dataset.cameras = [c for c in dataset.cameras if c.zone_key is None or c.zone_key in kept_zkeys]
    return dropped_zones


def build_database(
    input_path: Path,
    output_path: Path,
    overrides_path: Optional[Path] = None,
    osm_overpass_path: Optional[Path] = None,
    osm_pbf_path: Optional[Path] = None,
    tfl_csv_path: Optional[Path] = None,
    tfl_api_path: Optional[Path] = None,
    wales_json_path: Optional[Path] = None,
    scotland_json_path: Optional[Path] = None,
    scm_uk_cameras_path: Optional[Path] = None,
    scm_uk_sections_path: Optional[Path] = None,
    scm_couk_json_path: Optional[Path] = None,
    scm_couk_zones_only: bool = False,
    mapatlas_geojson_path: Optional[Path] = None,
    lufop_json_path: Optional[Path] = None,
    lufop_eu_zip_path: Optional[Path] = None,
    open_gatso_csv_path: Optional[Path] = None,
    uk_dataset_json_path: Optional[Path] = None,
    uk_only: bool = False,
    timestamp_utc: int = 0,
    report_path: Optional[Path] = None,
    spacing_m: float = 25.0,
    auto_grid: bool = False,
    cell_size_e6: Optional[int] = None,
    corroborate_mapatlas: bool = False,
) -> Dict[str, Any]:
    """Run full ingestion -> override -> QA -> pack -> binary verify pipeline."""
    ts = int(timestamp_utc)
    if not auto_grid and cell_size_e6 is not None and int(cell_size_e6) != fmt.GRID_CELL_SIZE_E6:
        raise ValueError(
            f"--cell-size-e6 ({cell_size_e6}) requires --auto-grid (fixed UK grid uses {fmt.GRID_CELL_SIZE_E6})"
        )
    allow_ext_unmapped = osm_overpass_path is None

    dataset = ing.load_seed_dataset(input_path)
    if osm_overpass_path is not None:
        osm_json = json.loads(Path(osm_overpass_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(dataset, ing.parse_osm_overpass(osm_json))
    if tfl_csv_path is not None:
        tfl_text = Path(tfl_csv_path).read_text(encoding="utf-8")
        dataset = ing.merge_datasets(dataset, ing.parse_tfl_csv(tfl_text))
    if tfl_api_path is not None:
        tfl_api_json = json.loads(Path(tfl_api_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset, srcs.parse_tfl_api_json(tfl_api_json, allow_unmapped_way=allow_ext_unmapped)
        )
    if wales_json_path is not None:
        wales_json = json.loads(Path(wales_json_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset, srcs.parse_wales_json(wales_json, allow_unmapped_way=allow_ext_unmapped)
        )
    if scotland_json_path is not None:
        scotland_json = json.loads(Path(scotland_json_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset, srcs.parse_scotland_json(scotland_json, allow_unmapped_way=allow_ext_unmapped)
        )
    if scm_uk_cameras_path is not None:
        scm_cams_json = json.loads(Path(scm_uk_cameras_path).read_text(encoding="utf-8"))
        scm_secs_json = (
            json.loads(Path(scm_uk_sections_path).read_text(encoding="utf-8"))
            if scm_uk_sections_path is not None
            else None
        )
        dataset = ing.merge_datasets(
            dataset,
            srcs.parse_speedcameramap_uk(
                scm_cams_json, scm_secs_json, allow_unmapped_way=allow_ext_unmapped
            ),
        )
    elif scm_uk_sections_path is not None:
        raise ValueError("--scm-uk-sections requires --scm-uk-cameras")
    if scm_couk_json_path is not None:
        scm_couk_json = json.loads(Path(scm_couk_json_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset,
            srcs.parse_speedcameramap_couk_json(
                scm_couk_json,
                allow_unmapped_way=allow_ext_unmapped,
                zones_only=scm_couk_zones_only,
            ),
        )
    if mapatlas_geojson_path is not None:
        ma_json = json.loads(Path(mapatlas_geojson_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset, srcs.parse_mapatlas_geojson(ma_json, allow_unmapped_way=allow_ext_unmapped)
        )
    if lufop_json_path is not None:
        lf_json = json.loads(Path(lufop_json_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset, srcs.parse_lufop_json(lf_json, allow_unmapped_way=allow_ext_unmapped)
        )
    if lufop_eu_zip_path is not None and not uk_only:
        dataset = ing.merge_datasets(
            dataset, srcs.parse_lufop_eu_csv_zip(Path(lufop_eu_zip_path), exclude_uk_bbox=True)
        )
    if open_gatso_csv_path is not None:
        gatso_text = Path(open_gatso_csv_path).read_text(encoding="utf-8")
        dataset = ing.merge_datasets(
            dataset, srcs.parse_open_gatso_csv(gatso_text, allow_unmapped_way=allow_ext_unmapped)
        )
    if uk_dataset_json_path is not None:
        uk_ds_json = json.loads(Path(uk_dataset_json_path).read_text(encoding="utf-8"))
        dataset = ing.merge_datasets(
            dataset, srcs.parse_uk_cameras_dataset_json(uk_ds_json, allow_unmapped_way=allow_ext_unmapped)
        )

    if uk_only:
        dataset.cameras = [
            c for c in dataset.cameras if c.region != "EU" and srcs._in_uk_bbox(c.lat, c.lon)
        ]

    if osm_pbf_path is not None:
        ext_coords = [
            (c.lat, c.lon)
            for c in dataset.cameras
            if c.region != "EU" and srcs._in_uk_bbox(c.lat, c.lon)
        ]
        dataset = ing.merge_datasets(
            dataset, srcs.parse_osm_pbf(Path(osm_pbf_path), extra_snap_coords=ext_coords)
        )

    dropped_uncorroborated_mapatlas = 0
    if corroborate_mapatlas:
        non_ma_grid: Dict[tuple, List[tuple]] = {}
        for c in dataset.cameras:
            if c.source != "mapatlas":
                cell = (int(c.lat * 200), int(c.lon * 200))
                non_ma_grid.setdefault(cell, []).append((c.lat, c.lon))
        if non_ma_grid:
            kept_ma_filtered: List[ing.RawCamera] = []
            for c in dataset.cameras:
                if (
                    c.source != "mapatlas"
                    or c.zone_key is not None
                    or c.add_override
                    or c.provenance == "verified"
                    or c.cam_type in (
                        fmt.CAM_VARIABLE,
                        fmt.CAM_AVERAGE_SPEED_ENTRY,
                        fmt.CAM_AVERAGE_SPEED_CHECKPOINT,
                        fmt.CAM_AVERAGE_SPEED_EXIT,
                        fmt.CAM_AVERAGE_SPEED_ZONE,
                    )
                    or bool(c.flags & fmt.FLAG_VARIABLE_LIMIT)
                ):
                    kept_ma_filtered.append(c)
                    continue
                cy, cx = int(c.lat * 200), int(c.lon * 200)
                corroborated = False
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        for sla, slo in non_ma_grid.get((cy + dy, cx + dx), ()):
                            if fmt.haversine_m(c.lat, c.lon, sla, slo) <= 120.0:
                                corroborated = True
                                break
                        if corroborated:
                            break
                    if corroborated:
                        break
                if corroborated:
                    kept_ma_filtered.append(c)
                else:
                    dropped_uncorroborated_mapatlas += 1
            dataset.cameras = kept_ma_filtered

    dropped_osm_surveillance = 0
    if osm_pbf_path is not None:
        surv_nodes = srcs.extract_osm_surveillance_nodes(Path(osm_pbf_path))
        if surv_nodes:
            surv_grid: Dict[tuple, List[tuple]] = {}
            for sla, slo, stags in surv_nodes:
                cell = (int(sla * 500), int(slo * 500))
                surv_grid.setdefault(cell, []).append((sla, slo, stags))
            kept_surv_filtered: List[ing.RawCamera] = []
            for c in dataset.cameras:
                if (
                    c.provenance == "verified"
                    or c.add_override
                    or c.zone_key is not None
                    or c.authority_id in (fmt.AUTH_TFL, fmt.AUTH_ESSEX, fmt.AUTH_NATIONAL_HIGHWAYS)
                ):
                    kept_surv_filtered.append(c)
                    continue
                cy, cx = int(c.lat * 500), int(c.lon * 500)
                hit_surv = None
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        for sla, slo, stags in surv_grid.get((cy + dy, cx + dx), ()):
                            if fmt.haversine_m(c.lat, c.lon, sla, slo) <= 20.0:
                                hit_surv = stags
                                break
                        if hit_surv is not None:
                            break
                    if hit_surv is not None:
                        break
                if hit_surv is not None:
                    dropped_osm_surveillance += 1
                    dataset.rejected_cctv.append(
                        {
                            "source_id": c.source_id,
                            "lat": c.lat,
                            "lon": c.lon,
                            "reason": f"Within 20m of OSM surveillance node ({hit_surv.get('surveillance:type') or hit_surv.get('camera:type') or hit_surv.get('surveillance')})",
                        }
                    )
                else:
                    kept_surv_filtered.append(c)
            dataset.cameras = kept_surv_filtered

    override_audit: List[Dict[str, Any]] = []
    post_snap_tombstones: List[Dict[str, Any]] = []
    if overrides_path is not None:
        entries = ovr.load_overrides_file(overrides_path)
        res = ovr.apply_overrides(dataset, entries)
        dataset = res.dataset
        override_audit = [asdict(a) for a in res.audit]
        post_snap_tombstones = [
            e for e in entries if str(e.get("op", "")).strip().upper() in ("TOMBSTONE", "EXCLUDE_CCTV")
        ]

    if uk_only:
        dataset.cameras = [
            c for c in dataset.cameras if c.region != "EU" and srcs._in_uk_bbox(c.lat, c.lon)
        ]
        zone_gantry_counts: Dict[str, int] = {}
        for c in dataset.cameras:
            if c.zone_key is not None:
                zone_gantry_counts[c.zone_key] = zone_gantry_counts.get(c.zone_key, 0) + 1
        kept_zkeys = {zk for zk, cnt in zone_gantry_counts.items() if cnt >= 2}
        dataset.zones = [z for z in dataset.zones if z.zone_key in kept_zkeys]
        for c in dataset.cameras:
            if c.zone_key is not None and c.zone_key not in kept_zkeys:
                c.zone_key = None
                c.gantry_seq = None
                c.link_dist_m = None
                c.cam_type = fmt.CAM_AVERAGE_SPEED_ZONE

    dropped_overlapping_zones = _dedup_overlapping_unverified_zones(dataset)

    prepared = qa.validate_and_prepare(
        dataset, spacing_m=spacing_m, post_snap_tombstones=post_snap_tombstones
    )
    if auto_grid:
        lat_min_e6, lon_min_e6, eff_cell_size_e6, grid_rows, grid_cols = fmt.compute_auto_grid(
            prepared.packed_cams, cell_size_e6=cell_size_e6
        )
    else:
        lat_min_e6 = fmt.GRID_LAT_MIN_E6
        lon_min_e6 = fmt.GRID_LON_MIN_E6
        eff_cell_size_e6 = fmt.GRID_CELL_SIZE_E6
        grid_rows = fmt.GRID_ROWS
        grid_cols = fmt.GRID_COLS

    blob = fmt.pack_tcdb(
        cams=prepared.packed_cams,
        zones=prepared.packed_zones,
        build_timestamp_utc=ts,
        lat_min_e6=lat_min_e6,
        lon_min_e6=lon_min_e6,
        cell_size_e6=eff_cell_size_e6,
        grid_rows=grid_rows,
        grid_cols=grid_cols,
    )

    out_p = Path(output_path)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_bytes(blob)

    file_sha = hashlib.sha256(blob).hexdigest()
    sha_p = Path(f"{out_p}.sha256")
    sha_p.write_text(f"{file_sha}  {out_p.name}\n", encoding="utf-8")

    # Rule 7: Post-build binary re-read & integrity verification
    parsed = qa.verify_tcdb_file(out_p)

    # Collect unverified path nodes as well for full provenance transparency
    unverified_path_nodes = 0
    for z in parsed.zones:
        for idx in range(z.path_first, z.path_first + z.path_count):
            if parsed.zone_paths[idx].flags & fmt.PATH_FLAG_UNVERIFIED:
                unverified_path_nodes += 1

    report: Dict[str, Any] = {
        "status": "PASS",
        "build_timestamp_utc": ts,
        "output_path": str(out_p),
        "output_sha256_path": str(sha_p),
        "tcdb_size_bytes": len(blob),
        "file_sha256": file_sha,
        "payload_sha256": parsed.header.payload_sha256.hex(),
        "cam_count": parsed.header.cam_count,
        "zone_count": parsed.header.zone_count,
        "zone_path_count": parsed.header.zone_path_count,
        "strpool_size": parsed.header.strpool_size,
        "grid_rows": parsed.header.grid_rows,
        "grid_cols": parsed.header.grid_cols,
        "lat_min_e6": parsed.header.lat_min_e6,
        "lon_min_e6": parsed.header.lon_min_e6,
        "cell_size_e6": parsed.header.cell_size_e6,
        "unverified_path_node_count": unverified_path_nodes,
        "dropped_uncorroborated_mapatlas": dropped_uncorroborated_mapatlas,
        "dropped_osm_surveillance": dropped_osm_surveillance,
        "dropped_overlapping_zones": dropped_overlapping_zones,
        "overrides_applied": override_audit,
        "qa": prepared.qa_report,
    }

    if report_path is not None:
        rep_p = Path(report_path)
        rep_p.parent.mkdir(parents=True, exist_ok=True)
        rep_p.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    return report


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build deterministic TCDB v2 camera database with strict QA gates."
    )
    parser.add_argument("--input", required=True, type=Path, help="Seed/baseline JSON input path")
    parser.add_argument("--overrides", type=Path, default=None, help="Curated overrides JSON path")
    parser.add_argument("--osm-overpass", type=Path, default=None, help="Optional OSM Overpass JSON dump")
    parser.add_argument("--osm-pbf", type=Path, default=None, help="Optional Geofabrik .osm.pbf extract")
    parser.add_argument("--tfl-csv", type=Path, default=None, help="Optional TfL CSV dump")
    parser.add_argument("--tfl-api", type=Path, default=None, help="Optional TfL Unified API Place JSON")
    parser.add_argument("--wales-json", type=Path, default=None, help="Optional GoSafe Wales raw JSON")
    parser.add_argument("--scotland-json", type=Path, default=None, help="Optional Safety Cameras Scotland JSON")
    parser.add_argument("--scm-uk-cameras", type=Path, default=None, help="Optional speedcameramap.uk cameras.json")
    parser.add_argument("--scm-uk-sections", type=Path, default=None, help="Optional speedcameramap.uk sections.json")
    parser.add_argument("--scm-couk-json", type=Path, default=None, help="Optional speedcameramap.co.uk raw JSON")
    parser.add_argument(
        "--scm-couk-zones-only",
        action="store_true",
        help="Keep only SPECS zones (SC/SCM/SCE) and variable cameras from --scm-couk-json",
    )
    parser.add_argument("--mapatlas-geojson", type=Path, default=None, help="Optional MapAtlas GeoJSON (CC BY 4.0)")
    parser.add_argument("--lufop-json", type=Path, default=None, help="Optional Lufop offline JSON (ODbL 1.0)")
    parser.add_argument("--lufop-eu-zip", type=Path, default=None, help="Optional Lufop EU CSV zip (ODbL 1.0)")
    parser.add_argument("--open-gatso-csv", type=Path, default=None, help="Optional Open-GATSO-POI CSV (MIT)")
    parser.add_argument("--uk-dataset-json", type=Path, default=None, help="Optional curated UK cameras dataset JSON")
    parser.add_argument(
        "--uk-only",
        action="store_true",
        help="Restrict output strictly to UK bounding box and exclude EU datasets",
    )
    parser.add_argument("--output", required=True, type=Path, help="Output .tcdb binary path")
    parser.add_argument(
        "--timestamp",
        type=int,
        default=0,
        help="Deterministic build_timestamp_utc (default: 0)",
    )
    parser.add_argument("--report", type=Path, default=None, help="Optional JSON QA/provenance report path")
    parser.add_argument(
        "--spacing-m",
        type=float,
        default=25.0,
        help="Target ZonePathNode densification spacing in metres (default: 25.0)",
    )
    parser.add_argument(
        "--auto-grid",
        action="store_true",
        help="Compute grid bounds dynamically with 1-cell margin over packed coordinates",
    )
    parser.add_argument(
        "--cell-size-e6",
        type=int,
        default=None,
        help="Grid cell size in 1e-6 deg (default: 50000 for UK-only; 100000 for >12 deg auto-grid)",
    )
    parser.add_argument(
        "--corroborate-mapatlas",
        action="store_true",
        help="Drop unverified single-source MapAtlas points lacking non-MapAtlas UK corroboration within 120 m",
    )
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    try:
        report = build_database(
            input_path=args.input,
            output_path=args.output,
            overrides_path=args.overrides,
            osm_overpass_path=args.osm_overpass,
            osm_pbf_path=args.osm_pbf,
            tfl_csv_path=args.tfl_csv,
            tfl_api_path=args.tfl_api,
            wales_json_path=args.wales_json,
            scotland_json_path=args.scotland_json,
            scm_uk_cameras_path=args.scm_uk_cameras,
            scm_uk_sections_path=args.scm_uk_sections,
            scm_couk_json_path=args.scm_couk_json,
            scm_couk_zones_only=args.scm_couk_zones_only,
            mapatlas_geojson_path=args.mapatlas_geojson,
            lufop_json_path=args.lufop_json,
            lufop_eu_zip_path=args.lufop_eu_zip,
            open_gatso_csv_path=args.open_gatso_csv,
            uk_dataset_json_path=args.uk_dataset_json,
            uk_only=args.uk_only,
            timestamp_utc=args.timestamp,
            report_path=args.report,
            spacing_m=args.spacing_m,
            auto_grid=args.auto_grid,
            cell_size_e6=args.cell_size_e6,
            corroborate_mapatlas=args.corroborate_mapatlas,
        )
    except (ovr.OverrideValidationError, qa.QAValidationError, ValueError) as exc:
        print(f"[TCDB BUILD FAILED] {exc}", file=sys.stderr)
        return 2
    print(
        f"[TCDB BUILD OK] {report['output_path']} ({report['tcdb_size_bytes']} B, "
        f"cams={report['cam_count']}, zones={report['zone_count']}, "
        f"paths={report['zone_path_count']}, unverified_cams={report['qa']['unverified_camera_count']}, "
        f"sha256={report['file_sha256'][:16]}...)"
    )
    return 0


if __name__ == "__main__":
    _repo_root = str(Path(__file__).resolve().parents[2])
    if _repo_root not in sys.path:
        sys.path.insert(0, _repo_root)
    raise SystemExit(main())
