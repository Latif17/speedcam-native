#!/bin/sh
# Cold-boot volatile IC staging helper (executed asynchronously from CID on-boot).
# Opt-in only via SPEEDCAM_IC_AUTO_STAGE=1 in config.env. Stages libspeedcam_ic.so
# from CID tmpfs into IC volatile tmpfs (/tmp/tesla-custom-ic) after verifying
# remote hostname == ic, dm-verity health (if present), Park + speed==0, and skipping
# if IC already runs a healthy instance with the identical SHA-256.
# With --watch (or IC_BOOT_WATCH=1), transitions after the initial boot burst
# into a low-frequency parked watcher so an IC that cold-boots later (e.g. after
# an asymmetric overnight CID wake) is automatically re-staged cleanly.
set -u

SCRIPT_DIR="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
STAGE_DIR="${STAGE_DIR:-$SCRIPT_DIR}"
CONFIG_PATH="${IC_BOOT_CONFIG_PATH:-${STAGE_DIR}/config.env}"
SO_PATH="${IC_BOOT_SO_PATH:-${SCRIPT_DIR}/libspeedcam_ic.so}"
LAUNCHER_PATH="${IC_BOOT_LAUNCHER_PATH:-${SCRIPT_DIR}/launch-ic.sh}"
DEPLOY_SCRIPT="${IC_BOOT_DEPLOY_SCRIPT:-${SCRIPT_DIR}/ic-stage-deploy.sh}"

IC_SSH_CMD="${IC_SSH_CMD:-ssh}"
IC_SSH_TARGET="${IC_SSH_TARGET:-ic}"
IC_STAGE_DIR="${IC_STAGE_DIR:-/tmp/tesla-custom-ic}"
IC_LV_BIN="${IC_LV_BIN:-/usr/local/bin/lv}"
ATTEMPTS="${IC_BOOT_STAGE_ATTEMPTS:-12}"
SLEEP_SEC="${IC_BOOT_STAGE_SLEEP_SEC:-5}"
WATCH_MODE="${IC_BOOT_WATCH:-0}"
WATCH_SLEEP_SEC="${IC_BOOT_WATCH_SLEEP_SEC:-30}"
MAX_WATCH_CYCLES="${IC_BOOT_WATCH_MAX_CYCLES:-0}"
PID_FILE="${IC_BOOT_WATCH_PID_FILE:-${STAGE_DIR}/state/ic-watch.pid}"

_ibs_usage() {
    printf 'Usage: ic-boot-stage.sh [--watch|-h|--help]\n'
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --watch)
            WATCH_MODE=1
            shift
            ;;
        -h|--help)
            _ibs_usage
            exit 0
            ;;
        *)
            printf '[ic-boot-stage] unknown argument: %s\n' "$1" >&2
            _ibs_usage >&2
            exit 2
            ;;
    esac
done

is_auto_stage_enabled() {
    if [ "${SPEEDCAM_IC_AUTO_STAGE:-0}" = "1" ]; then
        return 0
    fi
    if [ -n "$CONFIG_PATH" ] && [ -f "$CONFIG_PATH" ] && [ ! -L "$CONFIG_PATH" ] && [ -r "$CONFIG_PATH" ]; then
        if grep -Eq '^[[:space:]]*SPEEDCAM_IC_AUTO_STAGE=1([[:space:]]*#.*)?$' "$CONFIG_PATH" 2>/dev/null; then
            return 0
        fi
    fi
    return 1
}

if ! is_auto_stage_enabled; then
    exit 0
fi

if [ ! -r "$SO_PATH" ] || [ ! -r "$LAUNCHER_PATH" ] || [ ! -r "$DEPLOY_SCRIPT" ]; then
    printf '[ic-boot-stage] missing IC stage artifacts under %s\n' "$SCRIPT_DIR" >&2
    exit 1
fi

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

LOCAL_SO_SHA="$(sha256_file "$SO_PATH")" || exit 1

CFG_ARG=""
if [ -n "$CONFIG_PATH" ] && [ -f "$CONFIG_PATH" ] && [ ! -L "$CONFIG_PATH" ] && [ -r "$CONFIG_PATH" ]; then
    CFG_ARG="$CONFIG_PATH"
fi

_SLEEP_PID=""
_ibs_pid_written=0

_ibs_cleanup() {
    if [ -n "$_SLEEP_PID" ]; then
        kill -TERM "$_SLEEP_PID" 2>/dev/null || true
        wait "$_SLEEP_PID" 2>/dev/null || true
        _SLEEP_PID=""
    fi
    if [ "$_ibs_pid_written" -eq 1 ] && [ -f "$PID_FILE" ]; then
        _cur_pf="$(tr -d '[:space:]' < "$PID_FILE" 2>/dev/null || true)"
        if [ "$_cur_pf" = "$$" ]; then
            rm -f "$PID_FILE" 2>/dev/null || true
        fi
        _ibs_pid_written=0
    fi
}

_ibs_on_sig() {
    _ibs_cleanup
    exit 0
}

trap '_ibs_cleanup' EXIT
trap '_ibs_on_sig' TERM INT HUP

_ibs_sleep() {
    _sec="$1"
    if [ "$_sec" -le 0 ] 2>/dev/null; then
        return 0
    fi
    sleep "$_sec" &
    _SLEEP_PID="$!"
    wait "$_SLEEP_PID" 2>/dev/null || true
    _SLEEP_PID=""
}

local_cid_in_park_if_known() {
    if [ ! -x "$IC_LV_BIN" ]; then
        return 0
    fi
    _sv="$("$IC_LV_BIN" VAPI_shiftState 2>/dev/null | tr -d '"\r\n[:space:]' || true)"
    case "$_sv" in
        ""|"P"|"1"|"<invalid>"|"SNA")
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

