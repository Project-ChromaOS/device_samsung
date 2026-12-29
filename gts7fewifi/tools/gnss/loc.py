#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-only
"""Standalone SM-T733 QMI LOC position-report diagnostic. No coordinates in output."""

import argparse
from contextlib import ExitStack
import fcntl
import math
import os
import select
import signal
import socket
import struct
import subprocess
import sys
import time


QRTR = 42
CTRL = 0xfffffffe
NEW_SERVER, DEL_SERVER, NEW_LOOKUP = 4, 5, 10
DMS, LOC = 2, 16
GET_OPERATING_MODE, SET_OPERATING_MODE = 0x2d, 0x2e
EVENTS, START, STOP, POSITION = 0x21, 0x22, 0x23, 0x24
INJECT_UTC = 0x38
SET_LOCK, GET_LOCK = 0x3a, 0x3b
SET_MODE, GET_MODE = 0x4a, 0x4b
SESSION = 1
POSITION_EVENT = 1
TIMEOUT = 2
SERVICE = struct.Struct('<5I')
HEADER = struct.Struct('<BHHH')
TLV = struct.Struct('<BH')
FIX = struct.Struct('<4sQddf')  # T73G, UTC milliseconds, degrees, circular uncertainty in meters
GPS_UID = 655360 + 1021  # ARC's OCI UID map, Android AID_GPS


class ProtocolError(Exception):
    pass


class ClientGone(Exception):
    pass


def tlv(tag, value):
    return TLV.pack(tag, len(value)) + value


def num(tag, value, width=4):
    return tlv(tag, value.to_bytes(width, 'little'))


def fields(raw):
    result = {}
    off = 0
    while off < len(raw):
        if len(raw) - off < TLV.size:
            raise ProtocolError('incomplete TLV header')
        tag, size = TLV.unpack_from(raw, off)
        off += TLV.size
        if size > len(raw) - off or tag in result:
            raise ProtocolError('invalid TLV')
        result[tag] = raw[off:off + size]
        off += size
    return result


def get(msg, tag, fmt):
    value = msg.get(tag)
    if value is None or len(value) != struct.calcsize(fmt):
        raise ProtocolError(f'missing or invalid field {tag:#x}')
    return struct.unpack(fmt, value)[0]


def satellite_fix(msg):
    """Accept a completed satellite fix with measured uncertainty and UTC."""
    if get(msg, 1, '<I') or get(msg, 2, '<B') != SESSION:
        return None
    technology = get(msg, 0x23, '<I')
    if not technology & 1:
        return None
    lat, lon = get(msg, 0x10, '<d'), get(msg, 0x11, '<d')
    accuracy = get(msg, 0x12, '<f')
    utc = get(msg, 0x25, '<Q')
    if not (-90 <= lat <= 90 and -180 <= lon <= 180 and
            math.isfinite(accuracy) and 0 < accuracy and
            1577836800000 <= utc <= 4102444800000):
        raise ProtocolError('invalid satellite fix')
    return lat, lon, accuracy, utc


