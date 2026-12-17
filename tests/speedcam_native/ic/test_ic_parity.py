"""Host parity, ABI symbol presence, asset SHA-256, wrapper crash-loop, mock CID/IC stage scripts, and ShellCheck tests for Tier B IC."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import stat
import subprocess
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[3]
IC_DIR = REPO_ROOT / "plugins/speedcam-native/ic"
SCRIPTS_DIR = IC_DIR / "scripts"
ASSETS_MCU2 = Path(
    os.environ.get(
        "MCU2_ASSETS_ROOT",
        str(REPO_ROOT / "firmware/mcu2/extracted/squashfs-root/usr/tesla/UI/assets"),
    )
)

FIRMWARE_ROOTS = {
    ver: Path(val)
    for ver, env_key in (
        ("2025.20.6", "MCU1_FW_2025_20_6_ROOT"),
        ("2025.38.7", "MCU1_FW_2025_38_7_ROOT"),
    )
    if (val := os.environ.get(env_key))
}

LLVM_NM = Path(
    os.environ.get("LLVM_NM")
    or shutil.which("llvm-nm")
    or "/opt/homebrew/opt/llvm/bin/llvm-nm"
)


def _llvm_nm_defined(path: Path) -> set[str]:
    out = subprocess.check_output([str(LLVM_NM), "-D", "--defined-only", str(path)], text=True)
    return {line.split()[-1] for line in out.splitlines() if line.strip()}


def _llvm_nm_undefined(path: Path) -> set[str]:
    out = subprocess.check_output([str(LLVM_NM), "-D", "--undefined-only", str(path)], text=True)
    return {line.split()[-1] for line in out.splitlines() if line.strip()}


def _parse_ic_sym_table() -> list[tuple[str, bool]]:
    src = (IC_DIR / "ic_syms.cpp").read_text(encoding="utf-8")
    entries = re.findall(r'IC_SYM_ENTRY\([^,]+,\s*"([^"]+)",\s*(\d+)u,\s*(\d+)u\)', src)
    assert entries, "Failed to parse kIcSymTable from ic_syms.cpp"
    return [(sym, use_next != "0") for sym, use_next, req in entries if req != "0"]


def test_host_c_suite_and_syntax(tmp_path: Path) -> None:
    subprocess.run(["make", "-C", str(IC_DIR), "syntax"], check=True)
    res = subprocess.run(
        ["make", "-C", str(IC_DIR), f"BUILD_DIR={tmp_path}", "test"],
        check=True,
        capture_output=True,
        text=True,
    )
    assert "ALL 13 IC HOST TESTS PASSED" in res.stdout


def test_mcu1_symbol_parity_2025_20_6_and_2025_38_7() -> None:
    if not LLVM_NM.is_file():
        pytest.skip("llvm-nm not installed")
    if not FIRMWARE_ROOTS:
        pytest.skip("Set MCU1_FW_2025_20_6_ROOT / MCU1_FW_2025_38_7_ROOT to run firmware symbol parity")

    sym_entries = _parse_ic_sym_table()
    assert len(sym_entries) == 67
    sym_names = {s for s, _ in sym_entries}
    expected_task7 = {
        "_ZN11DisplayView5lowerEPS_",
        "_ZN11DisplayView9setHeightEifN17InterpolatedValue8EaseTypeEf",
        "_ZN11DisplayView6fadeInEfN17InterpolatedValue8EaseTypeEf",
        "_ZN9ImageView8setImageERK7QStringNS_14ResizeBehaviorE",
        "_ZN9ImageView17setImageNineSliceERK7QStringiii",
        "_ZN5StyleC1ERK7QString",
        "_ZN9LabelView8setStyleERK5Styleb",
        "_ZN10NativeMaps12TileRenderer5setupEPNS_12TileProviderERK5QRectRKNS_12MapTransformENS_17CompositeTileTypeE",
        "_ZN10NativeMaps12TileRenderer10drawLabelsER8QPainterRK7QRegion",
        "_ZNK10NativeMaps12MapTransform29projectedViewPixelsFromLatLngERK18LocationCoordinate",
        "_ZN18LocationCoordinateC1Edd",
        "_ZN18LocationCoordinateD1Ev",
        "_ZN6QImageC1EPKcS1_",
        "_ZN6QImageD1Ev",
        "_ZNK6QImage6isNullEv",
        "_ZNK6QImage5widthEv",
        "_ZNK6QImage6heightEv",
        "_ZN8QPainter9drawImageERK7QPointFRK6QImage",
    }
    assert expected_task7.issubset(sym_names)

    for ver, root in FIRMWARE_ROOTS.items():
        if not root.is_dir():
            pytest.skip(f"Extracted firmware root missing: {root}")
        cluster_bin = root / "usr/tesla/UI/bin/QtCarCluster"
        ui_fw = root / "usr/tesla/UI/lib/libQtCarUIFramework.so.1.0.0"
        qt_utils = root / "usr/tesla/UI/lib/libQtCarUtils.so.1.0.0"
        qt_core = root / "usr/lib/libQtCore.so.4.8.7"
        qt_gui = root / "usr/lib/libQtGui.so.4.8.7"

        defined = (
            _llvm_nm_defined(cluster_bin)
            | _llvm_nm_defined(ui_fw)
            | _llvm_nm_defined(qt_utils)
            | _llvm_nm_defined(qt_core)
            | _llvm_nm_defined(qt_gui)
        )
        undef_cluster = _llvm_nm_undefined(cluster_bin)

        missing = []
        for sym, use_next in sym_entries:
            if sym not in defined:
                missing.append(sym)
            if use_next:
                # Verify interposed hook is an undefined @plt import in QtCarCluster, NOT intra-binary bl
                assert sym in undef_cluster, f"{ver}: {sym} must be undefined @plt in QtCarCluster"

        assert not missing, f"{ver}: missing required symbols in MCU1 IC binaries: {missing}"


def test_embedded_assets_match_donor_mcu2_sha256() -> None:
    if not ASSETS_MCU2.is_dir():
        pytest.skip("Set MCU2_ASSETS_ROOT to verify embedded IC PNG SHA-256 against local donor assets")
    hdr = (IC_DIR / "embedded_ic_assets.h").read_text(encoding="utf-8")
    matches = re.findall(
        r'\{\s*"([^"]+)",\s*sc_ic_asset_[^,]+,\s*sizeof\([^)]+\),\s*"([0-9a-f]{64})"\s*\}',
        hdr,
    )
    assert len(matches) == 28
    for idx, (rel_path, hdr_sha) in enumerate(matches):
        src = ASSETS_MCU2 / rel_path
        assert src.is_file(), f"Missing donor asset: {src}"
        raw = src.read_bytes()
        actual = hashlib.sha256(raw).hexdigest()
        assert actual == hdr_sha, f"SHA-256 mismatch for {rel_path}"
        if idx >= 13:
            assert "/maps/v2/markers/" in rel_path
            assert raw[:8] == b"\x89PNG\r\n\x1a\n"
            w = int.from_bytes(raw[16:20], "big")
            h = int.from_bytes(raw[20:24], "big")
            assert (w, h) == (40, 40), f"Expected 40x40 marker for {rel_path}, got {w}x{h}"

    total_m = re.search(r"#define SC_IC_ASSET_TOTAL_BYTES (\d+)u", hdr)
    assert total_m and int(total_m.group(1)) < 24576


def test_static_hygiene_and_abi_gates() -> None:
    c_files = [
        IC_DIR / "ic_syms.h",
        IC_DIR / "ic_syms.cpp",
        IC_DIR / "speedcam_ic.cpp",
        IC_DIR / "ic_state.h",
        IC_DIR / "ic_state.c",
    ]
    for path in c_files:
        text = path.read_text(encoding="utf-8")
        assert "/dev/fb0" not in text, f"Forbidden /dev/fb0 in {path.name}"
        assert "std::string" not in text, f"Forbidden std::string across Tesla ABI in {path.name}"
        assert not re.search(r"\bthrow\b", text), f"Forbidden C++ throw in {path.name}"
        if path.name != "ic_state.c":
            assert "/var/" not in text, f"Forbidden /var/ path in {path.name}"

    cpp_text = (IC_DIR / "speedcam_ic.cpp").read_text(encoding="utf-8")
    syms_h = (IC_DIR / "ic_syms.h").read_text(encoding="utf-8")
    syms_cpp = (IC_DIR / "ic_syms.cpp").read_text(encoding="utf-8")

    # Verify ClusterSignView is discovered for nesting (no longer excluded in is_excluded_container_class)
    assert "ClusterSignView" in cpp_text
    assert "ClusterSpeedSign" in cpp_text
    excl_m = re.search(
        r"is_excluded_container_class\s*\([^)]*\)\s*\{(.*?)\n\}",
        cpp_text,
        re.DOTALL,
    )
    assert excl_m is not None
    assert "ClusterSignView" not in excl_m.group(1)
    assert "_ZN15ClusterSignView" not in syms_cpp

    sign_excl_m = re.search(
        r"is_excluded_sign_search_class\s*\([^)]*\)\s*\{(.*?)\n\}",
        cpp_text,
        re.DOTALL,
    )
    assert sign_excl_m is not None
    assert "ClusterDialDriverAssistReadouts" not in sign_excl_m.group(1)
    assert "kMarkerImageCount = 15u" in cpp_text
    assert "kMarkerAssetBase = 13" in cpp_text
    assert "IC_ICON_AVERAGE_SPEED_CAMERA" in cpp_text
    assert "IC_ICON_MOBILE_SPEED_CAMERA" in cpp_text

    # Verify Task 7 nesting, 9-patch, 1.5s animation, TileRenderer pin hook, and TSIP UDP rx
    assert "ImageView_setImageNineSlice" in cpp_text
    assert re.search(r"ImageView_setImageNineSlice\([^,]+,\s*&qpath,\s*10,\s*36,\s*36\)", cpp_text)
    assert "ImageView_setImageQString" in syms_h
    assert "QPixmap_loadFromData" not in syms_cpp
    assert "thread_local" not in cpp_text
    assert "__thread" in cpp_text
    assert "kResizeScaled = 1" in cpp_text
    assert "VehicleUtils_rightHandDrive()" in cpp_text
    assert "DisplayView_lower" in cpp_text
    assert "DisplayView_setHeight" in cpp_text
    assert "DisplayView_fadeIn" in cpp_text
    assert "0.35f" in cpp_text
    assert "0.20f, kEaseOut, 0.15f" in cpp_text
    assert "qt_op_set_avg_title" in cpp_text
    assert "layout_scale > 1.01f" not in cpp_text
    assert "ic_anim_set_want_visible" in cpp_text
    assert "ic_anim_on_collapse_timer" in cpp_text
    assert "collapse_timer" in cpp_text
    assert "ic_materialize_assets" in cpp_text
    assert "ic_build_ui_target_ex" in cpp_text
    assert "ic_pins_rx_ingest" in cpp_text
    assert "ic_pins_rx_check_expiry" in cpp_text
    assert "sc_deoverlap_screen_pins" in cpp_text
    assert "SC_IC_PIN_MIN_DIST_PX" in cpp_text
    assert "SC_IC_PIN_RENDER_CAP" in cpp_text
    assert "SPEEDCAM_IC_APPROACH_ALERT" in cpp_text
    assert "SPEEDCAM_IC_APPLY_SCALE" in cpp_text
    assert "SPEEDCAM_IC_ASSET_DIR" in cpp_text
    assert "/tmp/tesla-custom-ic/assets" in cpp_text
    assert "_ZN10NativeMaps12TileRenderer5setupEPNS_12TileProviderERK5QRectRKNS_12MapTransformENS_17CompositeTileTypeE" in cpp_text
    assert "_ZN10NativeMaps12TileRenderer10drawLabelsER8QPainterRK7QRegion" in cpp_text
    udp_m = re.search(
        r"on_udp_readable\s*\([^)]*\)\s*\{(.*?)\n\}",
        cpp_text,
        re.DOTALL,
    )
    assert udp_m is not None
    assert re.search(r"uint8_t\s+buf\[(?:512|1024)\]", udp_m.group(1))
    assert "TSIC_PACKET_SIZE" in udp_m.group(1)
    assert "TSIP_PACKET_SIZE" in udp_m.group(1)

    # Verify scripts never call Upstart 1.x-only `initctl show-config` or `restart ic`
    for name in ("ic-stage-deploy.sh", "ic-stage-rollback.sh"):
        stext = (SCRIPTS_DIR / name).read_text(encoding="utf-8")
        assert "show-config" not in stext, f"Upstart 0.6.x lacks show-config ({name})"
        assert not re.search(r"\brestart\s+ic\b", stext), f"Use stop->reload->start instead of restart ic ({name})"


def test_launch_ic_self_disarming_crash_recovery(tmp_path: Path) -> None:
    stage = tmp_path / "stage-ic"
    state_dir = stage / "state"
    stage.mkdir()
    state_dir.mkdir(mode=0o750)
    fake_so = stage / "libspeedcam_ic.so"
    fake_so.write_bytes(b"ELF_MOCK")
    armed = state_dir / "armed"
    armed.write_text("")

    log_file = tmp_path / "exec.log"
    mock_bin = tmp_path / "mock_qtcarcluster"
    mock_bin.write_text(
        f"""#!/bin/sh
