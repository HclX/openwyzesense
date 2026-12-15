#!/usr/bin/env python3
"""Automated hardware-in-the-loop (HIL) RF bench test suite for OpenWyzeSense.

Exercises real 906.8 MHz RF communication between a Wyze USB dongle running our gateway firmware and a CC1310
LaunchPad running our sensor firmware (no manual button presses required; uplinks are triggered over the LaunchPad
UART console).

    uv run python tools/bench_test.py --skip-ota
    uv run python tools/bench_test.py --fw-dir build/fw/firmware
    uv run python tools/bench_test.py --dongle /dev/hidraw0 --sensor-tty /dev/ttyACM0 --cases ping,multi_drain

Test cases:
  1. idle_a2      Plain A2 with nothing queued -> MAC_ACK FP=0 (0200xx), no extra poll, 0x5319 alarm delivered
  2. unknown_mac  OWS_SUB_SENSOR_CMD (0x28) for an unknown MAC -> GW_CCFG_REFUSED (0xE0), queue untouched
  3. ping         Single OWS_CMD_PING via MAC_ACK FP=1 -> 0x53F1 0x29 exact echo
  4. multi_drain  5-command FIFO burst on ONE A2 (PING, IDENTIFY, REQ_INFO->0x24, unknown 0x7F, PING+FLAG_NO_ACK)
  5. cap_cancel   PEND_DOWNLINK 12/16 occupancy cap (13th -> 0xE0) + OWS_CMD_CANCEL purge
  6. reboot       OWS_CMD_REBOOT -> 0x29 OK received before soft-reset, sensor reboots and returns to state 4
  7. legacy_info  Legacy OWS_SUB_REQ_SENSOR_INFO (0x25) -> MAC_ACK FP=1 -> 0x53F1 0x24 SENSOR_INFO
  8. cfg_tlv      Runtime TLV config (CFG_LIST, CFG_SET, clamp, CFG_GET, persist across REBOOT, RESET_ALL)
  9. ota_mid_cmd  Buttonless RF OTA (version+1 to opposite slot) via plain A2 + mid-OTA OWS_CMD_PING concurrency
"""

import argparse
import glob
import os
import pathlib
import re
import select
import shutil
import subprocess
import sys
import tempfile
import termios
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'reference'))

import host_link  # noqa: E402
import slot_image  # noqa: E402
from wyzesense_ref import host  # noqa: E402

ALL_CASES = [
    'idle_a2',
    'unknown_mac',
    'ping',
    'multi_drain',
    'cap_cancel',
    'reboot',
    'legacy_info',
    'cfg_tlv',
    'ota_mid_cmd',
    'ota_resumable',
]

INFO_RE = re.compile(
    r'info\s+([0-9A-Fa-f]{8})\s+type\s+([0-9A-Fa-f]{2})\s+state\s+(\d+)\s+pan\s+([0-9A-Fa-f]{4})'
    r'(?:.*?slot\s+([AB])\s+v(\d+))?'
)


class RawSerial:
    """Minimal non-blocking 115200 8N1 serial wrapper using only stdlib termios."""

    def __init__(self, path):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        attr = termios.tcgetattr(self.fd)
        attr[0] = attr[1] = 0
        attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attr[3] = 0
        attr[4] = attr[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, attr)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def write(self, data):
        os.write(self.fd, data)

    def read(self, n=4096, timeout=0.04):
        ready, _, _ = select.select([self.fd], [], [], timeout)
        if not ready:
            return b''
        try:
            return os.read(self.fd, n)
        except BlockingIOError:
            return b''

    def drain(self, wait_s=0.12):
        time.sleep(wait_s)
        buf = b''
        while True:
            chunk = self.read(4096, timeout=0.03)
            if not chunk:
                break
            buf += chunk
        return buf.decode('utf-8', 'replace')

    def cmd(self, text, wait_s=0.45):
        self.drain(0.05)
        self.write((text + '\r\n').encode('ascii'))
        return self.drain(wait_s)

    def close(self):
        os.close(self.fd)


def parse_sensor_info(text):
    m = INFO_RE.search(text)
    if not m:
        return None
    return {
        'mac': m.group(1).upper(),
        'type': int(m.group(2), 16),
        'state': int(m.group(3)),
        'pan': m.group(4).upper(),
        'slot': m.group(5),
        'version': int(m.group(6)) if m.group(6) else None,
        'raw': m.group(0),
    }


def detect_sensor_tty(explicit=None, expected_mac=None):
    want = expected_mac.upper() if expected_mac else None
    candidates = [explicit] if explicit else sorted(glob.glob('/dev/ttyACM*'))
    for path in candidates:
        try:
            ser = RawSerial(path)
        except OSError:
            continue
        matched = False
        try:
            out = ser.cmd('info', wait_s=0.4)
            info = parse_sensor_info(out)
            if info and (want is None or info['mac'] == want):
                matched = True
                return ser, info
        finally:
            if not matched:
                ser.close()
    hint = f' matching MAC {want}' if want else ''
    raise FileNotFoundError(
        f'no LaunchPad sensor console{hint} answered "info" on {candidates!r}; pass --sensor-tty PATH'
    )


