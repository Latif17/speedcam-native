#!/bin/sh
# plugins/speedcam-native/hooks/common.sh
# Shared POSIX /bin/sh helpers for speedcam-native lifecycle hooks.
# No bashisms, no Python, no runtime /var writes or open /var FDs.

scn_log_info() {
    printf '[speedcam-native][INFO] %s\n' "$*" >&2
}

scn_log_warn() {
    printf '[speedcam-native][WARN] %s\n' "$*" >&2
}

scn_log_err() {
    printf '[speedcam-native][ERR] %s\n' "$*" >&2
}

scn_init_env() {
    for _scn_p in /usr/local/sbin /usr/local/bin /usr/sbin /usr/bin /sbin /bin; do
        case ":${PATH:-}:" in
            *":${_scn_p}:"*) ;;
            *) PATH="${PATH:+$PATH:}${_scn_p}" ;;
        esac
    done
    export PATH

    ROOT_PREFIX="${ROOT_PREFIX:-}"
    case "$ROOT_PREFIX" in
        /) ROOT_PREFIX="" ;;
        */) ROOT_PREFIX="${ROOT_PREFIX%/}" ;;
    esac

    TESLA_BASE_DIR="${TESLA_BASE_DIR:-${BASE:-${ROOT_PREFIX}/var/local/tesla-custom}}"
    TESLA_RUN_DIR="${TESLA_RUN_DIR:-${RUN_BASE:-${ROOT_PREFIX}/run/tesla-custom}}"
    PKG_DIR="${PKG_DIR:-${TESLA_BASE_DIR}/plugins/speedcam-native}"
    STAGE_DIR="${STAGE_DIR:-${TESLA_RUN_DIR}/plugins/speedcam-native}"

    ETC_DIR="${ETC_DIR:-${ROOT_PREFIX}/etc}"
    INIT_DIR="${INIT_DIR:-${ETC_DIR}/init}"
    QTCAR_CONF="${QTCAR_CONF:-${INIT_DIR}/qtcar.conf}"
    OVERLAY_DIR="${OVERLAY_DIR:-${ROOT_PREFIX}/.overlay}"
    PROC_DIR="${PROC_DIR:-/proc}"
    PROC_MOUNTS="${PROC_MOUNTS:-${PROC_DIR}/mounts}"
    RUN_SHIELD="${RUN_SHIELD:-${TESLA_RUN_DIR}/shield}"
    STOCK_BACKUP_DIR="${STOCK_BACKUP_DIR:-${TESLA_RUN_DIR}/state/stock-backups}"

    MOUNT_BIN="${MOUNT_BIN:-mount}"
    UMOUNT_BIN="${UMOUNT_BIN:-umount}"
    INITCTL_BIN="${INITCTL_BIN:-initctl}"
    PGREP_BIN="${PGREP_BIN:-pgrep}"
    LV_BIN="${LV_BIN:-${ROOT_PREFIX}/usr/local/bin/lv}"
    GDV_BIN="${GDV_BIN:-${ROOT_PREFIX}/usr/local/bin/gdv}"
    QTCAR_BIN="${QTCAR_BIN:-/usr/tesla/UI/bin/QtCar}"

    export ROOT_PREFIX TESLA_BASE_DIR TESLA_RUN_DIR PKG_DIR STAGE_DIR
    export ETC_DIR INIT_DIR QTCAR_CONF OVERLAY_DIR PROC_DIR PROC_MOUNTS
    export RUN_SHIELD STOCK_BACKUP_DIR
}