echo "LD_PRELOAD=${{LD_PRELOAD:-NONE}} HEALTHY=${{SPEEDCAM_IC_HEALTHY_PATH:-NONE}} ARGS=$*" >> "{log_file}"
if [ -n "${{LD_PRELOAD:-}}" ]; then
    kill -SEGV $$
fi
exit 0
""",
        encoding="utf-8",
    )
    mock_bin.chmod(mock_bin.stat().st_mode | stat.S_IXUSR)

    launcher = SCRIPTS_DIR / "launch-ic.sh"
    env = os.environ.copy()
    env["IC_STAGE_DIR"] = str(stage)
    env["IC_BIN"] = str(mock_bin)
    env.pop("LD_PRELOAD", None)
    env.pop("SPEEDCAM_IC_HEALTHY_PATH", None)

    # Try #1: armed in state/ + crashing mock -> consumes state/armed BEFORE exec, exits 139/-11
    res1 = subprocess.run([str(launcher), "--rate", "50", "--car", "ModelS"], env=env)
    assert res1.returncode in (139, -11)
    assert not armed.exists(), "state/armed file MUST be atomically consumed before exec"

    # Try #2: immediate retry without state/armed -> runs stock WITHOUT LD_PRELOAD, exits 0
    res2 = subprocess.run([str(launcher), "--rate", "50", "--car", "ModelS"], env=env)
    assert res2.returncode == 0

    lines = log_file.read_text(encoding="utf-8").splitlines()
    assert len(lines) == 2
    assert f"LD_PRELOAD={fake_so}" in lines[0]
    assert f"HEALTHY={state_dir / 'healthy'}" in lines[0]
    assert "ARGS=--rate 50 --car ModelS" in lines[0]
    assert lines[1] == "LD_PRELOAD=NONE HEALTHY=NONE ARGS=--rate 50 --car ModelS"

    # Negative check: refuse IC_STAGE_DIR under /var
    bad_env = env.copy()
    bad_env["IC_STAGE_DIR"] = "/var/local/ic"
    res_bad = subprocess.run([str(launcher)], env=bad_env, capture_output=True, text=True)
    assert res_bad.returncode != 0
    assert "/var" in res_bad.stderr


def test_stage_deploy_and_rollback_mock_cid(tmp_path: Path) -> None:
    """Verify quoted `lv` parsing, Park+speed==0 gates, state/ perms, and stop->reload->start ordering."""
    deploy = SCRIPTS_DIR / "ic-stage-deploy.sh"
    rollback = SCRIPTS_DIR / "ic-stage-rollback.sh"

    fake_so = tmp_path / "libspeedcam_ic.so"
    fake_so.write_bytes(b"\x7fELFMOCK")

    dv_state = tmp_path / "dv_values.txt"
    dv_state.write_text('"P"\n"0.000000"\n"false"\n', encoding="utf-8")

    # Mock `lv` mimicking 2025.20.6/usr/local/bin/lv quoted output
    mock_lv = tmp_path / "mock_lv"
    mock_lv.write_text(
        f"""#!/bin/sh
