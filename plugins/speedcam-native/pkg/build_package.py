#!/usr/bin/env python3
"""Host-only mcu-pkg .mpk builder for speedcam-native (zero sys.path hacks)."""

from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import struct
import sys
import tarfile
import tempfile
from typing import Any, Dict, List, Optional

from tools.pkg.elf_inspector import ElfValidationError, inspect_elf
from tools.pkg.manifest_validator import ManifestValidationError, validate_manifest
from tools.pkg.mpk_packager import DEFAULT_EPOCH_TIMESTAMP, package_mpk, unpack_mpk
from tools.pkg.recipe_parser import (
    generate_manifest_from_recipe,
    parse_plugin_recipe,
    sha256_file,
)


REQUIRED_HOOK_FILES = (
    "common.sh",
    "launch-cid.sh",
    "on-boot",
    "on-enable",
    "on-disable",
    "on-uninstall",
    "verify-zero-remnants.sh",
)


class PackageBuildError(RuntimeError):
    """Raised when speedcam-native package verification or assembly fails."""


def _load_compat_checker() -> Any:
    compat_path = Path(__file__).with_name("check_v2_compat.py")
    spec = importlib.util.spec_from_file_location("speedcam_native_check_v2_compat", compat_path)
    if spec is None or spec.loader is None:
        raise PackageBuildError(f"Unable to load compatibility checker: {compat_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _read_expected_tcdb_sha256(sha_file: Path) -> str:
    if not sha_file.is_file():
        raise PackageBuildError(f"Missing uk.tcdb.sha256 file: {sha_file}")
    tokens = sha_file.read_text(encoding="utf-8").strip().split()
    if not tokens:
        raise PackageBuildError(f"Empty uk.tcdb.sha256 file: {sha_file}")
    digest = tokens[0].lower()
    if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
        raise PackageBuildError(f"Invalid SHA-256 digest in {sha_file}: {digest!r}")
    return digest


def _verify_armhf_so(so_path: Path, label: str) -> None:
    if not so_path.is_file():
        raise PackageBuildError(f"Missing required {label} shared library: {so_path}")
    try:
        inspect_elf(so_path)
    except ElfValidationError as exc:
        raise PackageBuildError(f"ELF ABI check failed for {label} ({so_path}): {exc}") from exc
    raw_hdr = so_path.read_bytes()[:18]
    (e_type,) = struct.unpack_from("<H", raw_hdr, 16)
    if e_type != 3:  # ET_DYN shared object
        raise PackageBuildError(
            f"Expected ET_DYN (3) shared object for {label} ({so_path}), got e_type={e_type}"
        )


def build_speedcam_native_package(
    repo_root: Optional[Path] = None,
    cid_so: Optional[Path] = None,
    ic_so: Optional[Path] = None,
    include_ic: bool = False,
    tcdb: Optional[Path] = None,
    tcdb_sha256: Optional[Path] = None,
    out_mpk: Optional[Path] = None,
    out_dir: Optional[Path] = None,
    mtime: Optional[int] = None,
) -> Dict[str, Any]:
    """Validate inputs, generate coexistence metadata & manifest.json, and build deterministic .mpk."""
    root = (repo_root or Path(__file__).resolve().parents[3]).resolve()
    plugin_dir = root / "plugins" / "speedcam-native"
    recipe_path = plugin_dir / "plugin.toml"
    if not recipe_path.is_file():
        raise PackageBuildError(f"Missing plugin recipe: {recipe_path}")

    recipe = parse_plugin_recipe(recipe_path)
    plugin_meta = recipe["plugin"]
    plugin_id = plugin_meta["id"]
    version = plugin_meta["version"]

    cid_so_path = (cid_so or (plugin_dir / "cid" / "libspeedcam_cid.so")).resolve()
    _verify_armhf_so(cid_so_path, "libspeedcam_cid.so")

    ic_so_path: Optional[Path] = None
    if include_ic:
        if ic_so is not None:
            ic_so_path = ic_so.resolve()
        else:
            cand_ic = plugin_dir / "ic" / "libspeedcam_ic.so"
            if not cand_ic.is_file():
                cand_ic = plugin_dir / "ic" / "build-arm" / "libspeedcam_ic.so"
            ic_so_path = cand_ic.resolve()
        _verify_armhf_so(ic_so_path, "libspeedcam_ic.so")

    tcdb_path = (tcdb or (plugin_dir / "data" / "uk.tcdb")).resolve()
    tcdb_sha_path = (tcdb_sha256 or (plugin_dir / "data" / "uk.tcdb.sha256")).resolve()
    if not tcdb_path.is_file():
        raise PackageBuildError(f"Missing uk.tcdb database: {tcdb_path}")
    expected_tcdb_sha = _read_expected_tcdb_sha256(tcdb_sha_path)
    actual_tcdb_sha = sha256_file(tcdb_path)
    if actual_tcdb_sha != expected_tcdb_sha:
        raise PackageBuildError(
            f"uk.tcdb SHA-256 mismatch: expected {expected_tcdb_sha}, got {actual_tcdb_sha}"
        )

    hooks_dir = plugin_dir / "hooks"
    for hook_name in REQUIRED_HOOK_FILES:
        hpath = hooks_dir / hook_name
        if not hpath.is_file():
            raise PackageBuildError(f"Missing required hook script: {hpath}")

    compat_mod = _load_compat_checker()
    compat_report = compat_mod.run_v2_compat_check(root)
    if compat_report.get("violations"):
        raise PackageBuildError(
            f"Option 1/Option 2 coexistence check failed: {compat_report['violations']}"
        )

    coexistence_block = {
        "offline_only": True,
        "network_dependencies": compat_report["network_dependencies"],
        "option1": compat_report["option1"],
        "option2": compat_report["option2"],
        "qtcar_conf_finding": compat_report["qtcar_conf_finding"],
        "warnings": compat_report["warnings"],
    }

    pkg_filename = f"{plugin_id}-{version}.mpk"
    if out_mpk is not None:
        dest_mpk = out_mpk.resolve()
    elif out_dir is not None:
        dest_mpk = out_dir.resolve() / pkg_filename
    else:
        dest_mpk = plugin_dir / "pkg" / pkg_filename

    epoch = DEFAULT_EPOCH_TIMESTAMP if mtime is None else mtime

    with tempfile.TemporaryDirectory() as tmp_dir:
        staged = Path(tmp_dir) / "staged"
        (staged / "lib").mkdir(parents=True, exist_ok=True)
        (staged / "data").mkdir(parents=True, exist_ok=True)
        (staged / "hooks").mkdir(parents=True, exist_ok=True)

        shutil.copy2(cid_so_path, staged / "lib" / "libspeedcam_cid.so")
        if ic_so_path is not None:
            shutil.copy2(ic_so_path, staged / "lib" / "libspeedcam_ic.so")
            ic_scripts_dir = plugin_dir / "ic" / "scripts"
            ic_bin_names = (
                "launch-ic.sh",
                "ic-stage-deploy.sh",
                "ic-stage-rollback.sh",
                "ic-boot-stage.sh",
            )
            (staged / "bin").mkdir(parents=True, exist_ok=True)
            for sname in ic_bin_names:
                spath = ic_scripts_dir / sname
                if not spath.is_file():
                    raise PackageBuildError(f"Missing required IC script: {spath}")
                dst_bin = staged / "bin" / sname
                shutil.copy2(spath, dst_bin)
                dst_bin.chmod(0o755)

        shutil.copy2(tcdb_path, staged / "data" / "uk.tcdb")
        (staged / "data" / "uk.tcdb.sha256").write_text(
            f"{expected_tcdb_sha}  uk.tcdb\n", encoding="utf-8"
        )
        (staged / "data" / "coexistence.json").write_text(
            json.dumps(coexistence_block, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

        for hook_name in REQUIRED_HOOK_FILES:
            dst_hook = staged / "hooks" / hook_name
            shutil.copy2(hooks_dir / hook_name, dst_hook)
            dst_hook.chmod(0o755)

        # Deterministic payload.sha256 covering all files except itself and manifest.json
        payload_lines = []
        for item in sorted(staged.rglob("*")):
            if item.is_file():
                rel = item.relative_to(staged).as_posix()
                payload_lines.append(f"{sha256_file(item)}  {rel}")
        (staged / "data" / "payload.sha256").write_text(
            "\n".join(payload_lines) + "\n", encoding="utf-8"
        )

        try:
            manifest = generate_manifest_from_recipe(recipe_path, staged)
            validate_manifest(manifest)
        except ManifestValidationError as exc:
            raise PackageBuildError(f"Manifest validation failed: {exc}") from exc

        (staged / "manifest.json").write_text(
            json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
        )

        package_mpk(staged, dest_mpk, mtime=epoch)

    mpk_sha256 = sha256_file(dest_mpk)
    sha_out = Path(f"{dest_mpk}.sha256")
    sha_out.write_text(f"{mpk_sha256}  {dest_mpk.name}\n", encoding="utf-8")

    return {
        "mpk_path": str(dest_mpk),
        "mpk_sha256_path": str(sha_out),
        "mpk_sha256": mpk_sha256,
        "mpk_size": dest_mpk.stat().st_size,
        "manifest": manifest,
        "coexistence": coexistence_block,
    }


def verify_mpk_archive(mpk_path: Path) -> Dict[str, Any]:
    """Verify .mpk archive integrity, manifest schema, SHA-256 digests, and ELF headers."""
    mpk_path = mpk_path.resolve()
    if not mpk_path.is_file():
        raise PackageBuildError(f"Missing .mpk archive: {mpk_path}")

    sha_sidecar = Path(f"{mpk_path}.sha256")
    if sha_sidecar.is_file():
        expected_mpk_sha = _read_expected_tcdb_sha256(sha_sidecar)
        actual_mpk_sha = sha256_file(mpk_path)
        if actual_mpk_sha != expected_mpk_sha:
            raise PackageBuildError(
                f".mpk SHA-256 mismatch: expected {expected_mpk_sha}, got {actual_mpk_sha}"
            )

    tar_modes: Dict[str, int] = {}
    with tarfile.open(mpk_path, "r:gz") as tf:
        for member in tf.getmembers():
            if member.isfile():
                tar_modes[member.name] = member.mode & 0o777

    with tempfile.TemporaryDirectory() as tmp_dir:
        dest = Path(tmp_dir)
        unpack_mpk(mpk_path, dest)
        manifest_file = dest / "manifest.json"
        if not manifest_file.is_file():
            raise PackageBuildError("Archive missing manifest.json")
        manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
        validate_manifest(manifest)

        declared = set()
        for entry in manifest["files"]:
            rel = entry["path"]
            declared.add(rel)
            fpath = dest / rel
            if not fpath.is_file():
                raise PackageBuildError(f"Missing declared archive file: {rel}")
            if fpath.stat().st_size != entry["size"]:
                raise PackageBuildError(f"Size mismatch for {rel}")
            expected_mode = int(entry["mode"], 8)
            actual_mode = tar_modes.get(rel)
            if actual_mode != expected_mode:
                raise PackageBuildError(
                    f"File mode mismatch for {rel}: expected {entry['mode']}, got {oct(actual_mode or 0)}"
                )
            actual = sha256_file(fpath)
            if actual != entry["sha256"]:
                raise PackageBuildError(
                    f"Checksum mismatch for {rel}: expected {entry['sha256']}, got {actual}"
                )
            if rel.startswith("lib/") and rel.endswith(".so"):
                _verify_armhf_so(fpath, rel)

        for disk_file in dest.rglob("*"):
            if disk_file.is_file():
                rel = disk_file.relative_to(dest).as_posix()
                if rel != "manifest.json" and rel not in declared:
                    raise PackageBuildError(f"Undeclared file in archive: {rel}")

        return manifest


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Build or verify deterministic mcu-pkg .mpk for speedcam-native."
    )
    sub = parser.add_subparsers(dest="command", required=True)

    b_p = sub.add_parser("build", help="Build speedcam-native .mpk package")
    b_p.add_argument("--repo-root", type=Path, default=None)
    b_p.add_argument("--cid-so", type=Path, default=None, help="Path to ARMv7 libspeedcam_cid.so")
    b_p.add_argument("--ic-so", type=Path, default=None, help="Path to ARMv7 libspeedcam_ic.so")
    b_p.add_argument("--include-ic", action="store_true", help="Include libspeedcam_ic.so")
    b_p.add_argument("--tcdb", type=Path, default=None, help="Path to uk.tcdb")
    b_p.add_argument("--tcdb-sha256", type=Path, default=None, help="Path to uk.tcdb.sha256")
    b_p.add_argument("--out", type=Path, default=None, help="Output .mpk path")
    b_p.add_argument("--out-dir", type=Path, default=None, help="Output directory")
    b_p.add_argument("--mtime", type=int, default=None, help="Deterministic epoch timestamp")

    v_p = sub.add_parser("verify", help="Verify an existing .mpk archive")
    v_p.add_argument("package", type=Path, help="Path to .mpk file")

    args = parser.parse_args(argv)
    try:
        if args.command == "build":
            result = build_speedcam_native_package(
                repo_root=args.repo_root,
                cid_so=args.cid_so,
                ic_so=args.ic_so,
                include_ic=args.include_ic,
                tcdb=args.tcdb,
                tcdb_sha256=args.tcdb_sha256,
                out_mpk=args.out,
                out_dir=args.out_dir,
                mtime=args.mtime,
            )
            print(
                f"[OK] Built {result['mpk_path']} ({result['mpk_size']} bytes, sha256={result['mpk_sha256']})"
            )
            return 0
        if args.command == "verify":
            manifest = verify_mpk_archive(args.package)
            print(f"[OK] Verified {args.package.name} ({manifest['id']} {manifest['version']})")
            return 0
    except PackageBuildError as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        return 1
    return 1


if __name__ == "__main__":
    sys.exit(main())
