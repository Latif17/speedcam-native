# `speedcam-native` Packaging & Lifecycle Guide

## Hard Constraints & Architecture
- **100% Native Runtime**: Zero Python on CID; all hooks/launchers are POSIX `/bin/sh` (`shellcheck`-clean).
- **Zero `/var` Runtime Activity**: Persistent package files reside under `PKG_DIR=/var/local/tesla-custom/plugins/speedcam-native`, while runtime staging/execution occurs strictly inside exec-capable tmpfs `STAGE_DIR=/run/tesla-custom/plugins/speedcam-native`. Hooks verify SHA-256 checksums before copying from `PKG_DIR`, drop `/var` references immediately, and verify zero `/var` FDs are held.
- **Single-Shot Self-Disarming CID Wrapper (`launch-cid.sh`)**: Checks `$STAGE_DIR/armed`, atomically removes `armed` prior to `exec`, sets `SPEEDCAM_DB_PATH="$STAGE_DIR/uk.tcdb"` and `LD_PRELOAD`, and launches `QtCar`. If `QtCar` crashes and Upstart retries, `armed` is already absent so `launch-cid.sh` immediately `exec`s stock `QtCar` without `LD_PRELOAD`.
- **Park-Gate Interlock**: Activation (`on-boot` / `on-enable`) and deactivation (`on-disable`, unless `--force-emergency` with `qtcar` already stopped) require `VAPI_shiftState == 1` (Park) and `VAPI_vehicleSpeed == 0`. `--skip-park-check` is strictly blocked in production.
- **Bench vs. Production**: Hooks never create `/var/local/tesla-custom/bench-mode`, never touch `/dev/fb0`, and never target the bench IC address.

## Host Build & Verification Commands
Run from repo root (`PYTHONPATH=.`):

```sh
# 1. Check Option 1 & Option 2 coexistence
PYTHONPATH=. python3 plugins/speedcam-native/pkg/check_v2_compat.py --json

# 2. Build deterministic .mpk + .mpk.sha256 (requires ARMv7-A hard-float libspeedcam_cid.so)
PYTHONPATH=. python3 plugins/speedcam-native/pkg/build_package.py build \
  --cid-so plugins/speedcam-native/cid/libspeedcam_cid.so \
  --out-dir /tmp/speedcam-native-dist

# Optional: include ARMv7-A libspeedcam_ic.so
PYTHONPATH=. python3 plugins/speedcam-native/pkg/build_package.py build \
  --cid-so plugins/speedcam-native/cid/libspeedcam_cid.so \
  --ic-so plugins/speedcam-native/ic/libspeedcam_ic.so \
  --include-ic \
  --out-dir /tmp/speedcam-native-dist

# 3. Verify .mpk archive integrity, SHA-256 digests, manifest schema, and ELF ABI
PYTHONPATH=. python3 plugins/speedcam-native/pkg/build_package.py verify \
  /tmp/speedcam-native-dist/speedcam-native-1.0.0.mpk
```

## On-CID Lifecycle Commands (`mcu-pkg` & Direct Hooks)
Verify `.mpk.sha256` on host/CID before installing (`sha256sum -c speedcam-native-1.0.0.mpk.sha256`):

```sh
# Install & enable (via mcu-pkg)
mcu-pkg install /tmp/speedcam-native-1.0.0.mpk --enable

# Enable / disable / uninstall (via mcu-pkg)
mcu-pkg enable speedcam-native
mcu-pkg disable speedcam-native
mcu-pkg uninstall speedcam-native --purge

# Standalone hook equivalents (if invoked directly)
/bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-enable
/bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-disable
/bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-uninstall

# Emergency rollback if QtCar is already stopped
/bin/sh /var/local/tesla-custom/plugins/speedcam-native/hooks/on-disable --force-emergency

# Standalone read-only zero-remnant verification (supply stock baseline hash/path)
STOCK_QTCAR_CONF=/run/tesla-custom/state/stock-backups/etc_init_qtcar.conf \
  /bin/sh /path/to/verify-zero-remnants.sh
```

## Option 1 & Option 2 Coexistence Matrix
| Profile | Policy File | `tools/v2` `qtcar.conf` Behavior | `speedcam-native` Behavior | Offline / Network Impact |
| :--- | :--- | :--- | :--- | :--- |
| **Option 1 (`zero-tesla.conf`)** | `OPTION2_QTCAR_PRIVACY=0`, `TM_SERVER_WAN_ALLOW=0` | Does **not** bind-mount `/etc/init/qtcar.conf`. | Bind-mounts `$STAGE_DIR/qtcar.conf` -> `/etc/init/qtcar.conf`; `on-disable` restores unmounted stock state. | **100% Offline** (zero sockets, zero DNS, zero outbound traffic). |
| **Option 2 (`selective-tesla.conf`)** | `OPTION2_QTCAR_PRIVACY=1`, `OPTION2_HERMES_GATEKEEPER=1` | `option2-privacy.sh` bind-mounts `/etc/init/qtcar.conf` with `PRIVACY_BASELINE_AP` and `LD_PRELOAD=.../libqtcar-privacy.so`. | `on-enable`/`on-boot` preserves `PRIVACY_BASELINE_AP` and chains `LD_PRELOAD` via `launch-cid.sh`; `on-disable` restores Option 2's `$RUN_SHIELD/qtcar.conf` bind mount. | **100% Offline**; zero collisions on gatekeeper ports (`4567`, `14567`, `17654`) or Hermes mounts. |

> **Boot-Order Caveat (Option 2)**: `tools/v2/cid/on-boot.sh` executes Stage 4 (`pkg/hooks/boot.d/*`) **before** Stage 6 (`hooks.d/post-boot.d/10-option2-privacy.sh`). Because `tools/v2/cid/bin/option2-privacy.sh` currently checks only `v2-pins/libspeedcam-pins.so`, Stage 6 rebinds `$RUN_SHIELD/qtcar.conf` on Option 2 boot unless `tools/v2` is extended in a separate task or `on-enable` is run post-boot.