if [ "$1" = "VAPI_shiftState" ]; then
    sed -n '1p' "{dv_state}"
elif [ "$1" = "VAPI_vehicleSpeed" ]; then
    sed -n '2p' "{dv_state}"
elif [ "$1" = "VAPI_driveRailOn" ]; then
    rail="$(sed -n '3p' "{dv_state}")"
    printf '%s\\n' "${{rail:-false}}"
else
    exit 1
fi
""",
        encoding="utf-8",
    )
    mock_lv.chmod(0o755)

    ssh_log = tmp_path / "ssh_ops.log"
    stage_dir = tmp_path / "ic-stage"

    # Mock SSH driver simulating remote `ic` shell execution and validating Upstart & perms calls
    mock_ssh = tmp_path / "mock_ssh"
    mock_ssh.write_text(
        f"""#!/bin/sh
target="$1"
shift
[ "$target" = "ic" ] || exit 99
cmd="$*"
printf 'SSH_CMD: %s\n' "$cmd" >> "{ssh_log}"
case "$cmd" in
    *"cat > '"*)
        # Extract target path after "cat > '"
        out_path="$(printf '%s' "$cmd" | sed -n "s/.*cat > '\\([^']*\\)'.*/\\1/p")"
        mkdir -p "$(dirname "$out_path")"
        cat > "$out_path"
        chmod 0755 "$out_path"
        exit 0
        ;;
