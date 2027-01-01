#!/usr/bin/env python3
"""Automated hardware-in-the-loop (HIL) RF E2E test suite for the OpenWyzeSense secured radio link (#28).

Exercises real 906.8 MHz RF link-layer integrity & encryption (AES-CCM / AES-CMAC, 0x4F envelope) between a Wyze USB
dongle running our gateway firmware and a CC1310 LaunchPad running our sensor firmware.

    uv run python tools/bench_secure_test.py
    uv run python tools/bench_secure_test.py --dongle-mac 77A85A36 --sensor-mac 77FED830
    uv run python tools/bench_secure_test.py --with-ota --fw-dir build/fw/firmware --restore-slot

Test cases:
  1. pair_secure             Push K_net (0x53F0 0x07), pair LaunchPad -> A6_OURS_SECURE + SL_SESSION + NV secure bit
  2. sealed_events           Trigger open/close A2 events -> delivered to host as 0x5319 alarms over sealed SL_FRAME
  3. sealed_downlink         Queue OWS_CMD_PING + OWS_CMD_REQ_INFO -> FP=1 -> sealed C6 -> sealed C7 + C4 SENSOR_INFO
  4. sealed_cfg_tlv          Encrypted runtime TLV config round-trip over sealed link
  5. sensor_restart          OWS_CMD_REBOOT over sealed link -> NV key preserved, fresh SL_HELLO/SL_SESSION
  6. gw_restart_repush       Gateway ROM reset (RAM cleared) -> NV secure bit persisted, re-push K_net -> resync
  7. wrong_key_reject        Gateway ROM reset + wrong K_net -> events rejected; re-push right K_net -> recovers
  8. checkin_backoff_clear   Short-press check-in ('ota' console cmd) clears SL_HELLO backoff immediately (#175)
  9. unkeyed_outage_and_wdt  Unkeyed outage (bat_debug=30s + fake low Vdd) + RF reopen + hardware WDT recovery
 10. sealed_ota              (--with-ota) Sealed V1 OTA + mid-OTA PING + OWS_CMD_ROLLBACK + 2nd rollback refused
 11. sealed_ota_delta        (--with-ota) Sealed OTA_CAP_DELTA + mid-OTA PING + authenticated rollback
 Optional:
  -  motion_offline_backoff  (--with-motion-backoff) Offline motion PIR edges must not expedite SL_HELLO backoff
"""

import argparse
import os
import pathlib
import re
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'reference'))

import bench_test  # noqa: E402
import host_link  # noqa: E402
import sbl_common  # noqa: E402
import slot_image  # noqa: E402
from wyzesense_ref import app, host  # noqa: E402

A6_OURS_CMD = 1 << 3
A6_OURS_SECURE = 1 << 4
OWS_NV_SENSOR_SECURE = 0x01
CONTACT = 0x01

DEFAULT_CASES = [
    'pair_secure',
    'sealed_events',
    'sealed_downlink',
    'sealed_cfg_tlv',
    'sensor_restart',
    'gw_restart_repush',
    'wrong_key_reject',
    'checkin_backoff_clear',
    'unkeyed_outage_and_wdt',
    'event_survives_heartbeats',
]
ALL_CASES = DEFAULT_CASES + ['sealed_ota', 'sealed_ota_delta']

GW_OURS_RE = re.compile(r'gw ours ([0-9A-Fa-f]{4})')


def open_gateway(port_arg, expected_mac=None):
    link = host_link.HostLink(port_arg)
    hs = link.handshake()
    gw_mac = hs['mac'].decode('ascii', 'replace').upper()
    if expected_mac and gw_mac != expected_mac.upper():
        link.close()
        raise RuntimeError(f'gateway MAC mismatch: got {gw_mac}, expected {expected_mac.upper()}')
    link.send(host.TIME_SYNC, int(time.time() * 1000).to_bytes(8, 'big'))
    return link, gw_mac


def enable_gw_flags(link):
    wanted = host.FLAG_DEDUP | host.FLAG_OTA | host.FLAG_ANNOUNCE
    res = link.flags(wanted)
    assert res and res[0] == wanted, f'failed to set gateway flags: {res!r}'


def restart_gateway_chip(hidraw_path):
    """Reset the CC1310 gateway via its ROM bootloader (clears RAM K_net & sessions; NV flash intact)."""
    with open(hidraw_path, 'r+b', buffering=0) as f:
        sbl_common.enter(f)
        sbl_common.sbl_cmd(f, sbl_common.CMD_RESET)
    time.sleep(2.5)


def nv_sensor_flags(link, mac):
    """Query OWS_NV_GET_SENSOR (3-byte form) to read the persisted secure flag for `mac`."""
    first = link.ows_call(host.OWS_SUB_NV_IMPORT, bytes([host.OWS_NV_GET_SENSOR, 0, 1]), timeout=2.0)
    assert first and len(first) >= 4 and first[0] == host.OWS_NV_GET_SENSOR, f'bad GET_SENSOR: {first!r}'
    count = first[2]
    for idx in range(count):
        r = (
            first
            if idx == 0
            else link.ows_call(host.OWS_SUB_NV_IMPORT, bytes([host.OWS_NV_GET_SENSOR, idx, 1]), timeout=2.0)
        )
        if r and len(r) == 18 and r[0] == host.OWS_NV_GET_SENSOR and r[1] == 0x00 and r[6:14] == mac:
            return r[17]
    return None


def case_motion_offline_backoff(ctx):
    """Verify motion PIR triggers during an offline outage do not expedite SL_HELLO backoff (PR #197)."""
    ser, mac, right_key = ctx['ser'], ctx['mac'], ctx['net_key']
    link = reopen_after_gw_restart(ctx, push_key=right_key)
    pair_launchpad(ser, link, mac, expect_secure=True, sensor_type=0x02)
    try:
        link = reopen_after_gw_restart(ctx, push_key=None)
        ser.cmd('pir 1', wait_s=0.2)
        ser.cmd('pir 0', wait_s=0.2)
        # Advance past first two backoff steps (500 ms, 60 s) so sensor sits in a long backoff (>=5 min).
        time.sleep(6.0)
        _, tx0 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
        time.sleep(65.0)
        _, tx1 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
        ser.cmd('pir 1', wait_s=0.2)
        ser.cmd('pir 0', wait_s=0.2)
        time.sleep(5.0)
        _, tx2 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
        assert tx2 == tx1, f'motion PIR expedited offline SL_HELLO backoff: tx {tx1} -> {tx2} (baseline {tx0})'
        print(f'  motion offline backoff held: tx unchanged ({tx1} -> {tx2}) across PIR trigger after 65 s')
    finally:
        link = reopen_after_gw_restart(ctx, push_key=right_key)
        pair_launchpad(ser, link, mac, expect_secure=True, sensor_type=CONTACT)


