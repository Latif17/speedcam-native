#!/bin/sh
# plugins/speedcam-native/hooks/verify-zero-remnants.sh
# Standalone strictly read-only verifier checking /proc/mounts, $STAGE_DIR, $PKG_DIR,
# /etc/init/qtcar.conf hash vs stock baseline, and /proc/<qtcar_pid>/{maps,fd}.
# Fails closed with non-zero exit if ANY remnant or missing probe occurs.
set -u

_vzr_self="$0"
_vzr_depth=0
while [ -L "$_vzr_self" ] && [ "$_vzr_depth" -lt 32 ]; do
    _vzr_sdir="$(cd "$(dirname "$_vzr_self")" && pwd)"
    _vzr_slnk="$(readlink "$_vzr_self" 2>/dev/null || true)"
    [ -n "$_vzr_slnk" ] || break
    case "$_vzr_slnk" in
        /*) _vzr_self="$_vzr_slnk" ;;
        *) _vzr_self="${_vzr_sdir}/${_vzr_slnk}" ;;
    esac
    _vzr_depth=$((_vzr_depth + 1))
done
_VZR_DIR="$(cd "$(dirname "$_vzr_self")" && pwd)"
# shellcheck source=plugins/speedcam-native/hooks/common.sh
. "${_VZR_DIR}/common.sh"

scn_init_env

_vzr_allow_opt2=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --allow-option2-privacy)
            _vzr_allow_opt2=1
            shift
            ;;
        -h|--help)
            printf 'Usage: verify-zero-remnants.sh [--allow-option2-privacy]\n'
            exit 0
            ;;
        *)
            scn_log_err "verify-zero-remnants: unknown argument: $1"
            exit 2
            ;;
    esac
done

_vzr_fail=0
_vzr_err() {
    scn_log_err "ZERO-REMNANT FAIL: $*"
    _vzr_fail=1
}

# 1. Probe /proc/mounts (fail-closed if unreadable).
if [ ! -r "$PROC_MOUNTS" ]; then
    _vzr_err "missing or unreadable mounts probe: $PROC_MOUNTS"
else
    _vzr_stage_rel="$(scn_logical_path "$STAGE_DIR")"
    if awk -v sd="$STAGE_DIR" -v sr="$_vzr_stage_rel" '
        $2 == sd || $2 == sr || $0 ~ /speedcam-native/ { found=1; exit }
        END { exit !found }
    ' "$PROC_MOUNTS" 2>/dev/null; then
        _vzr_err "active speedcam-native mount found in $PROC_MOUNTS"
    fi

    if scn_is_mounted "$QTCAR_CONF"; then
        if [ "$_vzr_allow_opt2" -eq 1 ] &&
           grep -Fq "libqtcar-privacy.so" "$QTCAR_CONF" 2>/dev/null &&
           ! grep -Fq "launch-cid.sh" "$QTCAR_CONF" 2>/dev/null; then
            :
        else
            _vzr_err "$QTCAR_CONF is still bind-mounted in $PROC_MOUNTS"
        fi
    fi
fi

# 2. Assert $STAGE_DIR and $PKG_DIR are completely absent.
if [ -e "$STAGE_DIR" ] || [ -L "$STAGE_DIR" ]; then
    _vzr_err "runtime STAGE_DIR still exists: $STAGE_DIR"
fi
if [ -e "$PKG_DIR" ] || [ -L "$PKG_DIR" ]; then
    _vzr_err "persistent PKG_DIR still exists: $PKG_DIR"
fi

for _vzr_hk in "${TESLA_BASE_DIR}/pkg/hooks/"*/*speedcam-native*; do
    if [ -e "$_vzr_hk" ] || [ -L "$_vzr_hk" ]; then
        _vzr_err "residual hook symlink exists: $_vzr_hk"
    fi
done

for _vzr_rem in \
    "${ROOT_PREFIX}/tmp/speedcam-native"* \
    "${ROOT_PREFIX}/tmp/libspeedcam_cid"* \
    "${ROOT_PREFIX}/var/tmp/speedcam-native"* \
    "${ROOT_PREFIX}/var/crash/"*speedcam-native*; do
    if [ -e "$_vzr_rem" ] || [ -L "$_vzr_rem" ]; then
        _vzr_err "residual temp/crash artifact exists: $_vzr_rem"
    fi
