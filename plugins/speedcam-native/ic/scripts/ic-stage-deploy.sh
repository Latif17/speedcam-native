#!/bin/sh
# Stage 2/3 volatile deployment on production IC (executed on CID via `ssh ic`).
# Requires explicit --i-confirm-prod-ic-parked, Park + speed==0 interlock,
# dedicated tmpfs /tmp/tesla-custom-ic (zero /var writes) with tesla-owned state/,
# single-shot armed launch-ic.sh wrapper, Upstart stop->reload-configuration->start,
# 25 s health gate, and automatic rollback on failure.
#
# NOTE (Telemetry): stopping/restarting `ic` triggers Upstart `post-stop` ->
# `ReportStopped` (`printf "qtcar-cluster" | socat - UDP:224.0.0.26:4999`)
# consumed by `QtCarMonitor`. Audit `.crashlogs` and `QtCarMonitor` before going online.

SCRIPT_DIR="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
IC_SSH_CMD="${IC_SSH_CMD:-ssh}"
IC_SSH_TARGET="${IC_SSH_TARGET:-ic}"
IC_STAGE_DIR="${IC_STAGE_DIR:-/tmp/tesla-custom-ic}"
IC_LV_BIN="${IC_LV_BIN:-/usr/local/bin/lv}"
IC_VITALS_URL="${IC_VITALS_URL:-http://127.0.0.1:4035/vitals?raw=true}"
ROLLBACK_SCRIPT="${ROLLBACK_SCRIPT:-$SCRIPT_DIR/ic-stage-rollback.sh}"

CONFIRM_PARKED=0
MODE=""
SO_PATH=""
CONFIG_PATH=""
LAUNCHER_PATH="$SCRIPT_DIR/launch-ic.sh"

usage() {
    printf 'Usage: %s --i-confirm-prod-ic-parked (--dry-run | --visual) [--so PATH] [--launcher PATH] [--config PATH] [--stage-dir DIR]\n' "$0" >&2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --i-confirm-prod-ic-parked)
            CONFIRM_PARKED=1
            ;;
        --dry-run)
            MODE="dryrun"
            ;;
        --visual)
            MODE="visual"
            ;;
        --so)
            shift
            if [ "$#" -eq 0 ]; then
                usage
                exit 2
            fi
            SO_PATH="$1"
            ;;
        --launcher)
            shift
            if [ "$#" -eq 0 ]; then
                usage
                exit 2
            fi
            LAUNCHER_PATH="$1"
            ;;
        --config)
            shift
            if [ "$#" -eq 0 ]; then
                usage
                exit 2
            fi
            CONFIG_PATH="$1"
            ;;
        --stage-dir)
            shift
            if [ "$#" -eq 0 ]; then
                usage
                exit 2
            fi
            IC_STAGE_DIR="$1"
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

if [ "$CONFIRM_PARKED" -ne 1 ] || [ -z "$MODE" ]; then
    printf 'ERROR: explicit --i-confirm-prod-ic-parked and (--dry-run | --visual) are required.\n' >&2
    usage
    exit 2
fi

