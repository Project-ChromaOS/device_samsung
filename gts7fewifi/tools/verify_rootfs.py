#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check the mounted read-only image and its associated boot payload."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


def check_t733_linux(mnt: Path) -> None:
    lib = mnt / "usr/lib/cros-container"
    for name in ("cros_containerd.py", "container_mgr.py", "mapped.py", "pb.py", "desktop.py",
                 "files.py", "launch.sh", "guest/session.py", "guest/xwayland-run"):
        assert (lib / name).is_file(), name
    for name in ("usr/bin/sshfs", "usr/lib64/libcras.so",
                 "usr/lib64/alsa-lib/libasound_module_pcm_cras.so"):
        assert (mnt / name).is_file(), name
    assert json.loads((lib / "mapped-devices.json").read_text()) == {
        "render_node": "renderD128", "groups": [600, 601]}
    assert "CROS_RENDER_NODE" in (lib / "launch.sh").read_text()
    assert "/run/cros/groups" in (lib / "guest/session.py").read_text()
    server = lib / "guest/sftp-server"
    assert server.stat().st_mode & 0o7777 == 0o755 and server.read_bytes().startswith(b"\x7fELF")
    with (lib / "debian13-arm64.tar.zst").open("rb") as seed:
        assert hashlib.file_digest(seed, "sha256").hexdigest() == (lib / "mapped.conf").read_text().strip()
    for name in ("vsh", "cros-container-bootstrap"):
        assert (mnt / "usr/bin" / name).stat().st_mode & 0o7777 == 0o755
    jobs = mnt / "etc/init"
    assert "/usr/lib/cros-container/cros_containerd.py" in (jobs / "cros-container.conf").read_text()
    for name in ("vm_concierge", "vm_concierge_nodefer", "vm_cicerone", "seneschal"):
        assert (jobs / (name + ".override")).read_text() == "manual\n", name
    flags = (mnt / "etc/chrome_dev.conf").read_text().splitlines()
    assert "--disable-features=CrostiniUseDlc" not in flags
    assert "--enable-features=Crostini" in flags and "--disable-features=CrostiniContainerless" in flags
    print("PASS native Linux bridge, private user namespace, offline Debian seed and non-setuid vsh files")


def check_t733_arc(mnt: Path, model: dict, config: Path) -> None:
    for key in ("has-lid-accelerometer", "has-lid-gyroscope", "has-lid-magnetometer",
                "has-lid-light-sensor", "has-touchscreen"):
        assert model["hardware-properties"][key] is True, key
        assert (config / "hardware-properties" / key).read_text() == "true", key

    permissions = ET.parse(mnt / "etc/hardware_features.xml").getroot()
    assert permissions.tag == "permissions"
    cache = json.loads((mnt / "etc/arc/features.json").read_text())
    enabled = [item["name"] for item in cache["features"]]
    for suffix in ("camera", "camera.any", "camera.front", "camera.autofocus",
                   "sensor.accelerometer", "sensor.gyroscope", "sensor.light", "sensor.compass",
                   "touchscreen", "touchscreen.multitouch", "touchscreen.multitouch.distinct",
                   "touchscreen.multitouch.jazzhand"):
        name = "android.hardware." + suffix
        assert [e.tag for e in permissions if e.get("name") == name] == ["feature"], name
        assert enabled.count(name) == 1 and name not in cache["unavailable_features"], name

    profiles = ET.parse(mnt / "etc/camera/media_profiles.xml").findall("CamcorderProfiles")
    assert [p.get("cameraId") for p in profiles] == ["0", "1"]
    # Android 13 MediaProfiles reads the attributes in their original order.
    for camera in profiles:
        encoders = camera.findall("EncoderProfile")
        assert [p.get("quality") for p in encoders] == ["720p", "timelapse720p"]
        for encoder in encoders:
            assert list(encoder.attrib.items()) == [
                ("quality", encoder.get("quality")), ("fileFormat", "mp4"), ("duration", "60")]
            assert [child.tag for child in encoder] == ["Video", "Audio"]
            assert list(encoder[0].attrib.items()) == [
                ("codec", "h264"), ("bitRate", "8000000"), ("width", "1280"),
                ("height", "720"), ("frameRate", "30")]
            assert list(encoder[1].attrib.items()) == [
                ("codec", "aac"), ("bitRate", "96000"), ("sampleRate", "44100"), ("channels", "1")]
    print("[PASS] SM-T733 ARC input sensors, camera permissions and two camcorder profiles")


