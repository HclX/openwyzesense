# Host <-> dongle protocol (FACTS.md §9). The dongle's CC1310 speaks it on UART0 (115200 8N1); in the stock
# dongle a CH554 bridges that UART to USB HID (each HID read = 1 length byte + up to 63 protocol bytes).
#
#   packet: magic(2) type(1) b2(1) cmd(1) payload(b2 - 3) checksum(2, BE, 16-bit sum of all preceding bytes)
#   magic : AA 55 host -> dongle, 55 AA dongle -> host
#   type  : 0x43 sync (host-initiated request/reply), 0x53 async
#   ACK   : cmd 0xFF, b2 = low byte of the acknowledged command, no payload (7 bytes)
# Replies use cmd + 1. Every async packet except an ACK is ACKed by the receiver.

import struct

MAGIC_TO_DONGLE, MAGIC_TO_HOST = b'\xaa\x55', b'\x55\xaa'
SYNC, ASYNC = 0x43, 0x53

INQUIRY, GET_ENR, GET_MAC, GET_KEY = 0x4327, 0x4302, 0x4304, 0x4306
FINISH_AUTH, GET_VERSION, SET_SCAN = 0x5314, 0x5316, 0x531C
ALARM, SCAN_RESULT, GET_R1, VERIFY_SENSOR, DELETE_SENSOR = 0x5319, 0x5320, 0x5321, 0x5323, 0x5325
GET_SENSOR_COUNT, GET_SENSOR_LIST, SENSOR_LIST_ITEM = 0x532E, 0x5330, 0x5331
TIME_SYNC_REQ, TIME_SYNC, EVENT_LOG, DELETE_ALL, ALARM2, PLAY_CHIME = 0x5332, 0x5333, 0x5335, 0x533F, 0x5355, 0x5370
ACK = 0x53FF
# OpenWyzeSense host extensions: multiplexed under 0x53F0 (host -> gw) / 0x53F1 (gw -> host) + OWS_SUB_* (<= 56 B)
OWS_CMD, OWS_RSP = 0x53F0, 0x53F1
OWS_SUB_FLAGS, OWS_SUB_BUILD_INFO, OWS_SUB_CCFG = 0x01, 0x02, 0x03
OWS_SUB_NETWORK, OWS_SUB_ENTER_SBL, OWS_SUB_NV_IMPORT, OWS_SUB_NET_KEY = 0x04, 0x05, 0x06, 0x07
OWS_SUB_HOST_STATS = 0x08
OWS_NV_CLEAR, OWS_NV_SET_NET, OWS_NV_ADD_SENSOR, OWS_NV_GET_SENSOR = 0x01, 0x02, 0x03, 0x04
OWS_SUB_OTA_OFFER, OWS_SUB_OTA_NEED, OWS_SUB_OTA_DATA, OWS_SUB_OTA_DONE = 0x10, 0x11, 0x12, 0x13
OWS_SUB_OVERHEARD, OWS_SUB_ADDR_RANGE = 0x20, 0x23  # roaming (GW_FLAG_ROAM, docs/design/roaming.md)
OWS_SUB_SENSOR_INFO, OWS_SUB_REQ_SENSOR_INFO = 0x24, 0x25
OWS_SUB_SENSOR_DEBUG, OWS_SUB_GW_BOOT = 0x26, 0x27
OWS_SUB_SENSOR_CMD, OWS_SUB_SENSOR_CMD_RSP = 0x28, 0x29
OWS_CMD_CANCEL, OWS_CMD_PING, OWS_CMD_REQ_INFO, OWS_CMD_IDENTIFY, OWS_CMD_REBOOT = 0x00, 0x01, 0x02, 0x03, 0x04
OWS_CMD_CFG_GET, OWS_CMD_CFG_SET, OWS_CMD_CFG_LIST, OWS_CMD_SET_NETWORK, OWS_CMD_ROLLBACK = (
    0x05,
    0x06,
    0x07,
    0x08,
    0x09,
)
OWS_CMD_FLAG_NO_ACK = 1 << 0
OWS_CMD_OK, OWS_CMD_UNSUPPORTED, OWS_CMD_BAD_ARG, OWS_CMD_REFUSED = 0, 1, 2, 3