def parse_cmd_rsp(sub):
    t_ms = int.from_bytes(sub[0:8], 'big')
    mac = sub[8:16].decode('ascii', 'replace')
    seq, op, status, dlen = sub[16], sub[17], sub[18], sub[19]
    data = sub[20 : 20 + dlen]
    rssi = sub[20 + dlen]
    return {'t_ms': t_ms, 'mac': mac, 'seq': seq, 'op': op, 'status': status, 'data': data, 'rssi': rssi}


def collect_host(link, duration_s=1.0):
    pkts = list(link.backlog)
    link.backlog.clear()
    end = time.time() + duration_s
    while time.time() < end:
        m = link._read(min(0.05, max(0.005, end - time.time())))
        if m is not None and m['cmd'] != host.ACK:
            pkts.append(m)
    return pkts


def trigger_and_pump(ser, link, cmd, duration_s=1.5):
    """Issue a LaunchPad UART command while actively pumping HostLink so async packets are ACKed immediately."""
    ser.drain(0.05)
    pkts = list(link.backlog)
    link.backlog.clear()
    ser.write((cmd + '\r\n').encode('ascii'))
    ubuf = b''
    end = time.time() + duration_s
    while time.time() < end:
        chunk = ser.read(4096, timeout=0.02)
        if chunk:
            ubuf += chunk
        m = link._read(0.02)
        if m is not None and m['cmd'] != host.ACK:
            pkts.append(m)
    return ubuf.decode('utf-8', 'replace'), pkts


def find_acks_and_datas(uart_text):
    acks = re.findall(r'RX\s+-?\d+\s+((?:02|12)00[0-9a-fA-F]{2})\b', uart_text)
    datas = re.findall(r'RX\s+-?\d+\s+((?:61|71)88[0-9a-fA-F]+)\b', uart_text)
    return acks, datas


def cmd_rsps_from(pkts):
    tag = bytes([host.OWS_SUB_SENSOR_CMD_RSP])
    return [parse_cmd_rsp(p['payload'][1:]) for p in pkts if p['cmd'] == host.OWS_RSP and p['payload'][:1] == tag]


def sensor_infos_from(pkts):
    tag = bytes([host.OWS_SUB_SENSOR_INFO])
    return [p['payload'][1:] for p in pkts if p['cmd'] == host.OWS_RSP and p['payload'][:1] == tag]


def find_openocd():
    for candidate in sorted(glob.glob(str(ROOT / '.toolchain' / '*' / 'bin' / 'openocd'))):
        if os.access(candidate, os.X_OK):
            return candidate
    return shutil.which('openocd')


def restore_slot_via_openocd(slot_to_erase, full=False):
    ocd = find_openocd()
    if not ocd:
        raise RuntimeError('openocd not found; cannot restore slot')
    addr = '0x01000' if slot_to_erase == 'A' else '0x0F000'
    size = '0xE000' if full else '0x1000'
    subprocess.run(
        [
            ocd,
            '-f',
            'interface/xds110.cfg',
            '-c',
            'transport select jtag',
            '-f',
            'target/ti_cc13x0.cfg',
            '-c',
            f'init; halt; flash erase_address {addr} {size}; reset run; exit',
        ],
        check=True,
    )


def case_idle_a2(ser, link, mac, _ctx):
    u, pkts = trigger_and_pump(ser, link, 'event 1', 1.0)
    acks, datas = find_acks_and_datas(u)
    print(f'  UART ACKs: {acks} DATAs: {datas}')
    assert acks and all(a.startswith('0200') for a in acks), f'expected FP=0 ACK, got {acks}'
    assert not datas, f'unexpected downlink on idle A2: {datas}'
    assert any(p['cmd'] == host.ALARM and mac in p['payload'] for p in pkts), 'missing 0x5319 alarm'


def case_unknown_mac(ser, link, _mac, _ctx):
    st = link.sensor_cmd(b'NOSUCH01', 99, host.OWS_CMD_PING, 0, b'nope')
    print(f'  unknown MAC status: 0x{st:02X}' if st is not None else '  unknown MAC: timeout')
    assert st == 0xE0, f'expected GW_CCFG_REFUSED (0xE0), got {st!r}'
    u, _ = trigger_and_pump(ser, link, 'event 0', 1.0)
    acks, datas = find_acks_and_datas(u)
    print(f'  UART ACKs after unknown MAC: {acks}')
    assert acks and all(a.startswith('0200') for a in acks), f'queue polluted: ACKs={acks}'
    assert not datas


def case_ping(ser, link, mac, _ctx):
    assert link.sensor_cmd(mac, 1, host.OWS_CMD_PING, 0, b'bench-ping') == 0x00
    u, pkts = trigger_and_pump(ser, link, 'event 1', 1.5)
    acks, datas = find_acks_and_datas(u)
    rsps = cmd_rsps_from(pkts)
    print(f'  UART ACKs: {acks} DATAs: {[d[:10] for d in datas]} CMD_RSPs: {rsps}')
    assert any(a.startswith('1200') for a in acks), f'expected FP=1 ACK, got {acks}'
    assert any(d.startswith('6188') for d in datas), f'expected final DATA FP=0, got {datas}'
    assert len(rsps) == 1
    r = rsps[0]
    assert r['mac'] == mac.decode() and r['seq'] == 1 and r['op'] == host.OWS_CMD_PING
    assert r['status'] == host.OWS_CMD_OK and r['data'] == b'bench-ping'