scn_logical_path() {
    _slp_p="${1:-}"
    if [ -n "${ROOT_PREFIX:-}" ]; then
        case "$_slp_p" in
            "${ROOT_PREFIX}"/*)
                printf '%s\n' "${_slp_p#"${ROOT_PREFIX}"}"
                return 0
                ;;
            "${ROOT_PREFIX}")
                printf '/\n'
                return 0
                ;;
        esac
    fi
    printf '%s\n' "$_slp_p"
}

scn_validate_stage_dir() {
    _svs_dir="${STAGE_DIR:-}"
    [ -n "$_svs_dir" ] || { scn_log_err "STAGE_DIR is empty"; return 1; }
    case "$_svs_dir" in
        /*) ;;
        *) scn_log_err "STAGE_DIR must be an absolute path: $_svs_dir"; return 1 ;;
    esac
    case "$_svs_dir" in
        /|*/../*|*/..|../*|..)
            scn_log_err "unsafe STAGE_DIR path: $_svs_dir"
            return 1
            ;;
    esac
    if [ -L "$_svs_dir" ]; then
        scn_log_err "STAGE_DIR must not be a symlink: $_svs_dir"
        return 1
    fi

    # Strictly reject any runtime STAGE_DIR under /var (physical or logical under ROOT_PREFIX).
    case "$_svs_dir" in
        /var|/var/*)
            scn_log_err "STAGE_DIR under /var is forbidden (noexec & sleep-unmount invariant): $_svs_dir"
            return 1
            ;;
    esac
    if [ -n "${ROOT_PREFIX:-}" ]; then
        case "$_svs_dir" in
            "${ROOT_PREFIX}/var"|"${ROOT_PREFIX}/var/"*)
                scn_log_err "STAGE_DIR under logical /var is forbidden: $_svs_dir"
                return 1
                ;;
        esac
    fi
    case "$_svs_dir" in
        "${TESLA_BASE_DIR}"|"${TESLA_BASE_DIR}/"*|"${PKG_DIR}"|"${PKG_DIR}/"*)
            scn_log_err "STAGE_DIR cannot reside under PKG_DIR/TESLA_BASE_DIR: $_svs_dir"
            return 1
            ;;
    esac
    return 0
}

scn_sha256_file() {
    _ssf_file="${1:-}"
    [ -f "$_ssf_file" ] && [ -r "$_ssf_file" ] || return 1
    if command -v sha256sum >/dev/null 2>&1; then
        _ssf_out="$(sha256sum "$_ssf_file" 2>/dev/null)" || return 1
    elif command -v shasum >/dev/null 2>&1; then
        _ssf_out="$(shasum -a 256 "$_ssf_file" 2>/dev/null)" || return 1
    else
        scn_log_err "neither sha256sum nor shasum is available"
        return 1
    fi
    _ssf_hex="${_ssf_out%% *}"
    case "$_ssf_hex" in
        *[!a-fA-F0-9]*|'') return 1 ;;
    esac
    [ "${#_ssf_hex}" -eq 64 ] || return 1
    printf '%s\n' "$_ssf_hex" | tr 'A-F' 'a-f'
}

scn_is_mounted() {
    _sim_target="${1:-}"
    [ -n "$_sim_target" ] && [ -r "${PROC_MOUNTS:-/proc/mounts}" ] || return 1
    _sim_rel="$(scn_logical_path "$_sim_target")"
    awk -v p="$_sim_target" -v r="$_sim_rel" '$2 == p || $2 == r { found=1; exit } END { exit !found }' "$PROC_MOUNTS" 2>/dev/null
}

scn_resolve_pkg_artifacts() {
    SCN_PKG_CID_SO=""
    SCN_PKG_TCDB=""
    SCN_PKG_TCDB_SHA=""
    SCN_PKG_LAUNCHER=""

    for _srp_c in "${PKG_DIR}/lib/libspeedcam_cid.so" "${PKG_DIR}/libspeedcam_cid.so"; do
        if [ -f "$_srp_c" ] && [ ! -L "$_srp_c" ] && [ -r "$_srp_c" ]; then
            SCN_PKG_CID_SO="$_srp_c"
            break
        fi
    done
    for _srp_d in "${PKG_DIR}/data/uk.tcdb" "${PKG_DIR}/uk.tcdb"; do
        if [ -f "$_srp_d" ] && [ ! -L "$_srp_d" ] && [ -r "$_srp_d" ]; then
            SCN_PKG_TCDB="$_srp_d"
            break
        fi
    done
    for _srp_s in "${PKG_DIR}/data/uk.tcdb.sha256" "${PKG_DIR}/uk.tcdb.sha256"; do
        if [ -f "$_srp_s" ] && [ ! -L "$_srp_s" ] && [ -r "$_srp_s" ]; then
            SCN_PKG_TCDB_SHA="$_srp_s"
            break
        fi
    done
    if [ -f "${PKG_DIR}/hooks/launch-cid.sh" ] && [ ! -L "${PKG_DIR}/hooks/launch-cid.sh" ] && [ -r "${PKG_DIR}/hooks/launch-cid.sh" ]; then
        SCN_PKG_LAUNCHER="${PKG_DIR}/hooks/launch-cid.sh"
    fi

    [ -n "$SCN_PKG_CID_SO" ] || { scn_log_err "missing libspeedcam_cid.so in $PKG_DIR"; return 1; }
    [ -n "$SCN_PKG_TCDB" ] || { scn_log_err "missing uk.tcdb in $PKG_DIR"; return 1; }
    [ -n "$SCN_PKG_TCDB_SHA" ] || { scn_log_err "missing uk.tcdb.sha256 in $PKG_DIR"; return 1; }
    [ -n "$SCN_PKG_LAUNCHER" ] || { scn_log_err "missing hooks/launch-cid.sh in $PKG_DIR"; return 1; }
    return 0
}

scn_verify_manifest_entries() {
    _svm_manifest="${PKG_DIR}/manifest.json"
    [ -f "$_svm_manifest" ] && [ ! -L "$_svm_manifest" ] && [ -r "$_svm_manifest" ] || return 1

    _svm_pairs="$(awk '
        BEGIN { in_files = 0; in_obj = 0; obj = ""; hdr = ""; bad = 0; count = 0 }
        {
            line = $0
            n = length(line)
            for (i = 1; i <= n; i++) {
                ch = substr(line, i, 1)
                if (!in_files) {
                    hdr = hdr ch
                    if (length(hdr) > 128) {
                        hdr = substr(hdr, length(hdr) - 127)
                    }
                    if (hdr ~ /"files"[[:space:]]*:[[:space:]]*\[$/) {
                        in_files = 1
                        hdr = ""
                    }
                    continue
                }
                if (!in_obj) {
                    if (ch == "]") {
                        in_files = 0
                        break
                    }
                    if (ch == "{") {
                        in_obj = 1
                        obj = "{"
                    }
                } else {
                    obj = obj ch
                    if (ch == "}") {
                        in_obj = 0
                        p = ""
                        h = ""
                        if (match(obj, /"path"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
                            p = substr(obj, RSTART, RLENGTH)
                            sub(/^"path"[[:space:]]*:[[:space:]]*"/, "", p)
                            sub(/"$/, "", p)
                        }
                        if (match(obj, /"sha256"[[:space:]]*:[[:space:]]*"[a-fA-F0-9]+"/)) {
                            h = substr(obj, RSTART, RLENGTH)
                            sub(/^"sha256"[[:space:]]*:[[:space:]]*"/, "", h)
                            sub(/"$/, "", h)
                        }
                        if (p != "" && length(h) == 64) {
                            print p "|" tolower(h)
                            count++
                        } else {
                            bad = 1
                        }
                        obj = ""
                    }
                }
            }
            if (!in_files) {
                hdr = hdr " "
            } else if (in_obj) {
                obj = obj " "
            }
        }
        END { if (bad || in_obj || count == 0) exit 1 }
    ' "$_svm_manifest" 2>/dev/null)" || {
        scn_log_err "failed parsing valid (path, sha256) entries from $_svm_manifest"
        return 1
    }

    [ -n "$_svm_pairs" ] || { scn_log_err "no file digests parsed from $_svm_manifest"; return 1; }

    _svm_verified=0
    while IFS='|' read -r _svm_rel _svm_exp; do
        [ -n "$_svm_rel" ] || continue
        case "$_svm_rel" in
            /*|../*|*/../*|*/..)
                scn_log_err "unsafe manifest file path: $_svm_rel"
                return 1
                ;;
        esac
        _svm_fpath="${PKG_DIR}/${_svm_rel}"
        [ -f "$_svm_fpath" ] && [ ! -L "$_svm_fpath" ] || {
            scn_log_err "manifest file missing: $_svm_fpath"
            return 1
        }
        _svm_act="$(scn_sha256_file "$_svm_fpath")" || return 1
        if [ "$_svm_act" != "$_svm_exp" ]; then
            scn_log_err "SHA-256 mismatch for ${_svm_rel}: expected ${_svm_exp}, got ${_svm_act}"
            return 1
        fi
        _svm_verified=$((_svm_verified + 1))
    done <<EOF