case "$IC_STAGE_DIR" in
    ""|"/"|"/tmp"|"/var"|/var/*)
        printf 'ERROR: invalid IC_STAGE_DIR (must be dedicated subpath outside /var): %s\n' "$IC_STAGE_DIR" >&2
        exit 2
        ;;
esac

if [ -z "$SO_PATH" ]; then
    SO_PATH="$SCRIPT_DIR/../build-arm/libspeedcam_ic.so"
fi

if [ ! -r "$SO_PATH" ] || [ ! -r "$LAUNCHER_PATH" ]; then
    printf 'ERROR: missing artifact: so=%s launcher=%s\n' "$SO_PATH" "$LAUNCHER_PATH" >&2
    exit 3
fi

if [ -n "$CONFIG_PATH" ]; then
    if [ -L "$CONFIG_PATH" ] || [ ! -f "$CONFIG_PATH" ] || [ ! -r "$CONFIG_PATH" ]; then
        printf 'ERROR: invalid or symlinked --config file: %s\n' "$CONFIG_PATH" >&2
        exit 3
    fi
fi

check_park_and_zero_speed() {
    shift_val=""
    speed_val=""
    rail_val=""
    vitals=""
    if [ -x "$IC_LV_BIN" ]; then
        shift_val="$("$IC_LV_BIN" VAPI_shiftState 1 2>/dev/null | tr -d '"[:space:]')"
        speed_val="$("$IC_LV_BIN" VAPI_vehicleSpeed 1 2>/dev/null | tr -d '"[:space:]')"
    fi
    if [ -z "$shift_val" ] && command -v curl >/dev/null 2>&1; then
        vitals="$(curl -s --max-time 2 "$IC_VITALS_URL" 2>/dev/null || true)"
        if [ -n "$vitals" ]; then
            shift_val="$(printf '%s\n' "$vitals" | sed -n 's/.*"VAPI_shiftState"[[:space:]]*:[[:space:]]*"\?\([A-Za-z0-9_<>-]*\)"\?.*/\1/p' | head -n 1 | tr -d '"[:space:]')"
            speed_val="$(printf '%s\n' "$vitals" | sed -n 's/.*"VAPI_vehicleSpeed"[[:space:]]*:[[:space:]]*"\?\([A-Za-z0-9_.<>-]*\)"\?.*/\1/p' | head -n 1 | tr -d '"[:space:]')"
        fi
    fi

    case "$shift_val" in
        1|P)
            ;;
        *)
            printf 'ERROR: vehicle not in Park (VAPI_shiftState=%s); refusing IC operation.\n' "${shift_val:-unavailable}" >&2
            return 1
            ;;
    esac

    case "$speed_val" in
        "<invalid>"|SNA)
            if [ -x "$IC_LV_BIN" ]; then
                rail_val="$("$IC_LV_BIN" VAPI_driveRailOn 1 2>/dev/null | tr -d '"[:space:]' | tr 'A-F' 'a-f')"
            fi
            if [ -z "$rail_val" ] && command -v curl >/dev/null 2>&1; then
                if [ -z "$vitals" ]; then
                    vitals="$(curl -s --max-time 2 "$IC_VITALS_URL" 2>/dev/null || true)"
                fi
                if [ -n "$vitals" ]; then
                    rail_val="$(printf '%s\n' "$vitals" | sed -n 's/.*"VAPI_driveRailOn"[[:space:]]*:[[:space:]]*"\?\([A-Za-z0-9_<>-]*\)"\?.*/\1/p' | head -n 1 | tr -d '"[:space:]' | tr 'A-F' 'a-f')"
                fi
            fi
            case "$rail_val" in
                false|0)
                    return 0
                    ;;
                *)
                    printf 'ERROR: vehicle speed unavailable (VAPI_vehicleSpeed=%s, VAPI_driveRailOn=%s); refusing.\n' "${speed_val:-unavailable}" "${rail_val:-unavailable}" >&2
                    return 1
                    ;;
            esac
            ;;
    esac

    if ! awk -v s="$speed_val" 'BEGIN { exit !(s ~ /^-?[0-9]+(\.[0-9]+)?$/ && (s + 0) >= 0 && (s + 0) < 0.01) }'; then
        printf 'ERROR: vehicle speed is non-zero or unavailable (VAPI_vehicleSpeed=%s); refusing.\n' "${speed_val:-unavailable}" >&2
        return 1
    fi
    return 0
}

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

cleanup_partial_stage() {
    "$IC_SSH_CMD" "$IC_SSH_TARGET" "STAGE_DIR='$IC_STAGE_DIR' sh -s" >/dev/null 2>&1 <<'EOF' || true
set -u
if grep -q " $STAGE_DIR " /proc/mounts 2>/dev/null; then
    umount "$STAGE_DIR" || true
fi
if [ -n "$STAGE_DIR" ] && [ "$STAGE_DIR" != "/" ] && [ -d "$STAGE_DIR" ]; then
    rm -rf "$STAGE_DIR" 2>/dev/null || true
fi
EOF
}

check_park_and_zero_speed || exit 4

LOCAL_SO_SHA="$(sha256_file "$SO_PATH")"
LOCAL_LAUNCHER_SHA="$(sha256_file "$LAUNCHER_PATH")"
LOCAL_CONFIG_SHA=""
if [ -n "$CONFIG_PATH" ]; then
    LOCAL_CONFIG_SHA="$(sha256_file "$CONFIG_PATH")"
fi

# Pre-check remote target identity strictly (impossible to touch bench Pi)
"$IC_SSH_CMD" "$IC_SSH_TARGET" sh -s <<'EOF' || exit 5
set -u
h="$(hostname 2>/dev/null || true)"
if [ "$h" != "ic" ]; then
    printf 'ERROR: remote hostname is %s (expected ic); aborting.\n' "$h" >&2
    exit 5
fi
if [ ! -x /usr/tesla/UI/bin/QtCarCluster ]; then
    printf 'ERROR: /usr/tesla/UI/bin/QtCarCluster missing on remote host.\n' >&2
    exit 5
fi
EOF

# Mount dedicated exec-capable tmpfs outside /var and create UID-tesla state/ and assets/ subdirs
"$IC_SSH_CMD" "$IC_SSH_TARGET" "STAGE_DIR='$IC_STAGE_DIR' sh -s" <<'EOF' || exit 6
set -u
mkdir -p "$STAGE_DIR" || exit 6
if ! grep -q " $STAGE_DIR " /proc/mounts; then
    mount -t tmpfs -o mode=0755,nosuid,nodev,size=16m tmpfs "$STAGE_DIR" || exit 6