def case_multi_drain(ser, link, mac, _ctx):
    assert link.sensor_cmd(mac, 10, host.OWS_CMD_PING, 0, b'first') == 0x00
    assert link.sensor_cmd(mac, 11, host.OWS_CMD_IDENTIFY, 0, bytes([2])) == 0x00
    assert link.sensor_cmd(mac, 12, host.OWS_CMD_REQ_INFO, 0, b'') == 0x00
    assert link.sensor_cmd(mac, 13, 0x7F, 0, b'unk') == 0x00
    assert link.sensor_cmd(mac, 14, host.OWS_CMD_PING, host.OWS_CMD_FLAG_NO_ACK, b'silent') == 0x00

    u, pkts = trigger_and_pump(ser, link, 'event 0', 3.0)
    acks, datas = find_acks_and_datas(u)
    fp1 = [d for d in datas if d.startswith('7188')]
    fp0 = [d for d in datas if d.startswith('6188')]
    rsps = cmd_rsps_from(pkts)
    infos = sensor_infos_from(pkts)
    print(f'  UART ACKs ({len(acks)}): {acks}')
    print(f'  UART DATAs ({len(datas)}): FP=1={len(fp1)}, FP=0={len(fp0)}')
    print(f'  CMD_RSPs: {[(r["seq"], hex(r["op"]), r["status"], r["data"]) for r in rsps]}')
    print(f'  SENSOR_INFO (0x24) count: {len(infos)}')
    assert any(a.startswith('1200') for a in acks)
    assert len(fp1) >= 4 and len(fp0) >= 1 and len(datas) >= 5
    assert 'cmd identify' in u, f'missing "cmd identify" in UART:\n{u}'
    assert [r['seq'] for r in rsps] == [10, 11, 12, 13], f'unexpected FIFO order: {rsps}'
    assert rsps[0]['status'] == host.OWS_CMD_OK and rsps[0]['data'] == b'first'
    assert rsps[1]['status'] == host.OWS_CMD_OK and rsps[1]['op'] == host.OWS_CMD_IDENTIFY
    assert rsps[2]['status'] == host.OWS_CMD_OK and rsps[2]['op'] == host.OWS_CMD_REQ_INFO
    assert rsps[3]['status'] == host.OWS_CMD_UNSUPPORTED and rsps[3]['op'] == 0x7F
    assert not any(r['seq'] == 14 for r in rsps), 'FLAG_NO_ACK unexpectedly emitted CMD_RSP'
    assert any(mac in info for info in infos), 'REQ_INFO did not emit OWS_SUB_SENSOR_INFO (0x24)'
    collect_host(link, 0.8)  # let 2 s identify blink finish


def case_cap_cancel(ser, link, mac, _ctx):
    for i in range(12):
        st = link.sensor_cmd(mac, 20 + i, host.OWS_CMD_PING, 0, b'')
        assert st == 0x00, f'slot {i} unexpectedly failed with {st!r}'
    st_over = link.sensor_cmd(mac, 32, host.OWS_CMD_PING, 0, b'')
    print(f'  13th PEND_DOWNLINK status: 0x{st_over:02X}' if st_over is not None else '  13th: timeout')
    assert st_over == 0xE0, f'expected occupancy cap REFUSED (0xE0), got {st_over!r}'
    assert link.sensor_cmd(mac, 0, host.OWS_CMD_CANCEL, 0, b'') == 0x00

    u, pkts = trigger_and_pump(ser, link, 'event 1', 1.2)
    acks, datas = find_acks_and_datas(u)
    rsps = cmd_rsps_from(pkts)
    print(f'  after CANCEL -> ACKs: {acks}, CMD_RSPs: {len(rsps)}')
    assert acks and all(a.startswith('0200') for a in acks)
    assert not datas and not rsps


def case_reboot(ser, link, mac, _ctx):
    assert link.sensor_cmd(mac, 40, host.OWS_CMD_REBOOT, 0, b'') == 0x00
    u, pkts = trigger_and_pump(ser, link, 'event 0', 3.0)
    rsps = cmd_rsps_from(pkts)
    print(f'  CMD_RSPs: {rsps}')
    assert any(r['seq'] == 40 and r['op'] == host.OWS_CMD_REBOOT and r['status'] == host.OWS_CMD_OK for r in rsps)
    assert 'cmd reboot' in u, f'missing "cmd reboot" in UART:\n{u}'
    info = parse_sensor_info(ser.cmd('info', wait_s=0.5))
    print(f'  post-reboot sensor info: {info["raw"] if info else None}')
    assert info and info['mac'] == mac.decode() and info['state'] == 4


def case_legacy_info(ser, link, mac, _ctx):
    assert link.ows_call(host.OWS_SUB_REQ_SENSOR_INFO, mac, timeout=2.0) == b'\x00'
    u, pkts = trigger_and_pump(ser, link, 'event 1', 3.0)
    acks, _ = find_acks_and_datas(u)
    infos = sensor_infos_from(pkts)
    print(f'  UART ACKs: {acks}, SENSOR_INFO count: {len(infos)}')
    assert any(a.startswith('1200') for a in acks)
    assert any(mac in info for info in infos)