class Transport:
    def __init__(self, client=None):
        self.sock = socket.socket(QRTR, socket.SOCK_DGRAM | socket.SOCK_NONBLOCK)
        self.local, _ = self.sock.getsockname()
        self.client = client
        self.peers = {}
        self.txn = 0
        self.stash = []

    def close(self):
        self.sock.close()

    def receive(self, end):
        while time.monotonic() < end:
            sources = [self.sock]
            if self.client is not None:
                sources.append(self.client)
            ready = select.select(sources, [], [], max(0, end - time.monotonic()))[0]
            if self.client in ready:
                # The client may only read after connecting. Data or EOF ends the session.
                raise ClientGone
            if not ready:
                break
            data, ancillary, flags, addr = self.sock.recvmsg(4096)
            if not flags & socket.MSG_TRUNC and not ancillary:
                return data, addr
        raise TimeoutError('QRTR response deadline')

    def find(self):
        for service in (DMS, LOC):
            self.sock.sendto(SERVICE.pack(NEW_LOOKUP, service, 0, 0, 0), (self.local, CTRL))
        nodes = {}
        end = time.monotonic() + 60
        while True:
            data, addr = self.receive(end)
            if addr != (self.local, CTRL) or len(data) != SERVICE.size:
                continue
            cmd, service, _, node, port = SERVICE.unpack(data)
            if node == self.local or service not in (DMS, LOC) or not 0 < port < CTRL:
                continue
            found = nodes.setdefault(node, {})
            if cmd == DEL_SERVER and found.get(service) == port:
                del found[service]
            if cmd == NEW_SERVER:
                found[service] = port
            if DMS in found and LOC in found:
                self.peers = {key: (node, value) for key, value in found.items()}
                return

    def message(self, end, peer):
        while True:
            data, src = self.receive(end)
            if src == (self.local, CTRL) and len(data) == SERVICE.size:
                cmd, service, _, node, port = SERVICE.unpack(data)
                if cmd == DEL_SERVER and self.peers.get(service) == (node, port):
                    raise OSError('GNSS firmware service disappeared')
            if src != peer or len(data) < HEADER.size:
                continue
            kind, txn, msg, length = HEADER.unpack_from(data)
            if length == len(data) - HEADER.size:
                yield kind, txn, msg, data[HEADER.size:]

    def request(self, service, msg, payload=b'', indication=False):
        self.txn = self.txn % 65535 + 1
        peer = self.peers[service]
        self.sock.sendto(HEADER.pack(0, self.txn, msg, len(payload)) + payload, peer)
        reply = event = None
        for kind, txn, mid, raw in self.message(time.monotonic() + TIMEOUT, peer):
            if indication and event is None and kind == 4 and mid == msg:
                event = fields(raw)
            elif kind == 2 and txn == self.txn and mid == msg:
                reply = fields(raw)
                if get(reply, 2, '<I') & 0xffff:
                    raise ProtocolError(f'QMI {msg:#x} rejected')
            elif kind == 4 and mid == POSITION and service == LOC and len(self.stash) < 4:
                self.stash.append(raw)
            if reply is not None and (not indication or event is not None):
                if indication and get(event, 1, '<I') != 0:
                    raise ProtocolError(f'LOC {msg:#x} rejected')
                return event if indication else reply

    def positions(self, seconds):
        yield from self.stash
        self.stash.clear()
        try:
            for kind, _, msg, raw in self.message(time.monotonic() + seconds, self.peers[LOC]):
                if kind == 4 and msg == POSITION:
                    yield raw
        except TimeoutError:
            return


def restore(call, *args, **kwargs):
    try:
        call(*args, **kwargs)
    except (OSError, ProtocolError) as exc:
        print(f'GNSS cleanup failed: {exc}', file=sys.stderr)
        raise


