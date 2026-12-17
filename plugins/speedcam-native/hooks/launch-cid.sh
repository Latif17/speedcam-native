#!/bin/sh
# plugins/speedcam-native/hooks/launch-cid.sh
# Single-shot self-disarming CID QtCar launcher.
# Reads ONLY from volatile tmpfs $STAGE_DIR (zero /var touches).
set -u

_lcid_self="$0"
_lcid_depth=0
while [ -L "$_lcid_self" ] && [ "$_lcid_depth" -lt 32 ]; do
    _lcid_sdir="$(cd "$(dirname "$_lcid_self")" && pwd)"
    _lcid_slnk="$(readlink "$_lcid_self" 2>/dev/null || true)"
    [ -n "$_lcid_slnk" ] || break
    case "$_lcid_slnk" in
        /*) _lcid_self="$_lcid_slnk" ;;
        *) _lcid_self="${_lcid_sdir}/${_lcid_slnk}" ;;
    esac
    _lcid_depth=$((_lcid_depth + 1))
done
_lcid_dir="$(cd "$(dirname "$_lcid_self")" && pwd)"
ROOT_PREFIX="${ROOT_PREFIX:-}"
case "$ROOT_PREFIX" in
    /) ROOT_PREFIX="" ;;
    */) ROOT_PREFIX="${ROOT_PREFIX%/}" ;;
esac
TESLA_BASE_DIR="${TESLA_BASE_DIR:-${BASE:-${ROOT_PREFIX}/var/local/tesla-custom}}"
TESLA_RUN_DIR="${TESLA_RUN_DIR:-${RUN_BASE:-${ROOT_PREFIX}/run/tesla-custom}}"
STAGE_DIR="${STAGE_DIR:-${TESLA_RUN_DIR}/plugins/speedcam-native}"
if [ -z "${STAGE_DIR:-}" ]; then
    STAGE_DIR="$_lcid_dir"
fi

ARMED_FILE="${STAGE_DIR}/state/armed"
CID_SO="${STAGE_DIR}/libspeedcam_cid.so"
CID_DB="${STAGE_DIR}/uk.tcdb"

_lcid_had_exec=0
while [ "${1:-}" = "exec" ]; do
    _lcid_had_exec=1
    shift
done
if [ "$_lcid_had_exec" -eq 1 ] && [ "$#" -eq 0 ]; then
    printf '[speedcam-native][ERR] launch-cid.sh: missing command after leading exec\n' >&2
    exit 127
fi

_lcid_strip_preload() {
    _lsp_target="$1"
    _lsp_cur="${LD_PRELOAD:-}"
    [ -n "$_lsp_cur" ] || return 0
    _lsp_out=""
    _lsp_old_ifs="$IFS"
    IFS=":"
    for _lsp_tok in $_lsp_cur; do
        [ -n "$_lsp_tok" ] || continue
        if [ "$_lsp_tok" = "$_lsp_target" ]; then
            continue
        fi
        case "$_lsp_tok" in
            *libspeedcam_cid.so) continue ;;
        esac
        if [ -z "$_lsp_out" ]; then
            _lsp_out="$_lsp_tok"
        else
            _lsp_out="${_lsp_out}:${_lsp_tok}"
        fi
    done
    IFS="$_lsp_old_ifs"
    if [ -n "$_lsp_out" ]; then
        LD_PRELOAD="$_lsp_out"
        export LD_PRELOAD
    else
        unset LD_PRELOAD 2>/dev/null || true
    fi
}

_lcid_exec_target() {
    if [ "$#" -gt 0 ]; then
        case "$1" in
            -*)
                if [ -n "${QTCAR_BIN:-}" ]; then
                    exec "$QTCAR_BIN" "$@"
                fi
                ;;
            *)
                exec "$@"
                ;;
        esac
    fi
    exec "${QTCAR_BIN:-/usr/tesla/UI/bin/QtCar}" "$@"
}