def case_ota_mid_cmd(ser, link, mac, ctx):
    fw_dir = ctx['fw_dir']
    if not fw_dir:
        raise RuntimeError('ota_mid_cmd requires --fw-dir containing sensor-launchpad-slot-{a,b}.raw')
    raw_a = fw_dir / 'sensor-launchpad-slot-a.raw'
    raw_b = fw_dir / 'sensor-launchpad-slot-b.raw'
    if not raw_a.exists() or not raw_b.exists():
        raise FileNotFoundError(f'missing slot .raw images in {fw_dir}')

    info_before = parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_before and info_before['slot'] in ('A', 'B') and info_before['version'] is not None, (
        f'sensor is not running a dual-slot image: {info_before}'
    )
    target_ver = info_before['version'] + 1
    target_slot = 'B' if info_before['slot'] == 'A' else 'A'

    # Ensure the inactive target slot is blank so resumable-OTA hash checks do not skip pages left over from an
    # earlier ota_mid_cmd run (which only erases page 0 when restoring the active slot).
    if find_openocd():
        print(f'  clearing inactive slot {target_slot} (56 KB) via OpenOCD for clean resumable OTA...')
        restore_slot_via_openocd(target_slot, full=True)
        time.sleep(1.5)

    with tempfile.TemporaryDirectory(prefix='ows-bench-ota-') as tmp:
        tmp_p = pathlib.Path(tmp)
        img_a = slot_image.make(raw_a.read_bytes(), ctx['board_name'], target_ver, slot='a')
        img_b = slot_image.make(raw_b.read_bytes(), ctx['board_name'], target_ver, slot='b')
        slot_image.validate_builds([img_a, img_b])
        (tmp_p / 'slot-a.img').write_bytes(img_a)
        (tmp_p / 'slot-b.img').write_bytes(img_b)

    builds = [img_a, img_b]

    def fields(img):
        return img[12:16][::-1] + img[16:20][::-1]

    offer = img_a[4:8][::-1] + img_a[8:12][::-1] + fields(img_a) + fields(img_b)
    assert link.ows_call(host.OWS_SUB_OTA_OFFER, mac + offer, timeout=2.0) == b'\x00', 'OTA offer refused'
    print(
        f'  staged v{target_ver} (slot {info_before["slot"]} v{info_before["version"]} -> slot {target_slot}); '
        'triggering plain A2...'
    )
    ser.cmd('event 0', wait_s=0.25)

    needs = 0
    mid_queued = False
    early_rsp = None
    ota_done = None
    t0 = time.time()
    deadline = t0 + 60.0
    max_end = t0 + 420.0

    while time.time() < min(deadline, max_end):
        m = link._read(0.15)
        if m is None or m['cmd'] != host.OWS_RSP or not m['payload']:
            continue
        sub_id, sub = m['payload'][0], m['payload'][1:]
        if sub_id == host.OWS_SUB_OTA_NEED and len(sub) == 14:
            rmac, slot = sub[:8], sub[8]
            off = int.from_bytes(sub[9:13], 'big')
            blen = sub[13]
            if rmac == mac and slot in (0, 1):
                needs += 1
                deadline = time.time() + 60.0
                chunk = builds[slot][off : off + blen]
                for pos in range(0, len(chunk), 32):
                    link.send_ows(host.OWS_SUB_OTA_DATA, (off + pos).to_bytes(4, 'big') + chunk[pos : pos + 32])
                if needs == 15 and not mid_queued:
                    mid_queued = True
                    link.send_ows(
                        host.OWS_SUB_SENSOR_CMD,
                        mac + bytes([50, host.OWS_CMD_PING, 0, len(b'post-ota')]) + b'post-ota',
                    )
                    print(f'  [block #{needs}, off={off}] queued mid-OTA PING (seq=50, "post-ota")')
                elif needs % 100 == 0:
                    print(f'  [block #{needs}, off={off}/{len(builds[slot])}] ({time.time() - t0:.1f}s)')
        elif sub_id == host.OWS_SUB_SENSOR_CMD and len(sub) == 1:
            print(f'  mid-OTA OWS_SUB_SENSOR_CMD status: 0x{sub[0]:02X}')
            assert sub[0] == 0x00
        elif sub_id == host.OWS_SUB_OTA_DONE and len(sub) >= 13:
            st_done = sub[8]
            ver_done = int.from_bytes(sub[9:13], 'big')
            print(f'  OTA_DONE status={st_done} ver={ver_done} in {time.time() - t0:.1f}s ({needs} blocks)')
            ota_done = (st_done, ver_done)
            break
        elif sub_id == host.OWS_SUB_SENSOR_CMD_RSP:
            rsp = parse_cmd_rsp(sub)
            if rsp['seq'] == 50:
                early_rsp = rsp

    assert mid_queued, 'OTA never reached block #15'
    assert early_rsp is None, f'mid-OTA PING fired before OTA_DONE: {early_rsp}'
    assert ota_done == (0, target_ver), f'OTA failed or wrong version: {ota_done}'
    elapsed = time.time() - t0
    assert needs > 0 and (elapsed / needs) < 2.0, f'OTA pacing regressed: {elapsed:.1f}s for {needs} blocks'

    post_rsp = next((r for r in cmd_rsps_from(collect_host(link, 4.0)) if r['seq'] == 50), None)
    if post_rsp is None:
        _, pkts_after = trigger_and_pump(ser, link, 'event 1', 1.5)
        post_rsp = next((r for r in cmd_rsps_from(pkts_after) if r['seq'] == 50), None)
    print(f'  post-OTA PING CMD_RSP: {post_rsp}')
    assert post_rsp is not None and post_rsp['status'] == host.OWS_CMD_OK and post_rsp['data'] == b'post-ota'

    info_after = parse_sensor_info(ser.cmd('info', wait_s=0.5))
    print(f'  post-OTA sensor info: {info_after["raw"] if info_after else None}')
    assert info_after and info_after['slot'] == target_slot and info_after['version'] == target_ver

    if ctx['restore_slot']:
        print(f'  restoring original slot {info_before["slot"]} by erasing slot {target_slot} header via OpenOCD...')
        restore_slot_via_openocd(target_slot)
        time.sleep(1.5)
        info_restored = parse_sensor_info(ser.cmd('info', wait_s=0.5))
        print(f'  restored sensor info: {info_restored["raw"] if info_restored else None}')
        assert info_restored and info_restored['slot'] == info_before['slot']


