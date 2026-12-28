#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Install the SM-T733 ARC overlays and board service configuration."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

import yaml


def patch_loopback_shutdown(rootfs: Path) -> str:
    """Run the device's optional unmount helper before releasing STATE."""
    hook = "/usr/share/cros/init/t733-unmount.sh"
    if not (rootfs / hook[1:]).is_file():
        return "skipped (no extra mounts)"
    shutdown = rootfs / "sbin/chromeos_shutdown"
    original = shutdown.read_text(encoding="utf-8")
    if hook in original.splitlines():
        return "already installed"
    anchor = '\numount_mountpoint "/var/run"'
    if original.count(anchor) != 1 or "process_killer --shutdown" not in original.split(anchor)[0]:
        raise ValueError("No supported ChromeOS shutdown sequence found")
    updated = original.replace(anchor, "\n" + hook + anchor)
    shutdown.write_text(updated, encoding="utf-8")
    return "installed extra unmount step before unmounting STATE"


def _install_arc_library(src: Path, target: Path, arm64: bool) -> None:
    if src.is_symlink() or not src.is_file():
        raise ValueError(f"Missing ARC driver {src}")
    with src.open("rb") as f:
        header = f.read(20)
    elf_class, machine, abi = (2, 183, "AArch64") if arm64 else (1, 40, "ARM32")
    if (header[:6] != b"\x7fELF" + bytes([elf_class, 1]) or
            header[16:20] != bytes([3, 0, machine, 0])):
        raise ValueError(f"Expected an {abi} shared library at {src}")
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, target)
    target.chmod(0o644)


def patch_android_adreno_layers(rootfs: Path, vendor: Path, arc32: Path | None = None) -> str:
    """Keep the ARC drivers on ROOT-A across ARC overlay resets."""
    # OCI binds a generated build.prop over the one in system.raw.img.
    # Patch the host template so Android actually selects the installed HAL.
    config = rootfs / "opt/google/containers/android/config.json"
    mounts = json.loads(config.read_text(encoding="utf-8"))["mounts"]
    props = [m.get("source") for m in mounts if m["destination"] == "/system/build.prop"]
    if props != ["/run/arc/host_generated/build.prop"]:
        raise ValueError("Unexpected ARC build.prop source")
    template = rootfs / "usr/share/arc/properties/build.prop"
    prop_text = template.read_text(encoding="utf-8")
    for key, before, after in (("ro.hardware.vulkan", "broadcom", "freedreno"),
                               ("ro.board.platform", "RK3588S", "sm7325"),
                               ("ro.product.board", "fydroid_for_rk3588", "gts7fewifi")):
        pattern = rf"(?m)^{re.escape(key)}=(.*)$"
        found = re.findall(pattern, prop_text)
        if not found or any(value not in (before, after) for value in found):
            raise ValueError(f"Unexpected ARC template value for {key}")
        prop_text = re.sub(pattern, f"{key}={after}", prop_text)
    script = rootfs / "usr/sbin/mount_arc_root.sh"
    original = script.read_text(encoding="utf-8")
    anchor = "  md5_verify $lower\n"
    hook = ('  local arc_layers="$lower"\n'
            '  if [[ "$lower" == "$vro_dir" ]]; then\n'
            '    arc_layers="/usr/share/t733-arc/vendor:$lower"\n'
            '  fi\n')
    old = 'lowerdir=${lower},upperdir="${lower}_up"'
    new = 'lowerdir="${arc_layers}",upperdir="${lower}_up"'
    if original.count(anchor) != 1:
        raise ValueError("No unique ARC image verification step found")
    if "arc_layers" not in original and original.count(old) == 2 and new not in original:
        updated = original.replace(anchor, anchor + hook).replace(old, new)
    elif original.count(anchor + hook) == 1 and old not in original and original.count(new) == 2:
        updated = original
    else:
        raise ValueError("Unexpected ARC overlay mount commands")
    dest = rootfs / "usr/share/t733-arc/vendor"
    for rel in ("egl/libEGL_mesa.so", "egl/libGLESv1_CM_mesa.so", "egl/libGLESv2_mesa.so",
                "libgallium_dri.so", "hw/vulkan.APPLESILICON.so"):
        # Select Turnip with an explicit HAL name instead of a foreign board ID.
        vulkan = rel.startswith("hw/")
        target = "hw/vulkan.freedreno.so" if vulkan else rel
        _install_arc_library(vendor / "lib64" / rel, dest / "lib64" / target, True)
        if arc32 is not None:
            name = "libvulkan_freedreno.so" if vulkan else Path(rel).name
            _install_arc_library(arc32 / name, dest / "lib" / target, False)
    if updated != original:
        script.write_text(updated, encoding="utf-8")
    template.write_text(prop_text, encoding="utf-8")
    abi = "ARM64 + ARM32" if arc32 is not None else "ARM64"
    return f"installed {abi} Freedreno and Turnip below the writable ARC overlays"


