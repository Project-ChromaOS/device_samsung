#!/usr/bin/python3
import argparse
import fcntl
import os
from pathlib import Path
import pwd
import select
import shutil
import socket
import struct
import subprocess
import sys
import termios
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

PREFIX = Path(shutil.which("cros-container-bootstrap")).parent.parent
LIB = PREFIX / "lib/cros-container"
sys.path.insert(0, str(LIB))
import pb

OWNER = "1" * 40
USER = "penguin01"
APP = "org.xfce.mousepad"
VM = pb.f_bytes(1, "termina")
PAIR = VM + pb.f_bytes(2, "penguin")
CONTAINER = PAIR + pb.f_bytes(3, OWNER)
DISK = pb.f_bytes(1, OWNER) + pb.f_bytes(2, "termina")
DLC = pb.f_bytes(1, "termina-dlc")
VSH = [str(PREFIX / "bin/vsh"), "--owner_id=" + OWNER, "--vm_name=termina", "--target_container=penguin"]
USER_OPTIONS = {"user": 1000, "group": 1000, "extra_groups": [], "cwd": "/"}
ROOT = Path("/mnt/stateful_partition/debian13/rootfs")
TEMP = Path("/run/test-linux")


class ProxyTarget(dbus.service.Object):
    @dbus.service.signal("org.chromium.DlcServiceInterface", signature="ay")
    def DlcStateChanged(self, payload):
        pass

    @dbus.service.method("org.chromium.DlcServiceInterface", in_signature="ay")
    def Install(self, payload):
        assert bytes(payload) == pb.f_bytes(1, "test-dlc")
        self.DlcStateChanged(dbus.ByteArray(pb.f_varint(1, 2) + pb.f_bytes(2, "test-dlc")))

    @dbus.service.method("org.chromium.DlcServiceInterface", in_signature="ay", out_signature="ay")
    def GetInstalled2(self, payload):
        return dbus.ByteArray(pb.f_bytes(1, pb.f_bytes(2, "test-dlc")))


class Chrome(dbus.service.Object):
    @dbus.service.method("org.chromium.VmApplicationsService", in_signature="ay")
    def UpdateApplicationList(self, payload):
        data = pb.decode_fields(bytes(payload))
        assert pb.get_str(data, 4) == OWNER and pb.get_str(data, 3) == "penguin"
        apps = [pb.get_str(pb.decode_fields(item), 1) for item in data[1]]
        (TEMP / "apps").write_text("\n".join(apps))


class Session(dbus.service.Object):
    active = True

    @dbus.service.method("org.chromium.SessionManagerInterface", in_signature="", out_signature="ss")
    def RetrievePrimarySession(self):
        return ("test@example.invalid", OWNER) if self.active else ("", "")

    @dbus.service.signal("org.chromium.SessionManagerInterface", signature="s")
    def SessionStateChanged(self, state):
        pass

    @dbus.service.method("org.chromium.SessionManagerInterface", in_signature="", out_signature="")
    def TestEndSession(self):
        self.active = False
        self.SessionStateChanged("stopping")


def serve(bus):
    target_name = dbus.service.BusName("org.chromium.DlcRealSvc", bus)
    chrome_name = dbus.service.BusName("org.chromium.VmApplicationsService", bus)
    session_name = dbus.service.BusName("org.chromium.SessionManager", bus)
    session = Session(session_name, "/org/chromium/SessionManager")
    target = ProxyTarget(target_name, "/org/chromium/DlcService")
    chrome = Chrome(chrome_name, "/org/chromium/VmApplicationsService")
    GLib.MainLoop().run()


def wait_for(check, timeout=15):
    until = time.monotonic() + timeout
    context = GLib.MainContext.default()
    while time.monotonic() < until:
        while context.pending():
            context.iteration(False)
        if check():
            return
        time.sleep(0.05)
    raise TimeoutError(f"Failed at line {check.__code__.co_firstlineno}")


def shell(*command, timeout=20):
    result = subprocess.run([*VSH, "--", *command], capture_output=True, text=True,
                            timeout=timeout, **USER_OPTIONS)
    if result.returncode:
        raise RuntimeError(f"Guest {command[0]} failed ({result.returncode}): {result.stderr[-300:]}")
    return result.stdout.strip()


def check_namespaces():
    anchor = Path("/run/cros-container/anchor.pid").read_text().strip()
    process = Path("/proc") / anchor
    assert (process / "root").samefile(ROOT) and not ROOT.samefile("/")
    mounts = {line.split()[4] for line in (process / "mountinfo").read_text().splitlines()}
    assert "/" in mounts and "/.old_root" not in mounts
    for name in ("mnt", "pid", "uts", "ipc", "user", "net"):
        shared = (process / "ns" / name).samefile(Path("/proc/self/ns") / name)
        assert shared == (name == "net"), name
    assert shell("cat", "/etc/debian_version").split(".")[0] == "13"
    assert shell("dpkg", "--print-architecture") == "arm64"
    assert shell("uname", "-r") == os.uname().release
    print("PASS Debian 13 arm64 root, detached old root, private mount/PID/UTS/IPC/user, shared network and kernel")