def case_ota_resumable(ser, link, mac, ctx):
    """End-to-end HIL test for #134: battery defer + detail_mv + +150 mV hysteresis, reboot resume, RF loss resume."""
    fw_dir = ctx['fw_dir']
    if not fw_dir:
        raise RuntimeError('ota_resumable requires --fw-dir containing sensor-launchpad-slot-{a,b}.raw')
    raw_a = fw_dir / 'sensor-launchpad-slot-a.raw'
    raw_b = fw_dir / 'sensor-launchpad-slot-b.raw'
    if not raw_a.exists() or not raw_b.exists():
        raise FileNotFoundError(f'missing slot .raw images in {fw_dir}')

    info_before = parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_before and info_before['slot'] in ('A', 'B') and info_before['version'] is not None, (
        f'sensor is not running a dual-slot image: {info_before}'
    )
    target_ver = info_before['version'] + 1
    target_slot = 'B' if info_before['slot'] == 'A' else 'A'

    # Ensure the inactive target slot is blank so resumable-OTA hash checks do not skip pages left over from an
    # earlier ota_mid_cmd run (which only erases page 0 when restoring the active slot).
    if find_openocd():
        print(f'  clearing inactive slot {target_slot} (56 KB) via OpenOCD for clean resumable OTA...')
        restore_slot_via_openocd(target_slot, full=True)
        time.sleep(1.5)

    img_a = slot_image.make(raw_a.read_bytes(), ctx['board_name'], target_ver, slot='a')
    img_b = slot_image.make(raw_b.read_bytes(), ctx['board_name'], target_ver, slot='b')
    slot_image.validate_builds([img_a, img_b])
    builds = [img_a, img_b]

    def fields(img):
        return img[12:16][::-1] + img[16:20][::-1]

    offer = img_a[4:8][::-1] + img_a[8:12][::-1] + fields(img_a) + fields(img_b)

    def run_attempt(stop_at_off=None, on_stop=None, timeout_s=420.0):
        assert link.ows_call(host.OWS_SUB_OTA_OFFER, mac + offer, timeout=2.0) == b'\x00', 'OTA offer refused'
        ser.cmd('event 0', wait_s=0.25)
        first_off = None
        needs = 0
        stopped = False
        t0 = time.time()
        deadline = t0 + timeout_s
        while time.time() < deadline:
            m = link._read(0.15)
            if m is None or m['cmd'] != host.OWS_RSP or not m['payload']:
                continue
            sub_id, sub = m['payload'][0], m['payload'][1:]
            if sub_id == host.OWS_SUB_OTA_NEED and len(sub) == 14:
                rmac, slot = sub[:8], sub[8]
                off = int.from_bytes(sub[9:13], 'big')
                blen = sub[13]
                if rmac == mac and slot in (0, 1):
                    if first_off is None:
                        first_off = off
                    needs += 1
                    if stop_at_off is not None and off >= stop_at_off and not stopped:
                        stopped = True
                        if on_stop is not None:
                            on_stop(off, needs)
                            # Serve this block too if on_stop triggered a battery defer so sensor hits ota_write
                            if on_stop.__name__ == 'trigger_bat_defer':
                                chunk = builds[slot][off : off + blen]
                                for pos in range(0, len(chunk), 32):
                                    link.send_ows(
                                        host.OWS_SUB_OTA_DATA,
                                        (off + pos).to_bytes(4, 'big') + chunk[pos : pos + 32],
                                    )
                        continue
                    if stopped:
                        continue
                    chunk = builds[slot][off : off + blen]
                    for pos in range(0, len(chunk), 32):
                        link.send_ows(
                            host.OWS_SUB_OTA_DATA,
                            (off + pos).to_bytes(4, 'big') + chunk[pos : pos + 32],
                        )
                    if needs % 100 == 0:
                        print(f'    [block #{needs}, off={off}/{len(builds[slot])}] ({time.time() - t0:.1f}s)')
            elif sub_id == host.OWS_SUB_OTA_DONE and len(sub) >= 13:
                st_done = sub[8]
                ver_done = int.from_bytes(sub[9:13], 'big')
                detail = int.from_bytes(sub[13:15], 'big') if len(sub) >= 15 else None
                return st_done, ver_done, detail, first_off, needs
        raise AssertionError(f'OTA attempt timed out after {timeout_s}s (first_off={first_off}, needs={needs})')

    try:
        # Phase A: write pages 0..1 (>= 8192 B), then fake battery low -> OTA_DEFERRED_BATTERY (5) + detail=1700
        def trigger_bat_defer(off, needs):
            print(f'  [Phase A] at off={off} ({needs} blocks), injecting bat fake 1700...')
            out = ser.cmd('bat fake 1700', wait_s=0.2)
            assert 'ok' in out, f'bat fake 1700 failed: {out!r}'

        st, ver, detail, first_off, needs = run_attempt(stop_at_off=8192, on_stop=trigger_bat_defer)
        print(f'  [Phase A] OTA_DONE status={st} ver={ver} detail={detail} first_off={first_off} needs={needs}')
        assert st == 5 and ver == target_ver, f'expected OTA_DEFERRED_BATTERY (5), got {(st, ver, detail)}'
        if detail is not None:
            assert detail == 1700, f'expected detail_mv=1700, got {detail}'

        # Phase A2: hysteresis check at 1900 mV (>= 1800 mV floor, < 1950 mV hysteresis) -> still status 5
        assert 'ok' in ser.cmd('bat fake 1900', wait_s=0.2)
        st, ver, detail, first_off, needs = run_attempt(timeout_s=30.0)
        print(f'  [Phase A2] hysteresis at 1900 mV -> status={st} detail={detail} needs={needs}')
        assert st == 5 and ver == target_ver and needs == 0, f'hysteresis did not defer: {(st, ver, detail, needs)}'
        if detail is not None:
            assert detail == 1900, f'expected detail_mv=1900, got {detail}'

        # Phase B: hard reboot (RAM + hysteresis wiped) -> verify old slot boots -> resume from flash (>= 8192),
        # then simulate RF loss at off >= 16384 -> OTA_DONE_GAVE_UP (3)
        print('  [Phase B] resetting LaunchPad mid-OTA (RAM lost)...')
        ser.cmd('reset', wait_s=0.3)
        time.sleep(1.5)
        info_mid = parse_sensor_info(ser.cmd('info', wait_s=0.5))
        print(f'  [Phase B] post-reset sensor info: {info_mid["raw"] if info_mid else None}')
        assert info_mid and info_mid['slot'] == info_before['slot'] and info_mid['version'] == info_before['version']

        def trigger_rf_loss(off, needs):
            print(f'  [Phase B] at off={off} ({needs} blocks), withholding blocks to simulate RF loss...')

        st, ver, detail, first_off, needs = run_attempt(stop_at_off=16384, on_stop=trigger_rf_loss)
        print(f'  [Phase B] RF loss -> status={st} first_off={first_off} needs={needs}')
        assert first_off is not None and first_off >= 8192, f'did not resume after reboot: first_off={first_off}'
        assert st == 3 and ver == target_ver, f'expected OTA_DONE_GAVE_UP (3), got {(st, ver)}'

        # Phase C: resume from >= 16384 to completion -> OTA_DONE_OK (0) and boots target_slot v{target_ver}
        st, ver, detail, first_off, needs = run_attempt()
        print(f'  [Phase C] resumed completion -> status={st} ver={ver} first_off={first_off} needs={needs}')
        assert first_off is not None and first_off >= 16384, f'did not resume after RF loss: first_off={first_off}'
        assert st == 0 and ver == target_ver, f'resumed OTA failed: {(st, ver)}'

        time.sleep(1.5)
        info_after = parse_sensor_info(ser.cmd('info', wait_s=0.5))
        print(f'  [Phase C] post-OTA sensor info: {info_after["raw"] if info_after else None}')
        assert info_after and info_after['slot'] == target_slot and info_after['version'] == target_ver

        if ctx['restore_slot']:
            print(
                f'  restoring original slot {info_before["slot"]} by erasing slot {target_slot} header via OpenOCD...'
            )
            restore_slot_via_openocd(target_slot)
            time.sleep(1.5)
            info_restored = parse_sensor_info(ser.cmd('info', wait_s=0.5))
            print(f'  restored sensor info: {info_restored["raw"] if info_restored else None}')
            assert info_restored and info_restored['slot'] == info_before['slot']
    finally:
        ser.cmd('bat fake off', wait_s=0.2)