$_svm_pairs
EOF
    [ "$_svm_verified" -gt 0 ] || return 1
    return 0
}

scn_verify_checksums_file() {
    _svc_sum="${PKG_DIR}/data/payload.sha256"
    [ -f "$_svc_sum" ] && [ ! -L "$_svc_sum" ] && [ -r "$_svc_sum" ] || return 1
    _svc_count=0
    while read -r _svc_exp _svc_rel; do
        [ -n "$_svc_exp" ] || continue
        case "$_svc_exp" in
            \#*) continue ;;
        esac
        _svc_rel="${_svc_rel#./}"
        case "$_svc_rel" in
            /*|../*|*/../*|*/..)
                scn_log_err "unsafe checksum path: $_svc_rel"
                return 1
                ;;
        esac
        _svc_fpath="${PKG_DIR}/${_svc_rel}"
        [ -f "$_svc_fpath" ] && [ ! -L "$_svc_fpath" ] || {
            scn_log_err "payload file missing: $_svc_fpath"
            return 1
        }
        _svc_act="$(scn_sha256_file "$_svc_fpath")" || return 1
        _svc_exp_lc="$(printf '%s' "$_svc_exp" | tr 'A-F' 'a-f')"
        if [ "$_svc_act" != "$_svc_exp_lc" ]; then
            scn_log_err "SHA-256 mismatch for ${_svc_rel}: expected ${_svc_exp_lc}, got ${_svc_act}"
            return 1
        fi
        _svc_count=$((_svc_count + 1))
    done < "$_svc_sum"
    [ "$_svc_count" -gt 0 ] || return 1
    return 0
}