def terminal(lookup):
    master, slave = os.openpty()
    termios.tcsetwinsize(slave, (32, 95))
    with subprocess.Popen(VSH, stdin=slave, stdout=slave, stderr=slave, **USER_OPTIONS) as child:
        os.close(slave)
        data = bytearray()
        try:
            until = time.monotonic() + 20
            sent = False
            while time.monotonic() < until:
                if not select.select([master], [], [], 0.3)[0]:
                    continue
                try:
                    data.extend(os.read(master, 1024))
                except OSError:
                    break
                if not sent and b"$ " in data:
                    os.write(master, b"cd /tmp; printf 'guest-%s-%s\\n' $(id -u) $(hostname); stty size\n")
                    sent = True
                if b"guest-1000-penguin" in data and b"32 95" in data:
                    break
            assert b"guest-1000-penguin" in data and b"32 95" in data, data[-240:]
            session = lookup(child.pid)
            assert session[1] == [1] and session[3][0] > 1, session
            cwd = subprocess.check_output([*VSH, "--cwd=" + str(session[3][0]), "--", "pwd"],
                                          text=True, timeout=10, **USER_OPTIONS)
            assert cwd.strip() == "/tmp", cwd
            os.write(master, b"exit 7\n")
            assert child.wait(timeout=6) == 7
            assert not pb.get_int(lookup(child.pid), 1)
        finally:
            if child.poll() is None:
                child.kill()
            os.close(master)
    print("PASS interactive vsh with PTY, window size, login shell, new tab cwd and exit status")


def linux_files(port):
    assert port > 0
    with socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM) as client:
        client.settimeout(3)
        client.connect((1, port))
        try:
            assert not client.recv(1)
        except ConnectionResetError:
            pass
    account = pwd.getpwnam("fuse-sshfs")
    target = TEMP / "files"
    target.mkdir(exist_ok=True)
    options = f"rootmode=40000,user_id={account.pw_uid},group_id={account.pw_gid},allow_other,nosuid,nodev,noexec"
    helper = None
    with open("/dev/fuse", "r+b", buffering=0) as handle:
        descriptor = handle.fileno()
        subprocess.run(["mount", "-i", "-t", "fuse.sshfs", "-o", f"fd={descriptor},{options}",
                        "localhost:", target], check=True, pass_fds=(descriptor,))
        try:
            options = f"BatchMode=yes,follow_symlinks,cache=no,vsock=1:{port},uid=1000,gid=1001,max_read=4096,max_write=4096"
            helper = subprocess.Popen(["/usr/bin/sshfs", "-f", "localhost:", "-o", options, f"/dev/fd/{descriptor}"],
                                      user=account.pw_uid, group=account.pw_gid, extra_groups=[], cwd="/",
                                      pass_fds=(descriptor,))
            handle.close()
            shell("sh", "-ec", "printf 'from Debian' >file-bridge-test")
            sample = target / "file-bridge-test"
            subprocess.run(["sh", "-ec", 'test "$(cat "$1")" = "from Debian"; printf "from Files" >"$1"',
                            "test", sample], check=True, timeout=10)
            assert shell("cat", "file-bridge-test") == "from Files"
            assert shell("stat", "-c", "%u", "file-bridge-test") == "1000"
            sample.unlink()
            shell("test", "!", "-e", "file-bridge-test")
        finally:
            subprocess.run(["umount", "-l", target], timeout=5)
            if helper:
                try:
                    helper.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    helper.kill()
                    helper.wait()
    print("PASS Linux files via real FydeOS sshfs/FUSE, verified local client, both directions and delete")