def case_cfg_tlv(ser, link, mac, _ctx):
    # 1. CFG_LIST (full + paginated)
    assert link.sensor_cmd(mac, 60, host.OWS_CMD_CFG_LIST, 0, b'') == 0x00
    assert link.sensor_cmd(mac, 61, host.OWS_CMD_CFG_LIST, 0, bytes([host.OWS_CFG_HEARTBEAT_SEC])) == 0x00
    _, pkts = trigger_and_pump(ser, link, 'event 1', 2.5)
    rsps = {r['seq']: r for r in cmd_rsps_from(pkts)}
    print(f'  CFG_LIST rsps: { {k: (v["status"], v["data"].hex()) for k, v in rsps.items()} }')
    assert 60 in rsps and rsps[60]['status'] == host.OWS_CMD_OK and len(rsps[60]['data']) >= 9
    assert rsps[60]['data'][0] == host.ows_tlv_hdr(host.OWS_TLV_SZ_1, host.OWS_CFG_TYPE)
    assert 61 in rsps and rsps[61]['status'] == host.OWS_CMD_OK
    assert rsps[61]['data'][0] == host.ows_tlv_hdr(host.OWS_TLV_SZ_2, host.OWS_CFG_HEARTBEAT_SEC)

    # 2. CFG_SET: single-frame BE TLV (invert=1, pull=none, debounce=100, heartbeat=300, low_bat=2100, ota_min=2600)
    set_payload = host.ows_tlv_encode(
        [
            (host.OWS_CFG_INVERT, 1, host.OWS_TLV_SZ_1),
            (host.OWS_CFG_PULL, 1, host.OWS_TLV_SZ_1),
            (host.OWS_CFG_DEBOUNCE_MS, 100, host.OWS_TLV_SZ_2),
            (host.OWS_CFG_HEARTBEAT_SEC, 300, host.OWS_TLV_SZ_2),
            (host.OWS_CFG_LOW_BAT_WARN_MV, 2100, host.OWS_TLV_SZ_2),
            (host.OWS_CFG_OTA_MIN_MV, 2600, host.OWS_TLV_SZ_2),
            (host.OWS_CFG_BAT_DEBUG_SEC, 60, host.OWS_TLV_SZ_2),
        ]
    )
    assert link.sensor_cmd(mac, 62, host.OWS_CMD_CFG_SET, 0, set_payload) == 0x00
    _, pkts = trigger_and_pump(ser, link, 'event 0', 2.5)
    rsp_set = next((r for r in cmd_rsps_from(pkts) if r['seq'] == 62), None)
    assert rsp_set and rsp_set['status'] == host.OWS_CMD_OK
    dec_set = dict((pid, val) for pid, val, _ in host.ows_tlv_decode(rsp_set['data']))
    print(f'  CFG_SET echoed: {dec_set}')
    assert dec_set.get(host.OWS_CFG_INVERT) == 1 and dec_set.get(host.OWS_CFG_PULL) == 1
    assert dec_set.get(host.OWS_CFG_DEBOUNCE_MS) == 100 and dec_set.get(host.OWS_CFG_HEARTBEAT_SEC) == 300

    # 3. Clamping + CFG_GET (including unknown ID 61 -> size_code=0) + persistence across REBOOT
    clamp_payload = host.ows_tlv_encode(
        [
            (host.OWS_CFG_HEARTBEAT_SEC, 60000, host.OWS_TLV_SZ_2),
            (host.OWS_CFG_OTA_MIN_MV, 1500, host.OWS_TLV_SZ_2),
        ]
    )
    assert link.sensor_cmd(mac, 63, host.OWS_CMD_CFG_SET, 0, clamp_payload) == 0x00
    assert link.sensor_cmd(mac, 64, host.OWS_CMD_REBOOT, 0, b'') == 0x00
    u, pkts = trigger_and_pump(ser, link, 'event 1', 3.0)
    rsps = {r['seq']: r for r in cmd_rsps_from(pkts)}
    assert 63 in rsps and rsps[63]['status'] == host.OWS_CMD_OK
    dec_clamp = dict((pid, val) for pid, val, _ in host.ows_tlv_decode(rsps[63]['data']))
    print(f'  CFG_SET clamped: {dec_clamp}')
    assert dec_clamp.get(host.OWS_CFG_HEARTBEAT_SEC) == 18000
    assert dec_clamp.get(host.OWS_CFG_OTA_MIN_MV) >= 1700
    assert 64 in rsps and rsps[64]['status'] == host.OWS_CMD_OK
    assert 'cmd reboot' in u

    # Read back after reboot to prove (NV_CFG, 0) & (NV_CFG, 1) persisted on real flash
    get_ids = bytes([host.OWS_CFG_PULL, host.OWS_CFG_DEBOUNCE_MS, host.OWS_CFG_HEARTBEAT_SEC, 61])
    assert link.sensor_cmd(mac, 65, host.OWS_CMD_CFG_GET, 0, get_ids) == 0x00
    _, pkts = trigger_and_pump(ser, link, 'event 0', 2.5)
    rsp_get = next((r for r in cmd_rsps_from(pkts) if r['seq'] == 65), None)
    assert rsp_get and rsp_get['status'] == host.OWS_CMD_OK
    dec_get = dict((pid, val) for pid, val, _ in host.ows_tlv_decode(rsp_get['data']))
    print(f'  post-reboot CFG_GET: {dec_get}')
    assert dec_get.get(host.OWS_CFG_PULL) == 1 and dec_get.get(host.OWS_CFG_DEBOUNCE_MS) == 100
    assert dec_get.get(host.OWS_CFG_HEARTBEAT_SEC) == 18000
    assert dec_get.get(61) is None and 61 in dec_get

    # 4. Clean up via OWS_CFG_RESET_ALL so the bench LaunchPad stays at board defaults
    rst_payload = host.ows_tlv_encode([(host.OWS_CFG_RESET_ALL, None, host.OWS_TLV_SZ_0)])
    assert link.sensor_cmd(mac, 66, host.OWS_CMD_CFG_SET, 0, rst_payload) == 0x00
    _, pkts = trigger_and_pump(ser, link, 'event 1', 2.5)
    rsp_rst = next((r for r in cmd_rsps_from(pkts) if r['seq'] == 66), None)
    assert rsp_rst and rsp_rst['status'] == host.OWS_CMD_OK


