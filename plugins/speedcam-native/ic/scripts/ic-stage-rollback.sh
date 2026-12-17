#!/bin/sh
# 1-command stop-safe rollback for volatile IC staging over `ssh ic`.
# Stops ic (if running), unmounts /etc/init/ic.conf, runs initctl reload-configuration,
# starts stock QtCarCluster, unmounts and removes /tmp/tesla-custom-ic,
# and verifies 0 mounts & 0 files remain.

IC_SSH_CMD="${IC_SSH_CMD:-ssh}"
IC_SSH_TARGET="${IC_SSH_TARGET:-ic}"
IC_STAGE_DIR="${IC_STAGE_DIR:-/tmp/tesla-custom-ic}"
IC_LV_BIN="${IC_LV_BIN:-/usr/local/bin/lv}"
IC_VITALS_URL="${IC_VITALS_URL:-http://127.0.0.1:4035/vitals?raw=true}"

CONFIRM_PARKED=0
FORCE_EMERGENCY=0

usage() {
    printf 'Usage: %s (--i-confirm-prod-ic-parked | --force-emergency)\n' "$0" >&2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --i-confirm-prod-ic-parked)
            CONFIRM_PARKED=1
            ;;
        --force-emergency)
            FORCE_EMERGENCY=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            printf 'ERROR: unknown argument: %s\n' "$1" >&2
            usage
            exit 2
            ;;
    esac
    shift
done

case "$IC_STAGE_DIR" in
    ""|"/"|"/tmp"|"/var"|/var/*)
        printf 'ERROR: invalid IC_STAGE_DIR (must be dedicated subpath outside /var): %s\n' "$IC_STAGE_DIR" >&2
        exit 2
        ;;
esac

if [ "$FORCE_EMERGENCY" -ne 1 ]; then
    if [ "$CONFIRM_PARKED" -ne 1 ]; then
        printf 'ERROR: specify --i-confirm-prod-ic-parked or --force-emergency (when IC is already stopped/blank).\n' >&2
        usage
        exit 2
    fi
    shift_val=""
    if [ -x "$IC_LV_BIN" ]; then
        shift_val="$("$IC_LV_BIN" VAPI_shiftState 1 2>/dev/null | tr -d '"[:space:]')"
    fi
    if [ -z "$shift_val" ] && command -v curl >/dev/null 2>&1; then
        vitals="$(curl -s --max-time 2 "$IC_VITALS_URL" 2>/dev/null || true)"
        if [ -n "$vitals" ]; then
            shift_val="$(printf '%s\n' "$vitals" | sed -n 's/.*"VAPI_shiftState"[[:space:]]*:[[:space:]]*"\?\([A-Za-z0-9_<>-]*\)"\?.*/\1/p' | head -n 1 | tr -d '"[:space:]')"
        fi
    fi
    case "$shift_val" in
        1|P)
            ;;
        *)
            printf 'ERROR: vehicle not in Park (VAPI_shiftState=%s); use --force-emergency only if IC is already stopped/blank.\n' "${shift_val:-unavailable}" >&2
            exit 4
            ;;
    esac
fi

"$IC_SSH_CMD" "$IC_SSH_TARGET" "STAGE_DIR='$IC_STAGE_DIR' FORCE_EMERG='$FORCE_EMERGENCY' sh -s" <<'EOF'
set -u
h="$(hostname 2>/dev/null || true)"
if [ "$h" != "ic" ]; then
    printf 'ERROR: remote hostname is %s (expected ic); aborting rollback.\n' "$h" >&2
    exit 5
fi

if [ "$FORCE_EMERG" -eq 1 ]; then
    ic_stat="$(initctl status ic 2>&1 || true)"
    case "$ic_stat" in
        *start/running*)
            printf 'ERROR: --force-emergency is only permitted when ic is stopped/blank (status=%s); use --i-confirm-prod-ic-parked.\n' "$ic_stat" >&2
            exit 4
            ;;
    esac
fi

# Stop ic before unmounting + reloading Upstart so Upstart 0.6.x reloads stock /etc/init/ic.conf cleanly
case "$(initctl status ic 2>&1 || true)" in
    *start/running*|*start/pre-start*|*start/post-start*|*start/spawning*)
        initctl stop ic || exit 6
        ;;
esac

unmount_attempts=0
while grep -q " /etc/init/ic.conf " /proc/mounts 2>/dev/null; do
    umount /etc/init/ic.conf || exit 6
    unmount_attempts=$((unmount_attempts + 1))
    if [ "$unmount_attempts" -ge 5 ]; then
        printf 'ERROR: stacked /etc/init/ic.conf mounts did not drain\n' >&2
        exit 6
    fi
done

initctl reload-configuration || exit 6
initctl start ic || exit 7

# Wait up to 15 s for running stock QtCarCluster PID
elapsed=0
pid_ok=0
pid=""
while [ "$elapsed" -lt 15 ]; do
    if [ -r /var/run/QtCarCluster.pid ]; then
        pid="$(cat /var/run/QtCarCluster.pid 2>/dev/null || true)"
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            pid_ok=1
            break
        fi
    fi
    sleep 1
    elapsed=$((elapsed + 1))
done

if [ "$pid_ok" -ne 1 ]; then
    printf 'ERROR: stock QtCarCluster PID failed to come up after rollback.\n' >&2
    exit 8
fi

if grep -q " $STAGE_DIR " /proc/mounts 2>/dev/null; then
    umount "$STAGE_DIR" || exit 9
fi
if [ -n "$STAGE_DIR" ] && [ "$STAGE_DIR" != "/" ] && [ -d "$STAGE_DIR" ]; then
    rm -rf "$STAGE_DIR" 2>/dev/null || true
    if [ -d "$STAGE_DIR" ]; then
        rmdir "$STAGE_DIR" || exit 9
    fi
fi

# Verify 0 mounts & 0 files left
if grep -qE " (/etc/init/ic\.conf|$STAGE_DIR) " /proc/mounts 2>/dev/null; then
    printf 'ERROR: stray mount remains after rollback!\n' >&2
    exit 10
fi
if [ -e "$STAGE_DIR" ]; then
    printf 'ERROR: %s still exists after rollback!\n' "$STAGE_DIR" >&2
    exit 10
fi

printf 'Rollback verified clean: stock QtCarCluster running (pid=%s), 0 mounts, 0 files left.\n' "$pid"
EOF