scn_verify_pkg_payload() {
    scn_resolve_pkg_artifacts || return 1

    # Optional config.env is unhashed, but must be a non-symlink regular file if present.
    if [ -L "${PKG_DIR}/config.env" ] || { [ -e "${PKG_DIR}/config.env" ] && [ ! -f "${PKG_DIR}/config.env" ]; }; then
        scn_log_err "unsafe optional config.env (symlink or non-regular file): ${PKG_DIR}/config.env"
        return 1
    fi

    # Always verify uk.tcdb against uk.tcdb.sha256 first.
    _svp_tcdb_exp="$(awk '{print $1; exit}' "$SCN_PKG_TCDB_SHA" 2>/dev/null | tr 'A-F' 'a-f')"
    case "$_svp_tcdb_exp" in
        *[!a-f0-9]*|'') scn_log_err "invalid uk.tcdb.sha256"; return 1 ;;
    esac
    [ "${#_svp_tcdb_exp}" -eq 64 ] || { scn_log_err "invalid uk.tcdb.sha256 length"; return 1; }
    _svp_tcdb_act="$(scn_sha256_file "$SCN_PKG_TCDB")" || {
        scn_log_err "failed computing sha256 of $SCN_PKG_TCDB"
        return 1
    }
    if [ "$_svp_tcdb_act" != "$_svp_tcdb_exp" ]; then
        scn_log_err "uk.tcdb SHA-256 mismatch: expected $_svp_tcdb_exp, got $_svp_tcdb_act"
        return 1
    fi

    # Require manifest.json and/or data/payload.sha256 verification before staging.
    _svp_have_auth=0
    if [ -f "${PKG_DIR}/manifest.json" ]; then
        scn_verify_manifest_entries || return 1
        _svp_have_auth=1
    fi
    if [ -f "${PKG_DIR}/data/payload.sha256" ]; then
        scn_verify_checksums_file || return 1
        _svp_have_auth=1
    fi
    if [ "$_svp_have_auth" -ne 1 ]; then
        scn_log_err "neither manifest.json nor data/payload.sha256 found in $PKG_DIR (fail-closed)"
        return 1
    fi
    return 0
}

scn_is_prod_environment() {
    if [ -n "${SPEEDCAM_PROD_SENTINEL:-}" ] && [ -e "$SPEEDCAM_PROD_SENTINEL" ]; then
        return 0
    fi
    if [ -e "${TESLA_BASE_DIR}/production-live" ] || [ -e "${TESLA_BASE_DIR}/shield/production-live" ]; then
        return 0
    fi
    if [ "${SPEEDCAM_MOCK_TEST:-0}" != "1" ] || [ -z "${ROOT_PREFIX:-}" ]; then
        return 0
    fi
    return 1
}

scn_is_bench_unit() {
    if [ -n "${SPEEDCAM_PROD_SENTINEL:-}" ] && [ -e "$SPEEDCAM_PROD_SENTINEL" ]; then
        return 1
    fi
    if [ -e "${TESLA_BASE_DIR}/production-live" ] || [ -e "${TESLA_BASE_DIR}/shield/production-live" ]; then
        return 1
    fi
    if [ -f "${TESLA_BASE_DIR}/bench-mode" ] && [ ! -L "${TESLA_BASE_DIR}/bench-mode" ]; then
        return 0
    fi
    return 1
}

scn_query_vapi_value() {
    _sqv_key="$1"
    _sqv_val=""
    if [ -x "$LV_BIN" ] || command -v "$LV_BIN" >/dev/null 2>&1; then
        _sqv_val="$("$LV_BIN" "$_sqv_key" 1 2>/dev/null || true)"
    elif [ -x "$GDV_BIN" ] || command -v "$GDV_BIN" >/dev/null 2>&1; then
        _sqv_val="$("$GDV_BIN" "$_sqv_key" 2>/dev/null || true)"
    fi
    printf '%s' "$_sqv_val" | tr -d '"\r\n\t '
}

