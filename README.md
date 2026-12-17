# speedcam-native (Tesla MCU1)

Clean-room C11/C++11 `LD_PRELOAD` speed camera and average-speed warning overlay for **rooted Tesla MCU1** (Tegra 3 `armv7l-linux-gnueabihf`), supporting Center Display (CID) map pins, approach banners, ALSA-ducked chimes, and an optional volatile Instrument Cluster (IC) average-speed capsule + map pins.

> **IMPORTANT — READ BEFORE INSTALLING ON A VEHICLE**
>
> This repository is an extracted snapshot from a personal MCU1 development monorepo. Please read all **Compatibility**, **Known Limitations**, and **Safety & Connectivity Warnings** below before deploying to any car.

---

## 1. Compatibility & Known Limitations

### Verified Firmware Versions
- **Tested & Verified On:** Tesla MCU1 firmware **`2025.20.6`** and **`2025.38.7`** (Qt 4.8.7 + Tegra 3 ARMv7-A hard-float).
- **Firmware ABI Dependency:** `libspeedcam_cid.so` and `libspeedcam_ic.so` resolve 85 CID and 67 IC C++ mangled symbols dynamically via `dlsym()` (failing closed to stock UI if any required symbol is missing) **and** rely on Qt/QtCar opaque struct layouts in [`qtcar_abi.h`](plugins/speedcam-native/cid/qtcar_abi.h) and [`ic_syms.h`](plugins/speedcam-native/ic/ic_syms.h).
- **Hardcoded CID Pointer Offset (`+1064`):** [`speedcam_cid.cpp`](plugins/speedcam-native/cid/speedcam_cid.cpp#L1599-L1600) dereferences `MapMarkerManager + 1064` (`0x428`) for `MapInterface*` during `MapMarkerManager::draw()`. On firmware versions where that class layout differs, `QtCar` can segfault when drawing pins. (The single-shot `armed` launcher wrapper automatically falls back to stock `QtCar` on Upstart retry, but **always verify parked first**.)

### Vehicle Model Limitation (IC Staging)
- **CID (`libspeedcam_cid.so`):** Works in both LHD and RHD (`VehicleUtils::rightHandDrive()`).
- **IC (`libspeedcam_ic.so` + [`ic-stage-deploy.sh`](plugins/speedcam-native/ic/scripts/ic-stage-deploy.sh#L274-L338)):** **Currently hardcodes a Model S `/etc/init/ic.conf` template (`--car ModelS`, `TESLA_NVSKU=0008` `--scale 1.5`).**
  - **Do NOT enable `SPEEDCAM_IC_AUTO_STAGE=1` or run `ic-stage-deploy.sh` on a Model X** (or any unit with a non-matching `/etc/init/ic.conf`) without first adapting `ic-stage-deploy.sh` to match your IC's stock `/etc/init/ic.conf`.
  - IC auto-staging also requires working root `ssh ic` from CID and leaves IC rootfs `dm-verity` completely untouched (stages strictly in `/tmp/tesla-custom-ic` tmpfs).

### Region, Database & Units Caveats
- **Included Database (`uk.tcdb`):** `plugins/speedcam-native/data/uk.tcdb` covers the UK only (7,717 cameras / 60 average-speed zones at the time of snapshot).
- **Metric (`km/h`) Regions:**
  - `VAPI_vehicleSpeedLimit` in [`speedcam_cid.cpp`](plugins/speedcam-native/cid/speedcam_cid.cpp#L1951-L1954) and `sc_format_limit()` in [`speedcam_engine.c`](plugins/speedcam-native/core/speedcam_engine.c#L1882-L1896) currently assume **mph** for speed-limit values (average speed and remaining distance *do* convert to `km` when `GUI_distanceUnits` is metric).
  - [`qa_validator.py`](tools/speedcam-native/qa_validator.py#L98-L133) validates against UK speed limits `{20, 30, 40, 50, 60, 70}` mph, and [`tcdb_format.py`](tools/speedcam-native/tcdb_format.py#L25-L29) defaults to a UK grid unless `--auto-grid` is passed to `build_tcdb.py`.
  - Non-UK users will need to build their own `.tcdb` with `--auto-grid` and adapt the UK speed-limit validator/formatting if using km/h limits.

### Standalone Repo Dependencies
This repo was split out of a larger custom-firmware workspace (`tesla-mcu1-custom-dev`):
- **Core / CID / IC C/C++ builds & host tests** are **100% standalone**.
- **`plugins/speedcam-native/pkg/build_package.py`** and **`check_v2_compat.py`** currently expect `tools.pkg.*` and `tools/v2/` from the parent workspace (only needed if you use `mcu-pkg` `.mpk` packaging). Without `mcu-pkg`, you can still build the `.so` binaries directly and stage/run them manually (see **Manual Installation** below).
- **`tools/speedcam-native/ingest_sources.py`** supports `--osm-overpass`, `--tfl-api`, `--mapatlas-geojson`, `--lufop-json`, and `--open-gatso-csv` standalone, while `--osm-pbf` and `--uk-dataset-json` currently import `tools.speedcam.*` from the parent workspace.

---

## 2. Safety, Telemetry & Connected-Car Warnings

1. **Park-Gate Interlock:** `hooks/on-boot`, `hooks/on-enable`, `hooks/on-disable`, `ic-stage-deploy.sh`, and `ic-stage-rollback.sh` verify the vehicle is in **Park (`VAPI_shiftState=1|P`)** and **0 speed** (`VAPI_vehicleSpeed=0`, or `<invalid>` with `VAPI_driveRailOn=false`) before touching Upstart or restarting `QtCar`/`QtCarCluster`. Never bypass this on a live vehicle.
2. **Single-Shot Self-Disarming Launcher:** `launch-cid.sh` and `launch-ic.sh` atomically consume `state/armed` *before* `exec`ing with `LD_PRELOAD`. If `QtCar` or `QtCarCluster` crashes on startup, Upstart's automatic respawn runs stock `QtCar`/`QtCarCluster` with zero `LD_PRELOAD` in < 200 ms.
3. **Zero `/var` Runtime Activity:** Persistent files live in `/var/local/tesla-custom/plugins/speedcam-native` (read only during boot/enable staging), while all runtime execution, `.tcdb` reads, PNG materialization, and state live in tmpfs (`/run/tesla-custom/plugins/speedcam-native` on CID; `/tmp/tesla-custom-ic` on IC) so `/var` can cleanly unmount on sleep.
4. **Telemetry & Service-Status Warning:** Stopping/restarting `qtcar` or `ic` via `initctl` triggers Upstart `post-stop` (`ReportStopped` -> `QtCarMonitor`) and modifies `/etc/init/qtcar.conf` / `/etc/init/ic.conf` via volatile bind-mounts while active. On connected vehicles without an outbound firewall/privacy shield, Tesla diagnostics/service tooling can observe process restarts, crashlogs, or custom processes. Proceed at your own risk and always back up your vehicle's `/var/etc/openvpn/` and `/var/etc/saccess/` credentials offline first.
5. **No Warranty / Public Road Responsibility:** This software is provided as-is for educational/research use on hardware you own. Do not rely on speed camera alerts for safe driving or legal compliance.

---

## 3. Repository Layout

```text
plugins/speedcam-native/
  core/     C11 spatial engine, TCDB v2 reader, route corridor matcher, TSIC/TSIP protocol
  cid/      C++11/C11 CID LD_PRELOAD overlay (pins, banner, ALSA-ducked chime, TSIC/TSIP UDP)
  ic/       C++11/C11 IC LD_PRELOAD overlay + volatile IC staging/rollback scripts
  hooks/    POSIX /bin/sh lifecycle hooks (on-boot, on-enable, on-disable, on-uninstall, launch-cid.sh)
  data/     Prebuilt uk.tcdb + sha256, A13 baseline JSON, curated UK overrides JSON
  pkg/      mcu-pkg recipe/packaging helpers (requires parent tools.pkg/tools.v2)
tools/speedcam-native/
  Offline Python TCDB v2 database builder, importers, and QA validator (host-only)
tests/speedcam_native/
  C host unit/ASan tests + pytest suites
config.env.example
```

---

## 4. Building & Testing on Host

### Run Host Unit Tests (macOS / Linux)
```sh
make -C plugins/speedcam-native/core clean test asan
make -C plugins/speedcam-native/cid clean-host syntax test
make -C plugins/speedcam-native/ic clean-host syntax test
```

Run offline Python DB/core tests (requires `pytest`):
```sh
PYTHONPATH=. pytest tests/speedcam_native/core/ tests/speedcam_native/db/ -v
```

*(Optional)* If you have extracted your own MCU1 firmware rootfs (`2025.20.6` / `2025.38.7`), you can run symbol parity checks:
```sh
MCU1_FW_2025_20_6_ROOT=/path/to/2025.20.6-rootfs \
  PYTHONPATH=. pytest tests/speedcam_native/cid/test_cid_parity.py tests/speedcam_native/ic/test_ic_parity.py -v
```

### Cross-Compile ARMv7-A Hard-Float Binaries for MCU1 (Tegra 3)
Requires `arm-linux-gnueabihf-gcc` / `arm-linux-gnueabihf-g++` (GCC 7+ recommended for matching MCU1 `libstdc++` CXX11 ABI) **or** Docker image `tesla-gcc7-armhf:18.04`:
```sh
# Example toolchain image build (Ubuntu 18.04 armhf cross-compiler):
# docker build -t tesla-gcc7-armhf:18.04 -f - . <<'EOF'
# FROM ubuntu:18.04
# RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
#     gcc-7-arm-linux-gnueabihf g++-7-arm-linux-gnueabihf g++-arm-linux-gnueabihf \
#     libc6-dev-armhf-cross binutils-arm-linux-gnueabihf make && rm -rf /var/lib/apt/lists/*
# EOF

make -C plugins/speedcam-native/cid arm
make -C plugins/speedcam-native/ic arm
```
Outputs:
- `plugins/speedcam-native/cid/build-arm/libspeedcam_cid.so`
- `plugins/speedcam-native/ic/build-arm/libspeedcam_ic.so`

Verify ELF architecture before deploying (`ELF 32-bit LSB shared object, ARM, EABI5`, hard-float):
```sh
file plugins/speedcam-native/cid/build-arm/libspeedcam_cid.so
```

---

## 5. Manual Installation on a Rooted MCU1 CID (Without `mcu-pkg`)

Ensure the car is **parked** (`VAPI_shiftState=1`/`P`) and back up stock `/etc/init/qtcar.conf` first.

1. **Copy persistent plugin files onto CID `/var/local/tesla-custom/plugins/speedcam-native/`:**
   - `lib/libspeedcam_cid.so`
   - `data/uk.tcdb` and `data/uk.tcdb.sha256`
   - `hooks/*` (`chmod 0755`)
   - *(Optional, Model S only)* `lib/libspeedcam_ic.so` and `bin/{launch-ic.sh,ic-stage-deploy.sh,ic-stage-rollback.sh,ic-boot-stage.sh}` (`chmod 0755`)
   - *(Optional)* Copy `config.env.example` to `config.env` (`chmod 0644`) and edit settings.

2. **Create an integrity manifest (`data/payload.sha256`):**
   `hooks/common.sh` (`scn_verify_pkg_payload`) fails closed unless `manifest.json` or `data/payload.sha256` verifies every file:
   ```sh
   cd /var/local/tesla-custom/plugins/speedcam-native
   sha256sum lib/libspeedcam_cid.so data/uk.tcdb data/uk.tcdb.sha256 hooks/* > data/payload.sha256
   # Include lib/libspeedcam_ic.so and bin/* in payload.sha256 if staging IC files as well
   ```

3. **Enable live (while parked):**
   ```sh
   /bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-enable
   ```
   Verify `QtCar` is running with `libspeedcam_cid.so` mapped (and zero `/var` FDs):
   ```sh
   pid=$(pgrep -x QtCar)
   grep speedcam /proc/"$pid"/maps
   ls -l /proc/"$pid"/fd | grep tesla-custom || echo "0 /var FDs (good)"
   ```

4. **Boot persistence:** Call `/bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-boot --boot` from your own boot hook (before or after Upstart `qtcar` starts — `--boot-wait` handles cold-boot timing).

5. **Disable / Clean Uninstall:**
   ```sh
   /bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-disable
   /bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-uninstall
   ```

---

## 6. Building a Custom `.tcdb` Database

See [`tools/speedcam-native/README.md`](tools/speedcam-native/README.md) for the full offline pipeline (`build_tcdb.py`), QA gates, and source importers (`--osm-overpass`, `--mapatlas-geojson`, `--lufop-json`, `--open-gatso-csv`). For coordinates outside the UK bounding box, pass `--auto-grid`.

---

## 7. Data & Asset Licensing Notice

- **OpenStreetMap (OSM):** © OpenStreetMap contributors — **ODbL 1.0**.
- **Lufop:** © Lufop contributors — **ODbL 1.0**.
- **Transport for London (TfL):** Powered by TfL Open Data — **Open Government Licence (OGL v3.0)** (contains OS data © Crown copyright and database rights).
- **MapAtlas:** © MapAtlas contributors — **CC BY 4.0**.
- **Open-GATSO-POI:** © Open-GATSO-POI contributors — **MIT License**.
- **UI PNG Assets (`embedded_assets.h`, `embedded_ic_assets.h`):** Currently embed icons extracted from Tesla MCU2 `2024.8.9` UI assets (`gen_assets.py` / `gen_ic_assets.py`). If you redistribute prebuilt binaries or mirror this repository publicly, replace these with original clean-room icons first.
