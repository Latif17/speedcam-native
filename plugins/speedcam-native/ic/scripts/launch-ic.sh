#!/bin/sh
# Single-shot self-disarming wrapper for QtCarCluster (Tier B volatile IC).
# Binaries/scripts stay root:root 0755 in $IC_STAGE_DIR; mutable armed/healthy
# live in $IC_STAGE_DIR/state/ (owned by UID tesla under start-stop-daemon -c tesla).
# Atomically consumes $IC_STAGE_DIR/state/armed BEFORE exec'ing with LD_PRELOAD so
# any crash on try #1 causes Upstart try #2 to boot stock QtCarCluster in < 200 ms.

IC_STAGE_DIR="${IC_STAGE_DIR:-/tmp/tesla-custom-ic}"
IC_BIN="${IC_BIN:-/usr/tesla/UI/bin/QtCarCluster}"
SO_PATH="$IC_STAGE_DIR/libspeedcam_ic.so"
STATE_DIR="$IC_STAGE_DIR/state"
ARMED_PATH="$STATE_DIR/armed"

case "$IC_STAGE_DIR" in
    /var|/var/*)
        printf 'ERROR: IC_STAGE_DIR must not be under /var: %s\n' "$IC_STAGE_DIR" >&2
        exit 2
        ;;
esac

if [ ! -x "$IC_BIN" ]; then
    printf 'ERROR: IC_BIN is not executable: %s\n' "$IC_BIN" >&2
    exit 127
fi

_lic_load_config() {
    _lic_file="$1"
    [ -f "$_lic_file" ] && [ ! -L "$_lic_file" ] && [ -r "$_lic_file" ] || return 0
    _lic_cr="$(printf '\r')"
    while IFS= read -r _lic_line || [ -n "$_lic_line" ]; do
        _lic_line="${_lic_line%"$_lic_cr"}"
        case "$_lic_line" in
            ""|\#*) continue ;;
            *=*) ;;
            *) continue ;;
        esac
        _lic_k="${_lic_line%%=*}"
        _lic_v="${_lic_line#*=}"
        case "$_lic_v" in
            ""|*[!A-Za-z0-9_.-]*) continue ;;
        esac
        case "$_lic_k" in
            SPEEDCAM_IC_APPROACH_ALERT|\
            SPEEDCAM_IC_PORT|\
            SPEEDCAM_IC_APPLY_SCALE)
                export "${_lic_k}=${_lic_v}"
                ;;
            *)
                continue
                ;;
        esac
    done < "$_lic_file"
}

if [ -f "$ARMED_PATH" ] && [ ! -L "$ARMED_PATH" ] && [ -r "$SO_PATH" ] && [ ! -L "$SO_PATH" ]; then
    consumed="$STATE_DIR/armed.consumed.$$"
    if mv -f "$ARMED_PATH" "$consumed" 2>/dev/null; then
        rm -f "$consumed" 2>/dev/null || true
        if [ -n "${LD_PRELOAD:-}" ]; then
            LD_PRELOAD="$SO_PATH:$LD_PRELOAD"
        else
            LD_PRELOAD="$SO_PATH"
        fi
        SPEEDCAM_IC_HEALTHY_PATH="$STATE_DIR/healthy"
        SPEEDCAM_IC_ASSET_DIR="$IC_STAGE_DIR/assets"
        export LD_PRELOAD SPEEDCAM_IC_HEALTHY_PATH SPEEDCAM_IC_ASSET_DIR
        _lic_load_config "$IC_STAGE_DIR/config.env"
        exec "$IC_BIN" "$@"
    fi
fi

unset LD_PRELOAD
exec "$IC_BIN" "$@"