fi
chmod 0755 "$STAGE_DIR" || exit 6
mkdir -p "$STAGE_DIR/state" || exit 6
chown tesla:tesla "$STAGE_DIR/state" || exit 6
chmod 0750 "$STAGE_DIR/state" || exit 6
mkdir -p "$STAGE_DIR/assets" || exit 6
chown tesla:tesla "$STAGE_DIR/assets" || exit 6
chmod 0755 "$STAGE_DIR/assets" || exit 6
rm -f "$STAGE_DIR/config.env"
EOF

# Stream binary, launcher, and optional config.env over SSH into tmpfs (root:root, zero /var touch)
if ! "$IC_SSH_CMD" "$IC_SSH_TARGET" "cat > '$IC_STAGE_DIR/libspeedcam_ic.so' && chown root:root '$IC_STAGE_DIR/libspeedcam_ic.so' && chmod 0755 '$IC_STAGE_DIR/libspeedcam_ic.so'" < "$SO_PATH"; then
    cleanup_partial_stage
    exit 7
fi
if ! "$IC_SSH_CMD" "$IC_SSH_TARGET" "cat > '$IC_STAGE_DIR/launch-ic.sh' && chown root:root '$IC_STAGE_DIR/launch-ic.sh' && chmod 0755 '$IC_STAGE_DIR/launch-ic.sh'" < "$LAUNCHER_PATH"; then
    cleanup_partial_stage
    exit 7
fi
if [ -n "$CONFIG_PATH" ]; then
    if ! "$IC_SSH_CMD" "$IC_SSH_TARGET" "cat > '$IC_STAGE_DIR/config.env' && chown root:root '$IC_STAGE_DIR/config.env' && chmod 0644 '$IC_STAGE_DIR/config.env'" < "$CONFIG_PATH"; then
        cleanup_partial_stage
        exit 7
    fi
fi

DRYRUN_VAL=0
[ "$MODE" = "dryrun" ] && DRYRUN_VAL=1

check_park_and_zero_speed || {
    cleanup_partial_stage
    exit 4
}

"$IC_SSH_CMD" "$IC_SSH_TARGET" \
    "STAGE_DIR='$IC_STAGE_DIR' EXP_SO_SHA='$LOCAL_SO_SHA' EXP_LAUNCHER_SHA='$LOCAL_LAUNCHER_SHA' EXP_CONFIG_SHA='$LOCAL_CONFIG_SHA' DRYRUN_VAL='$DRYRUN_VAL' sh -s" <<'EOF'
set -u
got_so="$(sha256sum "$STAGE_DIR/libspeedcam_ic.so" | awk '{print $1}')"
got_la="$(sha256sum "$STAGE_DIR/launch-ic.sh" | awk '{print $1}')"
if [ "$got_so" != "$EXP_SO_SHA" ] || [ "$got_la" != "$EXP_LAUNCHER_SHA" ]; then
    printf 'ERROR: remote SHA-256 mismatch on IC!\n' >&2
    exit 8
fi
if [ -n "${EXP_CONFIG_SHA:-}" ]; then
    got_cfg="$(sha256sum "$STAGE_DIR/config.env" | awk '{print $1}')"
    if [ "$got_cfg" != "$EXP_CONFIG_SHA" ]; then
        printf 'ERROR: remote config.env SHA-256 mismatch on IC!\n' >&2
        exit 8
    fi
fi

cat > "$STAGE_DIR/ic.conf" <<EOCONF
description "Run Instrument Cluster (volatile speedcam-native stage)"

start on started x
stop on stopping x

respawn
nice -15

pre-start script
    boot-time-hack ic-pre-start-begin
    . /etc/tesla.env
    . \$TESLA_BIN/RunQtCar.vars
    if [ ! -d "\$TESLA_HOME/.Tesla" ] ; then
        mkdir -p "\$TESLA_HOME/.Tesla"
    fi
    /usr/bin/chown-recursive-smarter.sh "\$TESLA_USER" "\$TESLA_HOME/.Tesla" || true

    check_file_is_bad() {
        if [ ! -e "\$1" ] ; then return 1 ; fi
        if [ ! -f "\$1" ] ; then return 0 ; fi
        if [ "\$(stat -c %U "\$1")" != "\$TESLA_USER" ] ; then return 0 ; fi
        sudo -u "\$TESLA_USER" [ ! -w "\$1" -o ! -r "\$1" ]
    }

    FILES="\$TESLA_HOME/.Tesla/data/\${QCAPP}Settings.db \$TESLA_HOME/.Tesla/data/\${QCAPP}Settings.db-journal"
    MOVE_ASIDE=0
    for file in \$FILES ; do
        if check_file_is_bad "\$file" ; then
            echo "DB or journal file is bad, moving aside: \$file" >&2
            MOVE_ASIDE=1
        fi
    done
    if [ "\$MOVE_ASIDE" = 1 ] ; then
        mkdir -p "\$TESLA_HOME/bad_dbs" || echo "Could not create bad_dbs dir" >&2
        mv -f --backup=t \$FILES "\$TESLA_HOME/bad_dbs" || true
    fi

    echo "\$QCAPP starting"
    boot-time-hack ic-pre-start-end