def pair_launchpad(ser, link, mac, expect_secure=True, sensor_type=CONTACT):
    """Pair the LaunchPad bench sensor to the gateway and wait for join completion."""
    if mac in link.sensors():
        link.call(host.DELETE_SENSOR, mac)
    ser.cmd('leave', wait_s=0.4)
    ser.cmd(f'type {sensor_type:02X}', wait_s=0.3)

    assert link.call(host.SET_SCAN, b'\x01')[0]['payload'] == b'', 'SET_SCAN(1) failed'
    try:
        ser.write(b'join\r\n')
        scan = link.wait_for(host.SCAN_RESULT, 15)
        assert scan and scan[0]['payload'][1:9] == mac, f'no SCAN_RESULT for {mac.decode()}: {scan!r}'
        assert link.call(host.GET_R1, mac + app.R1_TOKEN, timeout=10), 'no R1 reply'
    finally:
        link.call(host.SET_SCAN, b'\x00')

    assert link.call(host.VERIFY_SENSOR, mac + b'\xff\x04')[0]['payload'] == b'', 'VERIFY_SENSOR failed'

    deadline = time.time() + 20.0
    last_info = ''
    while time.time() < deadline:
        bench_test.collect_host(link, 0.5)
        last_info = ser.cmd('info', wait_s=0.4)
        if 'state 4' in last_info and (not expect_secure or ' secure session' in last_info):
            return last_info
    raise AssertionError(
        f'sensor did not reach expected post-join state (expect_secure={expect_secure}): {last_info!r}'
    )


def alarms_for(pkts, mac, msg_type=0xA2):
    out = []
    for p in pkts:
        if p['cmd'] == host.ALARM:
            pt = host.parse_alarm(p['payload'])['plaintext']
            if pt[0] == msg_type and pt[1:9] == mac:
                out.append(pt)
    return out


def wait_for_event(ser, link, mac, state, timeout_s=6.0):
    u, pkts = bench_test.trigger_and_pump(ser, link, f'event {state}', duration_s=timeout_s)
    hits = alarms_for(pkts, mac, 0xA2)
    return u, pkts, hits


def case_pair_secure(ctx):
    ser, link, mac = ctx['ser'], ctx['link'], ctx['mac']
    key = ctx['net_key']

    has_before = link.net_key()
    print(f'  net_key before push: {has_before}')
    assert link.net_key(key) is True, 'gateway did not accept OWS_SUB_NET_KEY'
    assert link.net_key() is True, 'gateway did not report has_key=True'
    enable_gw_flags(link)

    info = pair_launchpad(ser, link, mac, expect_secure=True)
    line = next((ln for ln in info.splitlines() if 'info ' in ln), info.strip())
    print(f'  LaunchPad after secure pair: {line}')
    m = GW_OURS_RE.search(line)
    assert m, f'missing "gw ours" in info: {line}'
    feats = int(m.group(1), 16)
    assert feats & A6_OURS_SECURE, f'A6_OURS_SECURE (0x{A6_OURS_SECURE:04X}) missing in 0x{feats:04X}'
    assert feats & A6_OURS_CMD, f'A6_OURS_CMD (0x{A6_OURS_CMD:04X}) missing in 0x{feats:04X}'
    assert ' secure session' in line, f'no secure session established: {line}'

    nv_flags = nv_sensor_flags(link, mac)
    nv_str = f'0x{nv_flags:02X}' if nv_flags is not None else 'not found'
    print(f'  Gateway NV sensor flags for {mac.decode()}: {nv_str}')
    assert nv_flags is not None and (nv_flags & OWS_NV_SENSOR_SECURE), f'NV secure bit not set: {nv_flags!r}'


def case_sealed_events(ctx):
    ser, link, mac = ctx['ser'], ctx['link'], ctx['mac']

    for state in (1, 0):
        _, _, hits = wait_for_event(ser, link, mac, state, timeout_s=2.5)
        assert hits and hits[-1][14] == state, f'expected sealed A2 state={state}, got {hits}'
        print(f'  sealed event {state} delivered (seq={hits[-1][15] << 8 | hits[-1][16]})')

    info = ser.cmd('info', wait_s=0.4)
    assert ' secure session' in info, f'lost secure session: {info}'


def case_sealed_downlink(ctx):
    ser, link, mac = ctx['ser'], ctx['link'], ctx['mac']

    assert link.sensor_cmd(mac, 1, host.OWS_CMD_PING, 0, b'sec-ping') == 0x00
    assert link.sensor_cmd(mac, 2, host.OWS_CMD_REQ_INFO, 0, b'') == 0x00

    u, pkts = bench_test.trigger_and_pump(ser, link, 'event 1', duration_s=3.0)
    acks, datas = bench_test.find_acks_and_datas(u)
    rsps = bench_test.cmd_rsps_from(pkts)
    infos = bench_test.sensor_infos_from(pkts)
    rsp_summary = [(r['seq'], hex(r['op']), r['status'], r['data']) for r in rsps]
    print(f'  UART ACKs: {acks}, DATAs: {len(datas)}, CMD_RSPs: {rsp_summary}, INFOs: {len(infos)}')

    assert any(a.startswith('1200') for a in acks), f'expected FP=1 ACK on sealed report, got {acks}'
    assert len(rsps) == 2, f'expected 2 sealed CMD_RSPs, got {rsps}'
    assert rsps[0]['seq'] == 1 and rsps[0]['op'] == host.OWS_CMD_PING and rsps[0]['status'] == host.OWS_CMD_OK
    assert rsps[0]['data'] == b'sec-ping'
    assert rsps[1]['seq'] == 2 and rsps[1]['op'] == host.OWS_CMD_REQ_INFO and rsps[1]['status'] == host.OWS_CMD_OK
    matched_infos = [info for info in infos if mac in info]
    assert matched_infos, 'sealed REQ_INFO did not deliver OWS_SUB_SENSOR_INFO (0x24)'
    assert len(matched_infos[0]) >= 19 and (matched_infos[0][18] & (1 << 5)), (
        f'expected secured flag (bit 5) in APP_OWS_INFO flags byte, got 0x{matched_infos[0][18]:02x}'
    )