scn_check_park_gate() {
    _scpg_skip="${1:-0}"
    if [ "$_scpg_skip" = "1" ]; then
        if scn_is_prod_environment; then
            scn_log_err "--skip-park-check is strictly forbidden in production / non-mock environments"
            return 1
        fi
        scn_log_warn "mock test mode: bypassing Park check via --skip-park-check"
        return 0
    fi

    _scpg_shift=""
    _scpg_speed=""
    if ! scn_is_prod_environment && [ -n "${SPEEDCAM_MOCK_SHIFT_STATE+set}" ]; then
        _scpg_shift="$(printf '%s' "$SPEEDCAM_MOCK_SHIFT_STATE" | tr -d '"\r\n\t ')"
    else
        _scpg_shift="$(scn_query_vapi_value VAPI_shiftState)"
    fi

    if ! scn_is_prod_environment && [ -n "${SPEEDCAM_MOCK_SPEED+set}" ]; then
        _scpg_speed="$(printf '%s' "$SPEEDCAM_MOCK_SPEED" | tr -d '"\r\n\t ')"
    else
        _scpg_speed="$(scn_query_vapi_value VAPI_vehicleSpeed)"
    fi

    case "$_scpg_shift" in
        1|P)
            case "$_scpg_speed" in
                "<invalid>"|SNA)
                    if ! scn_is_prod_environment && [ -n "${SPEEDCAM_MOCK_DRIVE_RAIL+set}" ]; then
                        _scpg_rail="$(printf '%s' "$SPEEDCAM_MOCK_DRIVE_RAIL" | tr -d '"\r\n\t ' | tr 'A-F' 'a-f')"
                    else
                        _scpg_rail="$(scn_query_vapi_value VAPI_driveRailOn | tr 'A-F' 'a-f')"
                    fi
                    case "$_scpg_rail" in
                        false|0)
                            scn_log_warn "Park gate passed: VAPI_shiftState='${_scpg_shift}', VAPI_driveRailOn='${_scpg_rail}', VAPI_vehicleSpeed='${_scpg_speed}' (drive rail off)"
                            return 0
                            ;;
                        *)
                            scn_log_err "Park gate rejected: VAPI_vehicleSpeed='${_scpg_speed}' with VAPI_driveRailOn='${_scpg_rail}' (requires 0 or driveRailOn=false)"
                            return 1
                            ;;
                    esac
                    ;;
            esac
            if ! awk -v s="$_scpg_speed" 'BEGIN {
                if (s !~ /^-?[0-9]+(\.[0-9]+)?$/) exit 1
                if ((s + 0) != 0) exit 1
                exit 0
            }'; then
                scn_log_err "Park gate rejected: VAPI_vehicleSpeed='${_scpg_speed}' (requires 0)"
                return 1
            fi
            return 0
            ;;
        "<invalid>"|SNA)
            if scn_is_bench_unit; then
                if ! scn_is_prod_environment && [ -n "${SPEEDCAM_MOCK_DRIVE_RAIL+set}" ]; then
                    _scpg_rail="$(printf '%s' "$SPEEDCAM_MOCK_DRIVE_RAIL" | tr -d '"\r\n\t ' | tr 'A-F' 'a-f')"
                else
                    _scpg_rail="$(scn_query_vapi_value VAPI_driveRailOn | tr 'A-F' 'a-f')"
                fi
                case "$_scpg_rail" in
                    false|0) ;;
                    *)
                        scn_log_err "Park gate rejected on bench: VAPI_driveRailOn='${_scpg_rail}' (requires false/0)"
                        return 1
                        ;;
                esac
                case "$_scpg_speed" in
                    "<invalid>"|SNA)
                        scn_log_warn "bench unit: VAPI_shiftState='${_scpg_shift}', VAPI_vehicleSpeed='${_scpg_speed}', VAPI_driveRailOn='${_scpg_rail}'; Park gate passed"
                        return 0
                        ;;
                    *)
                        if awk -v s="$_scpg_speed" 'BEGIN {
                            if (s !~ /^-?[0-9]+(\.[0-9]+)?$/) exit 1
                            if ((s + 0) != 0) exit 1
                            exit 0
                        }'; then
                            scn_log_warn "bench unit: VAPI_shiftState='${_scpg_shift}', VAPI_vehicleSpeed='${_scpg_speed}', VAPI_driveRailOn='${_scpg_rail}'; Park gate passed"
                            return 0
                        fi
                        scn_log_err "Park gate rejected on bench: VAPI_vehicleSpeed='${_scpg_speed}' (requires 0 or <invalid>/SNA)"
                        return 1
                        ;;
                esac
            fi
            scn_log_err "Park gate rejected: VAPI_shiftState='${_scpg_shift}' (requires 1 / Park)"
            return 1
            ;;
        *)
            scn_log_err "Park gate rejected: VAPI_shiftState='${_scpg_shift}' (requires 1 / Park)"
            return 1
            ;;
    esac
}

scn_ensure_stage_tmpfs() {
    scn_validate_stage_dir || return 1
    _sest_parent="$(dirname "$STAGE_DIR")"
    mkdir -p "$_sest_parent" "$STAGE_DIR" 2>/dev/null || {
        scn_log_err "failed creating STAGE_DIR=$STAGE_DIR"
        return 1
    }
    chmod 0755 "$STAGE_DIR" 2>/dev/null || true

    if [ "${SPEEDCAM_SKIP_TMPFS_MOUNT:-0}" != "1" ]; then
        if ! scn_is_mounted "$STAGE_DIR"; then
            "$MOUNT_BIN" -t tmpfs -o rw,nosuid,nodev,mode=0755,size=16m tmpfs "$STAGE_DIR" 2>/dev/null || {
                scn_log_err "failed mounting exec-capable tmpfs at $STAGE_DIR"
                return 1
            }
            chmod 0755 "$STAGE_DIR" 2>/dev/null || true
        fi
    fi

    # Verify STAGE_DIR mount is not noexec if listed in PROC_MOUNTS.
    if [ -r "$PROC_MOUNTS" ]; then
        _sest_rel="$(scn_logical_path "$STAGE_DIR")"
        if awk -v p="$STAGE_DIR" -v r="$_sest_rel" '
            ($2 == p || $2 == r) && $4 ~ /(^|,)noexec(,|$)/ { bad=1; exit }
            END { exit !bad }
        ' "$PROC_MOUNTS" 2>/dev/null; then
            scn_log_err "STAGE_DIR is mounted noexec: $STAGE_DIR"
            return 1
        fi
    fi
    return 0
}

