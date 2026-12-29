#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Describe the tablet's built-in cameras and input sensors to ChromeOS and ARC."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET

import yaml


PROPERTIES = ("has-lid-accelerometer", "has-lid-magnetometer", "has-lid-gyroscope",
              "has-lid-light-sensor", "has-touchscreen")
FEATURES = tuple("android.hardware." + name for name in (
    "camera", "camera.autofocus", "camera.any", "camera.front",
    "sensor.accelerometer", "sensor.compass", "sensor.gyroscope", "sensor.light",
    "touchscreen", "touchscreen.multitouch", "touchscreen.multitouch.distinct",
    "touchscreen.multitouch.jazzhand"))


def arc_features(root):
    # ARC setup runs board_hardware_features on a fresh copy of this XML.
    # Only camera and camera.autofocus are handled by its multicamera check.
    platform = root / "etc/hardware_features.xml"
    xml = platform.read_text()
    permissions = ET.fromstring(xml)
    if permissions.tag != "permissions" or xml.count("</permissions>") != 1:
        raise ValueError("Unexpected ARC hardware features")
    path = root / "etc/arc/features.json"
    info = json.loads(path.read_text())
    names = [item["name"] for item in info["features"]]
    for name in FEATURES:
        entries = [e.tag for e in permissions if e.get("name") == name]
        if not entries and name in ("android.hardware.camera.any", "android.hardware.camera.front"):
            xml = xml.replace("</permissions>", f'    <feature name="{name}" />\n</permissions>')
        elif entries != ["feature"]:
            raise ValueError(f"Conflicting ARC board feature {name}")
        if name in info["unavailable_features"] or names.count(name) > 1:
            raise ValueError(f"Conflicting ARC feature cache {name}")
        if name not in names:
            info["features"].append({"name": name, "version": 0})
    return {platform: xml, path: json.dumps(info, separators=(",", ":"))}


def media_profiles(root):
    # Android 13 MediaProfiles checks both attribute values and order. Copy
    # the base profiles verbatim, including the audio and JPEG settings.
    path = root / "etc/camera/media_profiles.xml"
    xml = path.read_text()
    data = ET.fromstring(xml)
    profiles = data.findall("CamcorderProfiles")
    ids = [profile.get("cameraId") for profile in profiles]
    blocks = re.findall(r'    <CamcorderProfiles cameraId="[01]">.*?</CamcorderProfiles>',
                        xml, re.DOTALL)
    if ids not in (["0"], ["0", "1"]) or len(blocks) != len(ids):
        raise ValueError("Unexpected camera IDs in ARC media profiles")
    encoders = profiles[0].findall("EncoderProfile")
    if [p.get("quality") for p in encoders] != ["720p", "timelapse720p"]:
        raise ValueError("Unexpected camcorder profiles")
    for p in encoders:
        video = p.find("Video")
        audio = p.find("Audio")
        if (list(p.attrib.items()) != [("quality", p.get("quality")), ("fileFormat", "mp4"),
                                       ("duration", "60")] or
                [c.tag for c in p] != ["Video", "Audio"] or
                audio is None or video is None or
                list(audio.attrib.items()) != [("codec", "aac"), ("bitRate", "96000"),
                                               ("sampleRate", "44100"), ("channels", "1")] or
                list(video.attrib.items()) != [("codec", "h264"), ("bitRate", "8000000"),
                                               ("width", "1280"), ("height", "720"),
                                               ("frameRate", "30")]):
            raise ValueError("Unexpected ARC camcorder settings")
    front = blocks[0].replace('cameraId="0"', 'cameraId="1"')
    if len(blocks) == 2:
        if front != blocks[1]:
            raise ValueError("Conflicting front camera profiles")
    else:
        xml = xml.replace(blocks[0], blocks[0] + "\n\n" + front)
    return {path: xml}


def utility(name):
    local = Path(__file__).resolve().parents[3] / "toolchains/squash/usr/bin" / name
    return str(local) if local.is_file() else name


def cam_config(root):
    # Read the same IDs and corrections as the Android camera HAL.
    path = root / "etc/camera/libcamera/camera_hal.yaml"
    cameras = yaml.safe_load(path.read_text())["cameras"]
    devices = []
    for bus, addr, facing in (("ac4a000", "1a", "back"), ("ac4b000", "37", "front")):
        props = cameras[f"/base/soc@0/cci@{bus}/i2c-bus@0/camera@{addr}"]
        if props["location"] != facing or props["rotation"] not in (0, 90, 180, 270):
            raise ValueError(f"Invalid orientation for {facing} camera")
        devices.append({"interface": "mipi", "facing": facing,
                        "orientation": props["rotation"], "detachable": False})
    return {"count": len(devices), "devices": devices}


def insert_after(path, anchor, new_text):
    body = path.read_text()
    if body.count(anchor) != 1:
        raise ValueError(f"Unexpected layout in {path}")
    if anchor + new_text not in body:
        path.write_text(body.replace(anchor, anchor + new_text))