def case_sealed_cfg_tlv(ctx):
    ser, link, mac = ctx['ser'], ctx['link'], ctx['mac']

    # Sealed CFG_LIST + CFG_SET + CFG_GET + RESET_ALL over AES-CCM SL_FRAME
    assert link.sensor_cmd(mac, 70, host.OWS_CMD_CFG_LIST, 0, b'') == 0x00
    set_payload = host.ows_tlv_encode(
        [
            (host.OWS_CFG_PULL, 1, host.OWS_TLV_SZ_1),
            (host.OWS_CFG_HEARTBEAT_SEC, 300, host.OWS_TLV_SZ_2),
        ]
    )
    assert link.sensor_cmd(mac, 71, host.OWS_CMD_CFG_SET, 0, set_payload) == 0x00
    get_ids = bytes([host.OWS_CFG_PULL, host.OWS_CFG_HEARTBEAT_SEC])
    assert link.sensor_cmd(mac, 72, host.OWS_CMD_CFG_GET, 0, get_ids) == 0x00
    rst_payload = host.ows_tlv_encode([(host.OWS_CFG_RESET_ALL, None, host.OWS_TLV_SZ_0)])
    assert link.sensor_cmd(mac, 73, host.OWS_CMD_CFG_SET, 0, rst_payload) == 0x00

    _, pkts = bench_test.trigger_and_pump(ser, link, 'event 0', duration_s=4.0)
    rsps = {r['seq']: r for r in bench_test.cmd_rsps_from(pkts)}
    print(f'  sealed CFG rsps: { {k: (v["status"], v["data"].hex()) for k, v in rsps.items()} }')
    assert 70 in rsps and rsps[70]['status'] == host.OWS_CMD_OK and len(rsps[70]['data']) >= 9
    assert 71 in rsps and rsps[71]['status'] == host.OWS_CMD_OK
    assert 72 in rsps and rsps[72]['status'] == host.OWS_CMD_OK
    dec_get = dict((pid, val) for pid, val, _ in host.ows_tlv_decode(rsps[72]['data']))
    assert dec_get.get(host.OWS_CFG_PULL) == 1 and dec_get.get(host.OWS_CFG_HEARTBEAT_SEC) == 300
    assert 73 in rsps and rsps[73]['status'] == host.OWS_CMD_OK


def case_sensor_restart(ctx):
    ser, link, mac = ctx['ser'], ctx['link'], ctx['mac']

    assert link.sensor_cmd(mac, 3, host.OWS_CMD_REBOOT, 0, b'') == 0x00
    u, pkts = bench_test.trigger_and_pump(ser, link, 'event 0', duration_s=3.0)
    rsps = bench_test.cmd_rsps_from(pkts)
    print(f'  sealed REBOOT CMD_RSPs: {rsps}')
    assert any(r['seq'] == 3 and r['op'] == host.OWS_CMD_REBOOT and r['status'] == host.OWS_CMD_OK for r in rsps)
    assert 'cmd reboot' in u, f'missing "cmd reboot" in UART:\n{u}'

    info = ser.cmd('info', wait_s=0.5)
    line = next((ln for ln in info.splitlines() if 'info ' in ln), info.strip())
    print(f'  post-reboot LaunchPad: {line}')
    assert 'state 4' in line and (' secure key' in line or ' secure session' in line), line

    # Send state=0 (counter=1 after reboot) so plaintext differs from case_sealed_events's (state=1, counter=1)
    # within GW_FLAG_DEDUP's 30 s window.
    _, _, hits = wait_for_event(ser, link, mac, 0, timeout_s=5.0)
    assert hits and hits[-1][14] == 0, 'no sealed event after sensor reboot'
    info2 = ser.cmd('info', wait_s=0.4)
    assert ' secure session' in info2, f'session did not re-establish after sensor reboot: {info2}'
    print('  sensor rebooted, kept NV key, re-established session, and delivered event 0')


def reopen_after_gw_restart(ctx, push_key=None):
    hidraw = ctx['hidraw_path']
    ctx['link'].close()
    ctx['link'] = None
    restart_gateway_chip(hidraw)
    link, _ = open_gateway(hidraw, expected_mac=ctx['gw_mac'])
    ctx['link'] = link
    assert link.net_key() is False, 'gateway unexpectedly retained K_net across reset'
    if push_key is not None:
        assert link.net_key(push_key) is True, 'gateway rejected K_net after reset'
    enable_gw_flags(link)
    return link


def case_gw_restart_repush(ctx):
    ser, mac, key = ctx['ser'], ctx['mac'], ctx['net_key']

    link = reopen_after_gw_restart(ctx, push_key=key)
    nv_flags = nv_sensor_flags(link, mac)
    print(f'  after GW restart: net_key pushed, NV flags=0x{nv_flags:02X}' if nv_flags is not None else '  NV missing')
    assert nv_flags is not None and (nv_flags & OWS_NV_SENSOR_SECURE), 'NV secure bit lost across GW restart'

    hits = []
    for state in (0, 1, 0):
        _, _, hits = wait_for_event(ser, link, mac, state, timeout_s=4.5)
        if hits:
            print(f'  post-GW-restart event {state} delivered after automatic session resync')
            break
    assert hits, 'no event arrived after gateway restart + K_net re-push'
    info = ser.cmd('info', wait_s=0.4)
    assert ' secure session' in info, f'session did not recover after GW restart: {info}'


def case_wrong_key_reject(ctx):
    ser, mac, right_key = ctx['ser'], ctx['mac'], ctx['net_key']
    wrong_key = bytes([b ^ 0xFF for b in right_key])

    link = reopen_after_gw_restart(ctx, push_key=wrong_key)
    _, _, hits = wait_for_event(ser, link, mac, 1, timeout_s=4.0)
    print(f'  with wrong K_net: alarms delivered = {len(hits)}')
    assert not hits, f'event unexpectedly accepted under wrong K_net: {hits}'

    # Push the right key back and verify recovery (reboot sensor so it sends a fresh SL_HELLO immediately)
    assert link.net_key(right_key) is True
    ser.cmd('reset', wait_s=2.0)
    _, _, hits2 = wait_for_event(ser, link, mac, 0, timeout_s=5.0)
    assert hits2 and hits2[-1][14] == 0, 'failed to recover after restoring right K_net'
    print('  wrong K_net rejected; right K_net restored and event 0 delivered')