scn_stage_copy() {
    _ssc_src="$1"
    _ssc_dst="$2"
    _ssc_mode="$3"
    [ -f "$_ssc_src" ] && [ ! -L "$_ssc_src" ] || return 1
    _ssc_tmp="$(mktemp "${STAGE_DIR}/.${_ssc_dst##*/}.XXXXXX" 2>/dev/null)" || return 1
    if cp -f "$_ssc_src" "$_ssc_tmp" 2>/dev/null &&
       chmod "$_ssc_mode" "$_ssc_tmp" 2>/dev/null &&
       mv -f "$_ssc_tmp" "$_ssc_dst" 2>/dev/null; then
        return 0
    fi
    rm -f "$_ssc_tmp" 2>/dev/null || true
    return 1
}

scn_read_v2_option2_privacy() {
    # Read-only inspection of tools/v2 policy without modifying or clobbering anything.
    SCN_V2_POLICY_NAME=""
    SCN_V2_OPTION2_PRIVACY="0"
    _srp_file=""
    for _srp_cand in \
        "${POLICY_FILE:-}" \
        "${TESLA_RUN_DIR}/lib/policy.d/active.conf" \
        "${TESLA_BASE_DIR}/lib/policy.d/active.conf" \
        "${TESLA_RUN_DIR}/lib/policy.d/zero-tesla.conf" \
        "${TESLA_BASE_DIR}/lib/policy.d/zero-tesla.conf"; do
        if [ -n "$_srp_cand" ] && [ -f "$_srp_cand" ] && [ -r "$_srp_cand" ]; then
            _srp_file="$_srp_cand"
            break
        fi
    done
    if [ -n "$_srp_file" ]; then
        SCN_V2_POLICY_NAME="$(awk -F '=' '/^[[:space:]]*POLICY_NAME=/{v=$2; gsub(/["'\''[:space:]]/,"",v); print v; exit}' "$_srp_file" 2>/dev/null || true)"
        SCN_V2_OPTION2_PRIVACY="$(awk -F '=' '/^[[:space:]]*OPTION2_QTCAR_PRIVACY=/{v=$2; gsub(/["'\''[:space:]]/,"",v); print v; exit}' "$_srp_file" 2>/dev/null || true)"
    fi
    [ -n "$SCN_V2_OPTION2_PRIVACY" ] || SCN_V2_OPTION2_PRIVACY="0"
    if [ "${OPTION2_QTCAR_PRIVACY+set}" = "set" ]; then
        SCN_V2_OPTION2_PRIVACY="$OPTION2_QTCAR_PRIVACY"
    fi
    export SCN_V2_POLICY_NAME SCN_V2_OPTION2_PRIVACY
}

scn_compose_qtcar_conf() {
    [ -f "$QTCAR_CONF" ] && [ ! -L "$QTCAR_CONF" ] && [ -r "$QTCAR_CONF" ] || {
        scn_log_err "missing or symlinked qtcar.conf: $QTCAR_CONF"
        return 1
    }

    scn_read_v2_option2_privacy

    _scq_in=""
    if grep -Fq "speedcam-native/launch-cid.sh" "$QTCAR_CONF" 2>/dev/null ||
       grep -Fq "${STAGE_DIR}/launch-cid.sh" "$QTCAR_CONF" 2>/dev/null; then
        if [ -f "${STAGE_DIR}/base-qtcar.conf" ]; then
            _scq_in="${STAGE_DIR}/base-qtcar.conf"
        else
            scn_log_err "qtcar.conf already wraps launch-cid.sh and base-qtcar.conf is missing"
            return 1
        fi
    else
        scn_stage_copy "$QTCAR_CONF" "${STAGE_DIR}/base-qtcar.conf" 0644 || return 1
        _scq_in="${STAGE_DIR}/base-qtcar.conf"
        if ! scn_is_mounted "$QTCAR_CONF"; then
            scn_stage_copy "$QTCAR_CONF" "${STAGE_DIR}/stock-qtcar.conf" 0644 || return 1
        elif grep -Fq "libqtcar-privacy.so" "$QTCAR_CONF" 2>/dev/null; then
            scn_stage_copy "$QTCAR_CONF" "${STAGE_DIR}/option2-qtcar.conf" 0644 || return 1
        fi
    fi

    _scq_launcher="${STAGE_DIR}/launch-cid.sh"
    _scq_has_qcexec=0
    if grep -Fq "\$QCEXEC -- \$QCOPTS" "$_scq_in" 2>/dev/null; then
        _scq_has_qcexec=1
    fi
    _scq_tmp="$(mktemp "${STAGE_DIR}/.qtcar.conf.XXXXXX" 2>/dev/null)" || return 1
    if ! awk -v launcher="$_scq_launcher" -v has_qcexec="$_scq_has_qcexec" '
        BEGIN { injected = 0; in_aux = 0 }
        /^[[:space:]]*(pre-start|post-start|pre-stop|post-stop)[[:space:]]+script([[:space:]]|$)/ {
            in_aux = 1
            print
            next
        }
        /^[[:space:]]*end[[:space:]]+script([[:space:]]|$)/ {
            in_aux = 0
            print
            next
        }
        {
            if (!injected && !in_aux) {
                matched = 0
                if (has_qcexec == 1) {
                    if (index($0, "$QCEXEC -- $QCOPTS") > 0) {
                        matched = 1
                    }
                } else if ($0 ~ /^[[:space:]]*exec[[:space:]]+/ &&
                           $0 !~ /^[[:space:]]*exec[[:space:]]+[0-9]*[<>]/ &&
                           $0 !~ /^[[:space:]]*exec[[:space:]]+[0-9]+>&/) {
                    matched = 1
                }
                if (matched) {
                    match($0, /^[[:space:]]*/)
                    indent = substr($0, 1, RLENGTH)
                    rest = substr($0, RLENGTH + 1)
                    sub(/^exec[[:space:]]+/, "", rest)
                    print indent "exec " launcher " " rest
                    injected = 1
                    next
                }
            }
            print
        }
        END {
            if (!injected) exit 1
        }
    ' "$_scq_in" > "$_scq_tmp" 2>/dev/null; then
        rm -f "$_scq_tmp" 2>/dev/null || true
        scn_log_err "failed composing $STAGE_DIR/qtcar.conf from $_scq_in"
        return 1
    fi

    chmod 0644 "$_scq_tmp" 2>/dev/null || { rm -f "$_scq_tmp" 2>/dev/null || true; return 1; }
    mv -f "$_scq_tmp" "${STAGE_DIR}/qtcar.conf" 2>/dev/null || { rm -f "$_scq_tmp" 2>/dev/null || true; return 1; }
    return 0
}