esac
body="$(cat)"
printf 'SSH_BODY:\n%s\n---END---\n' "$body" >> "{ssh_log}"
if printf '%s' "$body" | grep -q 'initctl stop ic'; then
    printf 'STOP_RELOAD_START_ORDERED\n' >> "{ssh_log}"
fi
if printf '%s' "$body" | grep -q 'chown tesla:tesla'; then
    printf 'TESLA_STATE_CHOWN\n' >> "{ssh_log}"
fi
# Simulate success for recon/mount/verify/start/rollback probes
exit 0
""",
        encoding="utf-8",
    )
    mock_ssh.chmod(0o755)

    env = os.environ.copy()
    env["IC_SSH_CMD"] = str(mock_ssh)
    env["IC_SSH_TARGET"] = "ic"
    env["IC_STAGE_DIR"] = str(stage_dir)
    env["IC_LV_BIN"] = str(mock_lv)

    # 1. Negative: missing --i-confirm-prod-ic-parked rejected
    r_noconf = subprocess.run([str(deploy), "--dry-run", "--so", str(fake_so)], env=env, capture_output=True)
    assert r_noconf.returncode == 2

    # 2. Negative: Drive ("D") rejected
    dv_state.write_text('"D"\n"0.000000"\n', encoding="utf-8")
    r_drive = subprocess.run(
        [str(deploy), "--i-confirm-prod-ic-parked", "--dry-run", "--so", str(fake_so)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert r_drive.returncode == 4
    assert "not in Park" in r_drive.stderr

    # 3. Negative: non-zero speed ("1.500000") rejected even in Park ("1")
    dv_state.write_text('"1"\n"1.500000"\n', encoding="utf-8")
    r_spd = subprocess.run(
        [str(deploy), "--i-confirm-prod-ic-parked", "--dry-run", "--so", str(fake_so)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert r_spd.returncode == 4
    assert "non-zero" in r_spd.stderr

    # 4. Positive quoted `"P"` + `"0.000000"` passes Park gate and invokes Upstart stop->reload->start & tesla chown
    dv_state.write_text('"P"\n"0.000000"\n', encoding="utf-8")
    r_ok = subprocess.run(
        [str(deploy), "--i-confirm-prod-ic-parked", "--dry-run", "--so", str(fake_so)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert r_ok.returncode == 0, r_ok.stderr
    log_txt = ssh_log.read_text(encoding="utf-8")
    assert "TESLA_STATE_CHOWN" in log_txt
    assert "STOP_RELOAD_START_ORDERED" in log_txt
    assert "show-config" not in log_txt

    # Verify stop -> reload -> start order inside the start heredoc
    stop_pos = log_txt.index("initctl stop ic")
    reload_pos = log_txt.index("initctl reload-configuration", stop_pos)
    start_pos = log_txt.index("initctl start ic", reload_pos)
    assert stop_pos < reload_pos < start_pos

    # 5. Rollback with quoted `"1"` (numeric Park) succeeds and also uses stop -> reload -> start
    dv_state.write_text('"1"\n"0"\n', encoding="utf-8")
    r_rb = subprocess.run([str(rollback), "--i-confirm-prod-ic-parked"], env=env, capture_output=True, text=True)
    assert r_rb.returncode == 0, r_rb.stderr

    # 6. Rollback refuses Drive ("4") without --force-emergency
    dv_state.write_text('"4"\n"0"\n', encoding="utf-8")
    r_rb_drive = subprocess.run([str(rollback), "--i-confirm-prod-ic-parked"], env=env, capture_output=True, text=True)
    assert r_rb_drive.returncode == 4

    # 7. Parked with <invalid> speed + driveRailOn=false passes Park gate (HV inverter asleep)
    dv_state.write_text('"P"\n"<invalid>"\n"false"\n', encoding="utf-8")
    r_inv_ok = subprocess.run(
        [str(deploy), "--i-confirm-prod-ic-parked", "--dry-run", "--so", str(fake_so)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert r_inv_ok.returncode == 0, r_inv_ok.stderr

    # 8. Parked with <invalid> speed + driveRailOn=true MUST be rejected
    dv_state.write_text('"P"\n"<invalid>"\n"true"\n', encoding="utf-8")
    r_inv_bad = subprocess.run(
        [str(deploy), "--i-confirm-prod-ic-parked", "--dry-run", "--so", str(fake_so)],
        env=env,
        capture_output=True,
        text=True,
    )
    assert r_inv_bad.returncode == 4
    assert "VAPI_driveRailOn" in r_inv_bad.stderr


def test_shellcheck_all_ic_scripts() -> None:
    if shutil.which("shellcheck") is None:
        pytest.skip("shellcheck not installed")
    scripts = sorted(SCRIPTS_DIR.glob("*.sh"))
    assert len(scripts) == 5
    subprocess.run(["shellcheck", *[str(s) for s in scripts]], check=True)
    subprocess.run(["shellcheck", "-s", "sh", *[str(s) for s in scripts]], check=True)


def test_ic_boot_stage_skips_healthy_and_stages_when_missing(tmp_path: Path) -> None:
    boot_stage = SCRIPTS_DIR / "ic-boot-stage.sh"
    fake_so = tmp_path / "libspeedcam_ic.so"
    fake_so.write_bytes(b"\x7fELF_IC_BOOT_TEST")
    fake_launcher = tmp_path / "launch-ic.sh"
    fake_launcher.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    fake_launcher.chmod(0o755)
    deploy_log = tmp_path / "deploy.log"
    fake_deploy = tmp_path / "ic-stage-deploy.sh"
    fake_deploy.write_text(
        f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{deploy_log}"\nexit 0\n',
        encoding="utf-8",
    )
    fake_deploy.chmod(0o755)

    cfg = tmp_path / "config.env"
    probe_rc_file = tmp_path / "probe_rc"
    mock_ssh = tmp_path / "mock_ssh"
    mock_ssh.write_text(
        f'#!/bin/sh\nrc="$(cat "{probe_rc_file}")"\nexit "$rc"\n',
        encoding="utf-8",
    )
    mock_ssh.chmod(0o755)

    base_env = os.environ.copy()
    base_env.update(
        {
            "IC_SSH_CMD": str(mock_ssh),
            "IC_SSH_TARGET": "ic",
            "IC_BOOT_CONFIG_PATH": str(cfg),
            "IC_BOOT_SO_PATH": str(fake_so),
            "IC_BOOT_LAUNCHER_PATH": str(fake_launcher),
            "IC_BOOT_DEPLOY_SCRIPT": str(fake_deploy),
            "IC_BOOT_STAGE_ATTEMPTS": "1",
            "IC_BOOT_STAGE_SLEEP_SEC": "0",
        }
    )

    # 1. Opt-in disabled -> exits 0 immediately without calling deploy
    cfg.write_text("SPEEDCAM_CHIME_MODE=speed_assist\n", encoding="utf-8")
    probe_rc_file.write_text("0", encoding="utf-8")
    r_off = subprocess.run(["/bin/sh", str(boot_stage)], env=base_env, capture_output=True, text=True)
    assert r_off.returncode == 0
    assert not deploy_log.exists()

    # 2. Enabled + IC already healthy with matching SHA (rc=42) -> skips restart/deploy
    cfg.write_text("SPEEDCAM_IC_AUTO_STAGE=1\n", encoding="utf-8")
    probe_rc_file.write_text("42", encoding="utf-8")
    r_skip = subprocess.run(["/bin/sh", str(boot_stage)], env=base_env, capture_output=True, text=True)
    assert r_skip.returncode == 0
    assert not deploy_log.exists()

    # 3. Wrong remote hostname / verity fail (rc=5) -> fail-closed exit 5
    probe_rc_file.write_text("5", encoding="utf-8")
    r_bad = subprocess.run(["/bin/sh", str(boot_stage)], env=base_env, capture_output=True, text=True)
    assert r_bad.returncode == 5
    assert not deploy_log.exists()

    # 4. Missing/stale IC stage (rc=0) -> invokes ic-stage-deploy.sh --i-confirm-prod-ic-parked --visual
    probe_rc_file.write_text("0", encoding="utf-8")
    r_go = subprocess.run(["/bin/sh", str(boot_stage)], env=base_env, capture_output=True, text=True)
    assert r_go.returncode == 0
    txt = deploy_log.read_text(encoding="utf-8")
    assert "--i-confirm-prod-ic-parked --visual" in txt
    assert str(fake_so) in txt


def test_ic_boot_stage_watch_mode_overnight_recovery_and_park_filter(tmp_path: Path) -> None:
    """Verify --watch mode stages IC after delayed cold boot, re-stages after reboot, and skips Drive probes."""
    boot_stage = SCRIPTS_DIR / "ic-boot-stage.sh"
    stage_dir = tmp_path / "stage"
    stage_dir.mkdir()
    pid_file = stage_dir / "state" / "ic-watch.pid"
    cfg = stage_dir / "config.env"
    cfg.write_text("SPEEDCAM_IC_AUTO_STAGE=1\n", encoding="utf-8")

    fake_so = stage_dir / "libspeedcam_ic.so"
    fake_so.write_bytes(b"\x7fELF_IC_WATCH")
    fake_launcher = stage_dir / "launch-ic.sh"
    fake_launcher.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    fake_launcher.chmod(0o755)

    deploy_log = tmp_path / "deploy.log"
    fake_deploy = tmp_path / "ic-stage-deploy.sh"
    fake_deploy.write_text(
        f'#!/bin/sh\nprintf "deploy %s\\n" "$*" >> "{deploy_log}"\nexit 0\n',
        encoding="utf-8",
    )
    fake_deploy.chmod(0o755)

    # Mock sequence via counter:
    # Call 1 (burst): rc=255 (IC off overnight)
    # Watch cycle 1 (Drive): skipped by local_cid_in_park_if_known (0 SSH call!)
    # Watch cycle 2 (Park): SSH Call 2 -> rc=0 -> deploy #1 (delayed IC cold boot)
    # Watch cycle 3 (Park): SSH Call 3 -> rc=42 (already healthy, skipped)
    # Watch cycle 4 (Park): SSH Call 4 -> rc=0 -> deploy #2 (simulated overnight IC reboot)
    # Watch cycle 5 (Park): SSH Call 5 -> rc=5 -> immediate fail-closed exit 5
    ssh_seq = tmp_path / "ssh_seq"
    ssh_seq.write_text("255\n0\n42\n0\n5\n", encoding="utf-8")
    ssh_cnt = tmp_path / "ssh_cnt"
    ssh_cnt.write_text("0\n", encoding="utf-8")
    lv_cnt = tmp_path / "lv_cnt"
    lv_cnt.write_text("0\n", encoding="utf-8")

    mock_ssh = tmp_path / "mock_ssh"
    mock_ssh.write_text(
        f"""#!/bin/sh