def case_checkin_backoff_clear(ctx):
    """Short-press check-in ('ota' console cmd) must clear SL_HELLO backoff immediately (#175)."""
    ser, right_key = ctx['ser'], ctx['net_key']

    # Restart gateway without K_net and trigger an event so the sensor drops its session and enters SL_HELLO backoff.
    link = reopen_after_gw_restart(ctx, push_key=None)
    ser.cmd('event 1', wait_s=0.3)
    # Wait for 8 jittered retries (#218: up to ~6 s) to exhaust and drop the session.
    deadline = time.time() + 8.0
    info1 = ''
    while time.time() < deadline:
        time.sleep(0.5)
        info1 = ser.cmd('info', wait_s=0.5)
        if ' secure session' not in info1:
            break
    assert ' secure session' not in info1, f'expected session dropped without K_net: {info1}'

    # Restore K_net and verify the sensor stays in backoff until a manual short-press check-in clears retry_at.
    assert link.net_key(right_key) is True
    time.sleep(2.5)
    info2 = ser.cmd('info', wait_s=0.5)
    assert ' secure session' not in info2, f'sensor unexpectedly left backoff before check-in: {info2}'

    t0 = time.time()
    ser.cmd('ota', wait_s=2.2)
    dt = time.time() - t0
    info3 = ser.cmd('info', wait_s=0.5)
    assert ' secure session' in info3, f'short-press check-in did not clear SL_HELLO backoff: {info3}'
    print(f'  short-press check-in cleared SL_HELLO backoff and restored session in {dt:.2f}s')


WDT_RE = re.compile(r'wdt\s+rst\s+(\d+)\s+tx\s+(\d+)')


def parse_wdt_line(text):
    m = WDT_RE.search(text)
    assert m, f'missing wdt status in UART output: {text!r}'
    return int(m.group(1)), int(m.group(2))


def case_unkeyed_outage_and_wdt(ctx):
    """Unkeyed gateway outage (with bat_debug=30s & low fake Vdd) + RF reopen + hardware WDT recovery."""
    ser, link, mac, right_key = ctx['ser'], ctx['link'], ctx['mac'], ctx['net_key']

    # 1. Exercise bounded CMD_FS + full RF_close/RF_open reopen on real CC1310 silicon
    rf_out = ser.cmd('rf reopen', wait_s=1.2)
    assert 'ok' in rf_out, f'rf reopen failed: {rf_out!r}'
    print('  CC1310 rf reopen (4x bounded CMD_FS + full RF_close/RF_open): ok')

    # 2. Enable bat_debug_sec=30 + heartbeat_sec=30 and simulate weak 2050 mV rail
    cfg_set = host.ows_tlv_encode(
        [
            (host.OWS_CFG_HEARTBEAT_SEC, 30, host.OWS_TLV_SZ_2),
            (host.OWS_CFG_BAT_DEBUG_SEC, 30, host.OWS_TLV_SZ_2),
        ]
    )
    assert link.sensor_cmd(mac, 85, host.OWS_CMD_CFG_SET, 0, cfg_set) == 0x00
    _, pkts_cfg = bench_test.trigger_and_pump(ser, link, 'event 0', duration_s=3.5)
    rsps_cfg = {r['seq']: r for r in bench_test.cmd_rsps_from(pkts_cfg)}
    assert 85 in rsps_cfg and rsps_cfg[85]['status'] == host.OWS_CMD_OK, f'CFG_SET failed: {rsps_cfg}'
    assert 'ok' in ser.cmd('bat fake 2050', wait_s=0.4)

    try:
        # 3. Reboot gateway WITHOUT K_net (GW_FLAG_ANNOUNCE enabled -> unauthenticated 0xB0 lacks A6_OURS_SECURE)
        link = reopen_after_gw_restart(ctx, push_key=None)
        _, tx0 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))

        # Trigger disposable 0xC5 debug (capped at 2 tries) + event 1 (SL_HELLO -> plain 0xB0 -> backoff)
        ser.cmd('debug', wait_s=1.2)
        _, tx_after_dbg = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
        assert 1 <= (tx_after_dbg - tx0) <= 3, f'expected <=2 debug tries without K_net, got {tx_after_dbg - tx0}'

        ser.cmd('event 1', wait_s=0.3)
        time.sleep(6.0)  # let SL_HELLO poll receive unauthenticated 0xB0 and enter 60 s backoff
        info_outage = ser.cmd('info', wait_s=0.5)
        m = GW_OURS_RE.search(info_outage)
        assert m and (int(m.group(1), 16) & A6_OURS_SECURE), (
            f'unauthenticated 0xB0 stripped A6_OURS_SECURE during unkeyed outage: {info_outage!r}'
        )
        assert ' secure key' in info_outage, f'expected secure key (no session) during outage: {info_outage!r}'

        # Observe a 32 s window (spanning both 30 s bat_debug and 30 s heartbeat): must stay quiet in backoff
        _, tx_mid0 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
        bench_test.collect_host(link, 32.0)
        _, tx_mid1 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
        assert (tx_mid1 - tx_mid0) <= 4, f'unexpected TX storm during unkeyed backoff: delta={tx_mid1 - tx_mid0}'
        print(
            f'  unkeyed outage: debug tries={tx_after_dbg - tx0}, 32s backoff TX delta={tx_mid1 - tx_mid0}, '
            f'A6_OURS_SECURE preserved'
        )

        # 4. Trigger real CC1310 hardware watchdog reset (2 x 150 ms = 300 ms) and verify CHIP_RESET_WARM (7)
        ser.write(b'wdt test\r\n')
        time.sleep(1.8)
        ser.drain(0.1)
        rst_src, _ = parse_wdt_line(ser.cmd('wdt', wait_s=0.5))
        assert rst_src == 7, f'expected CHIP_RESET_WARM (7) after hardware WDT timeout, got rst={rst_src}'
        info_wdt = ser.cmd('info', wait_s=0.5)
        assert 'state 4' in info_wdt and ' secure key' in info_wdt, f'NV/key lost across WDT reset: {info_wdt!r}'
        print(f'  hardware WDT reset verified on CC1310 silicon (rst={rst_src} == CHIP_RESET_WARM, NV & key intact)')

        # 5. Restore K_net on gateway and verify automatic SL_SESSION recovery on event
        assert link.net_key(right_key) is True
        _, _, hits = wait_for_event(ser, link, mac, 0, timeout_s=5.0)
        assert hits and hits[-1][14] == 0, 'failed to deliver sealed event after WDT + K_net restore'
        info_rec = ser.cmd('info', wait_s=0.4)
        assert ' secure session' in info_rec, f'session did not recover: {info_rec!r}'
        print('  K_net restored: SL_SESSION recovered automatically and sealed event 0 delivered')
    finally:
        ser.cmd('bat fake off', wait_s=0.3)
        if ctx.get('link') is not None:
            rst_tlv = host.ows_tlv_encode([(host.OWS_CFG_RESET_ALL, None, host.OWS_TLV_SZ_0)])
            ctx['link'].sensor_cmd(mac, 86, host.OWS_CMD_CFG_SET, 0, rst_tlv)
            bench_test.trigger_and_pump(ser, ctx['link'], 'event 1', duration_s=3.0)
            bench_test.trigger_and_pump(ser, ctx['link'], 'event 0', duration_s=2.0)