def check_t733_arc_gnss(mnt: Path) -> None:
    directory = mnt / "opt/google/containers/android"
    configs = [directory / "config.json", *directory.glob("t733-config-*.json")]
    job = mnt / "etc/init/t733-location.conf"
    image = mnt / "usr/share/t733-arc/gnss-vendor.squashfs"
    dest = "/var/run/arc/t733-location"
    assert job.is_file() and image.is_file(), "Missing GNSS integration"
    assert {p.name for p in configs} == {"config.json", "t733-config-239.json", "t733-config-240.json"}
    for config in configs:
        mounts = json.loads(config.read_text())["mounts"]
        matches = [m for m in mounts if m["destination"] == dest]
        assert matches == ([{"source": "/run/t733-location", "destination": dest, "type": "bind",
                            "options": ["bind", "ro", "nodev", "noexec", "nosuid"]}]
                           if job.is_file() else []), config
        if matches:
            parent = [i for i, m in enumerate(mounts) if m["destination"] == "/var/run/arc"]
            assert len(parent) == 1 and parent[0] < mounts.index(matches[0]), config
    assert len(configs) > 1 and (mnt / "usr/share/t733-gnss/loc.py").is_file()
    assert "loc.py --serve" in job.read_text()
    assert "gnss-vendor.squashfs" in (mnt / "usr/sbin/mount_arc_root.sh").read_text()
    cache = json.loads((mnt / "etc/arc/features.json").read_text())
    feature = "android.hardware.location.gps"
    assert feature not in cache["unavailable_features"]
    assert [e["name"] for e in cache["features"]].count(feature) == 1
    assert [e.tag for e in ET.parse(mnt / "etc/hardware_features.xml").getroot()
            if e.get("name") == feature] == ["feature"]
    local = Path(__file__).resolve().parents[3] / "toolchains/squash/usr/bin/unsquashfs"
    tool = str(local) if local.is_file() else "unsquashfs"
    name = "android.hardware.gnss-service.example"
    with tempfile.TemporaryDirectory(prefix="verify-arc-gnss-") as scratch:
        pseudo = Path(scratch) / "labels"
        subprocess.run([tool, "-processors", "2", "-no-progress", "-pf", str(pseudo), str(image)],
                       check=True, stdout=subprocess.DEVNULL)
        expected = (f"bin/hw/{name} x security.selinux=0t"
                    "u:object_r:hal_gnss_default_exec:s0\\000").encode("ascii")
        with pseudo.open("rb") as f:
            assert expected in f.read(16384).splitlines(), "Missing ARC GNSS executable label"
    def vendor(path):
        return subprocess.check_output([tool, "-cat", str(image), path])
    binary = vendor(f"bin/hw/{name}")
    assert binary[:6] == b"\x7fELF\x02\x01" and binary[16:20] == b"\x03\0\xb7\0"
    rc = vendor(f"etc/init/{name}.rc").decode("ascii").splitlines()
    assert rc[0] == f"service vendor.t733-gnss /vendor/bin/hw/{name}"
    assert "user gps" in [line.strip() for line in rc]
    manifest = ET.fromstring(vendor(f"etc/vintf/manifest/{name}.xml"))
    hal = manifest.find("hal")
    assert hal is not None and hal.get("format") == "aidl" and hal.findtext("version") == "2"
    assert hal.findtext("name") == "android.hardware.gnss" and hal.findtext("fqname") == "IGnss/default"
    print("[PASS] opt-in ARC GNSS manifest, labeled vendor layer, GPS feature and read-only relay")