probe_and_stage_once() {
    probe_rc=0
    "$IC_SSH_CMD" "$IC_SSH_TARGET" "STAGE_DIR='$IC_STAGE_DIR' EXP_SHA='$LOCAL_SO_SHA' sh -s" >/dev/null 2>&1 <<'EOF' || probe_rc=$?
set -u
h="$(hostname 2>/dev/null || true)"
if [ "$h" != "ic" ]; then
    exit 5
fi
if command -v dmsetup >/dev/null 2>&1; then
    vbad="$(dmsetup status 2>/dev/null | awk '/verity/ { if ($NF != "V") { print $NF; exit } }')"
    if [ -n "$vbad" ]; then
        exit 5
    fi
fi
if [ -f "${STAGE_DIR}/state/healthy" ] && [ -f "${STAGE_DIR}/libspeedcam_ic.so" ] && \
   grep -q " /etc/init/ic.conf " /proc/mounts 2>/dev/null; then
    cur_sha="$(sha256sum "${STAGE_DIR}/libspeedcam_ic.so" 2>/dev/null | awk '{print $1}')"
    if [ -n "$cur_sha" ] && [ "$cur_sha" = "$EXP_SHA" ]; then
        exit 42
    fi
fi
exit 0
EOF

    if [ "$probe_rc" -eq 42 ]; then
        return 42
    fi
    if [ "$probe_rc" -eq 5 ]; then
        printf '[ic-boot-stage] remote safety gate rejected target (expected hostname=ic, verity=V)\n' >&2
        return 5
    fi
    if [ "$probe_rc" -eq 0 ]; then
        deploy_rc=0
        if [ -n "$CFG_ARG" ]; then
            IC_SSH_CMD="$IC_SSH_CMD" IC_SSH_TARGET="$IC_SSH_TARGET" IC_STAGE_DIR="$IC_STAGE_DIR" \
                /bin/sh "$DEPLOY_SCRIPT" --i-confirm-prod-ic-parked --visual \
                --so "$SO_PATH" --launcher "$LAUNCHER_PATH" --config "$CFG_ARG" || deploy_rc=$?
        else
            IC_SSH_CMD="$IC_SSH_CMD" IC_SSH_TARGET="$IC_SSH_TARGET" IC_STAGE_DIR="$IC_STAGE_DIR" \
                /bin/sh "$DEPLOY_SCRIPT" --i-confirm-prod-ic-parked --visual \
                --so "$SO_PATH" --launcher "$LAUNCHER_PATH" || deploy_rc=$?
        fi
        if [ "$deploy_rc" -eq 0 ]; then
            return 0
        fi
        if [ "$deploy_rc" -eq 5 ]; then
            return 5
        fi
        return 1
    fi
    return 1
}

if [ "$WATCH_MODE" -eq 1 ]; then
    _ibs_pid_dir="$(dirname -- "$PID_FILE")"
    if [ ! -d "$_ibs_pid_dir" ]; then
        mkdir -p "$_ibs_pid_dir" 2>/dev/null || true
    fi
    if [ -d "$_ibs_pid_dir" ] && [ ! -L "$_ibs_pid_dir" ] && [ ! -L "$PID_FILE" ]; then
        printf '%s\n' "$$" > "${PID_FILE}.tmp.$$" 2>/dev/null && \
            mv -f "${PID_FILE}.tmp.$$" "$PID_FILE" 2>/dev/null && \
            _ibs_pid_written=1 || rm -f "${PID_FILE}.tmp.$$" 2>/dev/null || true
    fi
fi

_ibs_burst_done=0
attempt=0
while [ "$attempt" -lt "$ATTEMPTS" ]; do
    attempt=$((attempt + 1))
    _once_rc=0
    probe_and_stage_once || _once_rc=$?

    if [ "$_once_rc" -eq 42 ] || [ "$_once_rc" -eq 0 ]; then
        _ibs_burst_done=1
        if [ "$WATCH_MODE" -ne 1 ]; then
            exit 0
        fi
        break
    fi
    if [ "$_once_rc" -eq 5 ]; then
        exit 5
    fi

    if [ "$attempt" -lt "$ATTEMPTS" ]; then
        _ibs_sleep "$SLEEP_SEC"
    fi
done

if [ "$WATCH_MODE" -ne 1 ]; then
    printf '[ic-boot-stage] warning: IC auto-stage did not complete after %s attempts\n' "$ATTEMPTS" >&2
    exit 0
fi

if [ "$_ibs_burst_done" -ne 1 ]; then
    printf '[ic-boot-stage] initial %s attempts did not stage IC; entering parked watcher\n' "$ATTEMPTS" >&2
fi

_watch_cycles=0
while true; do
    if [ "$MAX_WATCH_CYCLES" -gt 0 ] 2>/dev/null && [ "$_watch_cycles" -ge "$MAX_WATCH_CYCLES" ]; then
        exit 0
    fi
    _ibs_sleep "$WATCH_SLEEP_SEC"
    _watch_cycles=$((_watch_cycles + 1))

    if [ ! -d "$STAGE_DIR" ] || [ ! -r "$SO_PATH" ] || [ ! -r "$LAUNCHER_PATH" ] || [ ! -r "$DEPLOY_SCRIPT" ]; then
        exit 0
    fi
    if ! is_auto_stage_enabled; then
        exit 0
    fi
    if ! local_cid_in_park_if_known; then
        continue
    fi

    _watch_rc=0
    probe_and_stage_once || _watch_rc=$?
    if [ "$_watch_rc" -eq 5 ]; then
        exit 5
    fi
done