OWS_TLV_SZ_0, OWS_TLV_SZ_1, OWS_TLV_SZ_2, OWS_TLV_SZ_4 = 0, 1, 2, 3
OWS_TLV_ESCAPE = 0xFF
OWS_CFG_TYPE, OWS_CFG_INVERT, OWS_CFG_PULL, OWS_CFG_DEBOUNCE_MS, OWS_CFG_PULSE_MS = 1, 2, 3, 4, 5
OWS_CFG_TX_POWER_DBM, OWS_CFG_LOW_BAT_WARN_MV, OWS_CFG_OTA_MIN_MV = 16, 17, 18
OWS_CFG_HEARTBEAT_SEC, OWS_CFG_BAT_DEBUG_SEC = 24, 25
OWS_CFG_RESET_ALL = 62


def ows_tlv_hdr(sz: int, param_id: int) -> int:
    return ((sz & 0x03) << 6) | (param_id & 0x3F)


def ows_tlv_encode(entries: list[tuple[int, int | None, int]]) -> bytes:
    """Encodes compact 1-byte header big-endian TLV entries: [(param_id, value_or_None, sz_code), ...]."""
    out = bytearray()
    for pid, val, sz in entries:
        out.append(ows_tlv_hdr(sz, pid))
        if sz == OWS_TLV_SZ_1:
            out.append(int(val) & 0xFF)
        elif sz == OWS_TLV_SZ_2:
            out.extend(int(val).to_bytes(2, 'big'))
        elif sz == OWS_TLV_SZ_4:
            out.extend(int(val).to_bytes(4, 'big'))
    return bytes(out)


def ows_tlv_decode(buf: bytes) -> list[tuple[int, int | None, int]]:
    """Decodes compact 1-byte header big-endian TLV entries into [(param_id, value_or_None, sz_code), ...]."""
    out = []
    i = 0
    while i < len(buf):
        hdr = buf[i]
        i += 1
        if hdr == OWS_TLV_ESCAPE:
            if i + 2 > len(buf):
                raise ValueError('truncated escaped TLV header')
            elen = buf[i + 1]
            i += 2 + elen
            continue
        sz = hdr >> 6
        pid = hdr & 0x3F
        if sz == OWS_TLV_SZ_0:
            out.append((pid, None, sz))
        elif sz == OWS_TLV_SZ_1:
            out.append((pid, buf[i], sz))
            i += 1
        elif sz == OWS_TLV_SZ_2:
            out.append((pid, int.from_bytes(buf[i : i + 2], 'big'), sz))
            i += 2
        elif sz == OWS_TLV_SZ_4:
            out.append((pid, int.from_bytes(buf[i : i + 4], 'big'), sz))
            i += 4
    return out


OWS_BUILD_INFO_P0_LEN, OWS_BUILD_INFO_P1_LEN, OWS_BUILD_INFO_P2_LEN = 53, 55, 27
FLAG_DEDUP, FLAG_OTA, FLAG_ANNOUNCE, FLAG_ROAM = 1 << 0, 1 << 2, 1 << 3, 1 << 4  # 1 << 1: reserved (#31)
OTA_DONE_STATUS = {
    0: 'ok',
    1: 'bad CRC',
    2: 'refused',
    3: 'gave up (no blocks)',
    4: 'flash failed',
    5: 'deferred (battery low)',
}
CCFG_MAGIC = b'OWS-CCFG-RESTORE'
CCFG_STATUS = {0x00: 'ok', 0x01: 'already right', 0xE0: 'refused', 0xE1: 'built-in CCFG not safe', 0xE2: 'failed'}
# Legacy pre-consolidation opcodes retained for ground_truth/host/2026-10-24_ota_launchpad_over_spare_dongle replay
OWS_FLAGS = 0x53F0
OWS_CCFG = 0x53F2
OWS_OTA_OFFER, OWS_OTA_NEED, OWS_OTA_DATA, OWS_OTA_DONE = 0x53F4, 0x53F6, 0x53F7, 0x53F8


def build(cmd, payload=b'', to_host=False):
    typ, c = cmd >> 8, cmd & 0xFF
    b = (MAGIC_TO_HOST if to_host else MAGIC_TO_DONGLE) + bytes([typ, len(payload) + 3, c]) + payload
    return b + (sum(b) & 0xFFFF).to_bytes(2, 'big')


