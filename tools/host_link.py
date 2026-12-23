#!/usr/bin/env python3
"""A host for the dongle protocol (docs/FACTS.md §9): our gateway on the LaunchPad's UART (a tty), or a stock
dongle through its USB HID interface (a /dev/hidraw device).

    uv run python tools/host_link.py [PORT] [--seconds N] [--pair N] [--log FILE.jsonl]
    uv run python tools/host_link.py PORT --ota MAC SLOT_A.img SLOT_B.img [--pair N] [--seconds N]

PORT: auto-detected by USB VID:PID (`0451:bef3` TI LaunchPad UART or `1a86:e024` Wyze USB dongle `/dev/hidrawN`), an
explicit `/dev/ttyACM*` / `/dev/hidraw*` / pty path, or `'dongle'` / `'launchpad'`. Does the stock handshake and a
time sync, prints the sensor list, then every packet the gateway sends, as it comes, for --seconds. --pair N: scanning
on for up to N seconds, pairing the first sensor that shows up as wyzesense2mqtt does (R1 with its token, scanning off,
verify).
--log: every byte both ways, as {ts_ms, dir, proto_hex} lines (the ground_truth/host/ format).
--ota: an OTA update for our sensor MAC (docs/design/ota.md) through our gateway: turns GW_FLAG_OTA on, offers the two
builds (tools/slot_image.py images, linked for slot A and slot B), serves the blocks the sensor asks for, prints its
result, for up to --seconds (default 360, extended while blocks advance). The sensor must be paired already (a 3 s
press; or --pair N first), and takes the update within 5 minutes of a short press of its button: press it once this
says so.
As a library: HostLink(port).handshake(), .call(cmd, payload), .packets(seconds).
"""

import os
import pathlib
import select
import struct
import sys
import termios
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'reference'))
sys.path.insert(0, str(ROOT / 'tools'))
import slot_image  # noqa: E402
import usb_dev  # noqa: E402
from wyzesense_ref import app, host, nvows  # noqa: E402

OTA_CAP_RELOC = 0x01
OTA_CAP_DELTA = 0x02
OTA_CAPS_DEFAULT = OTA_CAP_RELOC | OTA_CAP_DELTA
OTA_RELOC_BASE = 0x80000000
OTA_DELTA_BASE = 0xC0000000
OTA_DELTA_TAG_MASK = 0xC0000000
OTA_DELTA_CRC_MASK = 0x3FFF
OTA_DELTA_MODE_RAW = 0x00
OTA_DELTA_MODE_RELOC_SPARSE = 0x01
OTA_DELTA_MODE_PATCH = 0x02
OTA_DELTA_MODE_END = 0xFF