scn_find_qtcar_pids() {
    if [ -n "${QTCAR_PID:-}" ]; then
        if [ -r "${PROC_DIR}/${QTCAR_PID}/comm" ]; then
            printf '%s\n' "$QTCAR_PID"
            return 0
        fi
        return 0
    fi
    if [ "${PROC_DIR}" = "/proc" ] && command -v "$PGREP_BIN" >/dev/null 2>&1; then
        "$PGREP_BIN" -x QtCar 2>/dev/null || true
        return 0
    fi
    if [ -d "$PROC_DIR" ]; then
        for _sfqp_dir in "$PROC_DIR"/[0-9]*; do
            [ -d "$_sfqp_dir" ] || continue
            _sfqp_pid="${_sfqp_dir##*/}"
            _sfqp_comm=""
            [ -r "${_sfqp_dir}/comm" ] && IFS= read -r _sfqp_comm < "${_sfqp_dir}/comm" 2>/dev/null || true
            if [ "$_sfqp_comm" = "QtCar" ]; then
                printf '%s\n' "$_sfqp_pid"
                continue
            fi
            if [ -z "$_sfqp_comm" ] && [ -r "${_sfqp_dir}/cmdline" ]; then
                _sfqp_cmd="$(tr '\0' ' ' < "${_sfqp_dir}/cmdline" 2>/dev/null || true)"
                case " $_sfqp_cmd " in
                    */QtCar\ *|*" QtCar "*)
                        printf '%s\n' "$_sfqp_pid"
                        ;;
                esac
            fi
        done
    fi
}

scn_unmount_bounded() {
    _sub_target="${1:-}"
    [ -n "$_sub_target" ] || return 1
    _sub_i=0
    while [ "$_sub_i" -lt 5 ] && scn_is_mounted "$_sub_target"; do
        "$UMOUNT_BIN" "$_sub_target" 2>/dev/null ||
            "$UMOUNT_BIN" -f "$_sub_target" 2>/dev/null ||
            "$UMOUNT_BIN" -l "$_sub_target" 2>/dev/null ||
            break
        _sub_i=$((_sub_i + 1))
    done
    if scn_is_mounted "$_sub_target"; then
        return 1
    fi
    return 0
}

scn_upstart_cycle_qtcar() {
    _sucq_running=0
    if "$INITCTL_BIN" status qtcar 2>/dev/null | grep -Fq "start/running"; then
        _sucq_running=1
    elif [ -n "$(scn_find_qtcar_pids 2>/dev/null | head -n 1 || true)" ]; then
        _sucq_running=1
    fi
    if [ "$_sucq_running" -eq 1 ]; then
        "$INITCTL_BIN" stop qtcar >/dev/null 2>&1 || true
    fi
    "$INITCTL_BIN" reload-configuration || return 1
    "$INITCTL_BIN" start qtcar || return 1
    return 0
}

scn_safe_rm_rf() {
    _ssrr_path="${1:-}"
    [ -n "$_ssrr_path" ] || return 1
    case "$_ssrr_path" in
        /*) ;;
        *) return 1 ;;
    esac
    case "$_ssrr_path" in
        /|/tmp|/tmp/|/var|/var/|/var/local|/var/local/|/var/local/tesla-custom|/var/local/tesla-custom/|/run|/run/|/etc|/etc/|*/../*|*/..)
            scn_log_err "refusing unsafe rm -rf target: $_ssrr_path"
            return 1
            ;;
        /*/*/*) ;;
        *)
            scn_log_err "refusing shallow rm -rf target: $_ssrr_path"
            return 1
            ;;
    esac
    rm -rf "$_ssrr_path"
}