def enable_service(root):
    # Only this device opts out of ChromaOS's common "manual" override.
    override = root / "etc/init/cros-camera.override"
    if override.is_symlink() or (override.exists() and override.read_text().strip() != "manual"):
        raise ValueError("Unexpected cros-camera override")
    hal = root / "usr/lib64/camera_hal"
    for name in ("t733.so", "usb.so"):
        path = hal / name
        if not path.is_file() or path.is_symlink() or not path.stat().st_size:
            raise ValueError(f"Missing camera module {name}")
    # Keep the Pi 5 binaries on disk but avoid the fake camera and a second
    # owner for our media graph. The service enumerates files named *.so.
    legacy = hal / "libcamera-hal.so"
    if legacy.is_symlink():
        if os.readlink(legacy) != "../libcamera-hal.so":
            raise ValueError("Unknown libcamera HAL target")
        legacy.unlink()
    elif legacy.exists():
        raise ValueError("Unexpected libcamera HAL")
    fake = hal / "fake.so"
    if fake.exists():
        if fake.is_symlink() or (hal / "fake.so.disabled").exists():
            raise ValueError("Unexpected fake camera HAL")
        fake.rename(hal / "fake.so.disabled")

    # Both services need libfacessd_cros.so. Mount it before system-services
    # releases the two jobs together. Otherwise whichever starts second
    # can race the first job's still pending mount and exit with status 127.
    init = root / "etc/init"
    if not (root / "usr/share/cros-camera/g3_libs.squash").is_file():
        raise ValueError("Missing Pi 5 camera libraries")
    # The platform feature probe scans every NVMEM provider as a potential
    # camera EEPROM. On SM7325 this includes unrelated SoC/PMIC providers.
    # Keep this discovery path empty inside the camera jail only. The two
    # sensors are identified by the media graph and the explicit SKU.
    insert_after(init / "cros-camera.conf", "-b / -b /proc -b /sys -b /dev \\\n",
                 "      -k 'tmpfs,/sys/bus/nvmem/devices,tmpfs,MS_RDONLY|MS_NODEV|MS_NOSUID|MS_NOEXEC' \\\n")
    insert_after(init / "cros-camera-libfs.conf", "start on starting cros-camera \\\n",
                 "      or starting system-services \\\n"
                 "      or starting cros-camera-diagnostics \\\n")
    insert_after(root / "usr/share/minijail/cros-camera-diagnostics.conf",
                 "bind-mount = /dev\n", "bind-mount = /usr/share/cros-camera/libfs\n")
    override.unlink(missing_ok=True)


def configure(root):
    base = root / "usr/share/chromeos-config"
    image = base / "configfs.img"
    config = base / "yaml/config.yaml"
    desc = json.loads(config.read_text())
    sku, = desc["chromeos"]["configs"]
    expected = cam_config(root)
    if sku["name"] != "rpi5-fydeos-io" or sku.get("camera", expected) != expected:
        raise ValueError("Unexpected base SKU or conflicting camera definitions")
    hardware = sku.setdefault("hardware-properties", {})
    for key in PROPERTIES:
        if hardware.setdefault(key, True) is not True:
            raise ValueError(f"Conflicting board property {key}")
    arc = arc_features(root)
    arc.update(media_profiles(root))
    with tempfile.TemporaryDirectory() as work:
        tree = Path(work) / "tree"
        subprocess.run([utility("unsquashfs"), "-no-progress", "-d", tree, image], check=True)
        models = tree / "v1/chromeos/configs"
        model, = models.iterdir()
        if model.name != "0" or (model / "name").read_text() != sku["name"]:
            raise ValueError("Unexpected configfs model")
        camera = model / "camera"
        props = {"count": str(expected["count"])}
        for index, device in enumerate(expected["devices"]):
            for key, val in device.items():
                props[f"devices/{index}/{key}"] = str(val).lower()
        dirty = False
        if camera.exists():
            found = {str(f.relative_to(camera)): f.read_text()
                     for f in camera.rglob("*") if f.is_file()}
            if found != props:
                raise ValueError("Refusing to overwrite unrelated camera config")
        else:
            for name, value in props.items():
                f = camera / name
                f.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
                f.write_text(value)
                f.chmod(0o644)
            for d in (camera, camera / "devices", *(camera / "devices").iterdir()):
                d.chmod(0o755)
            dirty = True
        hw = model / "hardware-properties"
        for key in PROPERTIES:
            f = hw / key
            if f.exists():
                if f.read_text() != "true":
                    raise ValueError(f"Conflicting configfs property {key}")
                continue
            hw.mkdir(exist_ok=True)
            hw.chmod(0o755)
            f.write_text("true")
            f.chmod(0o644)
            dirty = True
        if dirty:
            out = Path(work) / "configfs.img"
            subprocess.run([utility("mksquashfs"), tree, out, "-noappend", "-no-progress",
                            "-all-root", "-all-time", "1", "-mkfs-time", "1", "-comp", "gzip"],
                           check=True, env={k: v for k, v in os.environ.items() if k != "SOURCE_DATE_EPOCH"})
            shutil.copyfile(out, image)
        sku["camera"] = expected
        config.write_text(json.dumps(desc, separators=(",", ":")))
    for path, contents in arc.items():
        path.write_text(contents)
    enable_service(root)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("rootfs", type=Path)
    args = parser.parse_args()
    configure(args.rootfs)