end script

script
    boot-time-hack ic-begin
    ionice -c 1 -p \$\$
    . /etc/tesla.env
    . \$TESLA_BIN/RunQtCar.vars
    \$TESLA_BIN/ensure-font-cache || echo "could not update font cache" >&2
    QCOPTS="\$QCOPTS --rate 50 --fps --car ModelS"
    ICOPTS="--rotate 180"
    [ "\$TESLA_NVSKU" = "0008" ] && ICOPTS="--scale 1.5"
    QCOPTS="\$QCOPTS \$ICOPTS"
    export IC_STAGE_DIR="$STAGE_DIR"
    export SPEEDCAM_IC_DRYRUN="$DRYRUN_VAL"
    export SPEEDCAM_IC_HEALTHY_PATH="$STAGE_DIR/state/healthy"
    boot-time-hack ic-qtcarcluster-launch
    exec start-stop-daemon --make-pidfile --pidfile "/var/run/\$QCAPP.pid" --nicelevel "\$QCNICE" --start -d "\$TESLA_BIN" -c "\$QCUSER" --exec "$STAGE_DIR/launch-ic.sh" -- \$QCOPTS
end script

post-stop script
    . /etc/tesla.env
    . \$TESLA_BIN/RunQtCar.vars
    ReportStopped
end script
EOCONF
chmod 0644 "$STAGE_DIR/ic.conf" || exit 8
: > "$STAGE_DIR/state/armed" || exit 8
chown tesla:tesla "$STAGE_DIR/state/armed" || exit 8
chmod 0640 "$STAGE_DIR/state/armed" || exit 8

if ! grep -q " /etc/init/ic.conf " /proc/mounts; then
    mount --bind "$STAGE_DIR/ic.conf" /etc/init/ic.conf || exit 8
fi
if ! grep -q " /etc/init/ic.conf " /proc/mounts; then
    printf 'ERROR: /etc/init/ic.conf bind-mount verification failed\n' >&2
    exit 8
fi
initctl status ic || true
EOF
stage_rc=$?
if [ "$stage_rc" -ne 0 ]; then
    "$ROLLBACK_SCRIPT" --i-confirm-prod-ic-parked >/dev/null 2>&1 || true
    exit 8
fi

check_park_and_zero_speed || {
    "$ROLLBACK_SCRIPT" --i-confirm-prod-ic-parked >/dev/null 2>&1 || true
    exit 4
}

# Upstart 0.6.x requires stop -> reload-configuration -> start so bind-mounted ic.conf takes effect!
# (ReportStopped is emitted on post-stop to QtCarMonitor.) Poll up to 25 s for state/healthy + PID.
"$IC_SSH_CMD" "$IC_SSH_TARGET" "STAGE_DIR='$IC_STAGE_DIR' sh -s" <<'EOF'
set -u
rm -f "$STAGE_DIR/state/healthy"
case "$(initctl status ic 2>&1 || true)" in
    *start/running*|*start/pre-start*|*start/post-start*|*start/spawning*)
        initctl stop ic || exit 9
        ;;
esac
initctl reload-configuration || exit 9
initctl start ic || exit 9

elapsed=0
while [ "$elapsed" -lt 25 ]; do
    pid_ok=0
    if [ -r /var/run/QtCarCluster.pid ]; then
        pid="$(cat /var/run/QtCarCluster.pid 2>/dev/null || true)"
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            pid_ok=1
        fi
    fi
    if [ "$pid_ok" -eq 1 ] && [ -f "$STAGE_DIR/state/healthy" ]; then
        printf 'IC healthy (pid=%s): %s\n' "$pid" "$(cat "$STAGE_DIR/state/healthy")"
        exit 0
    fi
    sleep 1
    elapsed=$((elapsed + 1))
done
printf 'ERROR: IC failed 25 s health gate (healthy=%s)\n' "$( [ -f "$STAGE_DIR/state/healthy" ] && echo present || echo missing )" >&2
exit 10
EOF
rc=$?

if [ "$rc" -ne 0 ]; then
    printf 'WARNING: Stage deployment failed (rc=%s); executing automatic rollback...\n' "$rc" >&2
    "$ROLLBACK_SCRIPT" --i-confirm-prod-ic-parked || "$ROLLBACK_SCRIPT" --force-emergency || true
    exit "$rc"
fi

printf 'Stage %s deployment succeeded.\n' "$MODE"
