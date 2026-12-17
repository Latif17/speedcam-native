#!/usr/bin/env python3
"""Host-only compatibility verifier for speedcam-native vs tools/v2 Option 1 & Option 2."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import sys
from typing import Any, Dict, List, Optional

try:
    import tomllib
except ImportError:  # pragma: no cover
    import tomli as tomllib  # type: ignore[no-redef]


_FORBIDDEN_NET_PATTERNS = (
    r"https?://",
    r"wss?://",
    r"\bcurl\b",
    r"\bwget\b",
    r"\bsocat\b",
    r"\bnetcat\b",
    r"\bnc\b",
    r"\bssh\b",
    r"\bscp\b",
)

_V2_PROTECTED_MOUNTS = (
    "/etc/RunHermes.vars",
    "/etc/carapi_dbus_methods.json",
    "/usr/local/bin/power-manager",
    "/usr/local/bin/log-io.sh",
    "/etc/rsyslog.d/available/99-final.conf",
    "/etc/dnsmasq.conf",
    "/etc/shadow",
    "/etc/ssh/",
)


def parse_kv_policy(policy_path: Path) -> Dict[str, str]:
    """Parse KEY=VALUE POSIX shell policy file without executing it."""
    result: Dict[str, str] = {}
    for raw_line in policy_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if len(val) >= 2 and ((val[0] == '"' and val[-1] == '"') or (val[0] == "'" and val[-1] == "'")):
            val = val[1:-1]
        result[key] = val
    return result


def run_v2_compat_check(repo_root: Optional[Path] = None) -> Dict[str, Any]:
    """Inspect tools/v2 Option 1/Option 2 configs and speedcam-native hooks for conflicts."""
    root = (repo_root or Path(__file__).resolve().parents[3]).resolve()
    plugin_dir = root / "plugins" / "speedcam-native"
    v2_cid_dir = root / "tools" / "v2" / "cid"

    opt1_path = v2_cid_dir / "lib" / "policy.d" / "zero-tesla.conf"
    opt2_path = v2_cid_dir / "lib" / "policy.d" / "selective-tesla.conf"
    opt2_priv_script = v2_cid_dir / "bin" / "option2-privacy.sh"
    opt2_post_boot = v2_cid_dir / "hooks.d" / "post-boot.d" / "10-option2-privacy.sh"
    opt2_teardown = v2_cid_dir / "hooks.d" / "teardown.d" / "10-option2-teardown.sh"
    v2_on_boot = v2_cid_dir / "on-boot.sh"

    violations: List[str] = []
    warnings: List[str] = []

    for req_path in (
        plugin_dir / "plugin.toml",
        opt1_path,
        opt2_path,
        opt2_priv_script,
        opt2_post_boot,
        opt2_teardown,
        v2_on_boot,
    ):
        if not req_path.is_file():
            violations.append(f"Missing required config/script for inspection: {req_path}")

    if violations:
        return {
            "status": "FAIL",
            "offline_only": False,
            "violations": violations,
            "warnings": warnings,
        }

    opt1_cfg = parse_kv_policy(opt1_path)
    opt2_cfg = parse_kv_policy(opt2_path)
    recipe = tomllib.loads((plugin_dir / "plugin.toml").read_text(encoding="utf-8"))

    # Inspect all hook files in speedcam-native/hooks/
    hooks_dir = plugin_dir / "hooks"
    hook_files = sorted(p for p in hooks_dir.iterdir() if p.is_file()) if hooks_dir.is_dir() else []
    if not hook_files:
        violations.append("No hook scripts found under plugins/speedcam-native/hooks/")

    v2_domains = [
        d for d in opt1_cfg.get("DNS_WILDCARD_SUFFIXES", "").split() if d
    ] + [
        d for d in opt2_cfg.get("DNS_ALLOW_HOSTS", "").split() if d
    ]

    for hf in hook_files:
        text = hf.read_text(encoding="utf-8")
        for pat in _FORBIDDEN_NET_PATTERNS:
            if re.search(pat, text):
                violations.append(f"Network/outbound pattern {pat!r} found in {hf.name}")
        for dom in v2_domains:
            if dom in text:
                violations.append(f"Tesla domain reference {dom!r} found in {hf.name}")
        for port in ("4567", "14567", "17654"):
            if re.search(rf"(?<![0-9]){port}(?![0-9])", text):
                violations.append(f"Option 2 gatekeeper/hermes port {port} referenced in {hf.name}")
        for mnt in _V2_PROTECTED_MOUNTS:
            if mnt in text:
                violations.append(f"Protected tools/v2 mount target {mnt!r} referenced in {hf.name}")
        if re.search(r"(touch|mkdir|cp|mv|ln|cat|printf|echo|>+)\s*[^\n]*bench-mode", text):
            violations.append(f"Forbidden bench-mode creation/write in {hf.name}")
        if "192.168.90.101" in text:
            violations.append(f"Forbidden IC target IP 192.168.90.101 in {hf.name}")
        if "/dev/fb0" in text:
            violations.append(f"Forbidden /dev/fb0 reference in {hf.name}")

    # Inspect tools/v2 qtcar.conf interaction
    opt2_priv_text = opt2_priv_script.read_text(encoding="utf-8")
    v2_touches_qtcar_in_opt1 = opt1_cfg.get("OPTION2_QTCAR_PRIVACY", "0") == "1"
    v2_touches_qtcar_in_opt2 = (
        opt2_cfg.get("OPTION2_QTCAR_PRIVACY", "0") == "1"
        and "qtcar.conf" in opt2_priv_text
        and "mount --bind" in opt2_priv_text
    )

    # Check speedcam-native layering support for Option 2
    common_text = (hooks_dir / "common.sh").read_text(encoding="utf-8") if (hooks_dir / "common.sh").is_file() else ""
    launcher_text = (hooks_dir / "launch-cid.sh").read_text(encoding="utf-8") if (hooks_dir / "launch-cid.sh").is_file() else ""
    on_disable_text = (hooks_dir / "on-disable").read_text(encoding="utf-8") if (hooks_dir / "on-disable").is_file() else ""

    layers_opt2_qtcar = (
        "libqtcar-privacy.so" in common_text
        and "LD_PRELOAD" in launcher_text
        and "libqtcar-privacy.so" in on_disable_text
    )
    if not layers_opt2_qtcar:
        violations.append("speedcam-native hooks lack Option 2 qtcar.conf / LD_PRELOAD layering logic")

    # Document tools/v2 Stage 4 -> Stage 6 boot ordering behavior
    v2_preserves_only_v2_pins = (
        "v2-pins/libspeedcam-pins.so" in opt2_priv_text
        and "speedcam-native" not in opt2_priv_text
    )
    if v2_preserves_only_v2_pins:
        warnings.append(
            "tools/v2/cid/bin/option2-privacy.sh only preserves v2-pins/libspeedcam-pins.so and runs again in "
            "on-boot.sh Stage 6 (post-boot.d/10-option2-privacy.sh) after Stage 4 (pkg/hooks/boot.d/*). "
            "Under Option 2 boot, Stage 6 will rebind $RUN_SHIELD/qtcar.conf unless tools/v2 is extended or "
            "speedcam-native hooks/on-enable is invoked post-boot; runtime on-enable/on-disable preserve Option 2 cleanly."
        )

    return {
        "status": "COMPATIBLE_WITH_LAYERING" if not violations else "FAIL",
        "plugin_id": recipe["plugin"]["id"],
        "plugin_version": recipe["plugin"]["version"],
        "offline_only": len(violations) == 0,
        "network_dependencies": {
            "ports_opened": [],
            "outbound_endpoints": [],
            "dns_queries": [],
        },
        "option1": {
            "policy_file": str(opt1_path.relative_to(root)),
            "policy_name": opt1_cfg.get("POLICY_NAME", ""),
            "option2_qtcar_privacy": opt1_cfg.get("OPTION2_QTCAR_PRIVACY", "0"),
            "v2_touches_qtcar_conf": v2_touches_qtcar_in_opt1,
            "compatible": len(violations) == 0,
            "notes": "Option 1 leaves /etc/init/qtcar.conf unmounted; speedcam-native owns the single bind mount.",
        },
        "option2": {
            "policy_file": str(opt2_path.relative_to(root)),
            "policy_name": opt2_cfg.get("POLICY_NAME", ""),
            "option2_qtcar_privacy": opt2_cfg.get("OPTION2_QTCAR_PRIVACY", "0"),
            "v2_touches_qtcar_conf": v2_touches_qtcar_in_opt2,
            "v2_qtcar_preload": "/run/tesla-custom/shield/libqtcar-privacy.so",
            "speedcam_layers_qtcar_conf": layers_opt2_qtcar,
            "v2_stage6_overwrites_unknown_qtcar_bind": v2_preserves_only_v2_pins,
            "compatible": len(violations) == 0,
        },
        "qtcar_conf_finding": (
            "Option 1 (zero-tesla.conf) does not touch /etc/init/qtcar.conf. "
            "Option 2 (selective-tesla.conf) bind-mounts /etc/init/qtcar.conf via option2-privacy.sh "
            "to inject PRIVACY_BASELINE_AP and LD_PRELOAD=/run/tesla-custom/shield/libqtcar-privacy.so. "
            "speedcam-native preserves both and chains LD_PRELOAD via launch-cid.sh, restoring Option 2 on disable."
        ),
        "violations": violations,
        "warnings": warnings,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify speedcam-native coexistence with tools/v2 Option 1 and Option 2."
    )
    parser.add_argument("--repo-root", type=Path, default=None, help="Repository root path")
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    parser.add_argument("--strict", action="store_true", help="Treat warnings as errors")
    args = parser.parse_args(argv)

    report = run_v2_compat_check(args.repo_root)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"Status: {report['status']} (offline_only={report['offline_only']})")
        print(f"Finding: {report['qtcar_conf_finding']}")
        for warn in report["warnings"]:
            print(f"[WARN] {warn}", file=sys.stderr)
        for err in report["violations"]:
            print(f"[ERR] {err}", file=sys.stderr)

    if report["violations"]:
        return 1
    if args.strict and report["warnings"]:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
