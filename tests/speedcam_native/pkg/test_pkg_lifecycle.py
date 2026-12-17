"""Comprehensive host-only lifecycle, packaging, Option 1/2 coexistence, and zero-remnant tests."""

from __future__ import annotations

import gzip
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
from typing import Dict, Set

import pytest

from tools.pkg.manifest_validator import validate_manifest
from tools.pkg.mpk_packager import unpack_mpk
from tools.pkg.recipe_parser import generate_manifest_from_recipe, parse_plugin_recipe


REPO_ROOT = Path(__file__).resolve().parents[3]
PLUGIN_DIR = REPO_ROOT / "plugins" / "speedcam-native"
HOOKS_DIR = PLUGIN_DIR / "hooks"
PKG_TOOLS_DIR = PLUGIN_DIR / "pkg"


def _load_pkg_module(name: str, filename: str):
    path = PKG_TOOLS_DIR / filename
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


build_package = _load_pkg_module("speedcam_native_build_package", "build_package.py")
check_v2_compat = _load_pkg_module("speedcam_native_check_v2_compat", "check_v2_compat.py")


def _make_synthetic_elf(
    ei_class: int = 1,
    ei_data: int = 1,
    e_machine: int = 40,
    e_flags: int = 0x05000400,
    e_type: int = 3,
) -> bytes:
    """Create a minimal 52-byte ELF header fixture (default: ARMv7-A EABI5 hard-float ET_DYN)."""
    e_ident = bytes([0x7F, ord("E"), ord("L"), ord("F"), ei_class, ei_data, 1]) + bytes(9)
    endian = "<" if ei_data == 1 else ">"
    if ei_class == 1:
        hdr = struct.pack(
            f"{endian}16sHHIIIIIHHHHHH",
            e_ident,
            e_type,
            e_machine,
            1,  # e_version
            0,  # e_entry
            52,  # e_phoff
            0,  # e_shoff
            e_flags,
            52,  # e_ehsize
            32,  # e_phentsize
            0,  # e_phnum
            40,  # e_shentsize
            0,  # e_shnum
            0,  # e_shstrndx
        )
        return hdr + b"\x00" * 12
    # 64-bit ELF header (64 bytes)
    return struct.pack(
        f"{endian}16sHHIQQQIHHHHHH",
        e_ident,
        e_type,
        e_machine,
        1,
        0,
        64,
        0,
        e_flags,
        64,
        56,
        0,
        64,
        0,
        0,
    )


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _snapshot_tree(base: Path) -> Dict[str, str]:
    """Snapshot relative file/symlink/dir paths under base for zero-remnant diff checks."""
    snap: Dict[str, str] = {}
    if not base.exists():
        return snap
    for p in sorted(base.rglob("*")):
        rel = p.relative_to(base).as_posix()
        if p.is_symlink():
            snap[rel] = f"symlink:{os.readlink(p)}"
        elif p.is_dir():
            snap[rel] = "dir"
        else:
            snap[rel] = f"file:{_sha256_bytes(p.read_bytes())}"
    return snap


def _setup_mock_root(tmp_path: Path, shift_state: str = "1", speed: str = "0") -> Dict[str, Path]:
    """Construct an isolated mock MCU1 filesystem root + mock system binaries."""
    root = tmp_path / "mock_root"
    etc_init = root / "etc" / "init"
    var_dir = root / "var" / "local" / "tesla-custom"
    run_dir = root / "run"
    tmp_dir = root / "tmp"
    mock_bin = tmp_path / "mock_bin"
    proc_dir = root / "proc"
    qt_pid_dir = proc_dir / "4242"
    qt_fd_dir = qt_pid_dir / "fd"

    for d in (etc_init, var_dir, run_dir, tmp_dir, mock_bin, qt_fd_dir):
        d.mkdir(parents=True, exist_ok=True)

    stock_qtcar = etc_init / "qtcar.conf"
    stock_qtcar.write_text(
        "description \"QtCar\"\n"
        "script\n"
        "    QCEXEC=/usr/tesla/UI/bin/QtCar\n"
        "    QCOPTS=\"cid --car ModelS\"\n"
        "    $QCEXEC -- $QCOPTS\n"
        "end script\n",
        encoding="utf-8",
    )

    proc_mounts = proc_dir / "mounts"
    proc_mounts.write_text(
        "rootfs / rootfs rw 0 0\n"
        "tmpfs /run tmpfs rw,nosuid,nodev,mode=755 0 0\n",
        encoding="utf-8",
    )

    (qt_pid_dir / "comm").write_text("QtCar\n", encoding="utf-8")
    (qt_pid_dir / "cmdline").write_bytes(b"/usr/tesla/UI/bin/QtCar\x00cid\x00")
    (qt_pid_dir / "maps").write_text(
        "00010000-00100000 r-xp 00000000 b3:01 100 /usr/tesla/UI/bin/QtCar\n",
        encoding="utf-8",
    )
    os.symlink("/dev/null", qt_fd_dir / "0")

    state_file = tmp_path / "initctl_state.log"
    state_file.write_text("", encoding="utf-8")

    # Mock mount: handles `-t tmpfs ... <dir>` and `--bind <src> <dst>`
    mount_sh = mock_bin / "mount"
    mount_sh.write_text(
        "#!/bin/sh\n"
        "set -u\n"
        f"MOUNTS='{proc_mounts}'\n"
        "if [ \"$1\" = \"-t\" ]; then\n"
        "    fstype=\"$2\"; shift 2\n"
        "    opts=\"rw\"\n"
        "    if [ \"$1\" = \"-o\" ]; then opts=\"$2\"; shift 2; fi\n"
        "    src=\"$1\"; dst=\"$2\"\n"
        "    mkdir -p \"$dst\"\n"
        "    printf '%s %s %s %s 0 0\\n' \"$src\" \"$dst\" \"$fstype\" \"$opts\" >> \"$MOUNTS\"\n"
        "    exit 0\n"
        "fi\n"
        "if [ \"$1\" = \"--bind\" ]; then\n"
        "    src=\"$2\"; dst=\"$3\"\n"
        "    bak=\"${dst}.__pre_bind_bak\"\n"
        "    [ -e \"$bak\" ] || cp -f \"$dst\" \"$bak\"\n"
        "    cp -f \"$src\" \"$dst\"\n"
        "    printf '%s %s none rw,bind 0 0\\n' \"$src\" \"$dst\" >> \"$MOUNTS\"\n"
        "    exit 0\n"
        "fi\n"
        "exit 1\n",
        encoding="utf-8",
    )
    mount_sh.chmod(0o755)

    # Mock umount: removes entry from mock mounts and restores bind-mounted file if backed up
    umount_sh = mock_bin / "umount"
    umount_sh.write_text(
        "#!/bin/sh\n"
        "set -u\n"
        f"MOUNTS='{proc_mounts}'\n"
        "tgt=\"$1\"\n"
        "tmp=\"${MOUNTS}.tmp.$$\"\n"
        "awk -v t=\"$tgt\" '$2 != t { print }' \"$MOUNTS\" > \"$tmp\" && mv -f \"$tmp\" \"$MOUNTS\"\n"
        "bak=\"${tgt}.__pre_bind_bak\"\n"
        "if [ -f \"$bak\" ]; then\n"
        "    mv -f \"$bak\" \"$tgt\"\n"
        "fi\n"
        "exit 0\n",
        encoding="utf-8",
    )
    umount_sh.chmod(0o755)

    # Mock initctl: strictly rejects `restart` and enforces stop -> reload-configuration -> start
    initctl_sh = mock_bin / "initctl"
    reload_flag = tmp_path / "initctl_reloaded"
    initctl_sh.write_text(
        "#!/bin/sh\n"
        "set -u\n"
        f"LOG='{state_file}'\n"
        f"RELOAD_FLAG='{reload_flag}'\n"
        f"QCONF='{stock_qtcar}'\n"
        f"MAPS='{qt_pid_dir / 'maps'}'\n"
        f"COMM='{qt_pid_dir / 'comm'}'\n"
        "printf '%s\\n' \"$*\" >> \"$LOG\"\n"
        "case \"$1\" in\n"
        "    reload-configuration)\n"
        "        [ -f \"$COMM\" ] && exit 98\n"
        "        : > \"$RELOAD_FLAG\"\n"
        "        exit 0 ;;\n"
        "    status)\n"
        "        if [ -f \"$COMM\" ]; then printf 'qtcar start/running, process 4242\\n'; else printf 'qtcar stop/waiting\\n'; fi\n"
        "        exit 0 ;;\n"
        "    restart)\n"
        "        printf 'initctl restart qtcar does not reload bind mounts\\n' >&2\n"
        "        exit 99 ;;\n"
        "    start)\n"
        "        [ -f \"$RELOAD_FLAG\" ] || { printf 'start called before reload-configuration\\n' >&2; exit 97; }\n"
        "        rm -f \"$RELOAD_FLAG\"\n"
        "        printf 'QtCar\\n' > \"$COMM\"\n"
        "        printf '00010000-00100000 r-xp 00000000 b3:01 100 /usr/tesla/UI/bin/QtCar\\n' > \"$MAPS\"\n"
        "        if grep -Fq 'launch-cid.sh' \"$QCONF\" 2>/dev/null; then\n"
        f"            printf 'b6000000-b6010000 r-xp 00000000 00:10 200 %s/run/tesla-custom/plugins/speedcam-native/libspeedcam_cid.so\\n' '{root}' >> \"$MAPS\"\n"
        "        fi\n"
        "        if grep -Fq 'libqtcar-privacy.so' \"$QCONF\" 2>/dev/null; then\n"
        f"            printf 'b6100000-b6110000 r-xp 00000000 00:10 201 %s/run/tesla-custom/shield/libqtcar-privacy.so\\n' '{root}' >> \"$MAPS\"\n"
        "        fi\n"
        "        exit 0 ;;\n"
        "    stop)\n"
        "        rm -f \"$COMM\" \"$RELOAD_FLAG\"\n"
        "        exit 0 ;;\n"
        "esac\n"
        "exit 1\n",
        encoding="utf-8",
    )
    initctl_sh.chmod(0o755)

    lv_sh = mock_bin / "lv"
    lv_sh.write_text(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        f"    VAPI_shiftState) printf '%s\\n' '{shift_state}' ;;\n"
        f"    VAPI_vehicleSpeed) printf '%s\\n' '{speed}' ;;\n"
        "    *) exit 1 ;;\n"
        "esac\n",
        encoding="utf-8",
    )
    lv_sh.chmod(0o755)

    pgrep_sh = mock_bin / "pgrep"
    pgrep_sh.write_text(
        "#!/bin/sh\n"
        f"[ -f '{qt_pid_dir / 'comm'}' ] && printf '4242\\n' && exit 0\n"
        "exit 1\n",
        encoding="utf-8",
    )
    pgrep_sh.chmod(0o755)

    return {
        "root": root,
        "etc_init": etc_init,
        "stock_qtcar": stock_qtcar,
        "proc_dir": proc_dir,
        "proc_mounts": proc_mounts,
        "qt_pid_dir": qt_pid_dir,
        "qt_fd_dir": qt_fd_dir,
        "mock_bin": mock_bin,
        "mount": mount_sh,
        "umount": umount_sh,
        "initctl": initctl_sh,
        "lv": lv_sh,
        "pgrep": pgrep_sh,
        "state_file": state_file,
    }


