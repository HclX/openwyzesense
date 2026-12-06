#!/usr/bin/env python3
"""Fill in the header of an OTA slot image (docs/design/ota.md, firmware/common/boot_slot.h): the raw binary of a slot
build (starting at the slot base: 256 bytes of 0xFF, then the vector table) -> the image a slot holds.

    slot_image.py RAW.bin OUT.img --board-name "LAUNCHXL-CC1310" --version 123
"""

import argparse
import binascii
import pathlib
import struct

MAGIC, OFFSET = 0x4953574F, 0x100
SLOT_BASES = (0x01000, 0x0F000)
SLOT_SIZE = 0xE000
PAGE_SIZE = 0x1000
SLOT_PAGES = SLOT_SIZE // PAGE_SIZE  # 14

HASH_MARKER_OFF = 0x50
HASH_TABLE_OFF = 0x54
HASH_ENTRY_LEN = 8
HASH_TABLE_LEN = SLOT_PAGES * HASH_ENTRY_LEN  # 112
HASH_ROOT_OFF = 0xC4
HASH_ROOT_LEN = 16
HASH_FORMAT = 1

try:
    from Crypto.Cipher import AES as _PYCRYPTO_AES
except ImportError:
    _PYCRYPTO_AES = None

# Pure-Python AES-128-ECB fallback (used only when pycryptodome is not installed in the CMake Python3).
_SBOX = (
    0x63,
    0x7C,
    0x77,
    0x7B,
    0xF2,
    0x6B,
    0x6F,
    0xC5,
    0x30,
    0x01,
    0x67,
    0x2B,
    0xFE,
    0xD7,
    0xAB,
    0x76,
    0xCA,
    0x82,
    0xC9,
    0x7D,
    0xFA,
    0x59,
    0x47,
    0xF0,
    0xAD,
    0xD4,
    0xA2,
    0xAF,
    0x9C,
    0xA4,
    0x72,
    0xC0,
    0xB7,
    0xFD,
    0x93,
    0x26,
    0x36,
    0x3F,
    0xF7,
    0xCC,
    0x34,
    0xA5,
    0xE5,
    0xF1,
    0x71,
    0xD8,
    0x31,
    0x15,
    0x04,
    0xC7,
    0x23,
    0xC3,
    0x18,
    0x96,
    0x05,
    0x9A,
    0x07,
    0x12,
    0x80,
    0xE2,
    0xEB,
    0x27,
    0xB2,
    0x75,
    0x09,
    0x83,
    0x2C,
    0x1A,
    0x1B,
    0x6E,
    0x5A,
    0xA0,
    0x52,
    0x3B,
    0xD6,
    0xB3,
    0x29,
    0xE3,
    0x2F,
    0x84,
    0x53,
    0xD1,
    0x00,
    0xED,
    0x20,
    0xFC,
    0xB1,
    0x5B,
    0x6A,
    0xCB,
    0xBE,
    0x39,
    0x4A,
    0x4C,
    0x58,
    0xCF,
    0xD0,
    0xEF,
    0xAA,
    0xFB,
    0x43,
    0x4D,
    0x33,
    0x85,
    0x45,
    0xF9,
    0x02,
    0x7F,
    0x50,
    0x3C,
    0x9F,
    0xA8,
    0x51,
    0xA3,
    0x40,
    0x8F,
    0x92,
    0x9D,
    0x38,
    0xF5,
    0xBC,
    0xB6,
    0xDA,
    0x21,
    0x10,
    0xFF,
    0xF3,
    0xD2,
    0xCD,
    0x0C,
    0x13,
    0xEC,
    0x5F,
    0x97,
    0x44,
    0x17,
    0xC4,
    0xA7,
    0x7E,
    0x3D,
    0x64,
    0x5D,
    0x19,
    0x73,
    0x60,
    0x81,
    0x4F,
    0xDC,
    0x22,
    0x2A,
    0x90,
    0x88,
    0x46,
    0xEE,
    0xB8,
    0x14,
    0xDE,
    0x5E,
    0x0B,
    0xDB,
    0xE0,
    0x32,
    0x3A,
    0x0A,
    0x49,
    0x06,
    0x24,
    0x5C,
    0xC2,
    0xD3,
    0xAC,
    0x62,
    0x91,
    0x95,
    0xE4,
    0x79,
    0xE7,
    0xC8,
    0x37,
    0x6D,
    0x8D,
    0xD5,
    0x4E,
    0xA9,
    0x6C,
    0x56,
    0xF4,
    0xEA,
    0x65,
    0x7A,
    0xAE,
    0x08,
    0xBA,
    0x78,
    0x25,
    0x2E,
    0x1C,
    0xA6,
    0xB4,
    0xC6,
    0xE8,
    0xDD,
    0x74,
    0x1F,
    0x4B,
    0xBD,
    0x8B,
    0x8A,
    0x70,
    0x3E,
    0xB5,
    0x66,
    0x48,
    0x03,
    0xF6,
    0x0E,
    0x61,
    0x35,
    0x57,
    0xB9,
    0x86,
    0xC1,
    0x1D,
    0x9E,
    0xE1,
    0xF8,
    0x98,
    0x11,
    0x69,
    0xD9,
    0x8E,
    0x94,
    0x9B,
    0x1E,
    0x87,
    0xE9,
    0xCE,
    0x55,
    0x28,
    0xDF,
    0x8C,
    0xA1,
    0x89,
    0x0D,
    0xBF,
    0xE6,
    0x42,
    0x68,
    0x41,
    0x99,
    0x2D,
    0x0F,
    0xB0,
    0x54,
    0xBB,
    0x16,
)
_XTIME = tuple(((i << 1) ^ (0x1B if i & 0x80 else 0)) & 0xFF for i in range(256))
_SHIFT = (0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11)


