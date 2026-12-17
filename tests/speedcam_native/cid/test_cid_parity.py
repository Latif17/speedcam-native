"""Host parity, symbol verification, asset integrity, and hygiene gate tests for CID plugin."""

from __future__ import annotations

import hashlib
import os
import pathlib
import re
import shutil
import subprocess

import pytest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[3]
CID_DIR = REPO_ROOT / "plugins/speedcam-native/cid"
MCU2_ASSETS = pathlib.Path(
    os.environ.get(
        "MCU2_ASSETS_ROOT",
        str(REPO_ROOT / "firmware/mcu2/extracted/squashfs-root/usr/tesla/UI/assets"),
    )
)
LLVM_NM = pathlib.Path(
    os.environ.get("LLVM_NM")
    or shutil.which("llvm-nm")
    or "/opt/homebrew/opt/llvm/bin/llvm-nm"
)


def _firmware_roots() -> dict[str, pathlib.Path]:
    roots: dict[str, pathlib.Path] = {}
    for ver, env_key in (
        ("2025.20.6", "MCU1_FW_2025_20_6_ROOT"),
        ("2025.38.7", "MCU1_FW_2025_38_7_ROOT"),
    ):
        val = os.environ.get(env_key)
        if val:
            roots[ver] = pathlib.Path(val)
    return roots

UI_LIBS = (
    "usr/lib/libQtCore.so.4.8.7",
    "usr/lib/libQtGui.so.4.8.7",
    "usr/tesla/UI/lib/libQtCarUtils.so.1.0.0",
    "usr/tesla/UI/lib/libQtCarUIFramework.so.1.0.0",
    "usr/tesla/UI/lib/libQtCarGUI.so.1.0.0",
)


def _extract_required_symbols() -> list[str]:
    text = (CID_DIR / "qtcar_syms.cpp").read_text(encoding="utf-8")
    syms = re.findall(r'SC_SYM_ENTRY\([^,]+,\s*"([^"]+)"', text)
    assert len(syms) == 85, f"Expected 85 symbols in qtcar_syms.cpp, found {len(syms)}"
    return syms