def case_sealed_ota(ctx):
    ser, link, mac = ctx['ser'], ctx['link'], ctx['mac']
    fw_dir = ctx['fw_dir']
    if not fw_dir:
        raise RuntimeError('sealed_ota requires --fw-dir containing sensor-launchpad-slot-{a,b}.raw')
    raw_a = fw_dir / 'sensor-launchpad-slot-a.raw'
    raw_b = fw_dir / 'sensor-launchpad-slot-b.raw'
    if not raw_a.exists() or not raw_b.exists():
        raise FileNotFoundError(f'missing slot .raw images in {fw_dir}')

    info_before = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_before and info_before['slot'] in ('A', 'B') and info_before['version'] is not None, (
        f'sensor is not running a dual-slot image: {info_before}'
    )
    target_ver = info_before['version'] + 1
    target_slot = 'B' if info_before['slot'] == 'A' else 'A'

    with tempfile.TemporaryDirectory(prefix='ows-sec-ota-'):
        img_a = slot_image.make(raw_a.read_bytes(), ctx['board_name'], target_ver, slot='a')
        img_b = slot_image.make(raw_b.read_bytes(), ctx['board_name'], target_ver, slot='b')
        slot_image.validate_builds([img_a, img_b])

    builds = [img_a, img_b]

    def fields(img):
        return img[12:16][::-1] + img[16:20][::-1]

    offer = img_a[4:8][::-1] + img_a[8:12][::-1] + fields(img_a) + fields(img_b)
    assert link.ows_call(host.OWS_SUB_OTA_OFFER, mac + offer, timeout=2.0) == b'\x00', 'OTA offer refused'
    print(f'  staged sealed OTA v{target_ver} (slot {info_before["slot"]} -> {target_slot}); triggering event 0...')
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
                        mac + bytes([50, host.OWS_CMD_PING, 0, len(b'sec-post')]) + b'sec-post',
                    )
                    print(f'  [block #{needs}, off={off}] queued mid-OTA sealed PING (seq=50)')
                elif needs % 100 == 0:
                    print(f'  [block #{needs}, off={off}/{len(builds[slot])}] ({time.time() - t0:.1f}s)')
        elif sub_id == host.OWS_SUB_SENSOR_CMD and len(sub) == 1:
            assert sub[0] == 0x00, f'mid-OTA SENSOR_CMD refused: 0x{sub[0]:02X}'
        elif sub_id == host.OWS_SUB_OTA_DONE and len(sub) >= 13:
            st_done = sub[8]
            ver_done = int.from_bytes(sub[9:13], 'big')
            print(f'  sealed OTA_DONE status={st_done} ver={ver_done} in {time.time() - t0:.1f}s ({needs} blocks)')
            ota_done = (st_done, ver_done)
            break
        elif sub_id == host.OWS_SUB_SENSOR_CMD_RSP:
            rsp = bench_test.parse_cmd_rsp(sub)
            if rsp['seq'] == 50:
                early_rsp = rsp

    assert mid_queued, 'sealed OTA never reached block #15'
    assert early_rsp is None, f'mid-OTA PING fired early: {early_rsp}'
    assert ota_done == (0, target_ver), f'sealed OTA failed: {ota_done}'
    elapsed = time.time() - t0
    assert needs > 0 and (elapsed / needs) < 2.0, f'sealed OTA pacing regressed: {elapsed:.1f}s for {needs} blocks'

    time.sleep(2.5)
    _, pkts_after = bench_test.trigger_and_pump(ser, link, 'event 1', duration_s=4.0)
    post_rsp = next((r for r in bench_test.cmd_rsps_from(pkts_after) if r['seq'] == 50), None)
    print(f'  post-OTA sealed PING CMD_RSP: {post_rsp}')
    assert post_rsp is not None and post_rsp['status'] == host.OWS_CMD_OK and post_rsp['data'] == b'sec-post'

    info_after = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_after and info_after['slot'] == target_slot and info_after['version'] == target_ver

    # Roll back via authenticated OWS_CMD_ROLLBACK -> returns [orig_slot, orig_ver], reboots into orig_slot
    orig_slot = info_before['slot']
    orig_ver = info_before['version']
    assert link.sensor_cmd(mac, 51, host.OWS_CMD_ROLLBACK, 0, b'') == 0x00
    _, pkts_rb = bench_test.trigger_and_pump(ser, link, 'event 0', duration_s=4.0)
    rb_rsp = next((r for r in bench_test.cmd_rsps_from(pkts_rb) if r['seq'] == 51), None)
    print(f'  sealed ROLLBACK CMD_RSP: {rb_rsp}')
    orig_slot_idx = 0 if orig_slot == 'A' else 1
    expected_data = bytes([orig_slot_idx]) + orig_ver.to_bytes(4, 'big')
    assert (
        rb_rsp is not None
        and rb_rsp['op'] == host.OWS_CMD_ROLLBACK
        and rb_rsp['status'] == host.OWS_CMD_OK
        and rb_rsp['data'] == expected_data
    ), f'unexpected rollback response: {rb_rsp}'

    time.sleep(2.5)
    info_rb = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    print(f'  post-rollback sensor info: {info_rb}')
    assert info_rb and info_rb['slot'] == orig_slot and info_rb['version'] == orig_ver, (
        f'rollback did not switch slot: {info_rb}'
    )

    # Second rollback must be refused now that target_slot header magic was cleared
    assert link.sensor_cmd(mac, 52, host.OWS_CMD_ROLLBACK, 0, b'') == 0x00
    _, pkts_rb2 = bench_test.trigger_and_pump(ser, link, 'event 1', duration_s=4.0)
    rb2_rsp = next((r for r in bench_test.cmd_rsps_from(pkts_rb2) if r['seq'] == 52), None)
    print(f'  second ROLLBACK CMD_RSP (expect REFUSED): {rb2_rsp}')
    assert rb2_rsp is not None and rb2_rsp['status'] == host.OWS_CMD_REFUSED, (
        f'second rollback should be refused: {rb2_rsp}'
    )
    info_rb2 = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_rb2 and info_rb2['slot'] == orig_slot and info_rb2['version'] == orig_ver


