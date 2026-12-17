"""Host pytest wrapper running the compiled C11 core test suite & tcdb_inspect."""

from pathlib import Path
import re
import subprocess

import pytest

REPO_ROOT = Path(__file__).resolve().parents[3]
CORE_DIR = REPO_ROOT / "plugins" / "speedcam-native" / "core"


@pytest.fixture(scope="module")
def core_build_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    build_dir = tmp_path_factory.mktemp("speedcam_core_host")
    make_res = subprocess.run(
        ["make", "-C", str(CORE_DIR), f"BUILD_DIR={build_dir}", "all"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert make_res.returncode == 0, f"make all failed:\n{make_res.stdout}\n{make_res.stderr}"
    return build_dir


def test_c_core_suite_compiles_and_passes(core_build_dir: Path):
    run_res = subprocess.run(
        [str(core_build_dir / "test_core")],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run_res.returncode == 0, f"test_core failed:\n{run_res.stdout}\n{run_res.stderr}"
    assert "0 failed" not in run_res.stdout or "passed" in run_res.stdout
    m = re.search(r"test_core summary: (\d+)/(\d+) passed", run_res.stdout)
    assert m is not None and m.group(1) == m.group(2) and int(m.group(1)) >= 14


def test_c_core_asan_ubsan(tmp_path: Path):
    asan_res = subprocess.run(
        ["make", "-C", str(CORE_DIR), f"BUILD_DIR={tmp_path}", "asan"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert asan_res.returncode == 0, f"make asan failed:\n{asan_res.stdout}\n{asan_res.stderr}"
    m = re.search(r"test_core summary: (\d+)/(\d+) passed", asan_res.stdout)
    assert m is not None and m.group(1) == m.group(2) and int(m.group(1)) >= 14


def test_tcdb_inspect_rejects_missing_file(core_build_dir: Path):
    inspect_bin = core_build_dir / "tcdb_inspect"
    assert inspect_bin.exists()
    res = subprocess.run(
        [str(inspect_bin), "/nonexistent/missing.tcdb"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 1
    assert "FAIL:" in res.stderr