def network(online, hardware):
    if not online and not hardware:
        print("PASS no network required for initial Linux setup")
        return
    host = Path("/etc/resolv.conf")
    if not host.is_file() or "nameserver" not in host.read_text():
        if online:
            raise RuntimeError("Missing host DNS")
        print("SKIP network: no host DNS before sign-in")
        return
    wait_for(lambda: shell("cat", "/etc/resolv.conf") == host.read_text().strip())
    if online and not hardware:
        if Path("/proc/1/comm").read_text().strip() != "bash" or not Path("/dev/vda1").is_block_device():
            raise RuntimeError("DNS transition test requires the standalone QEMU guest")
        anchor = Path("/run/cros-container/anchor.pid")
        initial_pid = anchor.read_text()
        resolver = host.resolve(strict=True)
        empty = TEMP / "offline-resolver"
        empty.touch()
        subprocess.run(["mount", "--bind", empty, resolver], check=True)
        try:
            wait_for(lambda: not shell("cat", "/etc/resolv.conf"))
        finally:
            subprocess.run(["umount", resolver], check=True)
        wait_for(lambda: shell("cat", "/etc/resolv.conf") == host.read_text().strip())
        assert anchor.read_text() == initial_pid
        print("PASS DNS loss and recovery without restarting Debian")
    assert shell("getent", "ahostsv4", "deb.debian.org")
    print("PASS Debian DNS with the current host resolver")
    endpoints = ["deb.debian.org/debian/dists/trixie/InRelease"]
    if hardware:
        endpoints.extend(["security.debian.org/debian-security/dists/trixie-security/InRelease",
                          "mirrors.tuna.tsinghua.edu.cn/debian/dists/trixie/InRelease"])
    blocked = 0
    for endpoint in endpoints:
        command = ["curl", "-fsSL", "--proto", "=https", "--max-time", "9", "--head", "--output", "/dev/null",
                   "--write-out", "%{http_code}", "https://" + endpoint]
        result = subprocess.run([*VSH, "--", *command], text=True, capture_output=True, timeout=20, **USER_OPTIONS)
        if result.returncode == 0 and result.stdout == "200":
            print("PASS Debian DNS and HTTPS against repository index", endpoint)
            if online:
                options = ["sudo", "-n", "apt-get", "-o", "Acquire::Languages=none", "-o", "Acquire::Retries=1",
                           "-o", "Acquire::https::Timeout=25", "-o", "APT::Update::Error-Mode=any"]
                shell(*options, "update", timeout=360)
                shell(*options, "install", "-y", "--no-install-recommends", "hello", timeout=150)
                assert shell("hello") == "Hello, world!"
                print("PASS signed APT indexes, online package installation and execution")
            return
        print("Debian HTTPS failure", endpoint, result.returncode, result.stderr.splitlines()[:1])
        if hardware and shutil.which("curl"):
            comparison = subprocess.run(command, text=True, capture_output=True, timeout=12, **USER_OPTIONS)
            print("FydeOS HTTPS comparison", endpoint, comparison.returncode, comparison.stdout, comparison.stderr.splitlines()[:1])
            if result.returncode == comparison.returncode == 60:
                blocked += 1
    if hardware and not online and blocked == len(endpoints):
        print("SKIP external HTTPS: both host and guest rejected repository certificates before sign-in")
        return
    raise RuntimeError("No trusted Debian repository reachable")


def graphics():
    assert shell("sh", "-ec", "test -c /dev/dri/renderD128; test -S /run/user/1000/wayland-0; wayland-info | grep -m1 'wl_compositor'")
    print("PASS Wayland compositor and render node")
    probe = Path(__file__).with_name("linux-gpu")
    if probe.exists():
        result = subprocess.run([*VSH, "--", "sh", "-ec", "cat >/tmp/gpu; chmod 700 /tmp/gpu; EGL_PLATFORM=surfaceless /tmp/gpu"],
                                input=probe.read_bytes(), capture_output=True, timeout=20, **USER_OPTIONS)
        print("Debian EGL/Vulkan using the shared graphics test binary:", result.stdout.decode(errors="replace")[:1400])
        if result.returncode:
            print("GPU status", result.returncode, result.stderr.decode(errors="replace")[-500:])
        assert not result.returncode and b"GLES pixel readback PASS 4096/4096" in result.stdout
        assert b"Vulkan buffer fill and readback PASS 4096 bytes" in result.stdout
    else:
        print("Vulkan", shell("sh", "-c", "vulkaninfo --summary 2>&1 | grep -E 'deviceName|driverName|ERROR' | head -8"))
    display = shell("xwayland-run", "sh", "-ec", "xdpyinfo | grep dimensions; glxinfo -B | grep -i renderer")
    assert "dimensions:" in display and "Adreno" in display
    print("PASS authenticated Xwayland", display)


def audio():
    print("Audio setup", shell("sh", "-c", "ls -l /run/cras/ /run/cros/.cras_socket; command -v pulseaudio || true"))
    sinks = shell("sh", "-c", "pactl list short sinks 2>&1 || true")
    print("Linux sinks", sinks[:380])
    if "fydeos" in sinks:
        shell("sh", "-ec", "head -c 38400 /dev/zero | pacat --playback --raw --rate=48000 --channels=2 --format=s16le")
        print("PASS silent PulseAudio playback via ALSA and CRAS")
    else:
        print("ALSA playback", shell("sh", "-c", "head -c 38400 /dev/zero | timeout 4 aplay -f S16_LE -c 2 -r 48000 -t raw 2>&1; echo status=$?"))
        raise RuntimeError("Missing PulseAudio playback sink")