def verify(mnt: Path, esp: Path, entry: Path, kver: str) -> None:
    if kver != "7.4.0-gts7fewifi-chromaos":
        raise ValueError("Unexpected SM-T733 kernel release")
    bls_txt = entry.read_text(encoding="utf-8")
    assert not {"cros_debug", "enforcing=0", "chromiumos.allow_overlayfs"}.intersection(bls_txt.split())
    check_t733_linux(mnt)
    check_t733_arc_gnss(mnt)
    modules = mnt / "lib/modules" / kver
    assert "module_blacklist=venus_enc" not in bls_txt.split()
    assert not (mnt / "etc/modprobe.d/t733-venus.conf").exists()
    video_rules = (mnt / "etc/udev/rules.d/70-t733-venus.rules").read_text()
    for role in ("enc", "dec"):
        assert f'ATTR{{name}}=="qcom-venus-{role}oder", SYMLINK+="video-{role}0"' in video_rules
    # The stock firmware can reset on the first frame with the
    # old DTB. Require a dedicated non-pixel stream before boot.
    tree, = [line.split()[1] for line in bls_txt.splitlines() if line.startswith("devicetree ")]
    dtb = esp / tree.lstrip("/")
    assert dtb.name == "sm7325-samsung-gts7fewifi.dtb"
    video = "/soc@0/video-codec@aa00000"
    encoder = video + "/video-encoder"

    def prop(node, key, kind="x"):
        return subprocess.check_output(
            ["fdtget", "-t", kind, str(dtb), node, key], text=True).strip()

    assert prop(encoder, "compatible", "s") == "qcom,sm7325-venus-encoder"
    smmu, sid, mask = prop(video, "iommus").split()
    assert (sid, mask) == ("2180", "20")
    assert prop(encoder, "iommus").split() == [smmu, "2184", "20"]
    print("[PASS] SM-T733 Venus encoder, decoder and dedicated non-pixel stream")
    assert (mnt / "lib/firmware/qcom/sm7325/samsung/gts7fewifi/vpu20_1v.mbn").is_file()
    for name in ("samsung-pogo", "qcom-ssc-bridge", "iio-trig-sysfs",
                 "nf_conntrack", "nf_conntrack_netlink", "nfnetlink_cthelper",
                 "nfnetlink_queue", "nf_nat", "xt_CT",
                 "venus-dec", "venus-enc", "venus-core",
                 "i2c-qcom-cci", "qcom-camss", "imx355", "gc5035", "dw9808",
                 "kfifo_buf", "fastrpc", "panel-focaltech-ft8203-ts124qdm",
                 "snd-soc-cs35l45", "snd-soc-cs35l45-i2c", "snd-soc-sm8250"):
        assert any(modules.rglob(name + ".ko*")), f"Missing {name}"
    for name in ("t733-cover", "t733-ssc", "t733-hexagonrpcd"):
        service = mnt / "usr/sbin" / name
        assert service.stat().st_mode & 0o111, f"Not executable: {name}"
        with service.open("rb") as f:
            hdr = f.read(20)
        assert hdr[:6] == b"\x7fELF\x02\x01" and hdr[18:20] == b"\xb7\x00", name
    for path in ("etc/init/t733-cover.conf", "etc/init/t733-sensors.conf",
                 "usr/share/cros/init/t733-sensors.sh",
                 "usr/share/licenses/t733-hexagonrpcd/COPYING",
                 "etc/udev/rules.d/95-t733-storage.rules"):
        assert (mnt / path).is_file(), f"Missing {path}"
    cover = (mnt / "etc/udev/rules.d/93-t733-wacom-cover.rules").read_text()
    assert [field.strip() for field in cover.replace("\\\n", "").split(",")] == [
        'SUBSYSTEM=="input"', 'KERNEL=="input[0-9]*"', 'ATTR{name}=="Wacom W9021 Digitizer"',
        'ENV{ID_INPUT_SWITCH}=="1"', 'ENV{POWERD_ROLE}=="internal_stylus"',
        'ENV{POWERD_TAGS_INHIBIT}=""', 'ENV{POWERD_TAGS_WAKEUP}="wakeup"',
    ], "W9021 must keep reporting cover changes while the lid is closed"
    print("[PASS] SM-T733 W9021 lid wake policy")
    assert not any(mnt.rglob("lsm6dso_0_platform.config")), "Board registry in ROOT-A"
    print("[PASS] SM-T733 cover, IIO bridge, sensor services and storage rules")
    for name, digest in {
        "etc/init/conntrackd.conf": "53f50a816ed6f625b581f16b4161273b678e4fcb6b4500b988fd9b543303cf78",
        "usr/share/policy/conntrackd-seccomp.policy":
            "b4dcbfb5cdd23e95ffc75bf1ecf6f3e56f8a21478ee45553948adc0c0fbe0f2c",
        "usr/sbin/conntrackd": "f55dc4e25304ad14fa4105a91f364d5d5231283d89d55fb55b7de26a1a2ae403",
        "etc/conntrackd/conntrackd.conf": "d5e63bed9d81135014a4e249b6241dbdb51217d376375cabe416b92cbc27b24b",
    }.items():
        assert hashlib.sha256((mnt / name).read_bytes()).hexdigest() == digest, name
    print("[PASS] SM-T733 stock conntrackd job, sandbox and separate SSDP and mDNS queues")
    assert (mnt / "etc/cpufreq.conf").read_text() == 'CPUFREQ_GOVERNOR="schedutil"\n'
    assert "exec cpufreq_config" in (mnt / "etc/init/cpufreq.conf").read_text().splitlines()
    for program in ("usr/bin/cpufreq_config", "usr/bin/timeout", "sbin/blockdev",
                    "usr/share/cros/init/t733-legacy-esp.sh"):
        assert (mnt / program).stat().st_mode & 0o111, program
    esp_job = (mnt / "etc/init/t733-legacy-esp.conf").read_text().splitlines()
    assert [s for s in esp_job if s and not s.startswith(("#", "description "))] == [
        "start on starting boot-services", "task",
        "exec /usr/bin/timeout 3 /usr/share/cros/init/t733-legacy-esp.sh"]
    guard = (mnt / "usr/share/cros/init/t733-legacy-esp.sh").read_text()
    for value in ("chroma.img=/fydeos/fydeos.img", "chroma.rootpart=3",
                  "/dev/loop0p12", "PARTNAME=EFI-SYSTEM", "PARTNAME=STATE",
                  "PARTNAME=ROOT-A", "282624", "131072", 'blockdev --setro "$dev"'):
        assert value in guard, value
    print("[PASS] SM-T733 schedutil and read-only legacy ESP task")
    camera = (mnt / "etc/camera/libcamera/camera_hal.yaml").read_text()
    for bus, sensor, facing, rotation in (("ac4a000", "1a", "back", 0),
                                           ("ac4b000", "37", "front", 0)):
        key = f'/base/soc@0/cci@{bus}/i2c-bus@0/camera@{sensor}'
        assert camera.count(f'"{key}":\n    location: {facing}\n    rotation: {rotation}\n') == 1, key
    for path in ("usr/lib64/camera_hal/usb.so", "usr/lib64/libcamera-hal.so",
                 "usr/lib64/libcros_camera.so", "usr/lib64/libcros_camera_android_deps.so",
                 "usr/lib64/libjpeg.so.62", "usr/share/cros-camera/g3_libs.squash",
                 "usr/share/policy/cros-camera-seccomp.policy"):
        assert (mnt / path).is_file(), f"Missing {path}"
    hal = mnt / "usr/lib64/camera_hal"
    assert {p.name for p in hal.glob("*.so")} == {"t733.so", "usb.so"}
    module = hal / "t733.so"
    assert module.is_file() and not module.is_symlink()
    hdr = module.read_bytes()[:20]
    assert hdr[:6] == b"\x7fELF\x02\x01" and hdr[16:20] == b"\x03\0\xb7\0"
    symbols = subprocess.check_output(["aarch64-linux-gnu-nm", "-D", "--defined-only",
                                       str(module)], text=True)
    assert " D HMI\n" in symbols and " D CCHI\n" in symbols
    assert not (mnt / "etc/init/cros-camera.override").exists()
    job = (mnt / "etc/init/cros-camera.conf").read_text()
    assert "start on " in job and ' -n -S "${SECCOMP_POLICY_FILE}"' in job
    isolated = "-k 'tmpfs,/sys/bus/nvmem/devices,tmpfs,MS_RDONLY|MS_NODEV|MS_NOSUID|MS_NOEXEC'"
    assert job.count(isolated) == 1 and job.index("-b /sys ") < job.index(isolated)
    libfs = (mnt / "etc/init/cros-camera-libfs.conf").read_text()
    assert "or starting system-services" in libfs and "or starting cros-camera-diagnostics" in libfs
    diag = (mnt / "usr/share/minijail/cros-camera-diagnostics.conf").read_text()
    assert "bind-mount = /usr/share/cros-camera/libfs\n" in diag
    cfg = mnt / "usr/share/chromeos-config"
    model, = json.loads((cfg / "yaml/config.yaml").read_text())["chromeos"]["configs"]
    spec = model["camera"]
    assert spec["count"] == len(spec["devices"]) == 2
    un = Path(__file__).resolve().parents[3] / "toolchains/squash/usr/bin/unsquashfs"
    fs = str(un) if un.is_file() else "unsquashfs"
    for index, (facing, rotation) in enumerate((("back", 0), ("front", 0))):
        assert spec["devices"][index] == {"interface": "mipi", "facing": facing,
                                          "orientation": rotation, "detachable": False}
    with tempfile.TemporaryDirectory() as work:
        tree = Path(work) / "config"
        subprocess.run([fs, "-no-progress", "-d", tree, cfg / "configfs.img"], check=True)
        root = tree / "v1/chromeos/configs/0/camera"
        check_t733_arc(mnt, model, root.parent)
        assert (root / "count").read_text() == "2"
        for index, dev in enumerate(spec["devices"]):
            for key, value in dev.items():
                assert (root / "devices" / str(index) / key).read_text() == str(value).lower()
    print("[PASS] SM-T733 CAMSS modules, 2 MIPI cameras, camera3 HAL and service")
    prefs = mnt / "usr/share/power_manager"
    assert (prefs / "has_ambient_light_sensor").read_text().strip() == "1"
    assert 0 < float((prefs / "als_smoothing_constant").read_text()) <= 1
    steps = (prefs / "internal_backlight_als_steps").read_text().strip().splitlines()
    assert len(steps) >= 2
    prev_pct, prev_low, prev_high = 0, -2, 0
    for i, row in enumerate(steps):
        pct, low, high = row.split(" ")
        pct, low, high = float(pct), int(low), int(high)
        assert prev_pct < pct <= 100 and prev_low < low < prev_high, row
        assert (low == -1) == (i == 0) and (high == -1) == (i == len(steps) - 1)
        assert high == -1 or high > prev_high, row
        prev_pct, prev_low, prev_high = pct, low, high
    ucm = (mnt / "usr/share/alsa/ucm/SM-T733/HiFi.conf").read_text()
    for side in ("Left", "Right"):
        for control in ("DACPCM Source' DSP_TX1", "Analog PCM Volume' 0",
                        "Digital PCM Volume' 361", "AMP Enable Switch' on"):
            assert f"name='{side} {control}\"" in ucm, (side, control)
    assert "MultiMedia2 Mixer TX_CODEC_DMA_TX_3' on" in ucm
    print("[PASS] SM-T733 automatic brightness and built-in audio")


if __name__ == "__main__":
    verify(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4])