def _aes128_block(key: bytes, block: bytes) -> bytes:
    if _PYCRYPTO_AES is not None:
        return _PYCRYPTO_AES.new(key, _PYCRYPTO_AES.MODE_ECB).encrypt(block)
    rk = list(key)
    rcon = 1
    sbox = _SBOX
    xt = _XTIME
    for i in range(16, 176, 4):
        t0, t1, t2, t3 = rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]
        if i % 16 == 0:
            t0, t1, t2, t3 = sbox[t1] ^ rcon, sbox[t2], sbox[t3], sbox[t0]
            rcon = xt[rcon]
        rk.append(rk[i - 16] ^ t0)
        rk.append(rk[i - 15] ^ t1)
        rk.append(rk[i - 14] ^ t2)
        rk.append(rk[i - 13] ^ t3)
    s = [block[i] ^ rk[i] for i in range(16)]
    for rnd in range(1, 11):
        t = [sbox[s[j]] for j in _SHIFT]
        if rnd < 10:
            for c in range(0, 16, 4):
                a0, a1, a2, a3 = t[c], t[c + 1], t[c + 2], t[c + 3]
                x = a0 ^ a1 ^ a2 ^ a3
                t[c] = a0 ^ x ^ xt[a0 ^ a1]
                t[c + 1] = a1 ^ x ^ xt[a1 ^ a2]
                t[c + 2] = a2 ^ x ^ xt[a2 ^ a3]
                t[c + 3] = a3 ^ x ^ xt[a3 ^ a0]
        off = rnd * 16
        s = [t[i] ^ rk[off + i] for i in range(16)]
    return bytes(s)


def aes_mmo(data: bytes) -> bytes:
    """AES-128 Matyas-Meyer-Oseas hash (H_0 = 0^128; H_i = AES(H_{i-1}, m_i) XOR m_i). len(data) % 16 == 0."""
    assert len(data) % 16 == 0
    h = b'\x00' * 16
    for i in range(0, len(data), 16):
        m = data[i : i + 16]
        e = _aes128_block(h, m)
        h = bytes(a ^ b for a, b in zip(e, m, strict=True))
    return h


def compute_page_hashes(slot_bytes: bytes) -> tuple[bytes, bytes, int]:
    """Return (marker_4B, table_112B, page_count) for a slot image (256 B header + code, <= 56 KB)."""
    total = len(slot_bytes)
    count = (total + PAGE_SIZE - 1) // PAGE_SIZE
    padded = slot_bytes + b'\xff' * (SLOT_SIZE - total)
    entries = []
    for k in range(SLOT_PAGES):
        if k < count:
            dom = b'OWSP' + struct.pack('>I', k) + b'\x00' * 8
            chunk = padded[OFFSET:PAGE_SIZE] if k == 0 else padded[k * PAGE_SIZE : (k + 1) * PAGE_SIZE]
            entries.append(aes_mmo(dom + chunk)[:HASH_ENTRY_LEN])
        else:
            entries.append(b'\xff' * HASH_ENTRY_LEN)
    marker = bytes((ord('P'), ord('H'), HASH_FORMAT, count))
    return marker, b''.join(entries), count


def compute_root_hash(hdr_64: bytes, table_112: bytes) -> bytes:
    dom = b'OWSR' + b'\x00' * 12
    return aes_mmo(dom + hdr_64 + table_112)


def infer_slot(reset, image_len):
    if not (reset & 1):
        raise ValueError(f'reset vector {reset:#010x} lacks Thumb bit')
    entry = reset & ~1
    for idx, base in enumerate(SLOT_BASES):
        start = base + OFFSET
        if start <= entry < min(base + SLOT_SIZE, start + image_len):
            return idx
    raise ValueError(f'reset vector {reset:#010x} is outside slot A and slot B image ranges')