done

# 3. Verify /etc/init/qtcar.conf against stock baseline SHA-256 (fail-closed if baseline probe missing).
if [ ! -f "$QTCAR_CONF" ] || [ -L "$QTCAR_CONF" ] || [ ! -r "$QTCAR_CONF" ]; then
    _vzr_err "missing or unsafe qtcar.conf probe: $QTCAR_CONF"
else
    if grep -Eq 'speedcam-native|libspeedcam_cid|launch-cid\.sh|SPEEDCAM_DB_PATH' "$QTCAR_CONF" 2>/dev/null; then
        _vzr_err "$QTCAR_CONF still contains speedcam-native references"
    fi

    if [ "$_vzr_allow_opt2" -eq 0 ]; then
        _vzr_exp_sha=""
        if [ -n "${STOCK_QTCAR_SHA256:-}" ]; then
            _vzr_exp_sha="$(printf '%s' "$STOCK_QTCAR_SHA256" | tr 'A-F' 'a-f')"
        else
            for _vzr_base_cand in \
                "${STOCK_QTCAR_CONF:-}" \
                "${STOCK_BACKUP_DIR}/etc_init_qtcar.conf" \
                "${OVERLAY_DIR}/etc/init/qtcar.conf"; do
                if [ -n "$_vzr_base_cand" ] && [ -f "$_vzr_base_cand" ] && [ ! -L "$_vzr_base_cand" ] && [ -r "$_vzr_base_cand" ]; then
                    _vzr_exp_sha="$(scn_sha256_file "$_vzr_base_cand" || true)"
                    break
                fi
            done
        fi

        if [ -z "$_vzr_exp_sha" ]; then
            _vzr_err "missing stock qtcar.conf baseline probe (STOCK_QTCAR_SHA256 / STOCK_QTCAR_CONF)"
        else
            _vzr_act_sha="$(scn_sha256_file "$QTCAR_CONF" || true)"
            if [ -z "$_vzr_act_sha" ] || [ "$_vzr_act_sha" != "$_vzr_exp_sha" ]; then
                _vzr_err "$QTCAR_CONF SHA-256 mismatch vs stock baseline (expected $_vzr_exp_sha, got ${_vzr_act_sha:-<none>})"
            fi
        fi
    fi
fi

# 4. Probe /proc/<qtcar_pid>/maps and /proc/<qtcar_pid>/fd (fail-closed on missing probe or remnant).
_vzr_qpids="$(scn_find_qtcar_pids 2>/dev/null | awk '!seen[$0]++')"
if [ -z "$_vzr_qpids" ]; then
    _vzr_err "missing QtCar process probe under $PROC_DIR"
else
    for _vzr_pid in $_vzr_qpids; do
        _vzr_maps="${PROC_DIR}/${_vzr_pid}/maps"
        _vzr_fddir="${PROC_DIR}/${_vzr_pid}/fd"
        if [ ! -r "$_vzr_maps" ]; then
            _vzr_err "missing or unreadable maps probe: $_vzr_maps"
        elif grep -Eq 'speedcam-native|libspeedcam_cid|uk\.tcdb|/var/local/tesla-custom' "$_vzr_maps" 2>/dev/null; then
            _vzr_err "QtCar pid $_vzr_pid maps still reference speedcam-native or custom /var"
        fi

        if [ ! -d "$_vzr_fddir" ] || [ ! -r "$_vzr_fddir" ]; then
            _vzr_err "missing or unreadable fd probe: $_vzr_fddir"
        else
            for _vzr_fd in "$_vzr_fddir"/*; do
                [ -L "$_vzr_fd" ] || continue
                _vzr_tgt="$(readlink "$_vzr_fd" 2>/dev/null || true)"
                case "$_vzr_tgt" in
                    "${TESLA_BASE_DIR}"*|/var/local/tesla-custom*|"${PKG_DIR}"*|*speedcam-native*|*libspeedcam_cid*|*uk.tcdb*)
                        _vzr_err "QtCar pid $_vzr_pid open FD references custom /var or speedcam-native: $_vzr_tgt"
                        ;;
                esac
            done
        fi
    done
fi

[ "$_vzr_fail" -eq 0 ] || exit 1
exit 0