def _hook_env(mock: Dict[str, Path]) -> Dict[str, str]:
    env = os.environ.copy()
    env.update(
        {
            "ROOT_PREFIX": str(mock["root"]),
            "PROC_DIR": str(mock["proc_dir"]),
            "PROC_MOUNTS": str(mock["proc_mounts"]),
            "MOUNT_BIN": str(mock["mount"]),
            "UMOUNT_BIN": str(mock["umount"]),
            "INITCTL_BIN": str(mock["initctl"]),
            "LV_BIN": str(mock["lv"]),
            "PGREP_BIN": str(mock["pgrep"]),
            "QTCAR_PID": "4242",
            "SPEEDCAM_SKIP_BOOT_WAIT": "1",
        }
    )
    return env


def test_plugin_toml_conforms_to_recipe_and_schema(tmp_path: Path) -> None:
    recipe = parse_plugin_recipe(PLUGIN_DIR / "plugin.toml")
    assert recipe["plugin"]["id"] == "speedcam-native"
    assert recipe["plugin"]["type"] == "runtime_hook"
    assert recipe["plugin"]["target_abi"] == "armv7l-linux-gnueabihf"
    assert recipe["resource_limits"]["max_rss_mb"] == 8.0
    assert recipe["resource_limits"]["max_cpu_percent"] == 2.0
    assert recipe["hooks"] == {
        "boot": "hooks/on-boot",
        "enable": "hooks/on-enable",
        "disable": "hooks/on-disable",
        "uninstall": "hooks/on-uninstall",
    }

    staged = tmp_path / "staged"
    (staged / "lib").mkdir(parents=True)
    (staged / "hooks").mkdir(parents=True)
    (staged / "lib" / "libspeedcam_cid.so").write_bytes(_make_synthetic_elf())
    for h in HOOKS_DIR.iterdir():
        if h.is_file():
            shutil.copy2(h, staged / "hooks" / h.name)

    manifest = generate_manifest_from_recipe(PLUGIN_DIR / "plugin.toml", staged)
    validate_manifest(manifest)
    assert manifest["id"] == "speedcam-native"
    assert manifest["resource_limits"]["max_rss_mb"] == 8.0
    assert manifest["resource_limits"]["max_cpu_percent"] == 2.0


def test_build_package_deterministic_and_verify_with_ic(tmp_path: Path) -> None:
    cid_so = tmp_path / "libspeedcam_cid.so"
    ic_so = tmp_path / "libspeedcam_ic.so"
    cid_so.write_bytes(_make_synthetic_elf())
    ic_so.write_bytes(_make_synthetic_elf())

    out1 = tmp_path / "dist1"
    out2 = tmp_path / "dist2"
    res1 = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=out1,
        mtime=1729188000,
    )
    res2 = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=out2,
        mtime=1729188000,
    )
    assert res1["mpk_sha256"] == res2["mpk_sha256"]
    assert Path(res1["mpk_path"]).read_bytes() == Path(res2["mpk_path"]).read_bytes()

    manifest = build_package.verify_mpk_archive(Path(res1["mpk_path"]))
    assert manifest["id"] == "speedcam-native"
    declared: Set[str] = {f["path"] for f in manifest["files"]}
    assert "lib/libspeedcam_cid.so" in declared
    assert "data/uk.tcdb" in declared
    assert "data/coexistence.json" in declared
    assert "data/payload.sha256" in declared

    unpack_dir = tmp_path / "unpacked"
    unpack_mpk(Path(res1["mpk_path"]), unpack_dir)
    coex = json.loads((unpack_dir / "data" / "coexistence.json").read_text(encoding="utf-8"))
    assert coex["offline_only"] is True
    assert coex["network_dependencies"]["outbound_endpoints"] == []
    assert coex["option1"]["v2_touches_qtcar_conf"] is False
    assert coex["option2"]["v2_touches_qtcar_conf"] is True

    # Verify optional --include-ic build
    out_ic = tmp_path / "dist_ic"
    res_ic = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        ic_so=ic_so,
        include_ic=True,
        out_dir=out_ic,
    )
    manifest_ic = build_package.verify_mpk_archive(Path(res_ic["mpk_path"]))
    declared_ic = {f["path"]: f["mode"] for f in manifest_ic["files"]}
    assert "lib/libspeedcam_ic.so" in declared_ic
    for ic_bin in (
        "bin/launch-ic.sh",
        "bin/ic-stage-deploy.sh",
        "bin/ic-stage-rollback.sh",
        "bin/ic-boot-stage.sh",
    ):
        assert declared_ic.get(ic_bin) == "0755", f"Expected {ic_bin} mode 0755 in .mpk"


def test_build_package_negative_elf_and_checksum_rejections(tmp_path: Path) -> None:
    good_so = tmp_path / "good.so"
    good_so.write_bytes(_make_synthetic_elf())

    # 1. Missing libspeedcam_cid.so
    with pytest.raises(build_package.PackageBuildError, match="Missing required libspeedcam_cid.so"):
        build_package.build_speedcam_native_package(
            repo_root=REPO_ROOT,
            cid_so=tmp_path / "nonexistent.so",
            out_dir=tmp_path / "out_missing",
        )

    # 2. Host x86_64 ELF (class=2, e_machine=62)
    x86_so = tmp_path / "x86_64.so"
    x86_so.write_bytes(_make_synthetic_elf(ei_class=2, e_machine=62, e_flags=0))
    with pytest.raises(build_package.PackageBuildError, match="ELF ABI check failed"):
        build_package.build_speedcam_native_package(
            repo_root=REPO_ROOT,
            cid_so=x86_so,
            out_dir=tmp_path / "out_x86",
        )

    # 3. Host arm64/aarch64 ELF (class=2, e_machine=183)
    arm64_so = tmp_path / "arm64.so"
    arm64_so.write_bytes(_make_synthetic_elf(ei_class=2, e_machine=183, e_flags=0))
    with pytest.raises(build_package.PackageBuildError, match="ELF ABI check failed"):
        build_package.build_speedcam_native_package(
            repo_root=REPO_ROOT,
            cid_so=arm64_so,
            out_dir=tmp_path / "out_arm64",
        )

    # 4. Soft-float ARM ELF (EF_ARM_ABI_FLOAT_SOFT = 0x00000200, missing hard-float 0x400)
    softfp_so = tmp_path / "softfp.so"
    softfp_so.write_bytes(_make_synthetic_elf(ei_class=1, e_machine=40, e_flags=0x05000200))
    with pytest.raises(build_package.PackageBuildError, match="ELF ABI check failed"):
        build_package.build_speedcam_native_package(
            repo_root=REPO_ROOT,
            cid_so=softfp_so,
            out_dir=tmp_path / "out_softfp",
        )

    # 5. Tampered uk.tcdb SHA-256
    bad_tcdb_sha = tmp_path / "bad.tcdb.sha256"
    bad_tcdb_sha.write_text("0" * 64 + "  uk.tcdb\n", encoding="utf-8")
    with pytest.raises(build_package.PackageBuildError, match="uk.tcdb SHA-256 mismatch"):
        build_package.build_speedcam_native_package(
            repo_root=REPO_ROOT,
            cid_so=good_so,
            tcdb_sha256=bad_tcdb_sha,
            out_dir=tmp_path / "out_bad_tcdb",
        )

    # 6. Tampered .mpk member checksum rejected on verify
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=good_so,
        out_dir=tmp_path / "out_tamper",
    )
    tampered_mpk = tmp_path / "tampered.mpk"
    raw_members = []
    with tarfile.open(res["mpk_path"], "r:gz") as tf:
        for member in tf.getmembers():
            data = tf.extractfile(member).read()
            if member.name == "data/uk.tcdb":
                data = b"TAMPERED" + data[8:]
            raw_members.append((member, data))
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf_out:
        for member, data in raw_members:
            member.size = len(data)
            tf_out.addfile(member, io.BytesIO(data))
    with gzip.GzipFile(filename="", mode="wb", fileobj=tampered_mpk.open("wb"), mtime=0.0) as gz:
        gz.write(buf.getvalue())

    with pytest.raises(build_package.PackageBuildError, match="Checksum mismatch"):
        build_package.verify_mpk_archive(tampered_mpk)


