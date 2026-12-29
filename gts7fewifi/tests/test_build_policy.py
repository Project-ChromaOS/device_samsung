"""Exercise board defaults without vendor files, network access or a device."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

BOARD = Path(__file__).resolve().parents[1]


class BoardBuild(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.ws = Path(tmp.name)
        self.board = self.ws / "device_samsung/gts7fewifi"
        (self.board / "tools").mkdir(parents=True)

    def test_arc_cache_is_verified_offline(self):
        script = self.board / "tools/build-arc32.sh"
        shutil.copyfile(BOARD / "tools/build-arc32.sh", script)
        cache = self.ws / "cache"
        cache.mkdir()
        env = dict(os.environ, T733_OFFLINE="1", T733_ARC_CACHE=str(cache))
        for corrupt in (False, True):
            if corrupt:
                (cache / "mesa-26.2.5.tar.xz").write_bytes(b"wrong")
            result = subprocess.run(["bash", script, "--fetch-only"], env=env,
                                    text=True, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("FAILED" if corrupt else "Missing ARC archive", result.stdout + result.stderr)

    def test_offline_msm_cache_rejects_missing_commits(self):
        result = subprocess.run(["bash", BOARD / "tools/fetch-msm.sh", "--fetch-only"],
                                env=dict(os.environ, T733_OFFLINE="1", T733_MSM_CACHE=str(self.ws)),
                                text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Missing qrtr", result.stderr)

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and Path("/usr/include/bluetooth").is_dir(),
                         "requires BlueZ headers and the ARM64 cross compiler")
    def test_console_is_compiled_only_for_debug(self):
        shutil.copytree(BOARD / "initramfs", self.board / "initramfs")
        fw = self.board / "firmware/tsp_focaltech/ft8203_gts7xllite.bin"
        fw.parent.mkdir(parents=True)
        fw.write_bytes(b"fixture")
        for enabled in (False, True):
            dest = self.ws / str(enabled)
            dest.mkdir()
            env = dict(os.environ, CROSS_COMPILE="aarch64-linux-gnu-")
            env.pop("T733_DEBUG", None)
            if enabled:
                env["T733_DEBUG"] = "1"
            subprocess.run(["bash", self.board / "initramfs/stage.sh", dest], env=env, check=True)
            self.assertEqual((dest / "t733-control").exists(), enabled)
            self.assertEqual(b"/t733-control" in (dest / "device-init").read_bytes(), enabled)
            self.assertTrue((dest / "t733-bluetooth").is_file())

    def test_gnss_transport_and_location_sources(self):
        gnss = BOARD / "tools/gnss"
        self.assertIn("normalize_and_sanitize_path", (gnss / "firmware.c").read_text())
        self.assertIn("--serve", (gnss / "loc.py").read_text())
