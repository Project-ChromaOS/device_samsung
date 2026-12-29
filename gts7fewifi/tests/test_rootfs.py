# SPDX-License-Identifier: GPL-3.0-only
import json
from pathlib import Path
import sys
import tempfile
import unittest

DEVICE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(DEVICE / "tools"))
sys.path.insert(0, str(DEVICE.parents[1] / "ChromaOS"))
import patch_rootfs as patchers  # noqa: E402
from common.patchers import patch_android_config  # noqa: E402


class TestBoardPatchers(unittest.TestCase):
    def test_arc_adreno_layers(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            script = root / "usr/sbin/mount_arc_root.sh"
            template = root / "usr/share/arc/properties/build.prop"
            template.parent.mkdir(parents=True)
            template.write_text("ro.hardware.vulkan=broadcom\nro.board.platform=RK3588S\n"
                                "ro.product.board=fydroid_for_rk3588\nro.board.platform=RK3588S\n")
            config = root / "opt/google/containers/android/config.json"
            config.parent.mkdir(parents=True)
            config.write_text(json.dumps({"mounts": [{"destination": "/system/build.prop",
                                                     "source": "/run/arc/host_generated/build.prop"}]}))
            script.parent.mkdir(parents=True)
            mount = 'mount -t overlay overlay -o lowerdir=${lower},upperdir="${lower}_up"\n'
            script.write_text("  md5_verify $lower\n" + mount * 2)
            vendor = root / "src"
            patch = patchers.patch_android_adreno_layers
            with self.assertRaises(ValueError):
                patch(root, vendor)
            for rel in ("egl/libEGL_mesa.so", "egl/libGLESv1_CM_mesa.so", "egl/libGLESv2_mesa.so",
                        "libgallium_dri.so", "hw/vulkan.APPLESILICON.so"):
                src = vendor / "lib64" / rel
                src.parent.mkdir(parents=True, exist_ok=True)
                src.write_bytes(b"\x7fELF\x02\x01" + bytes(10) + b"\x03\0\xb7\0")
            patch(root, vendor)
            patch(root, vendor)
            content = script.read_text()
            self.assertEqual(content.count('lowerdir="${arc_layers}"'), 2)
            self.assertEqual(content.count("/usr/share/t733-arc/vendor:"), 1)
            self.assertLess(content.index("md5_verify"), content.index("local arc_layers"))
            self.assertLess(content.index("local arc_layers"), content.index("mount -t overlay"))
            self.assertIn('if [[ "$lower" == "$vro_dir" ]]', content)
            self.assertEqual(template.read_text().count("ro.board.platform=sm7325"), 2)
            self.assertIn("ro.hardware.vulkan=freedreno", template.read_text())
            self.assertIn("ro.product.board=gts7fewifi", template.read_text())
            files = root / "usr/share/t733-arc/vendor/lib64"
            self.assertEqual((files / "hw/vulkan.freedreno.so").read_bytes(), src.read_bytes())
            self.assertEqual(len(list(files.rglob("*.so"))), 5)
            arc32 = root / "arm"
            arc32.mkdir()
            with self.assertRaisesRegex(ValueError, "Missing ARC driver"):
                patch(root, vendor, arc32)
            elf32 = b"\x7fELF\x01\x01" + bytes(10) + b"\x03\0\x28\0"
            for name in ("libEGL_mesa.so", "libGLESv1_CM_mesa.so", "libGLESv2_mesa.so",
                         "libgallium_dri.so", "libvulkan_freedreno.so"):
                (arc32 / name).write_bytes(elf32)
            patch(root, vendor, arc32)
            for path in files.rglob("*.so"):
                self.assertEqual(path.read_bytes(), src.read_bytes())
                self.assertEqual((files.parent / "lib" / path.relative_to(files)).read_bytes(),
                                 elf32)
            vk32 = arc32 / "libvulkan_freedreno.so"
            vk32.write_bytes(src.read_bytes())
            with self.assertRaisesRegex(ValueError, "ARM32"):
                patch(root, vendor, arc32)
            vk32.unlink()
            vk32.symlink_to(arc32 / "libEGL_mesa.so")
            with self.assertRaisesRegex(ValueError, "Missing ARC driver"):
                patch(root, vendor, arc32)
            src.write_bytes(b"not a library")
            with self.assertRaisesRegex(ValueError, "AArch64"):
                patch(root, vendor)
            script.write_text("  md5_verify $lower\n" + mount)
            with self.assertRaisesRegex(ValueError, "mount commands"):
                patch(root, vendor)
            template.write_text("ro.hardware.vulkan=unexpected\n")
            with self.assertRaisesRegex(ValueError, "template value"):
                patch(root, vendor)
            config.write_text('{"mounts":[]}')
            with self.assertRaisesRegex(ValueError, "build.prop source"):
                patch(root, vendor)

    def test_loopback_shutdown_order(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            hook = root / "usr/share/cros/init/t733-unmount.sh"
            shutdown = root / "sbin/chromeos_shutdown"
            shutdown.parent.mkdir()
            shutdown.write_text('process_killer --shutdown\nsync\numount_mountpoint "/var/run"\n')
            self.assertIn("skipped", patchers.patch_loopback_shutdown(root))
            hook.parent.mkdir(parents=True)
            hook.touch()
            patchers.patch_loopback_shutdown(root)
            patchers.patch_loopback_shutdown(root)
            content = shutdown.read_text()
            self.assertEqual(content.count("t733-unmount.sh"), 1)
            self.assertLess(content.index("process_killer"), content.index("t733-unmount.sh"))
            self.assertLess(content.index("t733-unmount.sh"), content.index("umount_mountpoint"))
            shutdown.write_text('umount_mountpoint "/var/run"\n')
            with self.assertRaises(ValueError):
                patchers.patch_loopback_shutdown(root)

    def test_android_binder_startup_order(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for file in ("usr/share/cros/init/t733-arc-binder.sh", "bin/bash", "usr/bin/stat"):
                (root / file).parent.mkdir(parents=True, exist_ok=True)
                (root / file).touch()
            override = root / "etc/init/arc-system-mount.override"
            override.parent.mkdir(parents=True)
            override.write_text("pre-start exec /usr/sbin/mount_arc_root.sh ${UPSTART_JOB}\n")
            script = root / "usr/sbin/mount_arc_root.sh"
            script.parent.mkdir(parents=True)
            script.write_text("  mount_img $ROOT_IMG $ro_dir $ROOT_MNT\n  /usr/sbin/arc-setup\n")
            config = root / "opt/google/containers/android/config.json"
            config.parent.mkdir(parents=True)
            config.write_text(json.dumps({"mounts": [
                {"destination": "/dev/binder", "type": "bind", "source": "/dev/binderfs/binder"},
            ]}))
            for _ in range(2):
                patch_android_config(root, [])
                patchers.patch_android_binder_startup(root, [239, 240])
            self.assertEqual(override.read_text().count("pre-start"), 1)
            text = script.read_text()
            self.assertEqual(text.count("t733-arc-binder.sh"), 1)
            self.assertLess(text.index("mount_img"), text.index("t733-arc-binder.sh"))
            self.assertLess(text.index("t733-arc-binder.sh"), text.index("/usr/sbin/arc-setup"))
            mounts = json.loads(config.read_text())["mounts"]
            self.assertEqual(len(mounts), 2)
            binder, init = mounts
            self.assertEqual(binder["destination"], "/var/run/arc/binderfs")
            self.assertIn("dev", binder["options"])
            self.assertEqual(init["source"], "/run/t733-arc/init.rc")
            self.assertIn("ro", init["options"])
            for major in (239, 240):
                variant = json.loads(config.with_name(f"t733-config-{major}.json").read_text())
                rules = variant["linux"]["resources"]["devices"]
                self.assertEqual(rules, [{"allow": True, "type": "c", "major": major,
                                          "minor": i, "access": "rw"} for i in (1, 2, 3)])
            self.assertNotIn("resources", json.loads(config.read_text())["linux"])
            for invalid in ([], [0], [239, 239], [True], ["239"]):
                with self.assertRaises(ValueError):
                    patchers.patch_android_binder_startup(root, invalid)
            override.write_text("pre-start exec /usr/bin/other\n")
            with self.assertRaises(ValueError):
                patchers.patch_android_binder_startup(root, [239, 240])