def check(bus, cached, hardware, online, peripherals):
    signals = {}

    def receive(data, member=None):
        signals.setdefault(member, []).append(pb.decode_fields(bytes(data)))

    def signal(name, timeout=12):
        wait_for(lambda: signals.get(name), timeout)
        return signals[name].pop(0)

    def interface(name):
        wait_for(lambda: bus.name_has_owner("org.chromium." + name))
        obj = bus.get_object("org.chromium." + name, "/org/chromium/" + name)
        full = "org.chromium." + name + ("Interface" if name == "DlcService" else "")
        bus.add_signal_receiver(receive, dbus_interface=full, member_keyword="member")
        return dbus.Interface(obj, full)

    def call(method, data=b"", fds=False):
        args = [dbus.ByteArray(data)]
        if fds:
            args.append(dbus.Array([], signature="h"))
        return pb.decode_fields(bytes(method(*args, timeout=45)))

    dlc = interface("DlcService")
    concierge = interface("VmConcierge")
    cicerone = interface("VmCicerone")
    seneschal = interface("Seneschal")
    assert call(concierge.GetVmLaunchAllowed)[1] == [1]
    dlc.Install(dbus.ByteArray(pb.f_bytes(1, "test-dlc")))
    assert pb.get_str(signal("DlcStateChanged"), 2) == "test-dlc"
    dlc.Install(dbus.ByteArray(DLC))
    assert signal("DlcStateChanged")[1] == [2]
    assert len(call(dlc.GetInstalled2)[1]) == 2
    print("PASS Termina DLC and forwarding of unrelated DLC requests/signals")

    def start_vm(capture=False):
        disk = call(concierge.CreateDiskImage, DISK + pb.f_varint(3, 10 * 1024**3), True)
        assert disk[1][0] in (1, 2) and pb.get_str(disk, 2) == str(ROOT), disk
        request = pb.f_bytes(4, "termina") + pb.f_bytes(7, OWNER) + pb.f_bytes(26, USER)
        vm = call(concierge.StartVm, request + pb.f_bool(11, capture), True)
        assert vm[1] == [1] and vm[4] == [2], vm
        info = pb.decode_fields(vm[3][0])
        assert info[6] == [1] and info[3] == [1] and info[2][0] > 1
        assert signal("VmStartedSignal")[4] == [1]
        assert pb.get_str(signal("TremplinStarted"), 2) == OWNER
        fonts = pb.f_varint(1, 1) + pb.f_bytes(2, pb.f_bool(2, True)) + pb.f_varint(3, 8)
        assert pb.get_str(call(seneschal.SharePath, fonts), 2) == "/mnt/chromeos/fonts"
        assert call(cicerone.StartLxd, VM + pb.f_bytes(2, OWNER))[1] == [2]

    def start_guest(disable=False):
        setup = call(cicerone.SetUpLxdContainerUser, CONTAINER + pb.f_bytes(4, USER))
        assert setup[1] == [1] and pb.get_str(setup, 3) == USER, setup
        started = call(cicerone.StartLxdContainer, CONTAINER + pb.f_bool(7, disable))
        assert started[1] == [4], started
        assert signal("LxdContainerStarting")[4] == [1]
        ready = signal("ContainerStarted")
        assert pb.get_str(ready, 4) == USER and pb.get_str(ready, 5) == f"/home/{USER}"
        session = call(cicerone.GetGarconSessionInfo, CONTAINER)
        assert session[1] == [3] and session[3] == ready[4] and session[4] == ready[5] and session[5] == ready[7]
        running = call(cicerone.ListRunningContainers, pb.f_bytes(1, OWNER))
        container = pb.decode_fields(running[1][0])
        assert pb.get_str(pb.decode_fields(container[3][0]), 4) == "13"
        assert pb.get_str(container, 4) == pb.get_str(ready, 8)
        return pb.get_int(ready, 7)

    invalid = call(concierge.CreateDiskImage, pb.f_bytes(1, "other") + pb.f_bytes(2, "termina"), True)
    assert invalid[1] == [3] and pb.get_str(invalid, 3) and not pb.get_str(invalid, 2), invalid
    start_vm()
    if not cached:
        ROOT.mkdir()
        (ROOT / "partial").touch()
        assert call(cicerone.CreateLxdContainer, CONTAINER)[1] == [1]
        failed = signal("LxdContainerCreated")
        assert failed[4] == [4] and pb.get_str(failed, 5) and (ROOT / "partial").is_file()
        (ROOT / "partial").unlink()
        ROOT.rmdir()
        print("PASS incomplete installation retained and failure reported to Chrome")
        signals["LxdContainerDownloading"] = []
        assert call(cicerone.CreateLxdContainer, CONTAINER)[1] == [1]
        assert call(cicerone.CreateLxdContainer, CONTAINER)[1] == [1]
        created = signal("LxdContainerCreated", 250)
        assert created[4] == [1], created
        progress = [entry[4][0] for entry in signals["LxdContainerDownloading"]]
        assert progress == sorted(progress) and progress[-1] == 100
        print("PASS concurrent offline install and retry", progress)
    assert call(cicerone.CreateLxdContainer, CONTAINER)[1] == [2]
    target = VM + pb.f_bytes(2, OWNER)
    if peripherals and not hardware:
        assert os.path.exists("/dev/ttyAMA0")
        usb = "/dev/bus/usb/001/002"
        checker = Path(__file__).with_name("linux-check.py").read_text()

        def attach(path=usb, product=0x0104):
            request = target + pb.f_varint(3, 1) + pb.f_varint(4, 1) + pb.f_varint(5, 0x1d6b) + pb.f_varint(6, product)
            with open(path, "rb+", buffering=0) as device:
                if path == usb:
                    fcntl.ioctl(device, 0x4004551e, struct.pack("=I", 1))  # USBDEVFS_DROP_PRIVILEGES
                return pb.decode_fields(bytes(concierge.AttachUsbDevice(dbus.ByteArray(request), dbus.types.UnixFd(device))))

        assert attach("/dev/null")[1] == [0] and attach(product=123)[1] == [0]
        attached = attach()
        assert attached[1] == [1], attached
        guest_port = pb.get_int(attached, 2)
        assert guest_port and attach() == attached
        grant = CONTAINER + pb.f_varint(4, guest_port)
        revoke = target + pb.f_varint(3, guest_port)
        start_guest()
        print(shell("python3", "-IB", "-c", checker, "--mic", "off"))
        shell("test", "!", "-e", usb)
        assert call(cicerone.AttachUsbToContainer, grant + pb.f_bytes(2, "other"))[1] == [2]
        shell("test", "!", "-e", usb)
        assert call(cicerone.AttachUsbToContainer, grant)[1] == [1]
        assert shell("python3", "-c", f"print(open('{usb}', 'rb+', buffering=0).read(18).hex())")[16:24] == "6b1d0401"
        shell("test", "!", "-e", "/dev/bus/usb/001/001")
        assert '1d6b:0104' in shell('lsusb', '-s', '001:002')
        assert shell("python3", "-c", r'''
import ctypes as c
lib = c.CDLL('libusb-1.0.so.0')
lib.libusb_open_device_with_vid_pid.restype = c.c_void_p
assert lib.libusb_init(None) == 0
handle = c.c_void_p(lib.libusb_open_device_with_vid_pid(None, 0x1d6b, 0x104))
assert handle, 'libusb could not find or open device'
data = c.create_string_buffer(18)
assert lib.libusb_control_transfer(handle, 0x80, 6, 0x100, 0, data, 18, 2000) == 18
assert lib.libusb_claim_interface(handle, 0) == 0
assert lib.libusb_release_interface(handle, 0) == 0
lib.libusb_close(handle)
lib.libusb_exit(None)
print(data.raw[8:12].hex())
''') == '6b1d0401'
        print("PASS Debian libusb enumeration, GET_DESCRIPTOR transfer and claim/release")
        keep_open = r'''
import errno, fcntl, os, select, struct, sys

usb = sys.argv[1]
fd = os.open(usb, os.O_RDWR)
assert not struct.unpack('=I', fcntl.ioctl(fd, 0x8004551a, bytes(4)))[0] & 0x20
claim = 0x8004550f  # USBDEVFS_CLAIMINTERFACE
fcntl.ioctl(fd, claim, struct.pack('=I', 0))
try:
    fcntl.ioctl(fd, claim, struct.pack('=I', 1))
except OSError as exc:
    assert exc.errno == errno.EACCES, exc
else:
    raise AssertionError('interface restriction lost')
print('ready', flush=True)
assert sys.stdin.readline() == 'revoked\n'
poll = select.poll()
poll.register(fd, select.POLLHUP | select.POLLERR)
assert poll.poll(0) and not os.path.exists(usb)
try:
    os.pread(fd, 18, 0)
except OSError as exc:
    assert exc.errno == errno.ENODEV, exc
else:
    raise AssertionError('old USB descriptor still usable')
os.close(fd)
'''
        with open(usb, "rb+", buffering=0) as host_usb, subprocess.Popen(
                [*VSH, "--", "python3", "-c", keep_open, usb],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, **USER_OPTIONS) as client:
            try:
                ready, _, _ = select.select([client.stdout], [], [], 10)
                assert ready and client.stdout.readline().strip() == "ready"
                assert call(cicerone.DetachUsbFromContainer, revoke)[1] == [1]
                assert client.communicate("revoked\n", timeout=10)[0] == "" and client.returncode == 0
                assert os.pread(host_usb.fileno(), 18, 0)[8:12] == bytes.fromhex("6b1d0401")
            finally:
                if client.poll() is None:
                    client.kill()
        shell("test", "!", "-e", usb)
        assert call(cicerone.AttachUsbToContainer, grant + pb.f_bytes(2, "other"))[1] == [2]
        shell("test", "!", "-e", usb)
        assert call(cicerone.AttachUsbToContainer, grant)[1] == [1]
        shell("test", "-c", usb)
        assert pb.decode_fields(call(concierge.ListUsbDevices, target)[2][0]) == {1: [guest_port], 2: [0x1d6b], 3: [0x0104]}
        with subprocess.Popen([*VSH, "--", "python3", "-IBu", "-c", checker, "--usb", usb, "--revoke"],
                              stdout=subprocess.PIPE, text=True, **USER_OPTIONS) as watcher:
            try:
                assert select.select([watcher.stdout], [], [], 15)[0]
                assert watcher.stdout.readline().startswith("PASS opened shared USB")
                assert call(concierge.DetachUsbDevice, target + pb.f_varint(3, guest_port))[1] == [1]
                stdout, _ = watcher.communicate(timeout=15)
                assert watcher.returncode == 0 and "PASS old handle returned ENODEV" in stdout, stdout
                print(stdout.strip())
            finally:
                if watcher.poll() is None:
                    watcher.kill()
        assert call(cicerone.AttachUsbToContainer, grant)[1] == [3]
        shell("test", "!", "-e", usb)
        assert attach() == attached
        shell("test", "!", "-e", usb)
        assert call(cicerone.AttachUsbToContainer, grant)[1] == [1]
        shell("test", "-c", usb)
        assert call(cicerone.StopLxdContainer, CONTAINER)[1] == [1]
        assert not os.path.ismount("/run/cros-container/usb")
        start_guest()
        shell("test", "!", "-e", usb)
        assert call(cicerone.AttachUsbToContainer, grant)[1] == [1]
        shell("test", "-c", usb)
        print("PASS VM-only USB hidden, container grant, restart and reattach to the original port")
        Path("/sys/kernel/config/usb_gadget/test/UDC").write_text("\n")
        wait_for(lambda: not call(concierge.ListUsbDevices, target).get(2))
        shell("test", "!", "-e", usb)
        print("PASS USB fd identity, interface mask, open handle revocation, host fd, and hotplug")
    if peripherals:
        if hardware:
            start_guest()
        for allow, disable in [(False, False), (True, True), (True, False), (False, False)]:
            if allow or disable or not os.path.exists("/run/cros-container/anchor.pid"):
                start_vm(allow)
                start_guest(disable)
            audio()
            sources = shell("pactl", "list", "short", "sources")
            assert ("fydeos_mic" in sources) == (allow and not disable), sources
            for action in (0, 1):
                update = pb.f_bytes(1, "MICROPHONE") + pb.f_varint(2, action)
                result = call(cicerone.UpdateContainerDevices, CONTAINER + pb.f_bytes(4, update))
                assert result[1] == [1]
                assert pb.get_int(pb.decode_fields(result[3][0]), 2) == (0 if (action == 0) == (allow and not disable) else 2)
            if allow and not disable:
                assert shell("pactl", "get-default-source") == "fydeos_mic"
                if not hardware:
                    assert call(cicerone.StopLxdContainer, CONTAINER)[1] == [1]
                    start_guest(disable=True)
                    assert "fydeos_mic" not in shell("pactl", "list", "short", "sources")
                    assert call(cicerone.StopLxdContainer, CONTAINER)[1] == [1]
                    start_guest()
                    assert shell("pactl", "get-default-source") == "fydeos_mic"
                    print("PASS VM microphone permission survives guest restarts, container veto takes precedence")
                capture = ("timeout 20 parec --device=fydeos_mic --raw --format=s16le "
                           "--rate=48000 --channels=2 --latency-msec=100 | ")
                if hardware:
                    # Only the counts leave the guest. No PCM file, even on failure.
                    stats = shell("sh", "-c", capture + "python3 -c 'import array,sys; "
                                  "a=array.array(\"h\",sys.stdin.buffer.read(384000)); "
                                  "print(len(a)//2,len(set(a[::2])),len(set(a[1::2])),"
                                  "sum(x!=y for x,y in zip(a[::2],a[1::2])))'", timeout=30)
                    print("CRAS frames, distinct L/R levels, unequal frames:", stats)
                    frames, left, right, different = map(int, stats.split())
                    assert frames == 96000 and min(left, right, different) > 1
                else:
                    count = shell("sh", "-c", capture + "head -c 38400 | wc -c", timeout=30)
                    print("CRAS fallback input bytes:", count)
                    assert count == "38400", count
            assert call(concierge.StopVm, target)[1] == [1]
            assert signal("VmStoppedSignal")[3] == [1]
            assert not os.path.ismount("/run/cros-container/usb")
        print("PASS", "hardware" if hardware else "USB and",
              "microphone opt-in, container veto, PulseAudio capture, revoke and cleanup")
        print("LINUX_BRIDGE_PASS")
        return
    port = start_guest()
    check_namespaces()
    assert shell("id", "-un") == USER
    assert shell("sudo", "-n", "id", "-u") == "0"
    assert shell("cat", "/proc/self/uid_map").split()[:2] == ["0", "3000000"]
    assert shell("hostname") == "penguin"
    assert shell("pwd") == f"/home/{USER}"
    shell("sh", "-ec", "test -d /mnt/chromeos/fonts; test ! -w /mnt/chromeos/fonts")
    shell("sh", "-ec", "test ! -e /dev/input; test ! -e /dev/sda; test ! -e /.old_root/etc; test ! -d /mnt/chromeos/MyFiles; test -S /run/dbus/system_bus_socket; test -S /run/user/1000/bus; dbus-send --session --print-reply --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ListNames >/dev/null")
    print("PASS mapped root, UID 1000, private devices, UTS and D-Bus")
    terminal(lambda pid: call(cicerone.GetVshSession, CONTAINER + pb.f_varint(4, pid)))
    assert call(cicerone.AddFileWatch, CONTAINER + pb.f_bytes(4, "../etc"))[1] == [1]
    assert call(cicerone.AddFileWatch, CONTAINER)[1] == [2]
    linux_files(port)
    assert pb.get_str(signal("FileWatchTriggered"), 3) == OWNER
    assert call(cicerone.RemoveFileWatch, CONTAINER)[1] == [2]
    print("PASS Linux files change notifications and removal")
    wait_for(lambda: (TEMP / "apps").is_file() and APP in (TEMP / "apps").read_text())
    icons = call(cicerone.GetContainerAppIcon, PAIR + pb.f_bytes(3, APP) + pb.f_bytes(6, OWNER))
    assert pb.decode_fields(icons[1][0])[2][0].startswith(b"\x89PNG")
    print("PASS launcher received Mousepad and returned PNG icon")
    package = "/tmp/t733-install-check.deb"
    request = CONTAINER + pb.f_bytes(4, package) + pb.f_bytes(6, "local-test")
    shell("touch", package)
    assert not pb.get_int(call(cicerone.GetLinuxPackageInfo, request), 1)
    assert not pb.get_int(call(cicerone.InstallLinuxPackage, request), 1)
    assert signal("InstallLinuxPackageProgress", 45)[4] == [1]
    shell("bash", "-ec", """
        mkdir -p /tmp/testpkg/{DEBIAN,usr/share/applications}
        printf '%s\n' 'Package: t733-install-check' 'Version: 1' 'Architecture: all' 'Description: Offline test' \
            'Maintainer: Test <test@example.invalid>' >/tmp/testpkg/DEBIAN/control
        printf '%s\n' '[Desktop Entry]' 'Type=Application' 'Name=T733 Test' 'Exec=/usr/bin/true' \
            >/tmp/testpkg/usr/share/applications/t733-deb.desktop
        dpkg-deb --root-owner-group -b /tmp/testpkg /tmp/t733-install-check.deb
    """)
    response = call(cicerone.GetLinuxPackageInfo, request)
    assert pb.get_str(response, 3) == "t733-install-check;1;all;local", response
    assert pb.get_int(response, 7) == int(shell("stat", "-c", "%s", package))
    assert not pb.get_int(call(cicerone.InstallLinuxPackage, request), 1)
    assert call(cicerone.InstallLinuxPackage, request)[1] == [2]
    progress = signal("InstallLinuxPackageProgress", 65)
    assert progress[4] == [0] and pb.get_str(progress, 7) == "local-test", progress
    wait_for(lambda: "t733-deb" in (TEMP / "apps").read_text())
    assert shell("dpkg-query", "-W", "t733-install-check").split() == ["t733-install-check", "1"]
    print("PASS local .deb inspection, failed install, retry, concurrency and launcher refresh")
    if hardware:
        graphics()
        audio()
        launch = call(cicerone.LaunchContainerApplication, PAIR + pb.f_bytes(3, APP) + pb.f_bytes(4, OWNER))
        assert launch[1] == [1], launch
        time.sleep(3)
        assert shell("sh", "-ec", "grep -lsx mousepad /proc/[0-9]*/comm | head -1")
        print("PASS actual GTK application running via LaunchContainerApplication")
    path = Path(f"/home/user/{OWNER}/MyFiles/Demo")
    path.mkdir(parents=True)
    (path / "readme").write_text("shared")
    os.chown(path, 1000, 1000)
    os.chown(path / "readme", 1000, 1000)
    request = pb.f_varint(1, 1) + pb.f_varint(3, 5) + pb.f_bytes(4, OWNER)
    assert not pb.get_int(call(seneschal.SharePath, request + pb.f_bytes(2, pb.f_bytes(1, "../Other"))), 1)
    share = call(seneschal.SharePath, request + pb.f_bytes(2, pb.f_bytes(1, "Demo") + pb.f_bool(2, True)))
    guest_path = pb.get_str(share, 2)
    assert guest_path == "/mnt/chromeos/MyFiles/Demo", share
    assert shell("cat", guest_path + "/readme") == "shared"
    shell("touch", guest_path + "/result")
    assert (path / "result").exists()
    assert call(seneschal.UnsharePath, pb.f_varint(1, 1) + pb.f_bytes(2, "MyFiles/Demo"))[1] == [1]
    shell("test", "!", "-e", guest_path + "/readme")
    readonly = call(seneschal.SharePath, request + pb.f_bytes(2, pb.f_bytes(1, "Demo")))
    assert pb.get_str(readonly, 2) == guest_path
    shell("test", "!", "-w", guest_path + "/readme")
    assert call(seneschal.UnsharePath, pb.f_varint(1, 1) + pb.f_bytes(2, "MyFiles/Demo"))[1] == [1]
    print("PASS explicit MyFiles share, bidirectional access, read-only and unshare")
    network(online, hardware)
    disk_info = call(concierge.ListVmDisks, pb.f_bytes(1, OWNER))
    image = pb.decode_fields(disk_info[2][0])
    assert image[8][0] > 0 and 800 * 1024**2 < image[3][0] < 2000 * 1024**2
    shell("touch", "persistent-test")
    assert call(concierge.StopVm, VM + pb.f_bytes(2, OWNER))[1] == [1]
    assert signal("VmStoppedSignal")[3] == [1]
    assert not call(cicerone.ListRunningContainers, pb.f_bytes(1, OWNER))
    start_vm()
    assert call(seneschal.SharePath, request + pb.f_bytes(2, pb.f_bytes(1, "Demo")))[1] == [1]
    assert call(cicerone.CreateLxdContainer, CONTAINER)[1] == [2]
    linux_files(start_guest())
    check_namespaces()
    shell("test", "-f", "persistent-test")
    assert shell("cat", guest_path + "/readme") == "shared"
    shell("test", "!", "-w", guest_path + "/readme")
    print("PASS pre-start share and read-only system fonts")
    session = bus.get_object("org.chromium.SessionManager", "/org/chromium/SessionManager")
    dbus.Interface(session, "org.chromium.SessionManagerInterface").TestEndSession()
    wait_for(lambda: not Path("/run/cros-container/anchor.pid").exists())
    assert not call(concierge.ListVms, pb.f_bytes(1, OWNER)).get(3)
    assert call(cicerone.StartLxdContainer, CONTAINER)[1] == [3]
    assert call(concierge.DestroyDiskImage, DISK)[1] == [3] and ROOT.is_dir()
    assert call(cicerone.DeleteLxdContainer, CONTAINER)[1] == [3] and ROOT.is_dir()
    print("PASS session shutdown, stale launch and removal requests rejected")
    assert not (Path("/run/cros-container/terminal/shell").exists() or os.path.ismount("/run/cros-container/shared"))
    print("PASS stop, restart, data persistence and clean shutdown")
    print("LINUX_BRIDGE_PASS")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--serve", action="store_true")
    parser.add_argument("--cached", action="store_true")
    parser.add_argument("--hardware", action="store_true")
    parser.add_argument("--online", action="store_true")
    parser.add_argument("--peripherals", action="store_true")
    args = parser.parse_args()
    if args.hardware and args.peripherals and not (
            Path("/run/t733-lab/probe.sh").is_file() and "t733.probe=1" in Path("/proc/cmdline").read_text().split()):
        parser.error("microphone hardware test requires the temporary sign-in probe")
    if (os.environ.get("DBUS_SYSTEM_BUS_ADDRESS") != "unix:path=/run/test-linux/bus"
            or not (TEMP / "isolated").is_file() or not os.path.ismount("/home")
            or not os.path.ismount("/mnt/stateful_partition")):
        sys.exit("Run only in an isolated test mount namespace with a private D-Bus")
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    if args.serve:
        serve(bus)
    else:
        check(bus, args.cached, args.hardware, args.online, args.peripherals)


if __name__ == "__main__":
    main()