def receiver_lock():
    fd = os.open('/run/lock/t733-gnss-reader', os.O_RDWR | os.O_CREAT | os.O_CLOEXEC |
                 os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        raise
    return fd


def session(transport, cleanup):
    transport.find()
    request = transport.request
    state = get(request(DMS, GET_OPERATING_MODE), 1, '<B')
    if state == 5:
        request(DMS, SET_OPERATING_MODE, num(1, 0, 1))
        for _ in range(10):
            state = get(request(DMS, GET_OPERATING_MODE), 1, '<B')
            if state == 0:
                break
            time.sleep(0.1)
    if state != 0:
        raise ProtocolError('GNSS firmware is not ready')

    def config(msg, payload=b''):
        return request(LOC, msg, payload, indication=True)

    lock = get(config(GET_LOCK), 0x12, '<Q')
    if lock & ~3:
        raise ProtocolError('unknown LOC lock bits')
    mode = get(config(GET_MODE), 0x10, '<I')
    if lock & 1:
        cleanup.callback(restore, config, SET_LOCK, num(1, lock + 1))
        config(SET_LOCK, num(1, (lock & 2) + 1))
    request(LOC, EVENTS, num(1, POSITION_EVENT, 8) + tlv(0x10, b'T733') + num(0x11, 1))
    utc = time.time_ns() // 1000000
    if utc >= 1577836800000:
        try:
            config(INJECT_UTC, num(1, utc, 8) + num(2, 60000))
        except (TimeoutError, ProtocolError):
            pass
    if mode != 4:
        cleanup.callback(restore, config, SET_MODE, num(1, mode))
        config(SET_MODE, num(1, 4))
    # Match the periodic, low-power settings already used by the NMEA driver.
    cleanup.callback(restore, request, LOC, STOP, num(1, SESSION, 1))
    request(LOC, START, num(1, SESSION, 1) +
            b''.join(num(tag, val) for tag, val in zip(range(0x10, 0x14), (1, 1, 1, 1000))))


def position_mode():
    try:
        with open('/run/t733-gnss/mode', encoding='ascii') as f:
            return f.readline() == 'position\n' and not os.path.exists('/dev/gnss0')
    except FileNotFoundError:
        return False


def stop_observing(transport):
    transport.client = None
    transport.stash.clear()


def start_position(client=None):
    """Request position reports before the job starts its single MPSS boot."""
    if position_mode():
        return
    if os.path.exists('/run/t733-mpss-started') or os.path.exists('/dev/gnss0'):
        raise ProtocolError('MPSS already used this boot; reboot before changing receiver mode')
    # The FydeOS job can start without variables supplied on initctl's
    # command line. Use a private directory in /run under the reader lock.
    marker = '/run/t733-position-request'
    os.mkdir(marker, 0o700)
    try:
        subprocess.run(['/sbin/initctl', 'start', 't733-gnss'],
                       check=True, timeout=10, stdout=subprocess.DEVNULL)
        end = time.monotonic() + 10
        while not position_mode():
            if time.monotonic() >= end:
                raise TimeoutError('GNSS position service did not start')
            time.sleep(0.1)
    finally:
        os.rmdir(marker)
    if client is not None and select.select([client], [], [], 0)[0]:
        raise ClientGone


def relay(client):
    """One reader for the whole receiver; never queue fixes for a slow client."""
    with ExitStack() as cleanup:
        cleanup.callback(os.close, receiver_lock())
        if select.select([client], [], [], 0)[0]:
            raise ClientGone
        if not position_mode():
            # A manual NMEA session owns the receiver. After shutdown or a
            # failed boot, don't let Android's reconnect loop restart MPSS.
            if os.path.exists('/run/t733-mpss-started') or os.path.exists('/dev/gnss0'):
                return
            # Keep MPSS up until host shutdown. Close each LOC session on its
            # own; cycling the remote firmware can crash the audio DSP.
            start_position(client)
        transport = Transport(client)
        cleanup.callback(transport.close)
        try:
            with ExitStack() as rollback:
                try:
                    session(transport, rollback)
                    while True:
                        for raw in transport.positions(30):
                            try:
                                fix = satellite_fix(fields(raw))
                            except ProtocolError:
                                continue
                            if fix is not None:
                                lat, lon, accuracy, utc = fix
                                client.sendall(FIX.pack(b'T73G', utc, lat, lon, accuracy))
                finally:
                    # Cleanup requests must reach the DSP even after EOF.
                    stop_observing(transport)
        except ClientGone:
            pass


def serve(directory='/run/t733-location'):
    # /run is transient. Keep the directory on the host and bind it into ARC
    # as read-only; Android can connect but cannot replace the socket.
    os.makedirs(directory, mode=0o755, exist_ok=True)
    st = os.stat(directory, follow_symlinks=False)
    if st.st_uid or st.st_mode & 0o022 or os.path.islink(directory):
        raise OSError('GNSS socket directory must belong to root')
    listener = directory + '/arc.sock'
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as sock:
        try:
            os.unlink(listener)
        except FileNotFoundError:
            pass
        # Restrictive until ownership and permissions are final.
        os.umask(0o077)
        sock.bind(listener)
        try:
            sock.listen(2)
            os.chown(listener, GPS_UID, 0)
            os.chmod(listener, 0o600)
            while True:
                client, _ = sock.accept()
                with client:
                    client.setblocking(False)
                    credentials = client.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
                    _, uid, _ = struct.unpack('=3i', credentials)
                    if uid != GPS_UID:
                        continue
                    try:
                        relay(client)
                    except (ClientGone, BrokenPipeError, ConnectionResetError, BlockingIOError):
                        pass
                    except (OSError, ProtocolError, subprocess.SubprocessError) as exc:
                        print(f'GNSS relay stopped: {exc}', file=sys.stderr, flush=True)
        finally:
            os.unlink(listener)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--seconds', type=int, default=120)
    parser.add_argument('--serve', action='store_true', help='run the on-demand ARC position relay')
    parser.add_argument('--start', action='store_true', help='start the receiver for this diagnostic')
    args = parser.parse_args()
    if not 1 <= args.seconds <= 600:
        parser.error('use a duration from 1 to 600 seconds')
    if os.geteuid() or not os.path.isfile('/proc/device-tree/compatible'):
        parser.error('requires root on an SM-T733 host')
    with open('/proc/device-tree/compatible', 'rb') as f:
        if b'samsung,gts7fewifi' not in f.read().split(b'\0'):
            parser.error('requires root on an SM-T733 host')
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    if args.serve:
        try:
            serve()
        except KeyboardInterrupt:
            return 0
        return 1
    if not args.start and not position_mode():
        parser.error('use --start on a fresh boot without NMEA')
    reports = invalid = 0
    fix = False
    try:
        with ExitStack() as cleanup:
            cleanup.callback(os.close, receiver_lock())
            if args.start:
                start_position()
            transport = Transport()
            cleanup.callback(transport.close)
            session(transport, cleanup)
            for raw in transport.positions(args.seconds):
                try:
                    fix = satellite_fix(fields(raw)) is not None
                    reports += 1
                except ProtocolError:
                    invalid += 1
                if fix:
                    break
    except (OSError, ProtocolError, subprocess.SubprocessError) as exc:
        print(f'GNSS session failed: {exc}', file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    print(f'LOC reports={reports} invalid={invalid} satellite_fix={fix}')
    return 0 if fix else 2 if reports else 3


if __name__ == '__main__':
    raise SystemExit(main())