def build_ack(cmd, to_host=False):
    b = (MAGIC_TO_HOST if to_host else MAGIC_TO_DONGLE) + bytes([cmd >> 8, cmd & 0xFF, 0xFF])
    return b + (sum(b) & 0xFFFF).to_bytes(2, 'big')


def parse(p):
    """One complete packet -> dict(cmd, payload, to_host[, acked]); None if malformed."""
    if (
        len(p) < 7
        or p[:2] not in (MAGIC_TO_DONGLE, MAGIC_TO_HOST)
        or p[2] not in (SYNC, ASYNC)
        or sum(p[:-2]) & 0xFFFF != int.from_bytes(p[-2:], 'big')
    ):
        return None
    m = {'cmd': p[2] << 8 | p[4], 'to_host': p[:2] == MAGIC_TO_HOST}
    if p[4] == 0xFF:
        m['acked'] = p[2] << 8 | p[3]
        m['payload'] = b''
    else:
        if len(p) != p[3] + 4:
            return None
        m['payload'] = p[5:-2]
    return m


def scan(buf):
    """Byte stream (possibly with garbage between packets) -> list of complete, checksum-valid packets."""
    out, i = [], 0
    while i + 7 <= len(buf):
        if buf[i : i + 2] in (MAGIC_TO_DONGLE, MAGIC_TO_HOST):
            n = 7 if buf[i + 4] == 0xFF else buf[i + 3] + 4
            if parse(buf[i : i + n]):
                out.append(buf[i : i + n])
                i += n
                continue
        i += 1
    return out


def hid_unwrap(report):
    """One HID read from the stock dongle -> its protocol bytes (byte 0 = valid length, rest is stale)."""
    return report[1 : 1 + min(report[0], 0x3F)]


# --- RF plaintext -> host notification (what the stock dongle forwards) ---


def alarm_payload(pt, time_ms, rssi):
    """0x5319 payload for a decrypted sensor message: dongle clock (8 bytes, Unix ms BE), then the RF plaintext
    up to its counter (A1/A2/E8: 16 + N bytes; AB: 23 bytes), then the received signal strength (-dBm)."""
    n = 23 if pt[0] == 0xAB else 16 + pt[13]  # 13: the data length (12: the low-battery flag, FACTS.md)
    return time_ms.to_bytes(8, 'big') + pt[:n] + bytes([rssi])


def parse_alarm(payload):
    """0x5319 payload -> dict(time_ms, plaintext, rssi)."""
    return {'time_ms': int.from_bytes(payload[:8], 'big'), 'plaintext': payload[8:-1], 'rssi': payload[-1]}


def parse_build_info(p0, p1, p2=None):
    """OWS_SUB_BUILD_INFO pages 0, 1[, 2] (with or without leading 0x02 sub-ID) -> dict, or None."""
    if p0 and len(p0) == OWS_BUILD_INFO_P0_LEN and p0[0] == OWS_SUB_BUILD_INFO:
        p0 = p0[1:]
    if p1 and len(p1) == OWS_BUILD_INFO_P1_LEN and p1[0] == OWS_SUB_BUILD_INFO:
        p1 = p1[1:]
    if p2 and len(p2) == OWS_BUILD_INFO_P2_LEN and p2[0] == OWS_SUB_BUILD_INFO:
        p2 = p2[1:]
    if (
        not p0
        or len(p0) != OWS_BUILD_INFO_P0_LEN - 1
        or not p1
        or len(p1) != OWS_BUILD_INFO_P1_LEN - 1
        or p0[8:16] != p1[:8]
    ):
        return None
    magic, fmt, flags, _ = struct.unpack_from('<IBBH', p0, 0)
    if magic != 0x4253574F or fmt != 1:
        return None
    ver = p1[32:54]
    if p2 is not None and len(p2) == OWS_BUILD_INFO_P2_LEN - 1:
        if p2[:8] != p0[8:16]:
            return None
        ver += p2[8:26]
    return {
        'flags': flags,
        'id': p0[8:16].hex(),
        'product': p0[16:40].split(b'\x00', 1)[0].decode(errors='replace'),
        'app': p0[40:52].split(b'\x00', 1)[0].decode(errors='replace'),
        'board': p1[8:32].split(b'\x00', 1)[0].decode(errors='replace'),
        'version': ver.split(b'\x00', 1)[0].decode(errors='replace'),
    }