def case_sealed_ota_delta(ctx):
    """Buttonless sealed SL_FRAME OTA_CAP_DELTA (#183): known-base sparse relocation + MODE_PATCH bindiff into a
    pre-erased slot (0 raw blocks above Page 0) + mid-OTA sealed PING + authenticated OWS_CMD_ROLLBACK."""
    ser, link, mac, fw_dir = ctx['ser'], ctx['link'], ctx['mac'], ctx['fw_dir']
    if not fw_dir:
        raise RuntimeError('sealed_ota_delta requires --fw-dir containing sensor-launchpad-slot-{a,b}.raw')
    raw_a = (fw_dir / 'sensor-launchpad-slot-a.raw').read_bytes()
    raw_b = (fw_dir / 'sensor-launchpad-slot-b.raw').read_bytes()

    info_before = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_before and info_before['slot'] in ('A', 'B') and info_before['version'] is not None, (
        f'sensor is not running a dual-slot image: {info_before}'
    )
    orig_slot, orig_ver = info_before['slot'], info_before['version']
    target_ver = orig_ver + 1
    target_slot = 'B' if orig_slot == 'A' else 'A'

    if bench_test.find_openocd():
        print(f'  clearing inactive slot {target_slot} (56 KB) via OpenOCD for clean sealed CAP_DELTA OTA...')
        bench_test.restore_slot_via_openocd(target_slot, full=True)
        time.sleep(1.5)

    base_pair = bench_test.make_bench_variant_pair(raw_a, raw_b, ctx['board_name'], orig_ver)
    target_pair = bench_test.make_bench_variant_pair(
        raw_a, raw_b, ctx['board_name'], target_ver, shift_rodata=True, grow_tail=True
    )
    mid_queued = [False]

    def queue_mid_sealed_ping(_off, _slot, stats):
        if stats['raw_needs'] == 15 and not mid_queued[0]:
            mid_queued[0] = True
            st_cmd = link.sensor_cmd(mac, 55, host.OWS_CMD_PING, 0, b'sec-delta')
            assert st_cmd == 0x00, f'mid-OTA sealed PING refused: {st_cmd!r}'
            print('  [raw block #15] queued mid-OTA sealed PING (seq=55, "sec-delta")')

    st, ver, _, stats = bench_test.serve_custom_ota_attempt(
        ser,
        link,
        mac,
        target_pair,
        caps=host_link.OTA_CAPS_DEFAULT,
        base_builds=[base_pair],
        on_need=queue_mid_sealed_ping,
    )
    print(f'  sealed CAP_DELTA OTA_DONE status={st} ver={ver} stats={stats}')
    assert mid_queued[0], 'sealed CAP_DELTA OTA never reached raw Page-0 block #15'
    assert st == 0 and ver == target_ver
    assert stats['reloc_needs'] == 0 and stats['delta_needs'] >= 1 and stats['above_p0_needs'] == 0, stats

    time.sleep(2.5)
    _, pkts_after = bench_test.trigger_and_pump(ser, link, 'event 1', duration_s=4.0)
    post_rsp = next((r for r in bench_test.cmd_rsps_from(pkts_after) if r['seq'] == 55), None)
    print(f'  post-OTA sealed PING CMD_RSP: {post_rsp}')
    assert post_rsp is not None and post_rsp['status'] == host.OWS_CMD_OK and post_rsp['data'] == b'sec-delta'

    info_after = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_after and info_after['slot'] == target_slot and info_after['version'] == target_ver

    assert link.sensor_cmd(mac, 56, host.OWS_CMD_ROLLBACK, 0, b'') == 0x00
    _, pkts_rb = bench_test.trigger_and_pump(ser, link, 'event 0', duration_s=4.0)
    rb_rsp = next((r for r in bench_test.cmd_rsps_from(pkts_rb) if r['seq'] == 56), None)
    orig_slot_idx = 0 if orig_slot == 'A' else 1
    expected_data = bytes([orig_slot_idx]) + orig_ver.to_bytes(4, 'big')
    assert (
        rb_rsp is not None
        and rb_rsp['op'] == host.OWS_CMD_ROLLBACK
        and rb_rsp['status'] == host.OWS_CMD_OK
        and rb_rsp['data'] == expected_data
    ), f'unexpected rollback response: {rb_rsp}'

    time.sleep(2.5)
    info_rb = bench_test.parse_sensor_info(ser.cmd('info', wait_s=0.5))
    assert info_rb and info_rb['slot'] == orig_slot and info_rb['version'] == orig_ver

    assert link.sensor_cmd(mac, 57, host.OWS_CMD_ROLLBACK, 0, b'') == 0x00
    _, pkts_rb2 = bench_test.trigger_and_pump(ser, link, 'event 1', duration_s=4.0)
    rb2_rsp = next((r for r in bench_test.cmd_rsps_from(pkts_rb2) if r['seq'] == 57), None)
    assert rb2_rsp is not None and rb2_rsp['status'] == host.OWS_CMD_REFUSED