def test_host_c_suite_passes(tmp_path: pathlib.Path) -> None:
    res = subprocess.run(
        ["make", "-C", str(CID_DIR), f"BUILD_DIR={tmp_path}", "test"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, f"make test failed:\n{res.stdout}\n{res.stderr}"
    assert "ALL CID HOST TESTS PASSED" in res.stdout


def test_cpp_syntax_clean() -> None:
    res = subprocess.run(
        ["make", "-C", str(CID_DIR), "syntax"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, f"syntax check failed:\n{res.stdout}\n{res.stderr}"


def test_symbol_parity_2025_20_6_and_2025_38_7() -> None:
    if not LLVM_NM.exists():
        pytest.skip(f"llvm-nm not installed ({LLVM_NM})")
    fw_roots = _firmware_roots()
    if not fw_roots:
        pytest.skip("Set MCU1_FW_2025_20_6_ROOT / MCU1_FW_2025_38_7_ROOT to run firmware symbol parity")
    required = _extract_required_symbols()
    assert "_ZN9ImageView8setImageERK7QStringNS_14ResizeBehaviorE" in required
    assert "_ZN11DisplayView6updateEv" in required
    assert "_ZN11DisplayView6enableEbb" in required
    assert "_ZN11DisplayView11setUseLayerEbb" in required
    assert "_ZN16MapMarkerManager4drawER8QPainter" in required
    assert "_ZThn1064_NK10NativeMaps13NativeMapView14screenLocationERK18LocationCoordinate" in required
    assert "_ZN8QPainter9drawImageERK7QPointFRK6QImage" in required
    assert "_ZN10NativeMaps14RouteLineModel12setRouteLineEiiRK5QListI18LocationCoordinateEb" in required
    assert "_ZN6QColorC1Ej" in required
    assert "_ZN6QColor7setRgbaEj" in required
    assert "_ZN9SkinColorC1ERK6QColor" in required
    assert "_ZN5Audio32asyncPlaySpeedAssistWarningChimeERKiPvb" in required

    for fw_ver, fw_root in fw_roots.items():
        assert fw_root.exists(), f"Missing extracted firmware directory: {fw_root}"
        defined: set[str] = set()
        for rel_lib in UI_LIBS:
            lib_path = fw_root / rel_lib
            assert lib_path.exists(), f"Missing library {lib_path}"
            out = subprocess.check_output(
                [str(LLVM_NM), "-D", "--defined-only", str(lib_path)],
                text=True,
            )
            for line in out.splitlines():
                parts = line.split()
                if len(parts) >= 3:
                    defined.add(parts[-1])

        missing = [s for s in required if s not in defined]
        assert not missing, f"{fw_ver} missing {len(missing)}/{len(required)} symbols: {missing}"


def test_skin_color_keys_exist_in_2025_20_6_and_2025_38_7() -> None:
    fw_roots = _firmware_roots()
    if not fw_roots:
        pytest.skip("Set MCU1_FW_2025_20_6_ROOT / MCU1_FW_2025_38_7_ROOT to run skin color parity")
    required_keys = (
        r"^red\s*=",
        r"^primary\s*=\s*Text/night_primary",
        r"^secondary\s*=\s*Text/night_secondary",
        r"^turn_list_notification_white_bg\s*=",
    )
    for fw_ver, fw_root in fw_roots.items():
        skin_path = fw_root / "usr/tesla/UI/assets/skin-common.conf"
        assert skin_path.exists(), f"Missing skin-common.conf in {fw_ver}"
        text = skin_path.read_text(encoding="utf-8")
        for pat in required_keys:
            assert re.search(pat, text, flags=re.MULTILINE), (
                f"{fw_ver} skin-common.conf missing required key pattern {pat}"
            )


def test_embedded_assets_sha256_match_mcu2_donor() -> None:
    if not MCU2_ASSETS.is_dir():
        pytest.skip("Set MCU2_ASSETS_ROOT to verify embedded PNG SHA-256 against local donor assets")
    header = (CID_DIR / "embedded_assets.h").read_text(encoding="utf-8")
    manifest_rows = re.findall(
        r'\{\s*"([^"]+)",\s*([a-zA-Z0-9_]+),\s*sizeof\([^)]+\),\s*(\d+)u,\s*(\d+)u,\s*"([0-9a-f]{64})"\s*\}',
        header,
    )
    assert len(manifest_rows) == 28, f"Expected 28 embedded assets, found {len(manifest_rows)}"

    for rel_path, cname, _w, _h, embedded_sha in manifest_rows:
        donor_path = MCU2_ASSETS / rel_path
        assert donor_path.exists(), f"Missing donor PNG {donor_path}"
        donor_bytes = donor_path.read_bytes()
        donor_sha = hashlib.sha256(donor_bytes).hexdigest()
        assert embedded_sha == donor_sha, f"SHA mismatch for {rel_path}: {embedded_sha} != {donor_sha}"

        arr_m = re.search(rf"static const uint8_t {cname}\[(\d+)\] = \{{([^}}]+)\}};", header)
        assert arr_m is not None, f"Missing array {cname} in embedded_assets.h"
        parsed_bytes = bytes(int(tok.strip(), 16) for tok in arr_m.group(2).split(","))
        assert parsed_bytes == donor_bytes, f"Byte mismatch for {rel_path}"


def test_static_hygiene_gates() -> None:
    forbidden_patterns = [
        (r"\bdrawRect\b", "drawRect"),
        (r"\bdrawRoundedRect\b", "drawRoundedRect"),
        (r"\bsetPen\b", "setPen"),
        (r"\bsetMapOverlay\b", "setMapOverlay"),
        (r"\bmodifyContainer\b", "modifyContainer"),
        (r"ItemList::setMessage", "ItemList::setMessage"),
        (r"/var/", "/var/ path"),
        (r"/dev/fb0", "/dev/fb0"),
        (r'dlopen\(\s*"libQtCarVAPI', "dlopen(libQtCarVAPI)"),
        (r"0x528|0x5a8|0x4a0|0x504|0x464|0x47c|0x79c", "hardcoded private struct offset"),
        (r"\bthrow\b", "C++ throw"),
        (r"\bstd::string\b", "std::string"),
    ]

    src_files = [
        CID_DIR / "qtcar_abi.h",
        CID_DIR / "qtcar_syms.h",
        CID_DIR / "qtcar_syms.cpp",
        CID_DIR / "render_shadow.h",
        CID_DIR / "render_shadow.c",
        CID_DIR / "cid_udp.h",
        CID_DIR / "cid_udp.c",
        CID_DIR / "speedcam_cid.cpp",
        CID_DIR / "embedded_assets.h",
    ]
    for path in src_files:
        text = path.read_text(encoding="utf-8")
        for pat, label in forbidden_patterns:
            assert not re.search(pat, text), f"Forbidden {label} found in {path.name}"

    cid_cpp = (CID_DIR / "speedcam_cid.cpp").read_text(encoding="utf-8")
    assert "draw_active_pin_frame" not in cid_cpp, "draw_active_pin_frame must be removed"
    assert "40.0f" not in cid_cpp, "Legacy 40.0f cull must be replaced by SC_CID_PIN_MIN_DIST_PX"
    assert "SC_CID_PIN_MIN_DIST_PX" in cid_cpp, "speedcam_cid.cpp must use SC_CID_PIN_MIN_DIST_PX"
    assert "marker_qimages[3][5]" in cid_cpp, "speedcam_cid.cpp must cache all 5 icon types across 3 themes"
    assert "SC_AUDIO_ANNOUNCE_USER_FEEDBACK" in (CID_DIR / "qtcar_abi.h").read_text(encoding="utf-8")
    assert "SC_AUDIO_ZONE_ALL_MASK" in (CID_DIR / "qtcar_abi.h").read_text(encoding="utf-8")
    assert "dv_cache" in cid_cpp, "speedcam_cid.cpp must cache DataValue* lookups"

    for udp_name in ("cid_udp.h", "cid_udp.c"):
        udp_text = (CID_DIR / udp_name).read_text(encoding="utf-8")
        assert "192.168.90.101" not in udp_text, f"Literal 192.168.90.101 must not appear in {udp_name}"