CASE_FUNCS = {
    'idle_a2': case_idle_a2,
    'unknown_mac': case_unknown_mac,
    'ping': case_ping,
    'multi_drain': case_multi_drain,
    'cap_cancel': case_cap_cancel,
    'reboot': case_reboot,
    'legacy_info': case_legacy_info,
    'cfg_tlv': case_cfg_tlv,
    'ota_mid_cmd': case_ota_mid_cmd,
    'ota_resumable': case_ota_resumable,
}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--dongle', default='dongle', help='Gateway device path or "dongle" (auto-detect /dev/hidraw*)')
    ap.add_argument('--dongle-mac', default=None, help='Expected gateway MAC (8-char ASCII) to verify after handshake')
    ap.add_argument('--sensor-tty', default=None, help='LaunchPad sensor UART (/dev/ttyACM*); auto-detected if omitted')
    ap.add_argument(
        '--sensor-mac', default=None, help='Expected LaunchPad sensor MAC (8-char ASCII) to select/verify over UART'
    )
    ap.add_argument(
        '--fw-dir',
        default=None,
        help='Directory with sensor-launchpad-slot-{a,b}.raw for ota_mid_cmd (default: build/fw/firmware if present)',
    )
    ap.add_argument('--board-name', default='LAUNCHXL-CC1310', help='Board name stamped into temporary OTA slot images')
    ap.add_argument('--skip-ota', action='store_true', help='Skip ota_mid_cmd (~25 s fast regression)')
    ap.add_argument('--cases', default=None, help=f'Comma-separated subset of: {",".join(ALL_CASES)}')
    ap.add_argument('--restore-slot', action='store_true', help='Erase upgraded slot via OpenOCD after ota_mid_cmd')
    args = ap.parse_args()

    if args.cases:
        selected = [c.strip() for c in args.cases.split(',') if c.strip()]
        unknown = [c for c in selected if c not in CASE_FUNCS]
        if unknown:
            ap.error(f'unknown case(s): {", ".join(unknown)}')
    else:
        selected = [c for c in ALL_CASES if not (args.skip_ota and c in ('ota_mid_cmd', 'ota_resumable'))]

    fw_dir = pathlib.Path(args.fw_dir) if args.fw_dir else (ROOT / 'build' / 'fw' / 'firmware')
    if not (fw_dir / 'sensor-launchpad-slot-a.raw').exists():
        fw_dir = None
        if any(c in selected for c in ('ota_mid_cmd', 'ota_resumable')) and not args.cases:
            print('Note: no sensor-launchpad-slot-{a,b}.raw found; skipping OTA cases (pass --fw-dir to include them).')
            selected = [c for c in selected if c not in ('ota_mid_cmd', 'ota_resumable')]

    ser, sinfo = detect_sensor_tty(args.sensor_tty, expected_mac=args.sensor_mac)
    link = host_link.HostLink(args.dongle)
    try:
        print(f'=== Bench HIL Setup (dongle={link.port}, sensor={ser.path}) ===')
        hs = link.handshake()
        gw_mac = hs['mac'].decode('ascii', 'replace').upper()
        if args.dongle_mac and gw_mac != args.dongle_mac.upper():
            raise RuntimeError(f'gateway MAC mismatch: got {gw_mac}, expected {args.dongle_mac.upper()}')
        bi = link.build_info()
        wanted = host.FLAG_DEDUP | host.FLAG_OTA | host.FLAG_ANNOUNCE
        flags_on, flags_sup = link.flags(wanted)
        assert flags_on == wanted, f'failed to enable gateway flags: on={flags_on:#x} sup={flags_sup:#x}'
        sensors = link.sensors()
        mac = sinfo['mac'].encode('ascii')
        print(f'  Gateway: MAC={gw_mac} build={bi}')
        print(f'  Sensor : {sinfo["raw"]}')
        assert mac in sensors, f'sensor {sinfo["mac"]} is not paired to gateway ({[s.decode() for s in sensors]})'

        link.ota_cancel()
        assert link.sensor_cmd(mac, 0, host.OWS_CMD_CANCEL) == 0x00
        collect_host(link, 0.3)

        ctx = {'fw_dir': fw_dir, 'board_name': args.board_name, 'restore_slot': args.restore_slot}
        for idx, name in enumerate(selected, 1):
            print(f'\n=== [{idx}/{len(selected)}] {name} ===')
            CASE_FUNCS[name](ser, link, mac, ctx)
            print(f'  PASS {name}')

        print(f'\nALL {len(selected)}/{len(selected)} BENCH HIL CASES PASSED!')
    finally:
        link.close()
        ser.close()


if __name__ == '__main__':
    main()