def test_negative_stage_dir_under_var_and_park_gate_and_skip_park_prod(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="4", speed="0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    dist = tmp_path / "dist"
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=dist,
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    # 1. Rejects runtime STAGE_DIR under /var (both literal /var and $ROOT_PREFIX/var)
    env_var = _hook_env(mock)
    env_var["STAGE_DIR"] = str(mock["root"] / "var" / "tmp" / "speedcam-stage")
    proc = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env_var,
        capture_output=True,
        text=True,
    )
    assert proc.returncode != 0
    assert "forbidden" in proc.stderr.lower()

    # 2. Rejects activation when VAPI_shiftState != 1 (Drive = 4), leaving qtcar.conf 100% stock
    stock_before = mock["stock_qtcar"].read_text(encoding="utf-8")
    env_drive = _hook_env(mock)
    proc_drive = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env_drive,
        capture_output=True,
        text=True,
    )
    assert proc_drive.returncode != 0
    assert "not in park" in proc_drive.stderr.lower()
    assert mock["stock_qtcar"].read_text(encoding="utf-8") == stock_before
    assert not (mock["root"] / "run" / "tesla-custom" / "plugins" / "speedcam-native").exists()

    # 3. Rejects --skip-park-check in production (SPEEDCAM_MOCK_TEST not set)
    proc_skip_prod = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable"), "--skip-park-check"],
        env=env_drive,
        capture_output=True,
        text=True,
    )
    assert proc_skip_prod.returncode != 0
    assert "blocked in production" in proc_skip_prod.stderr.lower()

    # 4. Rejects --skip-park-check even with SPEEDCAM_MOCK_TEST=1 when production-live sentinel exists
    prod_sentinel = mock["root"] / "var" / "local" / "tesla-custom" / "production-live"
    prod_sentinel.write_text("1\n", encoding="utf-8")
    env_prod_sentinel = _hook_env(mock)
    env_prod_sentinel["SPEEDCAM_MOCK_TEST"] = "1"
    proc_skip_sent = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable"), "--skip-park-check"],
        env=env_prod_sentinel,
        capture_output=True,
        text=True,
    )
    assert proc_skip_sent.returncode != 0
    assert "blocked in production" in proc_skip_sent.stderr.lower()

    # 5. Rejects activation when speed != 0 even if VAPI_shiftState == 1
    mock_moving = _setup_mock_root(tmp_path / "moving", shift_state="1", speed="12")
    pkg_moving = mock_moving["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_moving)
    proc_moving = subprocess.run(
        ["/bin/sh", str(pkg_moving / "hooks" / "on-enable")],
        env=_hook_env(mock_moving),
        capture_output=True,
        text=True,
    )
    assert proc_moving.returncode != 0
    assert "park gate rejected" in proc_moving.stderr.lower()


def test_force_emergency_disable_and_ic_rollback_guard(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="4", speed="0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    # Enable with mock skip-park-check
    env = _hook_env(mock)
    env["SPEEDCAM_MOCK_TEST"] = "1"
    p_en = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable"), "--skip-park-check"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_en.returncode == 0, p_en.stderr

    # While QtCar is still running and car is in Drive (4), --force-emergency must still enforce Park
    p_em_running = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable"), "--force-emergency"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_em_running.returncode != 0

    # Once QtCar is stopped, --force-emergency succeeds cleanly
    subprocess.run([str(mock["initctl"]), "stop", "qtcar"], check=True)
    p_em_stopped = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable"), "--force-emergency"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_em_stopped.returncode == 0, p_em_stopped.stderr

    # IC volatile stage rollback: skipped on non-ic host, executed on ic host
    ic_stage = mock["root"] / "tmp" / "tesla-custom-ic"
    ic_stage.mkdir(parents=True, exist_ok=True)
    (ic_stage / "active").write_text("1\n", encoding="utf-8")
    ic_ran = tmp_path / "ic_rollback.ran"
    (ic_stage / "rollback.sh").write_text(
        f"#!/bin/sh\ntouch '{ic_ran}'\nrm -rf '{ic_stage}'\n",
        encoding="utf-8",
    )
    (ic_stage / "rollback.sh").chmod(0o755)

    # Restore comm so find_qtcar_pids works, test on-uninstall with SPEEDCAM_HOST_ROLE=ic
    env_ic = env.copy()
    env_ic["SPEEDCAM_HOST_ROLE"] = "ic"
    p_un_ic = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-uninstall")],
        env=env_ic,
        capture_output=True,
        text=True,
    )
    assert p_un_ic.returncode == 0, p_un_ic.stderr
    assert ic_ran.is_file()
    assert not ic_stage.exists()


def test_negative_tampered_tcdb_in_pkg_dir_rejected_by_on_enable(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    # Tamper uk.tcdb on disk before on-enable
    (pkg_dir / "data" / "uk.tcdb").write_bytes(b"corrupted-db")

    proc = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=_hook_env(mock),
        capture_output=True,
        text=True,
    )
    assert proc.returncode != 0
    assert "mismatch" in proc.stderr.lower()
    assert not (mock["root"] / "run" / "tesla-custom" / "plugins" / "speedcam-native").exists()


def test_full_lifecycle_and_zero_remnant_mock_root(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    stock_sha = _sha256_bytes(mock["stock_qtcar"].read_bytes())

    # Pre-install snapshot of root directories managed by lifecycle
    pre_etc = _snapshot_tree(root / "etc")
    pre_var = _snapshot_tree(root / "var")
    pre_run = _snapshot_tree(root / "run")
    pre_tmp = _snapshot_tree(root / "tmp")

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    env = _hook_env(mock)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    # 1. Enable
    p_en = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_en.returncode == 0, p_en.stderr
    assert (stage_dir / "libspeedcam_cid.so").is_file()
    assert (stage_dir / "uk.tcdb").is_file()
    assert (stage_dir / "launch-cid.sh").is_file()
    assert (stage_dir / "qtcar.conf").is_file()
    assert (stage_dir / "state" / "armed").is_file()
    assert (stage_dir / "assets").is_dir()
    assert ((stage_dir / "assets").stat().st_mode & 0o777) == 0o755
    assert "launch-cid.sh" in mock["stock_qtcar"].read_text(encoding="utf-8")
    assert f"{stage_dir}/qtcar.conf {mock['stock_qtcar']}" in mock["proc_mounts"].read_text(encoding="utf-8")
    initctl_cmds = mock["state_file"].read_text(encoding="utf-8").splitlines()
    assert "restart qtcar" not in initctl_cmds
    assert "stop qtcar" in initctl_cmds
    assert "reload-configuration" in initctl_cmds
    assert "start qtcar" in initctl_cmds
    assert initctl_cmds.index("stop qtcar") < initctl_cmds.index("reload-configuration") < initctl_cmds.index("start qtcar")

    # 1b. Disable with empty pre-created assets/ dir removes it cleanly
    p_dis_empty = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_dis_empty.returncode == 0, p_dis_empty.stderr
    assert not stage_dir.exists()

    # Re-enable and simulate materialized runtime assets/*.png + *.tmp and state/status.json written by QtCar
    p_en_pop = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_en_pop.returncode == 0, p_en_pop.stderr
    assets_dir = stage_dir / "assets"
    assert assets_dir.is_dir()
    assert (assets_dir.stat().st_mode & 0o777) == 0o755
    (assets_dir / "asset_pin_fixed_day.png").write_bytes(b"\x89PNG\r\n\x1a\n")
    (assets_dir / "asset_capsule_bg.png.tmp").write_bytes(b"partial")
    (stage_dir / "state" / "status.json").write_text('{"syms_ok":true}\n', encoding="utf-8")
    (stage_dir / "status.json").write_text('{"syms_ok":true}\n', encoding="utf-8")

    # 2. Disable
    p_dis = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_dis.returncode == 0, p_dis.stderr
    assert not stage_dir.exists()
    assert _sha256_bytes(mock["stock_qtcar"].read_bytes()) == stock_sha
    assert "speedcam-native" not in mock["proc_mounts"].read_text(encoding="utf-8")

    # 3. Re-enable, populate assets/ & state/status.json again, then directly on-uninstall
    p_en2 = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_en2.returncode == 0, p_en2.stderr
    (stage_dir / "assets").mkdir(parents=True, exist_ok=True)
    (stage_dir / "assets" / "asset_banner_icon.png").write_bytes(b"\x89PNG\r\n\x1a\n")
    (stage_dir / "state" / "status.json").write_text('{"syms_ok":true}\n', encoding="utf-8")
    p_un = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-uninstall")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_un.returncode == 0, p_un.stderr

    # 4. Assert pre/post filesystem diff is 100% empty
    assert _snapshot_tree(root / "etc") == pre_etc
    assert _snapshot_tree(root / "var") == pre_var
    assert _snapshot_tree(root / "run") == pre_run
    assert _snapshot_tree(root / "tmp") == pre_tmp

    # 5. Run standalone verify-zero-remnants.sh (from repo HOOKS_DIR since PKG_DIR is removed)
    env_vzr = env.copy()
    env_vzr["STOCK_QTCAR_SHA256"] = stock_sha
    p_vzr = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_vzr.returncode == 0, p_vzr.stderr

    # 6. Negative verify-zero-remnants checks: must FAIL on leftover file, stray mount, or missing probe
    stray_tmp = root / "tmp" / "speedcam-native-crash.log"
    stray_tmp.write_text("leftover", encoding="utf-8")
    p_bad_file = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_bad_file.returncode != 0
    stray_tmp.unlink()

    mounts_orig = mock["proc_mounts"].read_text(encoding="utf-8")
    mock["proc_mounts"].write_text(
        mounts_orig + f"tmpfs {stage_dir} tmpfs rw 0 0\n",
        encoding="utf-8",
    )
    p_bad_mnt = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_bad_mnt.returncode != 0
    mock["proc_mounts"].write_text(mounts_orig, encoding="utf-8")

    # Missing baseline probe must fail closed
    env_no_base = env.copy()
    p_no_base = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_no_base,
        capture_output=True,
        text=True,
    )
    assert p_no_base.returncode != 0

    # Legitimate stock system /var/run FD in QtCar must NOT cause false failure
    sys_var_fd = mock["qt_fd_dir"] / "7"
    os.symlink("/var/run/dbus/system_bus_socket", sys_var_fd)
    p_sys_fd = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_sys_fd.returncode == 0, p_sys_fd.stderr
    sys_var_fd.unlink()

    # Open custom /var/local/tesla-custom FD in QtCar must fail verify-zero-remnants.sh
    bad_fd = mock["qt_fd_dir"] / "9"
    os.symlink("/var/local/tesla-custom/plugins/speedcam-native/data/uk.tcdb", bad_fd)
    p_bad_fd = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_bad_fd.returncode != 0
    bad_fd.unlink()


def test_cid_self_disarming_wrapper_crash_and_option2_preload_chain(tmp_path: Path) -> None:
    stage_dir = tmp_path / "run" / "tesla-custom" / "plugins" / "speedcam-native"
    state_dir = stage_dir / "state"
    state_dir.mkdir(parents=True)
    launcher = stage_dir / "launch-cid.sh"
    shutil.copy2(HOOKS_DIR / "launch-cid.sh", launcher)
    launcher.chmod(0o755)

    (stage_dir / "libspeedcam_cid.so").write_bytes(_make_synthetic_elf())
    (stage_dir / "uk.tcdb").write_bytes(b"TCDB")
    (state_dir / "armed").write_text("", encoding="utf-8")

    run_log = tmp_path / "qtcar_runs.log"
    mock_qtcar = tmp_path / "mock_qtcar.sh"
    mock_qtcar.write_text(
        "#!/bin/sh\n"
        f"printf 'LD_PRELOAD=%s|DB=%s|ARMED_EXISTS=%s|ARGS=%s\\n' "
        "\"${LD_PRELOAD:-}\" \"${SPEEDCAM_DB_PATH:-}\" "
        f"\"$([ -e '{state_dir / 'armed'}' ] && echo 1 || echo 0)\" \"$*\" >> '{run_log}'\n"
        "case \"${LD_PRELOAD:-}\" in\n"
        "    *libspeedcam_cid.so*) exit 139 ;;\n"
        "esac\n"
        "exit 0\n",
        encoding="utf-8",
    )
    mock_qtcar.chmod(0o755)

    env = os.environ.copy()
    env.update(
        {
            "ROOT_PREFIX": str(tmp_path),
            "STAGE_DIR": str(stage_dir),
            "LD_PRELOAD": "/run/tesla-custom/shield/libqtcar-privacy.so",
            "PRIVACY_BASELINE_AP": "2",
        }
    )

    # Attempt #1 (armed, including leading `exec` from RunQtCar.vars QCEXEC="exec start-stop-daemon ..."):
    # loads libspeedcam_cid.so + preserves libqtcar-privacy.so, consumes armed before exec, crashes 139
    p1 = subprocess.run(
        ["/bin/sh", str(launcher), "exec", str(mock_qtcar), "cid", "--car", "ModelS"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p1.returncode == 139
    assert not (state_dir / "armed").exists()

    # Attempt #2 (Upstart retry after crash): armed absent -> runs stock QtCar without libspeedcam_cid.so, keeps libqtcar-privacy.so
    p2 = subprocess.run(
        ["/bin/sh", str(launcher), "exec", str(mock_qtcar), "cid", "--car", "ModelS"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p2.returncode == 0

    lines = run_log.read_text(encoding="utf-8").splitlines()
    assert len(lines) == 2
    assert f"LD_PRELOAD={stage_dir / 'libspeedcam_cid.so'}:/run/tesla-custom/shield/libqtcar-privacy.so" in lines[0]
    assert f"DB={stage_dir / 'uk.tcdb'}" in lines[0]
    assert "ARMED_EXISTS=0" in lines[0]
    assert "ARGS=cid --car ModelS" in lines[0]

    assert "LD_PRELOAD=/run/tesla-custom/shield/libqtcar-privacy.so|" in lines[1]
    assert "libspeedcam_cid.so" not in lines[1]
    assert "DB=|" in lines[1]

    # Negative: `launch-cid.sh exec` with nothing following must fail non-zero
    p_bad_exec = subprocess.run(
        ["/bin/sh", str(launcher), "exec"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_bad_exec.returncode == 127


def test_option1_and_option2_coexistence_and_qtcar_layering(tmp_path: Path) -> None:
    # 1. Static repo compatibility inspection
    report = check_v2_compat.run_v2_compat_check(REPO_ROOT)
    assert report["status"] == "COMPATIBLE_WITH_LAYERING"
    assert report["offline_only"] is True
    assert report["violations"] == []
    assert report["option1"]["v2_touches_qtcar_conf"] is False
    assert report["option2"]["v2_touches_qtcar_conf"] is True
    assert report["option2"]["speedcam_layers_qtcar_conf"] is True

    # 2. Mock-root Option 2 active -> enable speedcam-native -> disable restores Option 2 qtcar.conf
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    run_shield = root / "run" / "tesla-custom" / "shield"
    policy_dir = root / "run" / "tesla-custom" / "lib" / "policy.d"
    run_shield.mkdir(parents=True, exist_ok=True)
    policy_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(
        REPO_ROOT / "tools" / "v2" / "cid" / "lib" / "policy.d" / "selective-tesla.conf",
        policy_dir / "active.conf",
    )

    opt2_qtcar = run_shield / "qtcar.conf"
    opt2_qtcar.write_text(
        "description \"QtCar\"\n"
        "script\n"
        "    QCEXEC=/usr/tesla/UI/bin/QtCar\n"
        "    QCOPTS=\"cid --car ModelS\"\n"
        "    export PRIVACY_BASELINE_AP=2\n"
        "    export LD_PRELOAD=/run/tesla-custom/shield/libqtcar-privacy.so\n"
        "    $QCEXEC -- $QCOPTS\n"
        "end script\n",
        encoding="utf-8",
    )
    # Simulate Option 2 already bind-mounted onto /etc/init/qtcar.conf
    subprocess.run(
        [str(mock["mount"]), "--bind", str(opt2_qtcar), str(mock["stock_qtcar"])],
        check=True,
    )

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    env = _hook_env(mock)
    p_en = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_en.returncode == 0, p_en.stderr
    layered_txt = mock["stock_qtcar"].read_text(encoding="utf-8")
    assert "export PRIVACY_BASELINE_AP=2" in layered_txt
    assert "export LD_PRELOAD=/run/tesla-custom/shield/libqtcar-privacy.so" in layered_txt
    assert "launch-cid.sh" in layered_txt

    p_dis = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-disable")], env=env, capture_output=True, text=True)
    assert p_dis.returncode == 0, p_dis.stderr
    restored_txt = mock["stock_qtcar"].read_text(encoding="utf-8")
    assert "export PRIVACY_BASELINE_AP=2" in restored_txt
    assert "libqtcar-privacy.so" in restored_txt
    assert "launch-cid.sh" not in restored_txt


def test_cold_boot_v2_in_boot_skips_initctl_reload_and_preserves_latches(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    # During cold boot QtCar is not yet started
    (mock["qt_pid_dir"] / "comm").unlink()
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    env = _hook_env(mock)
    env["V2_IN_BOOT"] = "1"
    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr
    assert mock["state_file"].read_text(encoding="utf-8") == ""
    assert "launch-cid.sh" in mock["stock_qtcar"].read_text(encoding="utf-8")


def test_option2_late_failure_restores_bind_mount_and_cleans_stage(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    run_shield = root / "run" / "tesla-custom" / "shield"
    policy_dir = root / "run" / "tesla-custom" / "lib" / "policy.d"
    run_shield.mkdir(parents=True, exist_ok=True)
    policy_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(
        REPO_ROOT / "tools" / "v2" / "cid" / "lib" / "policy.d" / "selective-tesla.conf",
        policy_dir / "active.conf",
    )
    opt2_qtcar = run_shield / "qtcar.conf"
    opt2_qtcar.write_text(
        "script\n"
        "    export PRIVACY_BASELINE_AP=1\n"
        "    export LD_PRELOAD=/run/tesla-custom/shield/libqtcar-privacy.so\n"
        "    $QCEXEC -- $QCOPTS\n"
        "end script\n",
        encoding="utf-8",
    )
    subprocess.run([str(mock["mount"]), "--bind", str(opt2_qtcar), str(mock["stock_qtcar"])], check=True)

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    # Make initctl fail on reload-configuration to trigger late failure rollback
    failing_initctl = tmp_path / "fail_initctl.sh"
    failing_initctl.write_text(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "    status) printf 'qtcar start/running, process 4242\\n'; exit 0 ;;\n"
        "    stop) exit 0 ;;\n"
        "    reload-configuration) exit 1 ;;\n"
        "    start) exit 0 ;;\n"
        "esac\n"
        "exit 1\n",
        encoding="utf-8",
    )
    failing_initctl.chmod(0o755)

    env = _hook_env(mock)
    env["INITCTL_BIN"] = str(failing_initctl)
    p_fail = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_fail.returncode != 0
    assert not (root / "run" / "tesla-custom" / "plugins" / "speedcam-native").exists()
    restored = mock["stock_qtcar"].read_text(encoding="utf-8")
    assert "libqtcar-privacy.so" in restored
    assert "launch-cid.sh" not in restored
    assert f"{opt2_qtcar} {mock['stock_qtcar']}" in mock["proc_mounts"].read_text(encoding="utf-8")


def test_key_order_independent_manifest_and_qtcar_awk_guard_and_elf_mode_negatives(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    # qtcar.conf with pre-start exec AND exec >/dev/null before $QCEXEC -- $QCOPTS
    mock["stock_qtcar"].write_text(
        "pre-start script\n"
        "    exec logger -t qtcar-prestart\n"
        "end script\n"
        "script\n"
        "    exec >/dev/null 2>&1\n"
        "    QCEXEC=/usr/tesla/UI/bin/QtCar\n"
        "    QCOPTS=\"cid --car ModelS\"\n"
        "    $QCEXEC -- $QCOPTS\n"
        "end script\n",
        encoding="utf-8",
    )

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    # Rewrite manifest.json with reversed key order (sha256 before path) in single-line JSON
    m_path = pkg_dir / "manifest.json"
    m_data = json.loads(m_path.read_text(encoding="utf-8"))
    reordered_files = [
        {"size": f["size"], "sha256": f["sha256"], "mode": f["mode"], "path": f["path"]}
        for f in m_data["files"]
    ]
    m_data["files"] = reordered_files
    m_path.write_text(json.dumps(m_data, separators=(",", ":")), encoding="utf-8")

    env = _hook_env(mock)
    p_en = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_en.returncode == 0, p_en.stderr
    composed = mock["stock_qtcar"].read_text(encoding="utf-8")
    assert "exec logger -t qtcar-prestart" in composed
    assert "exec >/dev/null 2>&1" in composed
    assert composed.count("launch-cid.sh") == 1
    assert "launch-cid.sh $QCEXEC -- $QCOPTS" in composed

    # Negative: ET_EXEC (e_type=2) rejected for libspeedcam_cid.so
    exec_so = tmp_path / "et_exec.so"
    exec_so.write_bytes(_make_synthetic_elf(e_type=2))
    with pytest.raises(build_package.PackageBuildError, match="ET_DYN"):
        build_package.build_speedcam_native_package(
            repo_root=REPO_ROOT,
            cid_so=exec_so,
            out_dir=tmp_path / "out_exec",
        )

    # Negative: wrong tar mode rejected in verify_mpk_archive
    bad_mode_mpk = tmp_path / "bad_mode.mpk"
    raw_members = []
    with tarfile.open(res["mpk_path"], "r:gz") as tf:
        for member in tf.getmembers():
            data = tf.extractfile(member).read()
            if member.name == "hooks/on-boot":
                member.mode = 0o644
            raw_members.append((member, data))
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf_out:
        for member, data in raw_members:
            tf_out.addfile(member, io.BytesIO(data))
    with gzip.GzipFile(filename="", mode="wb", fileobj=bad_mode_mpk.open("wb"), mtime=0.0) as gz:
        gz.write(buf.getvalue())
    with pytest.raises(build_package.PackageBuildError, match="File mode mismatch"):
        build_package.verify_mpk_archive(bad_mode_mpk)

    # Negative: SPEEDCAM_MOCK_SHIFT_STATE ignored in production (SPEEDCAM_MOCK_TEST=0)
    env_prod_mock = _hook_env(mock)
    env_prod_mock["SPEEDCAM_MOCK_SHIFT_STATE"] = "1"
    # Replace lv with Drive=4; in prod SPEEDCAM_MOCK_SHIFT_STATE must NOT override lv
    mock["lv"].write_text("#!/bin/sh\nprintf '4\\n'\n", encoding="utf-8")
    p_prod_mock = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
        env=env_prod_mock,
        capture_output=True,
        text=True,
    )
    assert p_prod_mock.returncode != 0


def test_bench_invalid_park_gate_and_bench_env_gating(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="\"<invalid>\"", speed="\"<invalid>\"")
    root = mock["root"]
    base_dir = root / "var" / "local" / "tesla-custom"
    # Update mock lv to also answer VAPI_driveRailOn
    def _set_lv(shift: str, speed: str, rail: str) -> None:
        mock["lv"].write_text(
            "#!/bin/sh\n"
            "case \"$1\" in\n"
            f"    VAPI_shiftState) printf '%s\\n' '{shift}' ;;\n"
            f"    VAPI_vehicleSpeed) printf '%s\\n' '{speed}' ;;\n"
            f"    VAPI_driveRailOn) printf '%s\\n' '{rail}' ;;\n"
            "    *) exit 1 ;;\n"
            "esac\n",
            encoding="utf-8",
        )
        mock["lv"].chmod(0o755)

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = base_dir / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    env = _hook_env(mock)

    # 1. Missing bench-mode: <invalid> MUST be rejected
    _set_lv('"<invalid>"', '"<invalid>"', '"false"')
    p_no_bench = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_no_bench.returncode != 0

    # 2. bench-mode present + driveRailOn=true: MUST be rejected
    bench_flag = base_dir / "bench-mode"
    bench_flag.write_text("1\n", encoding="utf-8")
    _set_lv('"<invalid>"', '"<invalid>"', '"true"')
    p_rail_on = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_rail_on.returncode != 0

    # 3. bench-mode present + driveRailOn=false + non-zero speed: MUST be rejected
    _set_lv('"<invalid>"', '"12.5"', '"false"')
    p_speed = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_speed.returncode != 0

    # 4. bench-mode present + production-live present + driveRailOn=false: MUST be rejected
    prod_flag = base_dir / "production-live"
    prod_flag.write_text("1\n", encoding="utf-8")
    _set_lv('"<invalid>"', '"<invalid>"', '"false"')
    p_prod = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_prod.returncode != 0
    prod_flag.unlink()

    # 5. bench-mode present + no production-live + <invalid> + driveRailOn=false: PASS
    p_ok = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_ok.returncode == 0, p_ok.stderr

    # 6. Verify bench-env sourcing in launch-cid.sh is strictly gated to armed + bench-mode + !production-live
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"
    bench_env_file = stage_dir / "bench-env"
    bench_env_file.write_text("export SPEEDCAM_TEST_IPC=1\nexport SPEEDCAM_BENCH_PROBE=active\n", encoding="utf-8")

    mock_qtcar = tmp_path / "mock_qtcar_bench.sh"
    out_log = tmp_path / "bench_qtcar.log"
    mock_qtcar.write_text(
        "#!/bin/sh\n"
        f"printf 'IPC=%s|PROBE=%s\\n' \"${{SPEEDCAM_TEST_IPC:-}}\" \"${{SPEEDCAM_BENCH_PROBE:-}}\" >> '{out_log}'\n"
        "exit 0\n",
        encoding="utf-8",
    )
    mock_qtcar.chmod(0o755)
    launch_env = os.environ.copy()
    launch_env.update({"ROOT_PREFIX": str(root), "STAGE_DIR": str(stage_dir)})

    # With production-live present, bench-env MUST NOT be sourced
    prod_flag.write_text("1\n", encoding="utf-8")
    subprocess.run(["/bin/sh", str(stage_dir / "launch-cid.sh"), str(mock_qtcar)], env=launch_env, check=True)
    prod_flag.unlink()

    # Re-arm and run with bench-mode (no production-live): bench-env MUST be sourced
    (stage_dir / "state" / "armed").write_text("", encoding="utf-8")
    subprocess.run(["/bin/sh", str(stage_dir / "launch-cid.sh"), str(mock_qtcar)], env=launch_env, check=True)

    # Disarmed retry #2: bench-env MUST NOT be sourced
    subprocess.run(["/bin/sh", str(stage_dir / "launch-cid.sh"), str(mock_qtcar)], env=launch_env, check=True)

    logs = out_log.read_text(encoding="utf-8").splitlines()
    assert logs == ["IPC=|PROBE=", "IPC=1|PROBE=active", "IPC=|PROBE="]

    # 7. on-disable cleans up bench-env & STAGE_DIR on bench unit
    p_dis = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-disable")], env=env, capture_output=True, text=True)
    assert p_dis.returncode == 0, p_dis.stderr
    assert not stage_dir.exists()


def test_prod_park_gate_allows_invalid_speed_only_when_drive_rail_off(tmp_path: Path) -> None:
    """In prod Park (shiftState=P) with inverter asleep (speed=<invalid>), allow ONLY if driveRailOn=false."""
    mock = _setup_mock_root(tmp_path, shift_state='"P"', speed='"<invalid>"')
    root = mock["root"]
    base_dir = root / "var" / "local" / "tesla-custom"
    prod_flag = base_dir / "production-live"
    prod_flag.write_text("1\n", encoding="utf-8")

    def _set_lv(shift: str, speed: str, rail: str) -> None:
        mock["lv"].write_text(
            "#!/bin/sh\n"
            'case "$1" in\n'
            f"    VAPI_shiftState) printf '%s\\n' '{shift}' ;;\n"
            f"    VAPI_vehicleSpeed) printf '%s\\n' '{speed}' ;;\n"
            f"    VAPI_driveRailOn) printf '%s\\n' '{rail}' ;;\n"
            "    *) exit 1 ;;\n"
            "esac\n",
            encoding="utf-8",
        )
        mock["lv"].chmod(0o755)

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = base_dir / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    env = _hook_env(mock)

    # 1. VAPI_driveRailOn="true" MUST be rejected
    _set_lv('"P"', '"<invalid>"', '"true"')
    p_true = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_true.returncode != 0

    # 2. VAPI_driveRailOn="" MUST be rejected
    _set_lv('"P"', '"<invalid>"', "")
    p_empty = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_empty.returncode != 0

    # 3. VAPI_driveRailOn="false" with shiftState="P" and speed="<invalid>" MUST pass
    _set_lv('"P"', '"<invalid>"', '"false"')
    p_ok = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-enable")], env=env, capture_output=True, text=True)
    assert p_ok.returncode == 0, p_ok.stderr

    # Clean disable
    p_dis = subprocess.run(["/bin/sh", str(pkg_dir / "hooks" / "on-disable")], env=env, capture_output=True, text=True)
    assert p_dis.returncode == 0, p_dis.stderr


def test_mcu_pkg_symlink_hook_invocation(tmp_path: Path) -> None:
    """Verify hooks resolve $0 symlinks under pkg/hooks/<phase>.d/10_speedcam-native."""
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    base_dir = root / "var" / "local" / "tesla-custom"
    stock_sha = _sha256_bytes(mock["stock_qtcar"].read_bytes())

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = base_dir / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    # Mirror mcu-pkg register_hooks symlink layout:
    # base_dir/pkg/hooks/<phase>.d/10_speedcam-native -> ../../../plugins/speedcam-native/hooks/<script>
    hooks_root = base_dir / "pkg" / "hooks"
    phase_map = {
        "boot.d": "on-boot",
        "enable.d": "on-enable",
        "disable.d": "on-disable",
        "uninstall.d": "on-uninstall",
    }
    symlinks: Dict[str, Path] = {}
    for phase, script in phase_map.items():
        pdir = hooks_root / phase
        pdir.mkdir(parents=True, exist_ok=True)
        link = pdir / "10_speedcam-native"
        os.symlink(f"../../../plugins/speedcam-native/hooks/{script}", link)
        symlinks[phase] = link

    env = _hook_env(mock)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    # 1. boot.d via symlink with V2_IN_BOOT=1
    env_boot = env.copy()
    env_boot["V2_IN_BOOT"] = "1"
    p_boot = subprocess.run(["/bin/sh", str(symlinks["boot.d"])], env=env_boot, capture_output=True, text=True)
    assert p_boot.returncode == 0, p_boot.stderr
    assert (stage_dir / "libspeedcam_cid.so").is_file()
    assert "launch-cid.sh" in mock["stock_qtcar"].read_text(encoding="utf-8")

    # 2. disable.d via symlink
    p_dis = subprocess.run(["/bin/sh", str(symlinks["disable.d"])], env=env, capture_output=True, text=True)
    assert p_dis.returncode == 0, p_dis.stderr
    assert not stage_dir.exists()

    # 3. enable.d via symlink
    p_en = subprocess.run(["/bin/sh", str(symlinks["enable.d"])], env=env, capture_output=True, text=True)
    assert p_en.returncode == 0, p_en.stderr
    assert (stage_dir / "state" / "armed").is_file()
    assert "launch-cid.sh" in mock["stock_qtcar"].read_text(encoding="utf-8")

    # 4. uninstall.d via symlink
    p_un = subprocess.run(["/bin/sh", str(symlinks["uninstall.d"])], env=env, capture_output=True, text=True)
    assert p_un.returncode == 0, p_un.stderr
    assert not pkg_dir.exists()
    assert not stage_dir.exists()

    # Clean up mcu-pkg-owned symlinks before verify-zero-remnants.sh
    shutil.rmtree(base_dir / "pkg")
    env_vzr = env.copy()
    env_vzr["STOCK_QTCAR_SHA256"] = stock_sha
    vzr_link = tmp_path / "verify_link.sh"
    os.symlink(str(HOOKS_DIR / "verify-zero-remnants.sh"), vzr_link)
    p_vzr = subprocess.run(["/bin/sh", str(vzr_link)], env=env_vzr, capture_output=True, text=True)
    assert p_vzr.returncode == 0, p_vzr.stderr


def test_mawk_no_interval_quantifiers_and_bad_manifest_sha_length(tmp_path: Path) -> None:
    """Ensure hooks avoid regex {n} interval quantifiers (mawk 1.3.4) and reject !=64-char digests."""
    import re as _re

    for hfile in sorted(HOOKS_DIR.iterdir()):
        if not hfile.is_file():
            continue
        text = hfile.read_text(encoding="utf-8")
        # Strip POSIX ${var:-default} / ${#var} parameter expansions before checking regex {n}
        for line in text.splitlines():
            if "{64}" in line or _re.search(r"\[[^\]]+\]\{[0-9]+(?:,[0-9]*)?\}", line):
                raise AssertionError(f"mawk-incompatible regex interval quantifier in {hfile.name}: {line}")

    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    m_path = pkg_dir / "manifest.json"
    m_data = json.loads(m_path.read_text(encoding="utf-8"))
    m_data["files"][0]["sha256"] = m_data["files"][0]["sha256"][:63]
    m_path.write_text(json.dumps(m_data), encoding="utf-8")

    p_bad = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=_hook_env(mock),
        capture_output=True,
        text=True,
    )
    assert p_bad.returncode != 0
    assert "failed parsing valid (path, sha256) entries" in p_bad.stderr.lower()


def test_shellcheck_clean_across_all_hooks() -> None:
    sc = shutil.which("shellcheck")
    assert sc is not None, "shellcheck is required"
    hook_files = sorted(str(p) for p in HOOKS_DIR.iterdir() if p.is_file())
    assert len(hook_files) == 7

    res_default = subprocess.run([sc] + hook_files, cwd=str(REPO_ROOT), capture_output=True, text=True)
    assert res_default.returncode == 0, res_default.stdout + res_default.stderr

    res_sh = subprocess.run([sc, "-s", "sh"] + hook_files, cwd=str(REPO_ROOT), capture_output=True, text=True)
    assert res_sh.returncode == 0, res_sh.stdout + res_sh.stderr


def test_launch_cid_whitelisted_config_blocks_injection_and_ipc(tmp_path: Path) -> None:
    stage_dir = tmp_path / "run" / "tesla-custom" / "plugins" / "speedcam-native"
    state_dir = stage_dir / "state"
    state_dir.mkdir(parents=True)
    launcher = stage_dir / "launch-cid.sh"
    shutil.copy2(HOOKS_DIR / "launch-cid.sh", launcher)
    launcher.chmod(0o755)

    (stage_dir / "libspeedcam_cid.so").write_bytes(_make_synthetic_elf())
    (stage_dir / "uk.tcdb").write_bytes(b"TCDB")
    (state_dir / "armed").write_text("", encoding="utf-8")

    pwn_file = tmp_path / "pwned"
    # Intentionally omit trailing newline on last line and include CRLF + comments + malicious values
    (stage_dir / "config.env").write_text(
        "# CID runtime config\n"
        "\n"
        "SPEEDCAM_CHIME_MODE=speed_assist\r\n"
        "SPEEDCAM_RED_LIGHT_BANNER=1\n"
        "SPEEDCAM_TEST_IPC=1\n"
        "SPEEDCAM_STATUS_FILE=/tmp/pwn\n"
        "LD_PRELOAD=/tmp/evil.so\n"
        f"SPEEDCAM_FREE_DRIVE=$(touch {pwn_file})\n"
        "SPEEDCAM_IC_PORT=`id`\n"
        "SPEEDCAM_CHIME_OVERSPEED_ONLY=1;echo pwn\n"
        "SPEEDCAM_IC_HOST=127.0.0.1",
        encoding="utf-8",
    )

    env_dump = tmp_path / "cid_env.txt"
    mock_qtcar = tmp_path / "mock_qtcar_env.sh"
    mock_qtcar.write_text(
        "#!/bin/sh\n"
        f"env > '{env_dump}'\n"
        "exit 0\n",
        encoding="utf-8",
    )
    mock_qtcar.chmod(0o755)

    env = os.environ.copy()
    for k in list(env):
        if k.startswith("SPEEDCAM_") or k == "LD_PRELOAD":
            del env[k]
    env.update(
        {
            "ROOT_PREFIX": str(tmp_path),
            "STAGE_DIR": str(stage_dir),
            "QTCAR_BIN": str(mock_qtcar),
        }
    )

    proc = subprocess.run(
        ["/bin/sh", str(launcher), "--car", "ModelS"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0, proc.stderr
    assert not pwn_file.exists()

    exported = dict(
        line.split("=", 1)
        for line in env_dump.read_text(encoding="utf-8").splitlines()
        if "=" in line
    )
    assert exported.get("SPEEDCAM_CHIME_MODE") == "speed_assist"
    assert exported.get("SPEEDCAM_RED_LIGHT_BANNER") == "1"
    assert exported.get("SPEEDCAM_IC_HOST") == "127.0.0.1"
    assert "SPEEDCAM_TEST_IPC" not in exported
    assert "SPEEDCAM_STATUS_FILE" not in exported
    assert "SPEEDCAM_FREE_DRIVE" not in exported
    assert "SPEEDCAM_IC_PORT" not in exported
    assert "SPEEDCAM_CHIME_OVERSPEED_ONLY" not in exported
    assert "/tmp/evil.so" not in exported.get("LD_PRELOAD", "")

    # Symlinked config.env in STAGE_DIR must be ignored cleanly
    (stage_dir / "config.env").unlink()
    real_cfg = tmp_path / "external.env"
    real_cfg.write_text("SPEEDCAM_CHIME_MODE=always\n", encoding="utf-8")
    os.symlink(real_cfg, stage_dir / "config.env")
    (state_dir / "armed").write_text("", encoding="utf-8")
    env_dump.unlink()
    proc2 = subprocess.run(
        ["/bin/sh", str(launcher)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert proc2.returncode == 0, proc2.stderr
    exported2 = dict(
        line.split("=", 1)
        for line in env_dump.read_text(encoding="utf-8").splitlines()
        if "=" in line
    )
    assert "SPEEDCAM_CHIME_MODE" not in exported2

    # bench-env loads AFTER config.env when bench-mode is active
    (stage_dir / "config.env").unlink()
    (stage_dir / "config.env").write_text("SPEEDCAM_CHIME_MODE=speed_assist\n", encoding="utf-8")
    base_dir = tmp_path / "var" / "local" / "tesla-custom"
    base_dir.mkdir(parents=True, exist_ok=True)
    (base_dir / "bench-mode").write_text("1\n", encoding="utf-8")
    (stage_dir / "bench-env").write_text(
        "export SPEEDCAM_CHIME_MODE=always\nexport SPEEDCAM_TEST_IPC=1\n",
        encoding="utf-8",
    )
    (state_dir / "armed").write_text("", encoding="utf-8")
    env_dump.unlink()
    proc3 = subprocess.run(
        ["/bin/sh", str(launcher)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert proc3.returncode == 0, proc3.stderr
    exported3 = dict(
        line.split("=", 1)
        for line in env_dump.read_text(encoding="utf-8").splitlines()
        if "=" in line
    )
    assert exported3.get("SPEEDCAM_CHIME_MODE") == "always"
    assert exported3.get("SPEEDCAM_TEST_IPC") == "1"


def test_launch_ic_whitelisted_config(tmp_path: Path) -> None:
    ic_scripts_dir = PLUGIN_DIR / "ic" / "scripts"
    stage_dir = tmp_path / "tesla-custom-ic"
    state_dir = stage_dir / "state"
    assets_dir = stage_dir / "assets"
    state_dir.mkdir(parents=True)
    assets_dir.mkdir(parents=True)

    launcher = stage_dir / "launch-ic.sh"
    shutil.copy2(ic_scripts_dir / "launch-ic.sh", launcher)
    launcher.chmod(0o755)
    (stage_dir / "libspeedcam_ic.so").write_bytes(_make_synthetic_elf())
    (state_dir / "armed").write_text("", encoding="utf-8")

    (stage_dir / "config.env").write_text(
        "# IC config\n"
        "LD_PRELOAD=/tmp/evil.so\n"
        "SPEEDCAM_IC_PORT=$(id)\n"
        "SPEEDCAM_TEST_IPC=1\n"
        "SPEEDCAM_IC_APPROACH_ALERT=1",
        encoding="utf-8",
    )

    env_dump = tmp_path / "ic_env.txt"
    mock_ic = tmp_path / "mock_qtcarcluster_env.sh"
    mock_ic.write_text(
        "#!/bin/sh\n"
        f"env > '{env_dump}'\n"
        "exit 0\n",
        encoding="utf-8",
    )
    mock_ic.chmod(0o755)

    env = os.environ.copy()
    for k in list(env):
        if k.startswith("SPEEDCAM_") or k == "LD_PRELOAD":
            del env[k]
    env.update(
        {
            "IC_STAGE_DIR": str(stage_dir),
            "IC_BIN": str(mock_ic),
        }
    )

    proc = subprocess.run(
        ["/bin/sh", str(launcher), "--rate", "50"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0, proc.stderr

    exported = dict(
        line.split("=", 1)
        for line in env_dump.read_text(encoding="utf-8").splitlines()
        if "=" in line
    )
    assert exported.get("SPEEDCAM_IC_APPROACH_ALERT") == "1"
    assert exported.get("SPEEDCAM_IC_ASSET_DIR") == str(assets_dir)
    assert "/tmp/evil.so" not in exported.get("LD_PRELOAD", "")
    assert "SPEEDCAM_IC_PORT" not in exported
    assert "SPEEDCAM_TEST_IPC" not in exported

    # Verify ic-stage-deploy.sh --config + --stage-dir creates assets/ (0755, tesla:tesla) and stages config.env
    deploy = ic_scripts_dir / "ic-stage-deploy.sh"
    fake_so = tmp_path / "libspeedcam_ic_src.so"
    fake_so.write_bytes(b"\x7fELFMOCK")
    local_cfg = tmp_path / "local_ic.env"
    local_cfg.write_text("SPEEDCAM_IC_APPROACH_ALERT=1\nSPEEDCAM_IC_APPLY_SCALE=1\n", encoding="utf-8")

    mock_lv = tmp_path / "mock_lv"
    mock_lv.write_text(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "    VAPI_shiftState) printf '\"P\"\\n' ;;\n"
        "    VAPI_vehicleSpeed) printf '\"0.0\"\\n' ;;\n"
        "    *) exit 1 ;;\n"
        "esac\n",
        encoding="utf-8",
    )
    mock_lv.chmod(0o755)

    ssh_log = tmp_path / "ic_deploy_ssh.log"
    custom_stage = tmp_path / "custom-ic-stage"
    mock_ssh = tmp_path / "mock_ic_ssh"
    mock_ssh.write_text(
        f"""#!/bin/sh
shift
cmd="$*"
case "$cmd" in
    *"cat > '"*)
        out_path="$(printf '%s' "$cmd" | sed -n "s/.*cat > '\\([^']*\\)'.*/\\1/p")"
        mkdir -p "$(dirname "$out_path")"
        cat > "$out_path"
        exit 0
        ;;
esac
body="$(cat)"
printf '%s\\n' "$body" >> "{ssh_log}"
exit 0
""",
        encoding="utf-8",
    )
    mock_ssh.chmod(0o755)

    dep_env = os.environ.copy()
    dep_env.update(
        {
            "IC_SSH_CMD": str(mock_ssh),
            "IC_SSH_TARGET": "ic",
            "IC_LV_BIN": str(mock_lv),
        }
    )

    # Reject symlinked --config
    sym_cfg = tmp_path / "sym_ic.env"
    os.symlink(local_cfg, sym_cfg)
    r_sym = subprocess.run(
        [
            str(deploy),
            "--i-confirm-prod-ic-parked",
            "--dry-run",
            "--so",
            str(fake_so),
            "--config",
            str(sym_cfg),
            "--stage-dir",
            str(custom_stage),
        ],
        env=dep_env,
        capture_output=True,
        text=True,
    )
    assert r_sym.returncode == 3

    # Valid --config + --stage-dir succeeds, stages config.env, and creates assets/ 0755 tesla:tesla
    r_dep = subprocess.run(
        [
            str(deploy),
            "--i-confirm-prod-ic-parked",
            "--dry-run",
            "--so",
            str(fake_so),
            "--config",
            str(local_cfg),
            "--stage-dir",
            str(custom_stage),
        ],
        env=dep_env,
        capture_output=True,
        text=True,
    )
    assert r_dep.returncode == 0, r_dep.stderr
    assert (custom_stage / "config.env").read_text(encoding="utf-8") == local_cfg.read_text(encoding="utf-8")
    ssh_text = ssh_log.read_text(encoding="utf-8")
    assert 'mkdir -p "$STAGE_DIR/assets"' in ssh_text
    assert 'chown tesla:tesla "$STAGE_DIR/assets"' in ssh_text
    assert 'chmod 0755 "$STAGE_DIR/assets"' in ssh_text
    assert 'chmod 0644' in ssh_text
    assert 'got_cfg=' in ssh_text


def test_on_boot_stages_optional_config_env_and_uninstall_removes_it(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    stock_sha = _sha256_bytes(mock["stock_qtcar"].read_bytes())

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)

    cfg_text = "SPEEDCAM_CHIME_MODE=speed_assist\nSPEEDCAM_RED_LIGHT_BANNER=1\n"
    pkg_cfg = pkg_dir / "config.env"
    pkg_cfg.write_text(cfg_text, encoding="utf-8")

    env = _hook_env(mock)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    # 1. on-boot (cold boot) accepts unhashed config.env and stages it mode 0644
    env_boot = env.copy()
    env_boot["V2_IN_BOOT"] = "1"
    (mock["qt_pid_dir"] / "comm").unlink()
    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot")],
        env=env_boot,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr
    staged_cfg = stage_dir / "config.env"
    assert staged_cfg.is_file()
    assert not staged_cfg.is_symlink()
    assert (staged_cfg.stat().st_mode & 0o777) == 0o644
    assert staged_cfg.read_text(encoding="utf-8") == cfg_text

    # Restore mock comm for on-disable / on-uninstall / verify-zero-remnants
    (mock["qt_pid_dir"] / "comm").write_text("QtCar\n", encoding="utf-8")
    p_dis = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_dis.returncode == 0, p_dis.stderr
    assert not stage_dir.exists()

    # 2. Symlinked PKG_DIR/config.env must be rejected cleanly by on-boot
    pkg_cfg.unlink()
    outside_cfg = tmp_path / "outside.env"
    outside_cfg.write_text("SPEEDCAM_CHIME_MODE=always\n", encoding="utf-8")
    os.symlink(outside_cfg, pkg_cfg)
    p_sym = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--no-boot"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_sym.returncode != 0
    assert not staged_cfg.exists()
    assert not stage_dir.exists()

    # Restore regular config.env, re-enable, then on-uninstall + verify-zero-remnants
    pkg_cfg.unlink()
    pkg_cfg.write_text(cfg_text, encoding="utf-8")
    p_en = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-enable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_en.returncode == 0, p_en.stderr
    assert staged_cfg.is_file()

    p_un = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-uninstall")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_un.returncode == 0, p_un.stderr
    assert not stage_dir.exists()
    assert not pkg_dir.exists()

    env_vzr = env.copy()
    env_vzr["STOCK_QTCAR_SHA256"] = stock_sha
    p_vzr = subprocess.run(
        ["/bin/sh", str(HOOKS_DIR / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_vzr.returncode == 0, p_vzr.stderr


def test_preserve_paths_config_env_passes_mcu_pkg_verify_and_upgrade(tmp_path: Path) -> None:
    """Verify plugin.toml preserve_paths=['config.env'] passes mcu-pkg verify & upgrade --reinstall."""
    mcu_pkg_bin = REPO_ROOT / "tools" / "pkg" / "mcu-pkg" / "target" / "release" / "mcu-pkg"
    if not mcu_pkg_bin.is_file():
        pytest.skip("host mcu-pkg release binary not built")

    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root_dir = mock["root"]
    env = _hook_env(mock)

    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    assert res["manifest"].get("preserve_paths") == ["config.env"]
    mpk_path = Path(res["mpk_path"])

    run_dir = root_dir / "run" / "tesla-custom"
    base_dir = root_dir / "var" / "local" / "tesla-custom"
    base_args = [str(mcu_pkg_bin), "--root", str(base_dir), "--run-dir", str(run_dir)]

    p_inst = subprocess.run(base_args + ["install", str(mpk_path)], env=env, capture_output=True, text=True)
    assert p_inst.returncode == 0, p_inst.stderr

    pkg_dir = base_dir / "plugins" / "speedcam-native"
    cfg = pkg_dir / "config.env"
    cfg_text = "SPEEDCAM_IC_UDP_ENABLE=1\nSPEEDCAM_IC_HOST=192.168.90.101\nSPEEDCAM_IC_PORT=49180\n"
    cfg.write_text(cfg_text, encoding="utf-8")

    # mcu-pkg verify MUST pass with preserve_paths config.env present
    p_ver1 = subprocess.run(base_args + ["verify", "speedcam-native"], env=env, capture_output=True, text=True)
    assert p_ver1.returncode == 0, p_ver1.stderr + p_ver1.stdout

    # manifest_validator.verify_zero_remnants must also accept preserved config.env
    from tools.pkg.manifest_validator import verify_zero_remnants

    installed_manifest = json.loads((pkg_dir / "manifest.json").read_text(encoding="utf-8"))
    assert verify_zero_remnants(root_dir=root_dir, manifest=installed_manifest) is True

    # Undeclared rogue file MUST still fail mcu-pkg verify
    rogue = pkg_dir / "evil.env"
    rogue.write_text("BAD=1\n", encoding="utf-8")
    p_bad = subprocess.run(base_args + ["verify", "speedcam-native"], env=env, capture_output=True, text=True)
    assert p_bad.returncode != 0
    rogue.unlink()

    # mcu-pkg upgrade --reinstall preserves config.env and verify still passes
    p_upg = subprocess.run(
        base_args + ["upgrade", str(mpk_path), "--reinstall"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_upg.returncode == 0, p_upg.stderr + p_upg.stdout
    assert cfg.read_text(encoding="utf-8") == cfg_text
    p_ver2 = subprocess.run(base_args + ["verify", "speedcam-native"], env=env, capture_output=True, text=True)
    assert p_ver2.returncode == 0, p_ver2.stderr + p_ver2.stdout

    # uninstall leaves zero remnants (and removes preserved config.env cleanly)
    p_un = subprocess.run(base_args + ["uninstall", "speedcam-native"], env=env, capture_output=True, text=True)
    assert p_un.returncode == 0, p_un.stderr + p_un.stdout
    assert not pkg_dir.exists()
    assert verify_zero_remnants(root_dir=root_dir) is True


def test_on_boot_stages_ic_scripts_and_on_disable_cleans_zero_remnants(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    stock_sha = _sha256_bytes(mock["stock_qtcar"].read_bytes())

    cid_so = tmp_path / "libspeedcam_cid.so"
    ic_so = tmp_path / "libspeedcam_ic.so"
    cid_so.write_bytes(_make_synthetic_elf())
    ic_so.write_bytes(_make_synthetic_elf())

    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        ic_so=ic_so,
        include_ic=True,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    (pkg_dir / "config.env").write_text("SPEEDCAM_CHIME_MODE=speed_assist\n", encoding="utf-8")

    env = _hook_env(mock)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--no-boot"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr
    for fname in (
        "libspeedcam_ic.so",
        "launch-ic.sh",
        "ic-stage-deploy.sh",
        "ic-stage-rollback.sh",
        "ic-boot-stage.sh",
    ):
        assert (stage_dir / "ic" / fname).is_file(), f"Missing staged IC file: {fname}"

    p_dis = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_dis.returncode == 0, p_dis.stderr
    assert not stage_dir.exists()

    p_un = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-uninstall")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_un.returncode == 0, p_un.stderr

    env_vzr = env.copy()
    env_vzr["STOCK_QTCAR_SHA256"] = stock_sha
    p_vzr = subprocess.run(
        ["/bin/sh", str(REPO_ROOT / "plugins" / "speedcam-native" / "hooks" / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_vzr.returncode == 0, p_vzr.stderr


def test_option1_cold_boot_wait_reloads_stock_qtcar_and_cleans_pidfile(tmp_path: Path) -> None:
    import time

    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = mock["root"] / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    # Simulate Upstart already starting stock QtCar before Stage 4 on-boot ran
    env = _hook_env(mock)
    env["V2_IN_BOOT"] = "1"
    env["SPEEDCAM_SKIP_BOOT_WAIT"] = "0"
    env["SPEEDCAM_BOOT_WAIT_SLEEP_SEC"] = "1"
    env["SPEEDCAM_BOOT_WAIT_TIMEOUT_SEC"] = "5"

    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr

    # Background --boot-wait reloads Upstart and restarts QtCar with libspeedcam_cid.so
    maps_path = mock["qt_pid_dir"] / "maps"
    pidfile = stage_dir / "boot-wait.pid"
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        if "libspeedcam_cid.so" in maps_path.read_text(encoding="utf-8") and not pidfile.exists():
            break
        time.sleep(0.1)

    state_log = mock["state_file"].read_text(encoding="utf-8").splitlines()
    assert "stop qtcar" in state_log
    assert "reload-configuration" in state_log
    assert "start qtcar" in state_log
    assert "libspeedcam_cid.so" in maps_path.read_text(encoding="utf-8")
    assert not pidfile.exists()


def test_option1_cold_boot_wait_refuses_restart_when_not_in_park(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="D", speed="15.0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = mock["root"] / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    # Stage with --skip-park-check disabled? Force Park during staging then switch mock lv to Drive
    mock["lv"].write_text(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "    VAPI_shiftState) printf '1\\n' ;;\n"
        "    VAPI_vehicleSpeed) printf '0\\n' ;;\n"
        "    *) exit 1 ;;\n"
        "esac\n",
        encoding="utf-8",
    )
    env = _hook_env(mock)
    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--boot"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr

    mock["lv"].write_text(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "    VAPI_shiftState) printf 'D\\n' ;;\n"
        "    VAPI_vehicleSpeed) printf '15.0\\n' ;;\n"
        "    *) exit 1 ;;\n"
        "esac\n",
        encoding="utf-8",
    )
    env["SPEEDCAM_BOOT_WAIT_SLEEP_SEC"] = "1"
    env["SPEEDCAM_BOOT_WAIT_TIMEOUT_SEC"] = "2"
    p_wait = subprocess.run(
        ["/bin/sh", str(stage_dir / "on-boot"), "--boot-wait"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_wait.returncode == 0, p_wait.stderr
    assert mock["state_file"].read_text(encoding="utf-8").strip() == ""
    assert not (stage_dir / "boot-wait.pid").exists()


def test_option1_cold_boot_wait_respects_consumed_armed_circuit_breaker(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = mock["root"] / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = mock["root"] / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    env = _hook_env(mock)
    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--boot"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr
    (stage_dir / "state" / "armed").unlink()

    env["SPEEDCAM_BOOT_WAIT_SLEEP_SEC"] = "1"
    env["SPEEDCAM_BOOT_WAIT_TIMEOUT_SEC"] = "2"
    p_wait = subprocess.run(
        ["/bin/sh", str(stage_dir / "on-boot"), "--boot-wait"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_wait.returncode == 0, p_wait.stderr
    assert mock["state_file"].read_text(encoding="utf-8").strip() == ""


def test_option2_cold_boot_skips_speedcam_boot_wait(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    policy_dir = root / "run" / "tesla-custom" / "lib" / "policy.d"
    policy_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(
        REPO_ROOT / "tools" / "v2" / "cid" / "lib" / "policy.d" / "selective-tesla.conf",
        policy_dir / "active.conf",
    )
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    env = _hook_env(mock)
    env["V2_IN_BOOT"] = "1"
    env["SPEEDCAM_SKIP_BOOT_WAIT"] = "0"
    env["SPEEDCAM_BOOT_WAIT_SLEEP_SEC"] = "1"
    env["SPEEDCAM_BOOT_WAIT_TIMEOUT_SEC"] = "2"

    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr
    assert not (stage_dir / "boot-wait.pid").exists()

    p_wait = subprocess.run(
        ["/bin/sh", str(stage_dir / "on-boot"), "--boot-wait"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_wait.returncode == 0, p_wait.stderr
    assert mock["state_file"].read_text(encoding="utf-8").strip() == ""


def test_on_disable_stops_boot_wait_and_leaves_zero_remnants(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    stock_sha = _sha256_bytes(mock["stock_qtcar"].read_bytes())
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    env = _hook_env(mock)
    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--boot"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr

    sleeper = subprocess.Popen(["sleep", "30"])
    ic_watcher = subprocess.Popen(["sleep", "30"])
    try:
        pdir = mock["proc_dir"] / str(sleeper.pid)
        pdir.mkdir(parents=True, exist_ok=True)
        (pdir / "cmdline").write_bytes(
            f"/bin/sh\x00{stage_dir}/on-boot\x00--boot-wait\x00".encode("utf-8")
        )
        (stage_dir / "boot-wait.pid").write_text(f"{sleeper.pid}\n", encoding="utf-8")

        wdir = mock["proc_dir"] / str(ic_watcher.pid)
        wdir.mkdir(parents=True, exist_ok=True)
        (wdir / "cmdline").write_bytes(
            f"/bin/sh\x00{stage_dir}/ic/ic-boot-stage.sh\x00--watch\x00".encode("utf-8")
        )
        (stage_dir / "state").mkdir(parents=True, exist_ok=True)
        (stage_dir / "state" / "ic-watch.pid").write_text(
            f"{ic_watcher.pid}\n", encoding="utf-8"
        )

        p_dis = subprocess.run(
            ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
            env=env,
            capture_output=True,
            text=True,
        )
        assert p_dis.returncode == 0, p_dis.stderr
        assert sleeper.wait(timeout=5) != 0
        assert ic_watcher.wait(timeout=5) != 0
    finally:
        for proc in (sleeper, ic_watcher):
            if proc.poll() is None:
                proc.kill()
                proc.wait()

    assert not stage_dir.exists()
    p_un = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-uninstall")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_un.returncode == 0, p_un.stderr

    env_vzr = env.copy()
    env_vzr["STOCK_QTCAR_SHA256"] = stock_sha
    p_vzr = subprocess.run(
        ["/bin/sh", str(REPO_ROOT / "plugins" / "speedcam-native" / "hooks" / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_vzr.returncode == 0, p_vzr.stderr


def test_on_disable_refuses_to_kill_recycled_unrelated_boot_wait_pid(tmp_path: Path) -> None:
    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    stock_sha = _sha256_bytes(mock["stock_qtcar"].read_bytes())
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    env = _hook_env(mock)
    p_boot = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--boot"],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_boot.returncode == 0, p_boot.stderr

    unrelated = subprocess.Popen(["sleep", "30"])
    try:
        pdir = mock["proc_dir"] / str(unrelated.pid)
        pdir.mkdir(parents=True, exist_ok=True)
        (pdir / "cmdline").write_bytes(b"sleep\x0030\x00")
        (stage_dir / "boot-wait.pid").write_text(f"{unrelated.pid}\n", encoding="utf-8")

        p_dis = subprocess.run(
            ["/bin/sh", str(pkg_dir / "hooks" / "on-disable")],
            env=env,
            capture_output=True,
            text=True,
        )
        assert p_dis.returncode == 0, p_dis.stderr
        assert "refusing to kill" in p_dis.stderr.lower()
        assert unrelated.poll() is None, "unrelated recycled PID must remain alive"
    finally:
        if unrelated.poll() is None:
            unrelated.kill()
            unrelated.wait()

    assert not stage_dir.exists()
    p_un = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-uninstall")],
        env=env,
        capture_output=True,
        text=True,
    )
    assert p_un.returncode == 0, p_un.stderr

    env_vzr = env.copy()
    env_vzr["STOCK_QTCAR_SHA256"] = stock_sha
    p_vzr = subprocess.run(
        ["/bin/sh", str(REPO_ROOT / "plugins" / "speedcam-native" / "hooks" / "verify-zero-remnants.sh")],
        env=env_vzr,
        capture_output=True,
        text=True,
    )
    assert p_vzr.returncode == 0, p_vzr.stderr


def test_on_boot_stops_prior_boot_wait_before_spawning_new(tmp_path: Path) -> None:
    import time

    mock = _setup_mock_root(tmp_path, shift_state="1", speed="0")
    root = mock["root"]
    cid_so = tmp_path / "libspeedcam_cid.so"
    cid_so.write_bytes(_make_synthetic_elf())
    res = build_package.build_speedcam_native_package(
        repo_root=REPO_ROOT,
        cid_so=cid_so,
        out_dir=tmp_path / "dist",
    )
    pkg_dir = root / "var" / "local" / "tesla-custom" / "plugins" / "speedcam-native"
    unpack_mpk(Path(res["mpk_path"]), pkg_dir)
    stage_dir = root / "run" / "tesla-custom" / "plugins" / "speedcam-native"

    env1 = _hook_env(mock)
    p_boot1 = subprocess.run(
        ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--boot"],
        env=env1,
        capture_output=True,
        text=True,
    )
    assert p_boot1.returncode == 0, p_boot1.stderr

    prior = subprocess.Popen(["sleep", "30"])
    try:
        pdir = mock["proc_dir"] / str(prior.pid)
        pdir.mkdir(parents=True, exist_ok=True)
        (pdir / "cmdline").write_bytes(
            f"/bin/sh\x00{stage_dir}/on-boot\x00--boot-wait\x00".encode("utf-8")
        )
        (stage_dir / "boot-wait.pid").write_text(f"{prior.pid}\n", encoding="utf-8")

        env2 = _hook_env(mock)
        env2["V2_IN_BOOT"] = "1"
        env2["SPEEDCAM_SKIP_BOOT_WAIT"] = "0"
        env2["SPEEDCAM_BOOT_WAIT_SLEEP_SEC"] = "1"
        env2["SPEEDCAM_BOOT_WAIT_TIMEOUT_SEC"] = "5"
        p_boot2 = subprocess.run(
            ["/bin/sh", str(pkg_dir / "hooks" / "on-boot"), "--boot"],
            env=env2,
            capture_output=True,
            text=True,
        )
        assert p_boot2.returncode == 0, p_boot2.stderr
        assert prior.wait(timeout=5) != 0
    finally:
        if prior.poll() is None:
            prior.kill()
            prior.wait()

    maps_path = mock["qt_pid_dir"] / "maps"
    pidfile = stage_dir / "boot-wait.pid"
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        if "libspeedcam_cid.so" in maps_path.read_text(encoding="utf-8") and not pidfile.exists():
            break
        time.sleep(0.1)

    assert "libspeedcam_cid.so" in maps_path.read_text(encoding="utf-8")
    assert not pidfile.exists()
