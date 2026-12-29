#!/usr/bin/env python3
"""Prepare an offline Debian 13 seed in a disposable ARM64 VM."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import file_digest
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
BASE = "https://images.linuxcontainers.org/images/debian/trixie/arm64/default/20261225_05%3A24/rootfs.tar.xz"
BASE_SHA256 = "92df9e28c88894a406aa1949e68781a647fa50d61c2bb44b9c3125e69bd9c066"
KEY_SHA256 = "506b815cbb32d9b6066b4a2aa524071e071761e7e7f68c3ac74f3061ba852017"
BOARD = HERE.parents[1]
TMP = ROOT / "artifacts/tmp"


def check(path, digest):
    with path.open("rb") as source:
        if file_digest(source, "sha256").hexdigest() != digest:
            raise ValueError(f"Checksum mismatch: {path}")


def fetch(url, path, digest, offline):
    if not path.is_file() and not offline:
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=path.parent) as directory:
            temp = Path(directory) / "file"
            subprocess.run(["curl", "--proto", "=https", "--retry", "3", "--max-time", "450", "-fLsS",
                            url, "-o", temp], check=True)
            check(temp, digest)
            temp.rename(path)
    check(path, digest)


def prepare(cache, work, offline):
    seed = cache / "trixie.tar.xz"
    fetch(BASE, seed, BASE_SHA256, offline)
    manifest = [line.split() for line in (HERE / "debian.sha256").read_text().splitlines()]

    def package(item):
        digest, relative = item
        if not relative.startswith(("pool/main/", "dists/trixie/")) or ".." in Path(relative).parts:
            raise ValueError(relative)
        fetch("https://deb.debian.org/debian/" + relative, cache / "archive" / relative, digest, offline)

    with ThreadPoolExecutor(max_workers=5) as pool:
        list(pool.map(package, manifest))
    keyring = work / "trusted.gpg"
    with keyring.open("wb") as target:
        subprocess.run(["tar", "-xOJf", seed, "./usr/share/keyrings/debian-archive-keyring.pgp"],
                       stdout=target, check=True)
    check(keyring, KEY_SHA256)
    subprocess.run(["gpgv", "--keyring", keyring, cache / "archive/dists/trixie/InRelease"], check=True)
    with (work / "input").open("wb") as target:
        subprocess.run(["tar", "-C", cache, "--owner=0", "--group=0", "--format=gnu", "-cf", "-",
                        "trixie.tar.xz", *("archive/" + item[1] for item in manifest)], stdout=target, check=True)
    print("Verified pinned LXC rootfs, signed Debian metadata and", len(manifest) - 2, "packages", flush=True)


def run_guest(work, dest):
    image = TMP / "pi5.raw"
    check(image, (ROOT / "records/progress/pi5-raw.sha256").read_text().split()[0])
    host = ROOT / "toolchains/host/usr"
    guest = (HERE / "guest.sh").read_text().replace(
        "export LC_ALL=C", (BOARD / "tests/guest-poweroff.sh").read_text() + "\nexport LC_ALL=C", 1).encode()
    (work / "guest").write_bytes(guest + b"\n" * (-len(guest) % 512))
    raw = work / "result"
    with raw.open("wb") as disk:
        disk.truncate(2 * 1024**3)
    cmd = [host / "bin/qemu-system-aarch64", "-L", host / "share/qemu", "-machine", "virt,gic-version=3",
           "-cpu", "cortex-a76", "-smp", "4", "-m", "2900", "-nographic", "-no-reboot", "-monitor", "none",
           "-nic", "none", "-kernel", BOARD / "kernel/Image", "-append", "console=ttyAMA0 panic=3 ro rootwait "
           "root=PARTUUID=009e2f7b-d96b-aa4c-9f32-e3ef58295a94 rootfstype=ext4 init=/bin/bash -- /dev/vdb"]
    for name, path, options in (("result", raw, ""), ("input", work / "input", ",readonly=on"),
                                ("guest", work / "guest", ",readonly=on"), ("base", image, ",snapshot=on")):
        cmd.extend(["-drive", f"file={path},format=raw,if=none,id={name}{options}",
                    "-device", "virtio-blk-device,drive=" + name])
    with (dest / "prepare.log").open("wb") as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=2700,
                       env=dict(os.environ, LD_LIBRARY_PATH=str(host / "lib"), TMPDIR=str(work)))
    lines = (dest / "prepare.log").read_text(errors="replace")
    match = re.search(r"^([0-9]+)\s+ARCHIVE_READY\s+Guest exiting, status=0", lines, re.M)
    if not match or not 0 < int(match[1]) < raw.stat().st_size:
        raise RuntimeError("Guest failed; see prepare.log")
    with raw.open("r+b") as disk:
        disk.truncate(int(match[1]))
    archive = work / "debian13-arm64.tar.zst"
    subprocess.run(["zstd", "-T3", "-15", raw, "-o", archive], check=True)
    subprocess.run(["zstd", "-t", archive], check=True)
    subprocess.run(["tar", "--zstd", "-tf", archive, "./usr/bin/bash", "./usr/bin/python3", "./usr/bin/sudo",
                    "./usr/bin/dbus-daemon", "./usr/bin/mousepad", "./usr/bin/pulseaudio",
                    "./usr/bin/aplay", "./usr/bin/lsusb", "./usr/lib/aarch64-linux-gnu/libusb-1.0.so.0", "./usr/lib/openssh/sftp-server"], check=True)
    with archive.open("rb") as source:
        digest = file_digest(source, "sha256").hexdigest()
    shutil.move(archive, dest / archive.name)
    (dest / (archive.name + ".sha256")).write_text(f"{digest}  {archive.name}\n")
    print("Debian image", digest, dest / archive.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, default=ROOT / "artifacts/output/linux/input")
    parser.add_argument("--out", type=Path, default=ROOT / "artifacts/output/linux/usb")
    parser.add_argument("--offline", action="store_true")
    parser.add_argument("--verify-inputs", action="store_true")
    args = parser.parse_args()
    if not args.verify_inputs and (args.out / "debian13-arm64.tar.zst").exists():
        parser.error("Choose a new --out directory rather than replacing an existing seed")
    with tempfile.TemporaryDirectory(dir=TMP, prefix="debian-seed-") as directory:
        work = Path(directory)
        prepare(args.cache.resolve(), work, args.offline)
        if not args.verify_inputs:
            args.out.mkdir(parents=True, exist_ok=True)
            run_guest(work, args.out)


if __name__ == "__main__":
    main()
