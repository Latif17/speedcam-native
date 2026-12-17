# `tools/speedcam-native` — Offline TCDB v2 Database Builder & QA Pipeline

Host-side offline tooling only (never deployed to MCU1 CID or IC).

## Architecture & Pipeline

1. `ingest_osm.py`: Parses OSM Overpass JSON (`node[highway=speed_camera]`, `relation[type=enforcement]`, `way[maxspeed][oneway]`), TfL CSV extracts (WGS84 or OSGB36 Easting/Northing), and structured baseline JSON (`plugins/speedcam-native/data/sources/a13_corridor_baseline.json`). Explicitly drops non-enforcement CCTV / TfL JamCam nodes and disambiguates 180-degree camera-facing OSM `direction` tags against `oneway=yes` road tangents.
2. `ingest_sources.py`: Modular offline importers for shared external camera datasets:
   - `--tfl-api`: TfL Unified API Place JSON (`SpeedCam`, `RedLightCam`, `RedLightAndSpeedCam`; rejects `JamCam`/non-enforcement types).
   - `--mapatlas-geojson`: MapAtlas Camera Index GeoJSON (`FeatureCollection` `Point` + `LineString`/`MultiPoint` average-speed sections; converts `km/h` -> `mph`).
   - `--lufop-json`: Offline Lufop API JSON (`lat`/`lng`, `type`, speed limit, `azimut`/`flash`; never embeds or reads API credentials).
   - `--open-gatso-csv`: Open-GATSO-POI Garmin/VAG CSV (`lon, lat, name, comment`; rejects non-camera/fuel/rest/CCTV POIs).
3. `overrides.py`: Applies curated `TOMBSTONE`, `PATCH`, `ADD`, and `EXCLUDE_CCTV` records from `plugins/speedcam-native/data/overrides/uk_cameras_overrides.json`. Every override must include non-empty `reason`, `evidence_ref`, and `verified_date`.
4. `qa_validator.py`: Enforces all 7 build-time QA gates:
   - Road-way snapping `<= 15 m` (when ways cover the area, unless explicit `ADD` override)
   - Dual-carriageway `oneway=yes` bearing alignment `<= 20°`, forbids `BIDIRECTIONAL` on `oneway=yes`, and rejects un-overridden undirected/bidirectional nodes within `60 m` of `oneway=yes`
   - SPECS zone topology (`gantry_count >= 2`, contiguous `0..N-1`, `ENTRY`/`CHECKPOINT`/`EXIT` roles, `150 m <= link_dist_m <= 15000 m`, `<= 65535`, `>= 0.98 * haversine`, uniform `authority_id`, bearing continuity `<= 90°`)
   - Speed-limit freshness (`!= 0` on non-variable/non-red-light-only cameras; `cam == way.maxspeed` unless explicit speed `PATCH` override)
   - Duplicate/type-conflict clustering (`25 m`, `±25°`, `AVERAGE_SPEED_* > RED_LIGHT_SPEED > RED_LIGHT > VARIABLE > FIXED`)
   - Non-enforcement CCTV / JamCam rejection
   - Post-build binary re-read & SHA-256 + CSR monotonicity + `first_cam_idx`/`next_cam_idx` chain verification
5. `tcdb_format.py`: Packs and verifies the frozen `TCDB` v2 binary layout (`Header=128 B`, CSR grid, `CamRecord=32 B`, `ZoneRecord=32 B`, `ZonePathNode=16 B`, 4-byte-aligned UTF-8 string pool, `payload_sha256` at `0x60..0x7F`).

## Building `uk.tcdb` Deterministically (A13 Ground-Truth + TfL Unified API)

```bash
python3 tools/speedcam-native/build_tcdb.py \
  --input plugins/speedcam-native/data/sources/a13_corridor_baseline.json \
  --tfl-api supporting/speedcam/SpeedCam,RedLightCam,RedLightAndSpeedCam.json \
  --overrides plugins/speedcam-native/data/overrides/uk_cameras_overrides.json \
  --output plugins/speedcam-native/data/uk.tcdb \
  --timestamp 1733695500 \
  --report /tmp/uk_tcdb_qa_report.json
```

## Refreshing External Source Dumps

To merge live OSM Overpass, MapAtlas GeoJSON, Lufop JSON, or Open-GATSO-POI CSV dumps:

```bash
python3 tools/speedcam-native/build_tcdb.py \
  --input plugins/speedcam-native/data/sources/a13_corridor_baseline.json \
  --tfl-api supporting/speedcam/SpeedCam,RedLightCam,RedLightAndSpeedCam.json \
  --osm-overpass /path/to/uk_overpass.json \
  --mapatlas-geojson /path/to/mapatlas_uk.geojson \
  --lufop-json /path/to/lufop_uk.json \
  --open-gatso-csv /path/to/open_gatso_uk.csv \
  --overrides plugins/speedcam-native/data/overrides/uk_cameras_overrides.json \
  --output plugins/speedcam-native/data/uk.tcdb \
  --timestamp "$(date -u +%s)" \
  --report /tmp/uk_tcdb_qa_report.json
```

## Auditing `UNVERIFIED` Rows

Any site lacking raw field/Mapillary/OSGB36 confirmation (including undirected TfL Unified API Place records and approximated `16/739526..29`/`34` rows) is tagged with `FLAG_UNVERIFIED` (`0x80`). Inspect `qa.unverified_cameras` and `unverified_path_node_count` in the `--report` JSON output before promoting any `UNVERIFIED` site to `verified`.

## Data Source Licensing & Attribution

- **Transport for London (TfL) Unified API / Speed Camera Dataset:** Powered by TfL Open Data, licensed under the **Open Government Licence (OGL v3.0)** (contains OS data © Crown copyright and database rights).
- **OpenStreetMap (OSM) Overpass:** © OpenStreetMap contributors, licensed under **ODbL 1.0** (Open Database License).
- **Lufop Speed Camera Database:** © Lufop contributors, licensed under **ODbL 1.0** (Open Database License).
- **MapAtlas Camera Index:** © MapAtlas contributors, licensed under **CC BY 4.0** (Creative Commons Attribution 4.0 International).
- **Open-GATSO-POI:** © Open-GATSO-POI contributors, licensed under the **MIT License**.