def case_event_survives_heartbeats(ctx):
    """Verify a queued state event survives >4 heartbeats during an unkeyed outage (#221, #213)."""
    ser, mac, right_key = ctx['ser'], ctx['mac'], ctx['net_key']
    link = reopen_after_gw_restart(ctx, push_key=right_key)
    pair_launchpad(ser, link, mac, expect_secure=True)

    # Set heartbeat_sec=30 over sealed link and confirm it took effect.
    set_payload = host.ows_tlv_encode([(host.OWS_CFG_HEARTBEAT_SEC, 30, host.OWS_TLV_SZ_2)])
    assert link.sensor_cmd(mac, 80, host.OWS_CMD_CFG_SET, 0, set_payload) == 0x00
    _, pkts = bench_test.trigger_and_pump(ser, link, 'event 1', 3.0)
    rsp = next((r for r in bench_test.cmd_rsps_from(pkts) if r['seq'] == 80), None)
    assert rsp and rsp['status'] == host.OWS_CMD_OK, f'failed to set heartbeat_sec=30: {rsp}'

    try:
        # Restart gateway without K_net so heartbeats fail to send and accumulate in the queue.
        link = reopen_after_gw_restart(ctx, push_key=None)
        time.sleep(1.5)
        ser.cmd('event 0', wait_s=0.2)
        print('  waiting 135 s across >4 heartbeats (heartbeat_sec=30) during unkeyed outage...', flush=True)
        time.sleep(135.0)

        # Restore K_net and check in; event 0 must still be delivered.
        assert link.net_key(right_key) is True
        _, pkts_rec = bench_test.trigger_and_pump(ser, link, 'ota', duration_s=8.0)
        states = []
        for p in pkts_rec:
            if p['cmd'] == host.ALARM:
                pt = host.parse_alarm(p['payload'])['plaintext']
                if pt[0] == 0xA2 and pt[1:9] == mac:
                    states.append(pt[14])
        print(f'  delivered A2 states after outage: {states}')
        assert 0 in states, f'queued event 0 was displaced by heartbeats: {states}'
    finally:
        # Restore default heartbeat interval.
        rst_payload = host.ows_tlv_encode([(host.OWS_CFG_RESET_ALL, None, host.OWS_TLV_SZ_0)])
        assert link.sensor_cmd(mac, 81, host.OWS_CMD_CFG_SET, 0, rst_payload) == 0x00
        _, pkts_rst = bench_test.trigger_and_pump(ser, link, 'event 1', 3.0)
        rsp_rst = next((r for r in bench_test.cmd_rsps_from(pkts_rst) if r['seq'] == 81), None)
        assert rsp_rst and rsp_rst['status'] == host.OWS_CMD_OK, f'failed to reset cfg: {rsp_rst}'


OWS_SUB_DEBUG_DROP = 0xF1


def set_debug_drop(link, kind, count):
    """Configure OWS_DEBUG=1 gateway frame drop hook via 0x53F0 [0xF1, kind, count]."""
    link.send(host.OWS_CMD, bytes([OWS_SUB_DEBUG_DROP, kind & 0xFF, count & 0xFF]))
    end = time.time() + 1.0
    while time.time() < end:
        m = link._read(end - time.time())
        if m is None:
            break
        if m['cmd'] == host.OWS_RSP and m.get('payload', b'')[:1] == bytes([OWS_SUB_DEBUG_DROP]):
            return len(m['payload']) >= 3 and m['payload'][1] == (kind & 0xFF)
        if m['cmd'] != host.ACK:
            link.backlog.append(m)
    return False


def wait_for_hello_recovery(ser, _link, mac, drop_kind, drop_count, label):
    """Restart gateway RAM session, arm OWS_SUB_DEBUG_DROP, trigger event 1, and trace recovery + UART/TX."""
    link = reopen_after_gw_restart(_drop_ctx, push_key=_drop_ctx['net_key'])
    assert set_debug_drop(link, drop_kind, drop_count), (
        f'OWS_SUB_DEBUG_DROP not answered ({label}); need OWS_DEBUG=1 fw'
    )
    _, tx0 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
    t0 = time.time()
    u, pkts = bench_test.trigger_and_pump(ser, link, 'event 1', duration_s=8.0)
    dt = time.time() - t0
    info = ser.cmd('info', wait_s=0.4)
    _, tx1 = parse_wdt_line(ser.cmd('wdt', wait_s=0.4))
    acks, datas = bench_test.find_acks_and_datas(u)
    hits = alarms_for(pkts, mac, 0xA2)
    sess = ' secure session' in info
    set_debug_drop(link, 0, 0)
    print(
        f'  [{label}] kind={drop_kind} drop={drop_count}: session={sess} alarms={len(hits)} '
        f'tx+={tx1 - tx0} dt={dt:.2f}s acks={len(acks)} datas={len(datas)}'
    )
    return sess, hits, tx1 - tx0, acks, datas, info


_drop_ctx = None


def case_sl_session_drop(ctx):
    """Verify #237 SL_SESSION retry on real RF using OWS_DEBUG=1 OWS_SUB_DEBUG_DROP (0x53F0 0xF1)."""
    global _drop_ctx
    _drop_ctx = ctx
    ser, link, mac, key = ctx['ser'], ctx['link'], ctx['mac'], ctx['net_key']
    orig_net = link.network()
    assert orig_net, 'failed to query OWS_SUB_NETWORK'
    orig_pan = int(orig_net['pan'], 16)
    orig_short = int(orig_net['short'], 16)
    orig_ext = int(orig_net['ext'], 16)
    # Isolate onto a temporary PAN so other lab gateways on 0x65FE do not collide or answer.
    test_pan = 0x65FF if orig_pan != 0x65FF else 0x65FE
    print(f'  Switching {ctx["gw_mac"]} to isolated PAN {test_pan:04X} (was {orig_pan:04X})')
    try:
        switched = link.network(pan=test_pan, short=orig_short, ext=orig_ext)
        assert switched and int(switched['pan'], 16) == test_pan, f'failed to switch PAN: {switched}'
        assert link.net_key(key) is True
        enable_gw_flags(link)
        pair_launchpad(ser, link, mac, expect_secure=True)
        print('  Paired securely on isolated PAN; running OWS_SUB_DEBUG_DROP matrix:')

        # 1. Drop 1x SL_SESSION: even v0.2.24 (HELLO_POLLS=2) must recover on the same SL_HELLO round!
        sess1, hits1, tx1, _, _, _ = wait_for_hello_recovery(ser, link, mac, 1, 1, 'drop 1x SL_SESSION')
        assert sess1 and hits1, 'expected immediate recovery after 1 dropped SL_SESSION'

        # 2. Drop 1x ACK(FP=1): sensor retries DATA_REQ and still gets SL_SESSION.
        sess2, hits2, tx2, _, _, _ = wait_for_hello_recovery(ser, link, mac, 2, 1, 'drop 1x ACK(FP=1)')
        assert sess2 and hits2, 'expected recovery after 1 dropped ACK(FP=1)'

        # 3. Drop 2x SL_SESSION: exhausts v0.2.24 HELLO_POLLS=2 (enters backoff on this round).
        #    A sensor running the #237 HELLO_POLLS=3 fix recovers immediately; older sensors back off (~60 s).
        sess3, hits3, tx3, _, _, _ = wait_for_hello_recovery(ser, link, mac, 1, 2, 'drop 2x SL_SESSION')
        print(f'    note: after 2x SL_SESSION drop, tx+={tx3} (vs {tx1} on 1x drop, {tx2} on 1x ACK drop)')
        if sess3:
            assert hits3, 'session recovered without delivering alarm'
        else:
            assert not hits3 and tx3 >= 10, f'unexpected partial failure: hits={len(hits3)} tx+={tx3}'

        # 4. Drop SL_HELLO RX continuously: sensor must exhaust 8 tries and enter backoff (no tight spin).
        sess4, hits4, tx4, _, _, _ = wait_for_hello_recovery(ser, link, mac, 3, 20, 'drop 20x SL_HELLO')
        assert not sess4 and not hits4, 'expected sensor to stay in backoff when SL_HELLO is dropped'
        assert 6 <= tx4 <= 20, f'unexpected TX count during dropped SL_HELLO: {tx4}'
    finally:
        cur = ctx.get('link')
        if cur is not None:
            set_debug_drop(cur, 0, 0)
            cur.network(pan=orig_pan, short=orig_short, ext=orig_ext)
            print(f'  Restored {ctx["gw_mac"]} network to PAN {orig_pan:04X}')