_lcid_should_arm=0
if [ -f "$ARMED_FILE" ] && [ ! -L "$ARMED_FILE" ]; then
    _lcid_claim="${ARMED_FILE}.consuming.$$"
    if mv -f "$ARMED_FILE" "$_lcid_claim" 2>/dev/null; then
        rm -f "$_lcid_claim" 2>/dev/null || true
        if [ -f "$CID_SO" ] && [ ! -L "$CID_SO" ] && [ -r "$CID_SO" ] &&
           [ -f "$CID_DB" ] && [ ! -L "$CID_DB" ] && [ -r "$CID_DB" ]; then
            _lcid_should_arm=1
        fi
    fi
fi

_lcid_load_config() {
    _llc_file="$1"
    [ -f "$_llc_file" ] && [ ! -L "$_llc_file" ] && [ -r "$_llc_file" ] || return 0
    _llc_cr="$(printf '\r')"
    while IFS= read -r _llc_line || [ -n "$_llc_line" ]; do
        _llc_line="${_llc_line%"$_llc_cr"}"
        case "$_llc_line" in
            ""|\#*) continue ;;
            *=*) ;;
            *) continue ;;
        esac
        _llc_k="${_llc_line%%=*}"
        _llc_v="${_llc_line#*=}"
        case "$_llc_v" in
            ""|*[!A-Za-z0-9_.-]*) continue ;;
        esac
        case "$_llc_k" in
            SPEEDCAM_FREE_DRIVE|\
            SPEEDCAM_OFFLINE_ROUTE_FALLBACK|\
            SPEEDCAM_RED_LIGHT_BANNER|\
            SPEEDCAM_CID_CAPSULE_FALLBACK|\
            SPEEDCAM_ACTIVE_ROUTE_ZOOM_GATE|\
            SPEEDCAM_CID_BANNER_EMBED|\
            SPEEDCAM_CHIME_MODE|\
            SPEEDCAM_CHIME_OVERSPEED_ONLY|\
            SPEEDCAM_SPEED_SCALED_APPROACH|\
            SPEEDCAM_IC_UDP_ENABLE|\
            SPEEDCAM_IC_HOST|\
            SPEEDCAM_IC_PORT)
                export "${_llc_k}=${_llc_v}"
                ;;
            *)
                continue
                ;;
        esac
    done < "$_llc_file"
}

if [ "$_lcid_should_arm" -eq 1 ]; then
    case ":${LD_PRELOAD:-}:" in
        *":${CID_SO}:"*) ;;
        *)
            if [ -n "${LD_PRELOAD:-}" ]; then
                LD_PRELOAD="${CID_SO}:${LD_PRELOAD}"
            else
                LD_PRELOAD="${CID_SO}"
            fi
            ;;
    esac
    SPEEDCAM_DB_PATH="$CID_DB"
    export LD_PRELOAD SPEEDCAM_DB_PATH
    _lcid_load_config "${STAGE_DIR}/config.env"
    if [ -z "${SPEEDCAM_PROD_SENTINEL:-}" ] || [ ! -e "$SPEEDCAM_PROD_SENTINEL" ]; then
        if [ ! -e "${TESLA_BASE_DIR}/production-live" ] &&
           [ ! -e "${TESLA_BASE_DIR}/shield/production-live" ] &&
           [ -f "${TESLA_BASE_DIR}/bench-mode" ] &&
           [ ! -L "${TESLA_BASE_DIR}/bench-mode" ] &&
           [ -f "${STAGE_DIR}/bench-env" ] &&
           [ ! -L "${STAGE_DIR}/bench-env" ]; then
            # shellcheck source=/dev/null
            . "${STAGE_DIR}/bench-env"
        fi
    fi
else
    _lcid_strip_preload "$CID_SO"
    unset SPEEDCAM_DB_PATH 2>/dev/null || true
fi

_lcid_exec_target "$@"