n="$(cat "{ssh_cnt}")"
n=$((n + 1))
printf '%s\\n' "$n" > "{ssh_cnt}"
rc="$(sed -n "${{n}}p" "{ssh_seq}")"
exit "${{rc:-42}}"
""",
        encoding="utf-8",
    )
    mock_ssh.chmod(0o755)

    mock_lv = tmp_path / "mock_lv"
    mock_lv.write_text(
        f"""#!/bin/sh
n="$(cat "{lv_cnt}")"
n=$((n + 1))
printf '%s\\n' "$n" > "{lv_cnt}"
if [ "$n" -eq 1 ]; then
    printf '"D"\\n'
else
    printf '"P"\\n'
fi
""",
        encoding="utf-8",
    )
    mock_lv.chmod(0o755)

    env = os.environ.copy()
    env.update(
        {
            "STAGE_DIR": str(stage_dir),
            "IC_SSH_CMD": str(mock_ssh),
            "IC_SSH_TARGET": "ic",
            "IC_LV_BIN": str(mock_lv),
            "IC_BOOT_CONFIG_PATH": str(cfg),
            "IC_BOOT_SO_PATH": str(fake_so),
            "IC_BOOT_LAUNCHER_PATH": str(fake_launcher),
            "IC_BOOT_DEPLOY_SCRIPT": str(fake_deploy),
            "IC_BOOT_STAGE_ATTEMPTS": "1",
            "IC_BOOT_STAGE_SLEEP_SEC": "0",
            "IC_BOOT_WATCH_SLEEP_SEC": "0",
            "IC_BOOT_WATCH_MAX_CYCLES": "6",
            "IC_BOOT_WATCH_PID_FILE": str(pid_file),
        }
    )

    r_watch = subprocess.run(["/bin/sh", str(boot_stage), "--watch"], env=env, capture_output=True, text=True)
    assert r_watch.returncode == 5, r_watch.stderr
    assert not pid_file.exists(), "PID file must be cleaned up on exit"
    assert ssh_cnt.read_text(encoding="utf-8").strip() == "5"
    deploys = deploy_log.read_text(encoding="utf-8").splitlines()
    assert len(deploys) == 2