CASE_FUNCS = {
    'pair_secure': case_pair_secure,
    'sealed_events': case_sealed_events,
    'sealed_downlink': case_sealed_downlink,
    'sealed_cfg_tlv': case_sealed_cfg_tlv,
    'sensor_restart': case_sensor_restart,
    'gw_restart_repush': case_gw_restart_repush,
    'wrong_key_reject': case_wrong_key_reject,
    'checkin_backoff_clear': case_checkin_backoff_clear,
    'unkeyed_outage_and_wdt': case_unkeyed_outage_and_wdt,
    'event_survives_heartbeats': case_event_survives_heartbeats,
    'sealed_ota': case_sealed_ota,
    'sealed_ota_delta': case_sealed_ota_delta,
    'motion_offline_backoff': case_motion_offline_backoff,
    'sl_session_drop': case_sl_session_drop,
}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--dongle', default='dongle', help='Gateway device path or "dongle" (auto-detect /dev/hidraw*)')
    ap.add_argument('--dongle-mac', default=None, help='Expected gateway MAC (8-char ASCII)')
    ap.add_argument('--sensor-tty', default=None, help='LaunchPad sensor UART (/dev/ttyACM*)')
    ap.add_argument('--sensor-mac', default=None, help='Expected LaunchPad sensor MAC (8-char ASCII)')
    ap.add_argument('--fw-dir', default=None, help='Firmware dir with sensor-launchpad-slot-{a,b}.raw for sealed_ota')
    ap.add_argument('--board-name', default='LAUNCHXL-CC1310', help='Board name stamped into OTA slot images')
    ap.add_argument('--cases', default=None, help=f'Comma-separated subset of: {",".join(ALL_CASES)}')
    ap.add_argument('--with-ota', action='store_true', help='Include sealed_ota and sealed_ota_delta')
    ap.add_argument(
        '--with-motion-backoff',
        action='store_true',
        help='Include optional motion_offline_backoff case (requires PR #197 sensor_profile)',
    )
    ap.add_argument('--restore-slot', action='store_true', help='Erase original slot via OpenOCD after sealed_ota')
    ap.add_argument('--keep-secured', action='store_true', help='Leave sensor paired in secured mode on exit')
    ap.add_argument('--net-key', default=None, help='16-byte network key as 32 hex chars (default: random)')
    args = ap.parse_args()

    if args.cases:
        selected = [c.strip() for c in args.cases.split(',') if c.strip()]
        unknown = [c for c in selected if c not in CASE_FUNCS]
        if unknown:
            ap.error(f'unknown case(s): {", ".join(unknown)}')
    else:
        selected = list(ALL_CASES if args.with_ota else DEFAULT_CASES)
        if args.with_motion_backoff and 'motion_offline_backoff' not in selected:
            selected.append('motion_offline_backoff')

    fw_dir = pathlib.Path(args.fw_dir) if args.fw_dir else (ROOT / 'build' / 'fw' / 'firmware')
    if not (fw_dir / 'sensor-launchpad-slot-a.raw').exists():
        if args.with_ota or any(c in ('sealed_ota', 'sealed_ota_delta') for c in selected):
            raise RuntimeError(f'missing {fw_dir / "sensor-launchpad-slot-a.raw"} (required for --with-ota)')
        fw_dir = None

    ser, sinfo = bench_test.detect_sensor_tty(args.sensor_tty, expected_mac=args.sensor_mac)
    link, gw_mac = open_gateway(args.dongle, expected_mac=args.dongle_mac)
    hidraw_path = link.port
    mac = sinfo['mac'].encode('ascii')
    net_key = bytes.fromhex(args.net_key) if args.net_key else os.urandom(16)
    if len(net_key) != 16:
        ap.error('--net-key must be 16 bytes (32 hex chars)')
    ctx = {
        'ser': ser,
        'link': link,
        'hidraw_path': hidraw_path,
        'gw_mac': gw_mac,
        'mac': mac,
        'net_key': net_key,
        'fw_dir': fw_dir,
        'board_name': args.board_name,
        'restore_slot': args.restore_slot,
    }

    try:
        bi = link.build_info()
        print(f'=== Secured Link HIL Setup (dongle={hidraw_path}, MAC={gw_mac}, sensor={ser.path} {sinfo["mac"]}) ===')
        print(f'  Gateway build: {bi}')
        print(f'  Sensor  info : {sinfo["raw"]}')

        for idx, name in enumerate(selected, 1):
            print(f'\n=== [{idx}/{len(selected)}] {name} ===')
            CASE_FUNCS[name](ctx)
            print(f'  PASS {name}')

        print(f'\nALL {len(selected)}/{len(selected)} SECURED LINK HIL CASES PASSED!')
    finally:
        try:
            if not args.keep_secured:
                print('\n=== Teardown: restoring bench sensor to unsecured mode for host stack ===')
                if ctx['link'] is not None:
                    ctx['link'].close()
                    ctx['link'] = None
                restart_gateway_chip(hidraw_path)
                link2, _ = open_gateway(hidraw_path, expected_mac=gw_mac)
                ctx['link'] = link2
                enable_gw_flags(link2)
                info_plain = pair_launchpad(ser, link2, mac, expect_secure=False)
                nv_f = nv_sensor_flags(link2, mac)
                line = next((ln for ln in info_plain.splitlines() if 'info ' in ln), info_plain.strip())
                print(f'  Restored unsecured pairing: {line} (NV flags=0x{nv_f:02X})')
        finally:
            if ctx['link'] is not None:
                ctx['link'].close()
            ser.close()


if __name__ == '__main__':
    main()