def patch_t733_android_gnss(rootfs: Path, source: Path, service: Path) -> str:
    """Install a labeled, read-only ARC GNSS layer over the stock vendor image."""
    name = "android.hardware.gnss-service.example"
    layer = rootfs / "usr/share/t733-arc/vendor"
    if not (layer / "lib64/hw/vulkan.freedreno.so").is_file():
        raise ValueError("SM-T733 GNSS requires the persistent ARC vendor layer")
    if service.is_symlink() or not service.is_file():
        raise ValueError("Missing SM-T733 ARC GNSS executable")
    with service.open("rb") as f:
        header = f.read(20)
    if header[:6] != b"\x7fELF\x02\x01" or header[16:20] != b"\x03\x00\xb7\x00":
        raise ValueError("Expected an ARM64 PIE for the SM-T733 ARC GNSS service")
    config = rootfs / "opt/google/containers/android/config.json"
    cfg = json.loads(config.read_text(encoding="utf-8"))
    ids = [m["hostID"] + 1021 - m["containerID"] for m in cfg["linux"]["uidMappings"]
           if m["containerID"] <= 1021 < m["containerID"] + m["size"]]
    if ids != [656381]:
        raise ValueError("ARC GPS UID does not match the host relay")
    destination = "/var/run/arc/t733-location"
    mount = {"source": "/run/t733-location", "destination": destination, "type": "bind",
             "options": ["bind", "ro", "nodev", "noexec", "nosuid"]}
    existing = [m for m in cfg["mounts"] if m["destination"] == destination]
    if existing and existing != [mount]:
        raise ValueError("Unexpected SM-T733 location relay mount")
    if not existing:
        cfg["mounts"].append(mount)
    feature = "android.hardware.location.gps"
    feature_file = rootfs / "etc/hardware_features.xml"
    feature_xml = feature_file.read_text(encoding="utf-8")
    features = ET.fromstring(feature_xml)
    entries = [e.tag for e in features if e.get("name") == feature]
    if features.tag != "permissions" or feature_xml.count("</permissions>") != 1 or entries not in ([], ["feature"]):
        raise ValueError("Unexpected ARC GNSS hardware feature declaration")
    feature_cache = rootfs / "etc/arc/features.json"
    cache = json.loads(feature_cache.read_text(encoding="utf-8"))
    enabled = [item["name"] for item in cache["features"]]
    if feature in cache["unavailable_features"] or enabled.count(feature) > 1:
        raise ValueError("Conflicting ARC GNSS feature cache")
    vendor = {
        service: (f"bin/hw/{name}", 0o755, "hal_gnss_default_exec"),
        source / f"{name}.rc": (f"etc/init/{name}.rc", 0o644, "vendor_configs_file"),
        source / f"{name}.xml": (f"etc/vintf/manifest/{name}.xml", 0o644, "vendor_configs_file"),
        source / "android.hardware.location.gps.xml": (
            "etc/permissions/android.hardware.location.gps.xml", 0o644, "vendor_configs_file"),
    }
    copies = {source / "loc.py": (rootfs / "usr/share/t733-gnss/loc.py", 0o644),
              source / "t733-location.conf": (rootfs / "etc/init/t733-location.conf", 0o644)}
    if any(path.is_symlink() or not path.is_file() for path in vendor.keys() | copies.keys()):
        raise ValueError("Missing SM-T733 ARC GNSS integration input")
    script = rootfs / "usr/sbin/mount_arc_root.sh"
    original = script.read_text(encoding="utf-8")
    base = '    arc_layers="/usr/share/t733-arc/vendor:$lower"\n'
    # Mount the layer during ARC setup, before Android init looks up its
    # service domain. Its SELinux xattrs must not depend on the build host.
    hook = ('    local gnss_layer=/run/t733-arc-gnss-vendor\n'
            '    install -d -m0755 "$gnss_layer" /run/t733-location || '
            'die "cannot create ARC GNSS mountpoints"\n'
            '    if ! mountpoint -q "$gnss_layer"; then\n'
            '      mount -t squashfs -o loop,ro,nodev,nosuid '
            '/usr/share/t733-arc/gnss-vendor.squashfs "$gnss_layer" || '
            'die "cannot mount ARC GNSS layer"\n'
            '    fi\n'
            '    arc_layers="$gnss_layer:$arc_layers"\n')
    if original.count(base) != 1 or original.count(hook) != original.count(base + hook):
        raise ValueError("No supported ARC vendor overlay for GNSS")
    squash = Path(__file__).resolve().parents[3] / "toolchains/squash/usr/bin/mksquashfs"
    with tempfile.TemporaryDirectory(prefix="t733-arc-gnss-") as temp:
        work = Path(temp)
        data = work / "files"
        data.mkdir(mode=0o755)
        labels = {}
        for path, (rel, mode, label) in vendor.items():
            target = data / rel
            target.parent.mkdir(parents=True, exist_ok=True, mode=0o755)
            shutil.copyfile(path, target)
            target.chmod(mode)
            for parent in Path(rel).parents:
                if not parent.parts:
                    continue
                labels[parent.as_posix()] = ("vendor_configs_file" if parent.parts[0] == "etc"
                                              else "vendor_file")
                (data / parent).chmod(0o755)
            labels[rel] = label
        pseudo = work / "labels"
        # libselinux stores the trailing NUL as part of security.selinux.
        pseudo.write_text("".join(f"{rel} x security.selinux=0tu:object_r:{label}:s0\\000\n"
                                  for rel, label in sorted(labels.items())), encoding="ascii")
        image = work / "vendor.squashfs"
        subprocess.run([str(squash) if squash.is_file() else "mksquashfs", str(data), str(image),
                        "-noappend", "-no-progress", "-processors", "2", "-mkfs-time", "0",
                        "-all-time", "0", "-force-uid", "655360", "-force-gid", "655360",
                        "-pf", str(pseudo)], check=True)
        target = layer.parent / "gnss-vendor.squashfs"
        shutil.copyfile(image, target)
        target.chmod(0o644)
    for path, (target, mode) in copies.items():
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)
        target.chmod(mode)
    if hook not in original:
        script.write_text(original.replace(base, base + hook), encoding="utf-8")
    if not entries:
        feature_file.write_text(feature_xml.replace("</permissions>",
                                f'    <feature name="{feature}" />\n</permissions>'), encoding="utf-8")
    if feature not in enabled:
        cache["features"].append({"name": feature, "version": 0})
        feature_cache.write_text(json.dumps(cache, separators=(",", ":")), encoding="utf-8")
    config.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    return "installed opt-in AIDL GNSS v2 and added the read-only ARC relay mount"