def make(raw, board_name, version, slot=None):
    assert raw[:OFFSET] == b'\xff' * OFFSET, 'no blank header in front: not a slot build'
    image = raw[OFFSET:]
    if len(image) < 8 or len(image) > SLOT_SIZE - OFFSET:
        raise ValueError(f'invalid slot image size: {len(image)} bytes')
    sp, reset = struct.unpack_from('<II', image)
    assert 0x20000000 < sp <= 0x20005000 and (sp & 3) == 0, 'no valid initial SP at the image start'
    inferred = infer_slot(reset, len(image))
    if slot is not None:
        want = {'a': 0, '0': 0, 0: 0, 'b': 1, '1': 1, 1: 1}[slot]
        if want != inferred:
            raise ValueError(f'image is linked for slot {"AB"[inferred]}, not slot {"AB"[want]}')
    hdr = bytearray(raw[:OFFSET])
    struct.pack_into(
        '<6I',
        hdr,
        0,
        MAGIC,
        binascii.crc32(board_name.encode()),
        version,
        len(image),
        binascii.crc32(image),
        inferred,
    )
    marker, table, _ = compute_page_hashes(bytes(hdr) + image)
    root = compute_root_hash(bytes(hdr[:0x40]), table)
    hdr[HASH_MARKER_OFF : HASH_MARKER_OFF + 4] = marker
    hdr[HASH_TABLE_OFF : HASH_TABLE_OFF + HASH_TABLE_LEN] = table
    hdr[HASH_ROOT_OFF : HASH_ROOT_OFF + HASH_ROOT_LEN] = root
    return bytes(hdr) + image


def validate_builds(builds):
    """Verify [slot_a_img, slot_b_img] headers, ARM vector tables, and (if present) AES-MMO page hash tables."""
    if len(builds) != 2:
        raise ValueError('expected exactly 2 slot images (slot A and slot B)')
    meta = []
    for idx, img in enumerate(builds):
        label = 'AB'[idx]
        if len(img) < OFFSET + 8:
            raise ValueError(f'slot {label} image is too short ({len(img)} bytes)')
        magic, board_id, version, size, crc, hdr_slot = struct.unpack_from('<6I', img, 0)
        if magic != MAGIC:
            raise ValueError(f'slot {label} image lacks OWSI header magic')
        if size < 8 or size > SLOT_SIZE - OFFSET or len(img) != OFFSET + size:
            raise ValueError(f'slot {label} image size mismatch (header={size}, actual={len(img) - OFFSET})')
        if binascii.crc32(img[OFFSET:]) != crc:
            raise ValueError(f'slot {label} image CRC-32 mismatch')
        if hdr_slot not in (idx, 0xFFFFFFFF):
            stamped = 'AB'[hdr_slot] if hdr_slot < 2 else hdr_slot
            raise ValueError(f'slot {label} argument contains an image stamped for slot {stamped}')
        sp, reset = struct.unpack_from('<II', img, OFFSET)
        if not (0x20000000 < sp <= 0x20005000 and (sp & 3) == 0):
            raise ValueError(f'slot {label} image has invalid initial SP {sp:#010x}')
        if infer_slot(reset, size) != idx:
            raise ValueError(f'slot {label} image reset vector {reset:#010x} is not linked for slot {label}')
        if img[HASH_MARKER_OFF : HASH_MARKER_OFF + 2] == b'PH':
            exp_marker, exp_table, _ = compute_page_hashes(img)
            exp_root = compute_root_hash(img[:0x40], exp_table)
            if img[HASH_MARKER_OFF : HASH_MARKER_OFF + 4] != exp_marker:
                raise ValueError(f'slot {label} image page-hash marker mismatch')
            if img[HASH_TABLE_OFF : HASH_TABLE_OFF + HASH_TABLE_LEN] != exp_table:
                raise ValueError(f'slot {label} image page-hash table mismatch')
            if img[HASH_ROOT_OFF : HASH_ROOT_OFF + HASH_ROOT_LEN] != exp_root:
                raise ValueError(f'slot {label} image root-hash mismatch')
        meta.append((board_id, version))
    if meta[0] != meta[1]:
        raise ValueError(f'slot A and slot B images disagree on (board_id, version): {meta[0]} vs {meta[1]}')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('raw')
    ap.add_argument('out')
    ap.add_argument('--board-name', required=True)
    ap.add_argument('--version', type=lambda s: int(s, 0), required=True)
    ap.add_argument('--slot', choices=['a', 'b', '0', '1'])
    a = ap.parse_args()
    out = make(pathlib.Path(a.raw).read_bytes(), a.board_name, a.version, slot=a.slot)
    pathlib.Path(a.out).write_bytes(out)


if __name__ == '__main__':
    main()