def compute_reloc_bitmaps(pair):
    """Per-page 128-byte (1,024-bit) word-relocation bitmaps derived from `[slot_a, slot_b]` (#183)."""
    pages = (max(len(pair[0]), len(pair[1])) + 0xFFF) // 0x1000
    out = [bytearray(128) for _ in range(pages)]
    delta = slot_image.SLOT_BASES[1] - slot_image.SLOT_BASES[0]
    for pg in range(1, pages):
        st = pg * 0x1000
        pa, pb = pair[0][st : st + 0x1000], pair[1][st : st + 0x1000]
        for w in range(min(len(pa), len(pb)) // 4):
            wa = int.from_bytes(pa[w * 4 : w * 4 + 4], 'little')
            wb = int.from_bytes(pb[w * 4 : w * 4 + 4], 'little')
            if wb == ((wa + delta) & 0xFFFFFFFF):
                out[pg][w >> 3] |= 1 << (w & 7)
    return [bytes(b) for b in out]


def pack_sparse_bmap(bmap):
    """Two-level sparse bitmap: `16 B` L1 byte-presence mask + `K` non-zero L2 bytes (`16..144 B`)."""
    l1 = bytearray(16)
    l2 = bytearray()
    for idx, b in enumerate(bmap):
        if b:
            l1[idx >> 3] |= 1 << (idx & 7)
            l2.append(b)
    return bytes(l1) + bytes(l2)


def _shift_page_words(src, bmap, add_delta):
    out = bytearray(src)
    for w in range(len(out) // 4):
        if bmap[w >> 3] & (1 << (w & 7)):
            v = (int.from_bytes(out[w * 4 : w * 4 + 4], 'little') + add_delta) & 0xFFFFFFFF
            out[w * 4 : w * 4 + 4] = v.to_bytes(4, 'little')
    return bytes(out)


def _flush_literals(ops, data):
    for pos in range(0, len(data), 128):
        chunk = data[pos : pos + 128]
        ops.append(len(chunk) - 1)
        ops.extend(chunk)


def _encode_patch_ops(pre_page, active_base):
    # Restrict COPY_ACTIVE sources strictly to `[0x100 .. limit)` so live-mutated `slot_header_t` words are never read.
    limit = min(len(active_base), slot_image.SLOT_SIZE)
    buckets = {}
    if limit >= slot_image.OFFSET + 4:
        for pos in range(slot_image.OFFSET, limit - 3):
            key = active_base[pos : pos + 4]
            lst = buckets.get(key)
            if lst is None:
                buckets[key] = [pos]
            elif len(lst) < 64:
                lst.append(pos)

    ops = bytearray()
    lit_start = 0
    cur = 0
    plen = len(pre_page)
    while cur + 4 <= plen and buckets:
        max_copy = min(131, plen - cur)
        cands = buckets.get(pre_page[cur : cur + 4])
        best_src = 0
        best_len = 0
        if cands:
            for src in cands:
                cap = min(max_copy, limit - src)
                if cap <= best_len or active_base[src + best_len] != pre_page[cur + best_len]:
                    continue
                m = 4
                while m < cap and active_base[src + m] == pre_page[cur + m]:
                    m += 1
                if m > best_len:
                    best_len = m
                    best_src = src
                    if best_len == max_copy:
                        break
        min_useful = 4 if cur == lit_start else 5
        if best_len >= min_useful:
            _flush_literals(ops, pre_page[lit_start:cur])
            ops.append(0x80 | (best_len - 4))
            ops.extend(best_src.to_bytes(2, 'little'))
            cur += best_len
            lit_start = cur
        else:
            cur += 1
    _flush_literals(ops, pre_page[lit_start:])
    return bytes(ops)


def encode_delta_stream(target_builds, reloc_bmaps, target_slot, active_base=None):
    """Encode whole-image `OTA_CAP_DELTA` stream (`p = 1..pages`, terminated by `0xFF`), matching Rust `ows-host`."""
    target_img = target_builds[target_slot]
    pages = (len(target_img) + 0xFFF) // 0x1000
    span = slot_image.SLOT_BASES[1] - slot_image.SLOT_BASES[0]
    sensor_delta = span if target_slot == 1 else (-span & 0xFFFFFFFF)
    inv_delta = (-sensor_delta) & 0xFFFFFFFF
    stream = bytearray()

    if active_base is None:
        for pg in range(1, pages):
            bmap = reloc_bmaps[pg] if pg < len(reloc_bmaps) else bytes(128)
            stream.append(OTA_DELTA_MODE_RELOC_SPARSE)
            stream.extend(pack_sparse_bmap(bmap))
        stream.append(OTA_DELTA_MODE_END)
        return bytes(stream), min(0x1000, len(target_img))

    first_raw = None
    for pg in range(1, pages):
        start = pg * 0x1000
        end = min(start + 0x1000, len(target_img))
        valid_len = end - start
        tpage = target_img[start:end]
        bmap = reloc_bmaps[pg] if pg < len(reloc_bmaps) else bytes(128)
        sbmap = pack_sparse_bmap(bmap)

        if end <= len(active_base) and _shift_page_words(active_base[start:end], bmap, sensor_delta) == tpage:
            stream.append(OTA_DELTA_MODE_RELOC_SPARSE)
            stream.extend(sbmap)
            continue

        pre_page = _shift_page_words(tpage, bmap, inv_delta)
        ops = _encode_patch_ops(pre_page, active_base)
        if 1 + len(sbmap) + len(ops) + 16 <= valid_len:
            stream.append(OTA_DELTA_MODE_PATCH)
            stream.extend(sbmap)
            stream.extend(ops)
        else:
            stream.append(OTA_DELTA_MODE_RAW)
            if first_raw is None:
                first_raw = pg

    stream.append(OTA_DELTA_MODE_END)
    prog_cap = len(target_img) if first_raw is None else min(len(target_img), first_raw * 0x1000)
    return bytes(stream), prog_cap


def resolve_port(
    port=None,
    hidraw_sysfs=pathlib.Path('/sys/class/hidraw'),
    tty_sysfs=pathlib.Path('/sys/class/tty'),
    dev_root=pathlib.Path('/dev'),
):
    """Resolve PORT (None/'auto'/'dongle'/'launchpad' or an explicit device path) via USB VID:PID."""
    if port in (None, 'auto'):
        found = usb_dev.auto_host_port(hidraw_sysfs=hidraw_sysfs, tty_sysfs=tty_sysfs, dev_root=dev_root)
        if not found:
            raise FileNotFoundError(
                'no TI LaunchPad (0451:bef3) or Wyze USB dongle (1a86:e024) found; pass PORT explicitly'
            )
        return found
    if port in ('dongle', 'hidraw'):
        found = usb_dev.find_hidraw(sysfs=hidraw_sysfs, dev_root=dev_root)
        if not found:
            raise FileNotFoundError('no Wyze USB dongle (1a86:e024) found on /dev/hidraw*')
        return found
    if port == 'launchpad':
        found = usb_dev.find_tty(sysfs=tty_sysfs, dev_root=dev_root)
        if not found:
            raise FileNotFoundError('no TI LaunchPad (0451:bef3) found on /dev/ttyACM*')
        return found
    return str(port)


class HostLink:
    def __init__(self, port=None, log=None):
        """log: a list to append every packet to, as {ts_ms, dir (W host -> dongle, R), proto_hex}"""
        port = resolve_port(port)
        self.port = port
        self.log = log
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self.hid = 'hidraw' in port  # each read: 1 length byte + protocol bytes
        self.auto_ack = True  # ACK async packets as they come (as a host must)
        self.buf = b''
        self.backlog = []  # packets read while waiting for something else
        if self.hid:
            return
        a = termios.tcgetattr(self.fd)
        a[0] = a[1] = 0  # raw: no input/output processing
        a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        a[3] = 0
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def close(self):
        os.close(self.fd)

    def _write(self, pkt):
        sent = pkt
        while pkt:  # the fd is non-blocking: wait while the port is full
            try:
                pkt = pkt[os.write(self.fd, pkt) :]
            except BlockingIOError:
                select.select([], [self.fd], [], 0.1)
        if self.log is not None:
            self.log.append({'ts_ms': int(time.time() * 1000), 'dir': 'W', 'proto_hex': sent.hex()})

    def send(self, cmd, payload=b''):
        self._write(host.build(cmd, payload))

    def _read(self, timeout):
        """Next packet from the gateway (ACKing async ones, answering time requests), or None on timeout."""
        end = time.time() + timeout
        while True:
            pkts = host.scan(self.buf)
            if pkts:
                p = pkts[0]
                self.buf = self.buf[self.buf.index(p) + len(p) :]
                if self.log is not None:
                    self.log.append({'ts_ms': int(time.time() * 1000), 'dir': 'R', 'proto_hex': p.hex()})
                m = host.parse(p)
                if self.auto_ack and m['cmd'] >> 8 == host.ASYNC and m['cmd'] != host.ACK:
                    self._write(host.build_ack(m['cmd']))
                if m['cmd'] == host.TIME_SYNC_REQ:
                    self.send(host.TIME_SYNC, int(time.time() * 1000).to_bytes(8, 'big'))
                m['t'] = time.time()
                return m
            if time.time() > end:
                return None
            try:
                data = os.read(self.fd, 64 if self.hid else 512)
                self.buf += host.hid_unwrap(data) if self.hid else data
            except BlockingIOError:
                time.sleep(0.005)

    def call(self, cmd, payload=b'', timeout=2.0, replies=1):
        """Sends a command, returns its reply packets (cmd + 1); other packets go to the backlog."""
        self.send(cmd, payload)
        return self.wait_for(cmd + 1 if cmd != host.GET_SENSOR_LIST else host.SENSOR_LIST_ITEM, timeout, replies)

    def wait_for(self, cmd, timeout, count=1):
        """Packets with this command, from the backlog first, then as they come; others go to the backlog."""
        got = [m for m in self.backlog if m['cmd'] == cmd][:count]
        self.backlog = [m for m in self.backlog if not any(m is g for g in got)]
        end = time.time() + timeout
        while len(got) < count and time.time() < end:
            m = self._read(end - time.time())
            if m is None:
                break
            if m['cmd'] == cmd:
                got.append(m)
            elif m['cmd'] != host.ACK:
                self.backlog.append(m)
        return got

    def handshake(self):
        """The 5 steps wyzesense2mqtt does before the stock dongle forwards events."""
        r = {}
        for _ in range(5):  # a gateway just reset may not answer yet
            got = self.call(host.INQUIRY, timeout=1.0)
            if got:
                break
        else:
            raise TimeoutError('no answer to Inquiry')
        r['inquiry'] = got[0]['payload']
        r['enr'] = self.call(host.GET_ENR, b'0' * 16)[0]['payload']
        r['mac'] = self.call(host.GET_MAC)[0]['payload']
        got = self.call(host.GET_VERSION) or self.call(
            host.GET_VERSION
        )  # the first one after a start can go unanswered
        r['version'] = got[0]['payload']
        r['auth'] = self.call(host.FINISH_AUTH, b'\xff')[0]['payload']
        return r

    def sensors(self):
        n = self.call(host.GET_SENSOR_COUNT)[0]['payload'][0]
        return [m['payload'] for m in self.call(host.GET_SENSOR_LIST, bytes([n]), replies=n)] if n else []

    def send_ows(self, sub_id, payload=b''):
        self.send(host.OWS_CMD, bytes([sub_id]) + payload)

    def wait_ows(self, sub_id, timeout, count=1):
        """0x53F1 packets with payload[0] == sub_id; other packets go to the backlog."""
        tag = bytes([sub_id])
        got = [m for m in self.backlog if m['cmd'] == host.OWS_RSP and m['payload'][:1] == tag][:count]
        self.backlog = [m for m in self.backlog if not any(m is g for g in got)]
        end = time.time() + timeout
        while len(got) < count and time.time() < end:
            m = self._read(end - time.time())
            if m is None:
                break
            if m['cmd'] == host.OWS_RSP and m['payload'][:1] == tag:
                got.append(m)
            elif m['cmd'] != host.ACK:
                self.backlog.append(m)
        return [m['payload'][1:] for m in got]

    def ows_call(self, sub_id, payload=b'', timeout=2.0, is_answer=None):
        """Sends 0x53F0 [sub_id, payload...], returns the matching 0x53F1 sub-payload (or None).
        The gateway sends a reply again when our ACK is late, and the copy has the same sub_id as the next reply:
        copies that came before this call are dropped, later ones only if is_answer(sub-payload) tells them apart."""
        tag = bytes([sub_id])
        self.backlog = [m for m in self.backlog if m['cmd'] != host.OWS_RSP or m['payload'][:1] != tag]
        self.send_ows(sub_id, payload)
        end = time.time() + timeout
        while got := self.wait_ows(sub_id, end - time.time(), 1):
            if is_answer is None or is_answer(got[0]):
                return got[0]
        return None

    def flags(self, set_to=None, timeout=1.0):
        """Our gateway's feature flags (R3): sets them if set_to is given; returns (on, supported), or None
        from a stock dongle, which does not answer."""
        p = self.ows_call(host.OWS_SUB_FLAGS, b'' if set_to is None else set_to.to_bytes(4, 'big'), timeout=timeout)
        if p is None or len(p) != 8:
            return None
        return int.from_bytes(p[:4], 'big'), int.from_bytes(p[4:], 'big')

    def net_key(self, key=None, timeout=1.0):
        """Our gateway's secured-link network key (OWS_SUB_NET_KEY, RAM only): pushes the 16-byte key (or queries with
        key=None); returns has_key as a bool, or None from a stock dongle."""
        if key is not None:
            key = bytes(key)
            if len(key) != 16:
                raise ValueError(f'network key must be 16 bytes, got {len(key)}')
        p = self.ows_call(host.OWS_SUB_NET_KEY, b'' if key is None else key, timeout=timeout)
        if p is None or len(p) != 1:
            return None
        return bool(p[0])

    def host_stats(self, timeout=1.0):
        """Our gateway's count of alarms the host did not ACK (OWS_SUB_HOST_STATS): {'lost': given up since its start,
        'waiting': still kept}, or None from a stock dongle or older firmware."""
        p = self.ows_call(host.OWS_SUB_HOST_STATS, timeout=timeout)
        return {'lost': int.from_bytes(p[:4], 'big'), 'waiting': p[4]} if p and len(p) == 5 else None

    def build_info(self, timeout=1.0):
        """Our gateway's three-page build info block (OWS_SUB_BUILD_INFO, <= 56 B CH554-safe), or None."""
        p0 = self.ows_call(host.OWS_SUB_BUILD_INFO, b'\x00', timeout=timeout)
        p1 = self.ows_call(host.OWS_SUB_BUILD_INFO, b'\x01', timeout=timeout) if p0 and len(p0) == 52 else None
        p2 = self.ows_call(host.OWS_SUB_BUILD_INFO, b'\x02', timeout=timeout) if p1 and len(p1) == 54 else None
        return host.parse_build_info(p0, p1, p2)

    def ccfg_restore(self, ieee):
        """Our gateway's CCFG restore (OWS_SUB_CCFG): arm with the chip's IEEE address, confirm with the nonce.
        Returns the status text of the last step."""
        head = host.CCFG_MAGIC + bytes([1]) + ieee.to_bytes(8, 'big')
        p = self.ows_call(host.OWS_SUB_CCFG, head)
        if p is None:
            return 'no reply (not our firmware?)'
        if len(p) < 2 or p[1] != 0 or len(p) != 6:
            return host.CCFG_STATUS.get(p[1], hex(p[1])) if len(p) >= 2 else '?'
        p = self.ows_call(host.OWS_SUB_CCFG, host.CCFG_MAGIC + bytes([2]) + ieee.to_bytes(8, 'big') + p[2:6], timeout=5)
        return host.CCFG_STATUS.get(p[1], '?') if p and len(p) >= 2 else 'no reply'

    def enter_sbl(self, timeout=1.0):
        """Pinless software ROM bootloader entry on direct-UART gateways (OWS_SUB_ENTER_SBL): returns 0x00 on success,
        0xE0 when refused (e.g. USB dongle CH554 or bootloader disabled in CCFG), or None on timeout. Does not send
        HOST_ACK on 0x00 so the ROM auto-baud detector sees 0x55 0x55 first."""
        was = self.auto_ack
        self.auto_ack = False
        try:
            p = self.ows_call(host.OWS_SUB_ENTER_SBL, b'OSBL', timeout=timeout)
        finally:
            self.auto_ack = was
        if p and p[0] != 0x00 and was:
            self._write(host.build_ack(host.OWS_RSP))
        return p[0] if p else None

    def network(self, pan=None, short=None, ext=None, timeout=1.0):
        """Queries (pan is None) or sets (pan, short, ext) the gateway's coordinator identity in OWNV item 1
        (OWS_SUB_NETWORK). Returns dict(status, pan, short, ext) with uppercase hex strings, or None on timeout."""
        req = b'' if pan is None else struct.pack('<HHQ', pan, short, ext)
        p = self.ows_call(host.OWS_SUB_NETWORK, req, timeout=timeout)
        if p is None or len(p) != 13:
            return None
        st, got_pan, got_short, got_ext = struct.unpack('<BHHQ', p)
        return {'status': st, 'pan': f'{got_pan:04X}', 'short': f'{got_short:04X}', 'ext': f'{got_ext:016X}'}

    def nv_export(self, timeout=2.0):
        """Exports the gateway's coordinator identity and sensor table over OWS_SUB_NETWORK + OWS_SUB_NV_IMPORT as an
        openwyzesense-nv-json v1 dict (compatible with tools/nv_json.py)."""
        net = self.network(timeout=timeout)
        if not net or net['status'] != 0x00:
            raise RuntimeError('gateway did not answer OWS_SUB_NETWORK (not our firmware?)')

        def get_sensor(idx):  # the reply names the index
            req = bytes([host.OWS_NV_GET_SENSOR, idx])
            return self.ows_call(
                host.OWS_SUB_NV_IMPORT, req, timeout, lambda p: p[:1] == req[:1] and (len(p) < 4 or p[3] == idx)
            )

        first = get_sensor(0)
        if not first or len(first) < 4 or first[0] != host.OWS_NV_GET_SENSOR:
            raise RuntimeError('gateway did not answer OWS_NV_GET_SENSOR')
        count = first[2]
        sensors = []
        for idx in range(count):
            r = first if idx == 0 else get_sensor(idx)
            if not r or len(r) != 17 or r[0] != host.OWS_NV_GET_SENSOR or r[1] != 0x00:
                raise RuntimeError(f'failed reading sensor index {idx}')
            sub = int.from_bytes(r[4:6], 'little')
            mac = r[6:14].decode('ascii')
            short = int.from_bytes(r[14:16], 'little')
            entry = {'sub': sub, 'mac': mac, 'short': f'{short:04X}'}
            if r[16]:
                entry['type'] = f'{r[16]:02X}'
            sensors.append(entry)
        return {
            'format': nvows.JSON_FORMAT,
            'version': 1,
            'source': {'layout': 'ows'},
            'network': {'pan': net['pan'], 'short': net['short'], 'ext': net['ext']},
            'sensors': sensors,
            'join': None,
            'dropped': [],
            'unrecognised': [],
        }

    def nv_import(self, doc, timeout=2.0):
        """Validates an openwyzesense-nv-json v1 document and imports its network + sensor table into the gateway via
        OWS_SUB_NV_IMPORT (CLEAR -> SET_NET -> ADD_SENSOR*)."""
        if doc.get('format') != nvows.JSON_FORMAT or doc.get('version') != 1 or not doc.get('network'):
            raise ValueError('expected an openwyzesense-nv-json v1 document with a network entry')
        net = doc['network']
        pan, coord, ext = int(net['pan'], 16), int(net['short'], 16), int(net['ext'], 16)
        if pan in (0x0000, 0xFFFF) or not 0 <= coord <= 0xFFFD:
            raise ValueError(f'network PAN {pan:04X} / coordinator {coord:04X} not usable')
        parsed = []
        seen_mac, seen_short, seen_sub = set(), {coord}, set()
        for idx, s in enumerate(doc.get('sensors', [])):
            mac = s['mac'].upper().encode('ascii')
            short = int(s['short'], 16)
            sub = int(s.get('sub', idx))
            typ = int(s.get('type', '0'), 16)
            if not nvows.hex_mac(mac) or not 0x0001 <= short <= 0xFFFD or not 0 <= sub <= 0xFFFF:
                raise ValueError(f'invalid sensor entry: {s}')
            if mac in seen_mac or short in seen_short or sub in seen_sub:
                raise ValueError(f'duplicate sensor MAC, short address, or sub-ID: {s}')
            seen_mac.add(mac)
            seen_short.add(short)
            seen_sub.add(sub)
            parsed.append((mac, short, typ & 0xFF, sub))
        if len(parsed) > 64:
            raise ValueError(f'{len(parsed)} sensors exceeds gateway table capacity (64)')

        def nv_call(req):
            return self.ows_call(host.OWS_SUB_NV_IMPORT, req, timeout, lambda p: p[:1] == req[:1])

        r = nv_call(bytes([host.OWS_NV_CLEAR]))
        if r != bytes([host.OWS_NV_CLEAR, 0x00]):
            raise RuntimeError(f'OWS_NV_CLEAR failed: {r!r}')
        r = nv_call(bytes([host.OWS_NV_SET_NET]) + struct.pack('<HHQ', pan, coord, ext))
        if r != bytes([host.OWS_NV_SET_NET, 0x00]):
            raise RuntimeError(f'OWS_NV_SET_NET failed: {r!r}')
        for mac, short, typ, sub in parsed:
            req = bytes([host.OWS_NV_ADD_SENSOR]) + mac + struct.pack('<HBH', short, typ, sub)
            r = nv_call(req)
            if not r or len(r) < 2 or r[0] != host.OWS_NV_ADD_SENSOR or r[1] != 0x00:
                raise RuntimeError(f'OWS_NV_ADD_SENSOR ({mac.decode()}) failed: {r!r}')
        return len(parsed)

    def ota_cancel(self, mac=b'********'):
        """Cancels a staged OTA offer for `mac` (default `********`: clear the entire staged wave)."""
        return self.ows_call(host.OWS_SUB_OTA_OFFER, mac + bytes(24))

    def sensor_cmd(self, mac, seq, op, flags=0, data=b'', timeout=2.0):
        """Queues a generic downlink command (OWS_SUB_SENSOR_CMD 0x28) for `mac` (8-byte ASCII).
        Returns the gateway status byte (0x00 = queued/ok, 0xE0 = refused), or None on timeout."""
        mb = mac.encode('ascii') if isinstance(mac, str) else bytes(mac)
        payload = mb.upper() + bytes([seq & 0xFF, op & 0xFF, flags & 0xFF, len(data)]) + bytes(data)
        rsp = self.ows_call(host.OWS_SUB_SENSOR_CMD, payload, timeout=timeout)
        return rsp[0] if rsp and len(rsp) == 1 else None

    def ota_batch(
        self,
        macs,
        builds,
        timeout=360,
        progress=None,
        staged=None,
        on_alarm=None,
        base_builds=None,
        caps=0x03,
    ):
        """Stages `builds` ([slot_a_img, slot_b_img]) for multiple sensor MACs (or wildcard `None` / `[b'********']`)
        and serves blocks until all targeted sensors report OWS_SUB_OTA_DONE or idle `timeout` expires. Dynamically
        extends the deadline while OWS_SUB_OTA_NEED blocks are actively advancing. Optional `base_builds` (an iterable
        of historical `[slot_a_img, slot_b_img]` pairs of the same board) enables `OTA_CAP_DELTA` intra-page bindiff
        patches; colliding `(active_slot, crc14)` entries degrade safely to pure sparse relocation. Returns
        `{mac_bytes: status_or_None}` (or `None` if staging itself was refused)."""

        def fields(img):
            return img[12:16][::-1] + img[16:20][::-1]  # size, CRC (header little-endian, the offer BE)

        slot_image.validate_builds(builds)
        target_board = int.from_bytes(builds[0][4:8], 'little')
        bmaps = compute_reloc_bitmaps(builds)
        base_catalog = {}  # (active_slot, crc14) -> bytes | None (None == ambiguous collision)
        for pair in base_builds or ():
            slot_image.validate_builds(pair)
            if int.from_bytes(pair[0][4:8], 'little') != target_board:
                continue
            for s_idx, b_img in enumerate(pair):
                crc14 = int.from_bytes(b_img[16:20], 'little') & OTA_DELTA_CRC_MASK
                key = (s_idx, crc14)
                if key not in base_catalog:
                    base_catalog[key] = bytes(b_img)
                elif (
                    base_catalog[key] is not None
                    and base_catalog[key][slot_image.OFFSET :] != bytes(b_img)[slot_image.OFFSET :]
                ):
                    base_catalog[key] = None

        delta_cache = {}
        head = builds[0]
        offer_body = head[4:8][::-1] + head[8:12][::-1] + fields(builds[0]) + fields(builds[1])
        cur_caps = [caps & 0xFF]  # falls back transparently to 32 B V1 offer on legacy 0xE0 reply

        def stage_offer(target_mac):
            extra = bytes(cur_caps) if cur_caps[0] else b''
            r = self.ows_call(host.OWS_SUB_OTA_OFFER, target_mac + offer_body + extra)
            if r == b'\xe0' and cur_caps[0]:
                cur_caps[0] = 0
                r = self.ows_call(host.OWS_SUB_OTA_OFFER, target_mac + offer_body)
            return r == b'\x00'

        wildcard = macs is None or list(macs) in ([], [b'********'], [b'*'])
        if wildcard:
            if not stage_offer(b'********'):
                return None
            known = set(self.sensors())
            results = {}
            pending_queue = []
            in_flight = set()
        else:
            targets = []
            for m in macs:
                mb = m.encode('ascii') if isinstance(m, str) else bytes(m)
                mb = mb.upper()
                if mb not in targets:
                    targets.append(mb)
            results = {m: None for m in targets}
            in_flight = set(targets[:8])
            pending_queue = list(targets[8:])
            for m in targets[:8]:
                if not stage_offer(m):
                    return None
        if staged:
            staged()
        end = time.time() + timeout
        last_off = {}
        while time.time() < end:
            if not wildcard and not in_flight and not pending_queue:
                break
            if wildcard and known and all(results.get(k) == 0 for k in known):
                break
            m = self.backlog.pop(0) if self.backlog else self._read(0.5)
            if not m:
                continue
            if m['cmd'] == host.ALARM:
                if on_alarm:
                    on_alarm(m)
                continue
            if m['cmd'] != host.OWS_RSP or not m['payload']:
                continue
            sub, p = m['payload'][0], m['payload'][1:]
            if sub == host.OWS_SUB_OTA_NEED and len(p) == 14:
                smac = p[:8]
                if not wildcard and smac not in in_flight:
                    continue
                slot, off, n = p[8], int.from_bytes(p[9:13], 'big'), p[13]
                if slot not in (0, 1):
                    continue
                if (off & OTA_DELTA_TAG_MASK) == OTA_DELTA_BASE:
                    if not (cur_caps[0] & OTA_CAP_DELTA):
                        continue
                    crc14 = (off >> 16) & OTA_DELTA_CRC_MASK
                    s_off = off & 0xFFFF
                    req_n = min(n, 0x10000 - s_off)
                    if req_n <= 0:
                        continue
                    dkey = (slot, crc14)
                    if dkey not in delta_cache:
                        active_base = base_catalog.get((1 - slot, crc14))
                        delta_cache[dkey] = encode_delta_stream(builds, bmaps, slot, active_base)
                    stream, prog_cap = delta_cache[dkey]
                    end_s = s_off + req_n
                    for cur in range(s_off, end_s, 32):
                        cend = min(cur + 32, end_s)
                        woff = (off & 0xFFFF0000) | cur
                        chunk = bytes(stream[i] if i < len(stream) else OTA_DELTA_MODE_END for i in range(cur, cend))
                        self.send_ows(host.OWS_SUB_OTA_DATA, woff.to_bytes(4, 'big') + chunk)
                    p0 = min(0x1000, len(builds[slot]))
                    if not stream or prog_cap <= p0:
                        done = p0
                    else:
                        done = p0 + (min(end_s, len(stream)) * (prog_cap - p0)) // len(stream)
                elif off >= OTA_RELOC_BASE:
                    if not (cur_caps[0] & OTA_CAP_RELOC):
                        continue
                    rel = off - OTA_RELOC_BASE
                    pg, k = rel // 128, rel % 128
                    if pg < 1 or pg >= len(bmaps) or k >= 128:
                        continue
                    end_k = min(128, k + n)
                    for ck in range(k, end_k, 32):
                        woff = OTA_RELOC_BASE + pg * 128 + ck
                        self.send_ows(
                            host.OWS_SUB_OTA_DATA, woff.to_bytes(4, 'big') + bmaps[pg][ck : min(ck + 32, end_k)]
                        )
                    done = min(len(builds[slot]), pg * 0x1000)
                else:
                    for k in range(off, off + n, 32):
                        self.send_ows(
                            host.OWS_SUB_OTA_DATA, k.to_bytes(4, 'big') + builds[slot][k : min(k + 32, off + n)]
                        )
                    done = off + n
                if last_off.get(smac) != (slot, off):
                    last_off[smac] = (slot, off)
                    end = max(end, time.time() + 60.0)
                if progress:
                    progress(smac, slot, done, len(builds[slot]))
            elif sub == host.OWS_SUB_OTA_DONE and len(p) >= 13:
                smac, st = p[:8], p[8]
                if not wildcard and smac not in in_flight and smac not in results:
                    continue
                if not wildcard or st == 0 or results.get(smac) != 0:
                    results[smac] = st
                in_flight.discard(smac)
                if pending_queue:
                    nxt = pending_queue.pop(0)
                    if stage_offer(nxt):
                        in_flight.add(nxt)
                if in_flight or (wildcard and (not known or not all(results.get(k) == 0 for k in known))):
                    end = max(end, time.time() + min(timeout, 120.0))
        return results

    def ota_update(self, mac, builds, timeout=360, progress=None, staged=None, base_builds=None, caps=0x03):
        """Our gateway's OTA (firmware/common/ota.h): offers the update to the sensor `mac`, then serves the blocks it
        asks for until it reports. builds: the slot images (tools/slot_image.py) linked for slot A and for slot B.
        GW_FLAG_OTA must be on; the sensor takes it within 5 minutes of a short press of its button. staged: called
        once the offer is staged (e.g. to press the button). Returns the sensor's status (0 ok;
        host.OTA_DONE_STATUS), or None on timeout."""
        mb = mac.encode('ascii').upper() if isinstance(mac, str) else bytes(mac).upper()
        cb = (lambda _m, slot, done, total: progress(slot, done, total)) if progress else None
        res = self.ota_batch(
            [mb], builds, timeout=timeout, progress=cb, staged=staged, base_builds=base_builds, caps=caps
        )
        return None if res is None else res.get(mb)

    def packets(self, seconds):
        """Everything the gateway sends for `seconds` (ACKs left out)."""
        out, end = list(self.backlog), time.time() + seconds
        self.backlog = []
        while time.time() < end:
            m = self._read(end - time.time())
            if m and m['cmd'] != host.ACK:
                out.append(m)
        return out


def show(m):
    t = time.strftime('%H:%M:%S', time.localtime(m['t'])) + f'.{int(m["t"] * 1000) % 1000:03d}'
    if m['cmd'] == host.ALARM:
        a = host.parse_alarm(m['payload'])
        pt = a['plaintext']
        print(
            f'{t} alarm {pt[0]:02x} {pt[1:9].decode(errors="replace")} type {pt[9]:02x} rssi -{a["rssi"]} {pt.hex()}',
            flush=True,
        )
    else:
        print(f'{t} {m["cmd"]:04x} {m["payload"].hex()}  {m["payload"]!r}', flush=True)


def pair_once(link, seconds):
    """Scanning on until a sensor shows (or seconds pass), then the rest of the pairing as wyzesense2mqtt does it."""
    link.call(host.SET_SCAN, b'\x01')
    try:
        scan = link.wait_for(host.SCAN_RESULT, seconds)
        if not scan:
            print('nothing paired', flush=True)
            return
        mac = scan[0]['payload'][1:9]
        link.call(host.GET_R1, mac + app.R1_TOKEN, timeout=15)
    finally:
        link.call(host.SET_SCAN, b'\x00')
    link.call(host.VERIFY_SENSOR, mac + b'\xff\x04')
    print(f'paired {mac.decode(errors="replace")}', flush=True)


def main():
    import argparse
    import json

    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('port', nargs='?', default=None, help='device path, dongle, launchpad, or omit to auto-detect')
    ap.add_argument('seconds_pos', nargs='?', type=float, help=argparse.SUPPRESS)  # the old form: PORT SECONDS
    ap.add_argument('--seconds', type=float, default=None)
    ap.add_argument('--pair', type=float, default=0)
    ap.add_argument('--log')
    ap.add_argument(
        '--ota',
        nargs=3,
        metavar=('MACS', 'SLOT_A_IMG', 'SLOT_B_IMG'),
        help='stage OTA for MAC, comma-separated MAC1,MAC2,..., or * / ALL for all matching paired sensors',
    )
    ap.add_argument(
        '--ota-all',
        '--ota-all-matching-board',
        dest='ota_all',
        nargs=2,
        metavar=('SLOT_A_IMG', 'SLOT_B_IMG'),
        help='stage wildcard fleet OTA for all paired sensors matching the image board',
    )
    ap.add_argument(
        '--ota-base',
        action='append',
        default=[],
        nargs=2,
        metavar=('BASE_SLOT_A_IMG', 'BASE_SLOT_B_IMG'),
        help='register a known historical slot A/B image pair in the base catalog for OTA_CAP_DELTA bindiff patches',
    )
    ap.add_argument('--network', nargs='*', metavar='HEX', help='query or set PAN SHORT EXT (hex)')
    ap.add_argument(
        '--nv-export', metavar='NV.json', help='export gateway network + sensor table to JSON (- for stdout)'
    )
    ap.add_argument('--nv-import', metavar='NV.json', help='import openwyzesense-nv-json v1 into gateway Page 30 OWNV')
    args = ap.parse_args()
    if args.ota and args.ota_all:
        ap.error('use either --ota or --ota-all, not both')
    if args.network is not None and len(args.network) not in (0, 3):
        ap.error('--network takes either 0 arguments (query) or 3 hex arguments: PAN SHORT EXT')
    ota_spec = ('*', *args.ota_all) if args.ota_all else args.ota
    default_secs = 360.0 if ota_spec else 60.0
    if args.seconds_pos is not None:
        seconds = args.seconds_pos
    elif args.seconds is not None:
        seconds = args.seconds
    else:
        seconds = default_secs
    log = [] if args.log else None
    link = HostLink(args.port, log=log)
    try:
        for k, v in link.handshake().items():
            print(f'{k}: {v.hex()}  {v!r}')
        link.send(host.TIME_SYNC, int(time.time() * 1000).to_bytes(8, 'big'))
        if args.network is not None:
            res = link.network() if not args.network else link.network(*(int(x, 16) for x in args.network))
            if not res or res['status'] != 0x00:
                sys.exit(f'network command failed: {res}')
            print(f'network: PAN {res["pan"]} short {res["short"]} ext {res["ext"]}', flush=True)
            return
        if args.nv_import:
            doc = json.loads(pathlib.Path(args.nv_import).read_text())
            n = link.nv_import(doc)
            print(f'imported network {doc["network"]["pan"]}/{doc["network"]["short"]} and {n} sensors', flush=True)
            return
        if args.nv_export:
            text = json.dumps(link.nv_export(), indent=2) + '\n'
            if args.nv_export == '-':
                sys.stdout.write(text)
            else:
                pathlib.Path(args.nv_export).write_text(text)
                print(f'exported NV to {args.nv_export}', flush=True)
            return
        print('sensors:', [s.decode(errors='replace') for s in link.sensors()], flush=True)
        if stats := link.host_stats():
            print(f'alarms not taken by the host: {stats["lost"]} lost, {stats["waiting"]} waiting', flush=True)
        if ota_spec:
            raw_target = ota_spec[0].strip()
            builds = [pathlib.Path(p).read_bytes() for p in ota_spec[1:]]
            base_builds = [[pathlib.Path(pa).read_bytes(), pathlib.Path(pb).read_bytes()] for pa, pb in args.ota_base]
            prev_flags = link.flags()
            prev_on = prev_flags[0] if prev_flags else 0
            try:
                print('flags:', link.flags(prev_on | host.FLAG_OTA), flush=True)
                if args.pair:
                    print("hold the sensor's button 3 s now (pairing)", flush=True)
                    pair_once(link, args.pair)
                wildcard = raw_target.upper() in ('*', '********', 'ALL')
                macs = (
                    None
                    if wildcard
                    else [x.strip().upper().encode('ascii') for x in raw_target.split(',') if x.strip()]
                )
                res = link.ota_batch(
                    macs,
                    builds,
                    timeout=seconds,
                    progress=lambda m, slot, done, total: print(
                        f'  {m.decode(errors="replace")} slot {"AB"[slot]}: {done}/{total}', flush=True
                    ),
                    staged=lambda: print("staged: press each target sensor's button briefly now", flush=True),
                    on_alarm=show,
                    base_builds=base_builds,
                )
                if res is None:
                    print('result: refused by gateway', flush=True)
                elif not wildcard and len(macs) == 1:
                    st = res.get(macs[0])
                    print('result:', 'timeout' if st is None else host.OTA_DONE_STATUS.get(st, st), flush=True)
                else:
                    for m, st in res.items():
                        label = 'timeout' if st is None else host.OTA_DONE_STATUS.get(st, st)
                        print(f'result {m.decode(errors="replace")}: {label}', flush=True)
            finally:
                link.ota_cancel()
                link.flags(prev_on)
            return
        end, pair_until = time.time() + seconds, time.time() + args.pair
        pairing = args.pair > 0
        if pairing:
            r = link.call(host.SET_SCAN, b'\x01')
            print(f'scanning on for {args.pair:.0f} s: {r and r[0]["payload"].hex()!r}', flush=True)
        while time.time() < end:
            if pairing and time.time() > pair_until:
                link.call(host.SET_SCAN, b'\x00')
                pairing = False
                print('scanning off (nothing paired)', flush=True)
            m = link.backlog.pop(0) if link.backlog else link._read(0.2)
            if not m or m['cmd'] == host.ACK:
                continue
            show(m)
            if m['cmd'] == host.SCAN_RESULT and pairing:
                mac = m['payload'][1:9]
                pairing = False
                print(f'pairing {mac.decode(errors="replace")}: R1', flush=True)
                r1 = link.call(host.GET_R1, mac + app.R1_TOKEN, timeout=15)
                for x in r1 or []:
                    show(x)
                link.call(host.SET_SCAN, b'\x00')
                v = link.call(host.VERIFY_SENSOR, mac + b'\xff\x04')
                print(
                    f'verify: {"ok" if v else "no reply"}; sensors: '
                    f'{[s.decode(errors="replace") for s in link.sensors()]}',
                    flush=True,
                )
    except KeyboardInterrupt:
        pass
    finally:
        if args.log:
            with open(args.log, 'w') as f:
                f.writelines(json.dumps(r) + '\n' for r in log)
        link.close()


if __name__ == '__main__':
    main()