def patch_android_binder_startup(rootfs: Path, majors: list[int]) -> str:
    """Build immutable OCI configs for the measured SM-T733 and QEMU binderfs majors."""
    if (not majors or any(type(m) is not int or not 1 <= m <= 4095 for m in majors)
            or len(set(majors)) != len(majors)):
        raise ValueError("Invalid binderfs major list")
    helper = "/usr/share/cros/init/t733-arc-binder.sh"
    for program in (helper, "/usr/bin/stat", "/bin/bash"):
        if not (rootfs / program[1:]).is_file():
            raise ValueError(f"ARC Binder requires {program}")
    override = (rootfs / "etc/init/arc-system-mount.override").read_text(encoding="utf-8")
    if override.splitlines().count("pre-start exec /usr/sbin/mount_arc_root.sh ${UPSTART_JOB}") != 1:
        raise ValueError("No unique ARC mount pre-start command found")
    script = rootfs / "usr/sbin/mount_arc_root.sh"
    original = script.read_text(encoding="utf-8")
    anchor = "  mount_img $ROOT_IMG $ro_dir $ROOT_MNT\n"
    hook = f'  {helper} || die "cannot prepare Android binderfs links"\n'
    if original.count(anchor) != 1 or original.count(hook) != original.count(anchor + hook):
        raise ValueError("No unique ARC root mount command found")
    config = rootfs / "opt/google/containers/android/config.json"
    cfg = json.loads(config.read_text(encoding="utf-8"))
    mounts = cfg["mounts"]
    names = {"binder", "hwbinder", "vndbinder"}
    for mount in mounts[:]:
        dest = mount["destination"]
        if dest in {"/dev/" + name for name in names}:
            if mount.get("source") != "/dev/binderfs/" + dest.split("/")[-1]:
                raise ValueError(f"Unexpected ARC mount at {dest}")
            mounts.remove(mount)
    # Restorecon walks /dev before Android init runs. Leave the actual
    # binderfs inodes at /var/run/arc and use Android's own links under /dev.
    for dest, source, flags in (
        ("/var/run/arc/binderfs", "/dev/binderfs", ["bind", "dev", "rw", "noexec", "nosuid"]),
        ("/system/etc/init/hw/init.rc", "/run/t733-arc/init.rc", ["bind", "ro", "nodev", "nosuid"]),
    ):
        existing = [m for m in mounts if m["destination"] == dest]
        if existing and (len(existing) != 1 or existing[0].get("source") != source):
            raise ValueError(f"Unexpected ARC mount at {dest}")
        if existing:
            existing[0]["options"] = flags
        else:
            mounts.append({"destination": dest, "type": "bind", "source": source, "options": flags})
    if hook not in original:
        script.write_text(original.replace(anchor, anchor + hook), encoding="utf-8")
    config.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    # run_oci requires a trusted config on an executable filesystem. Keep
    # each variant on the same read-only ROOT-A as the original. Grant
    # access to the three devices only, excluding binder-control (minor 0).
    for major in majors:
        variant = json.loads(config.read_text(encoding="utf-8"))
        rules = variant["linux"].setdefault("resources", {}).setdefault("devices", [])
        for minor in (1, 2, 3):
            rule = {"allow": True, "type": "c", "major": major, "minor": minor, "access": "rw"}
            if rule not in rules:
                rules.append(rule)
        path = config.with_name(f"t733-config-{major}.json")
        path.write_text(json.dumps(variant, indent=2) + "\n", encoding="utf-8")
        shutil.copystat(config, path)
    return "prepared ARC binderfs, init links and read-only device rules"


def main(rootfs: Path, chroma: Path) -> None:
    board = Path(__file__).resolve().parents[1]
    cfg = yaml.safe_load((board / "device.yaml").read_text())
    android = cfg["android"]
    profile = cfg["device"]["gpu_profile"]
    if profile != "qcom-adreno" or cfg["overlays"]["soc_state"] is not False:
        raise ValueError("This board requires the ROOT-A Adreno layer")
    vendor = chroma / "soc" / profile / "state/unencrypted/android/vendor_up"
    print("  shutdown:", patch_loopback_shutdown(rootfs))
    subprocess.run([sys.executable, "-IB", board / "tools/configure-camera.py", rootfs], check=True)
    print("  android graphics:", patch_android_adreno_layers(rootfs, vendor, board / android["arc32"]))
    print("  android GNSS:", patch_t733_android_gnss(
        rootfs, board / "tools/gnss", board / android["arc_gnss_service"]))
    # Capture the final set of mounts in every read-only binderfs variant.
    print("  android binder startup:", patch_android_binder_startup(rootfs, android["binderfs_majors"]))


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