scn_check_no_var_fds() {
    [ -d "$PROC_DIR" ] || return 0
    _scnv_bad=0
    for _scnv_pdir in "$PROC_DIR"/[0-9]*; do
        [ -d "$_scnv_pdir" ] || continue
        _scnv_pid="${_scnv_pdir##*/}"
        [ "$_scnv_pid" != "$$" ] || continue
        _scnv_comm=""
        [ -r "${_scnv_pdir}/comm" ] && IFS= read -r _scnv_comm < "${_scnv_pdir}/comm" 2>/dev/null || true
        case "$_scnv_comm" in
            QtCar|speedcam*|launch-cid*) ;;
            *) continue ;;
        esac
        if [ -d "${_scnv_pdir}/fd" ]; then
            for _scnv_fd in "${_scnv_pdir}/fd"/*; do
                [ -L "$_scnv_fd" ] || continue
                _scnv_tgt="$(readlink "$_scnv_fd" 2>/dev/null || true)"
                case "$_scnv_comm" in
                    speedcam*|launch-cid*)
                        case "$_scnv_tgt" in
                            /var/*|"${ROOT_PREFIX}/var/"*|*speedcam-native*|"${PKG_DIR}"*)
                                scn_log_err "open /var or plugin FD held by ${_scnv_comm} (pid ${_scnv_pid}): ${_scnv_tgt}"
                                _scnv_bad=1
                                ;;
                        esac
                        ;;
                    QtCar)
                        case "$_scnv_tgt" in
                            "${TESLA_BASE_DIR}"*|/var/local/tesla-custom*|"${PKG_DIR}"*|*speedcam-native*|*libspeedcam_cid*|*uk.tcdb*)
                                scn_log_err "open plugin / custom-var FD held by QtCar (pid ${_scnv_pid}): ${_scnv_tgt}"
                                _scnv_bad=1
                                ;;
                        esac
                        ;;
                esac
            done
        fi
    done
    [ "$_scnv_bad" -eq 0 ] || return 1
    return 0
}

_scn_stop_tracked_pidfile() {
    _stp_pidfile="$1"
    _stp_label="$2"
    _stp_pat1="$3"
    _stp_pat2="${4:-}"
    if [ -f "$_stp_pidfile" ] && [ ! -L "$_stp_pidfile" ]; then
        _stp_pid="$(tr -d '[:space:]' < "$_stp_pidfile" 2>/dev/null || true)"
        case "$_stp_pid" in
            ''|*[!0-9]*) ;;
            *)
                if [ "$_stp_pid" -gt 1 ] 2>/dev/null && [ "$_stp_pid" != "$$" ] && kill -0 "$_stp_pid" 2>/dev/null; then
                    _stp_cmdfile="${PROC_DIR}/${_stp_pid}/cmdline"
                    if [ -r "$_stp_cmdfile" ]; then
                        _stp_cmd="$(tr '\0' ' ' < "$_stp_cmdfile" 2>/dev/null || true)"
                        _stp_matched=0
                        if [ -n "$_stp_pat2" ]; then
                            case " $_stp_cmd " in
                                *"$_stp_pat1"*"$_stp_pat2"*|*"$_stp_pat2"*"$_stp_pat1"*) _stp_matched=1 ;;
                            esac
                        else
                            case " $_stp_cmd " in
                                *"$_stp_pat1"*) _stp_matched=1 ;;
                            esac
                        fi
                        if [ "$_stp_matched" -eq 1 ]; then
                            kill "$_stp_pid" 2>/dev/null || true
                            _stp_i=0
                            while [ "$_stp_i" -lt 20 ] && kill -0 "$_stp_pid" 2>/dev/null; do
                                if sleep 0.1 2>/dev/null; then
                                    _stp_i=$((_stp_i + 1))
                                else
                                    sleep 1 2>/dev/null || true
                                    _stp_i=$((_stp_i + 10))
                                fi
                            done
                            if kill -0 "$_stp_pid" 2>/dev/null; then
                                kill -9 "$_stp_pid" 2>/dev/null || true
                            fi
                        else
                            scn_log_warn "${_stp_label} (${_stp_pid}) cmdline mismatch; refusing to kill"
                        fi
                    else
                        scn_log_warn "${_stp_label} (${_stp_pid}) cmdline unreadable; refusing to kill"
                    fi
                fi
                ;;
        esac
        rm -f "$_stp_pidfile" 2>/dev/null || true
    fi
    return 0
}

scn_stop_boot_wait_pid() {
    _scn_stop_tracked_pidfile "${STAGE_DIR}/boot-wait.pid" "boot-wait.pid" "on-boot" "--boot-wait"
}

scn_stop_ic_watch_pid() {
    _scn_stop_tracked_pidfile "${STAGE_DIR}/state/ic-watch.pid" "ic-watch.pid" "ic-boot-stage" ""
}
