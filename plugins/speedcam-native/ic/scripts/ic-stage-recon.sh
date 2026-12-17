#!/bin/sh
# Stage 1 (READ-ONLY): Inspect live production IC over `ssh ic` from CID.
# Zero writes, zero restarts, zero /var modifications.

IC_SSH_CMD="${IC_SSH_CMD:-ssh}"
IC_SSH_TARGET="${IC_SSH_TARGET:-ic}"

"$IC_SSH_CMD" "$IC_SSH_TARGET" sh -s <<'EOF'
set -u
h="$(hostname 2>/dev/null || true)"
printf 'hostname=%s\n' "$h"
if [ "$h" != "ic" ]; then
    printf 'ERROR: target host is not ic (got %s)\n' "$h" >&2
    exit 2
fi
if [ ! -x /usr/tesla/UI/bin/QtCarCluster ]; then
    printf 'ERROR: /usr/tesla/UI/bin/QtCarCluster missing\n' >&2
    exit 3
fi
printf 'qtcarcluster=present\n'
if [ -r /etc/tesla.env ]; then
    # shellcheck source=/dev/null
    . /etc/tesla.env
fi
printf 'TESLA_NVSKU=%s\n' "${TESLA_NVSKU:-unknown}"
printf -- '--- status ic ---\n'
status ic 2>&1 || true
printf -- '--- /etc/init/ic.conf sha256 ---\n'
sha256sum /etc/init/ic.conf 2>&1 || true
printf -- '--- /proc/mounts (tmpfs|ic.conf) ---\n'
grep -E 'tmpfs|/etc/init/ic\.conf' /proc/mounts 2>/dev/null || true
printf -- '--- df -h /tmp ---\n'
df -h /tmp 2>&1 || true
printf -- '--- free -m ---\n'
free -m 2>&1 || true
printf -- '--- live QtCarCluster cmdline ---\n'
for p in /proc/[0-9]*/cmdline; do
    [ -r "$p" ] || continue
    cmd="$(tr '\000' ' ' < "$p" 2>/dev/null || true)"
    case "$cmd" in
        *QtCarCluster*)
            printf '%s: %s\n' "$p" "$cmd"
            ;;
    esac
done
EOF
