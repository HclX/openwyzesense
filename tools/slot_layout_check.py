#!/usr/bin/env python3
"""Verify dual-slot CC1310 OTA build-stability invariants (issue #183):

1. check-elf: Inspect linked slot ELF (with -Wl,--emit-relocs, before objcopy --update-section strips SHT_REL)
   to enforce zero un-veneered cross-zone relocations into Page 0 or across 4 KB zone firewalls, valid .data
   LMA placement, and fixed Page-0 veneer table geometry.
2. check-pair: Verify slot-a.img vs. slot-b.img page budgets and that 100% of Pages 1..N differences are
   4-byte-aligned +0x0000E000 words.
3. check-structs: Verify ARM Cortex-M3 field offsets of sensor_config_t, sensor_t, and sensor_app_t against
   firmware/chips/cc1310f128/slot_struct_offsets.json (existing fields must not shift; new fields append at end).
"""

import argparse
import json
import pathlib
import re
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_BASELINE = ROOT / 'firmware' / 'chips' / 'cc1310f128' / 'slot_struct_offsets.json'

PAGE_SIZE = 4096
SLOT_A_BASE = 0x01000
SLOT_B_BASE = 0x0F000
SLOT_DELTA = SLOT_B_BASE - SLOT_A_BASE
SLOT_SIZE = 56 * 1024
PROD_MAX_PAGES = 13
VENEER_SLOTS = 96
VENEER_BYTES = VENEER_SLOTS * 4

SHT_SYMTAB = 2
SHT_REL = 9
SHF_ALLOC = 0x2

# ARM ELF relocation types checked for cross-zone address coupling
R_ARM_NONE = 0
R_ARM_V4BX = 40
IGNORED_RELOC_TYPES = {R_ARM_NONE, R_ARM_V4BX}
RELOC_NAMES = {
    2: 'R_ARM_ABS32',
    3: 'R_ARM_REL32',
    10: 'R_ARM_THM_CALL',
    28: 'R_ARM_CALL',
    29: 'R_ARM_JUMP24',
    30: 'R_ARM_THM_JUMP24',
    42: 'R_ARM_PREL31',
    47: 'R_ARM_THM_MOVW_ABS_NC',
    48: 'R_ARM_THM_MOVT_ABS',
    51: 'R_ARM_THM_JUMP19',
    102: 'R_ARM_THM_JUMP11',
    103: 'R_ARM_THM_JUMP8',
}

STRUCT_FIELDS: dict[str, list[str]] = {
    'sensor_config_t': [
        'type',
        'mac',
        'fw_version',
        'a3_extra',
        'only_pan',
        'never_pan',
        'heartbeat_ms',
    ],
    'sensor_t': [
        'cfg',
        'io',
        'state',
        'pan',
        'coord',
        'short_addr',
        'seq',
        'counter',
        'temp_raw',
        'battery_raw',
        'low_battery',
        'state_byte',
        'leak',
        'climate',
        'sent_centi_c',
        'sent_humidity',
        'sent_climate',
        'next_heartbeat',
        'clock_ms',
        'out',
        'out_len',
        'radio_phase',
        'radio_at',
        'tries',
        'step',
        'polls_left',
        'queued',
        'n_queued',
        'token',
        'got_beacon',
        'join_tries',
        'join_deadline',
        'ota',
        'acks',
        'check_in',
        'gw_ours',
        'gw_features',
        'info_pending',
        'info_at',
        'heartbeat_info_count',
        'stock_b0_streak',
        'debug_pending',
        'debug_at',
        'debug_len',
        'debug_data',
        'sl',
        'cmd',
        'net_mig',
        'pir',
    ],
    'sensor_app_t': [
        'sensor',
        'nv',
        'nv_ok',
        'now_ms',
        'idle_mv',
        'loaded_mv',
        'loaded_at_ms',
        'last_loaded_mv',
        'have_loaded',
        'fake_bat_mv',
        'low_streak',
        'dbg_tx_min_mv',
        'dbg_tx_post_mv',
        'dbg_tx_count',
        'next_bat_debug_ms',
        'dbg_last_acks',
        'dbg_no_ack_streak',
        'dbg_sent',
        'rx_active',
        'rx_on_since_ms',
        'line',
        'n_line',
        'in',
        'halted',
        'confirmed',
        'joined_at_boot',
        'ota_window',
        'ota_window_until',
        'next_ota_poll',
        'ota_bat_deferred',
        'ota_has_table',
        'ota_offer_size',
        'ota_offer_crc',
        'ota_offer_version',
        'ota_offer_slot',
        'long_press_done',
        'button_down_ms',
        'led_on',
        'led_edges',
        'led_half_ms',
        'led_at',
        'watch_until',
        'watch_last',
        'watch_mask',
        'watch_pull',
        'cfg_type',
        'event_invert',
        'event_pull',
        'event_debounce_ms',
        'tx_power_dbm',
        'event_pulse_ms',
        'heartbeat_sec',
        'low_bat_warn_mv',
        'ota_min_mv',
        'bat_debug_sec',
        'event_powered',
        'event_blanked',
        'event_blank_until',
        'event_pulse_active',
        'event_pulse_settled',
        'event_pulse_at',
        'climate_sampling',
        'climate_have_sample',
        'climate_print_next',
        'climate_at',
        'was',
        'ota_reloc',
        'ota_reloc_filled',
        'ota_reloc_tried',
        'ota_reloc_bmap',
        'ota_d',
    ],
}


def _read_cstr(buf: bytes, off: int) -> str:
    end = buf.index(b'\x00', off)
    return buf[off:end].decode('utf-8', 'replace')


def check_elf(elf_path: pathlib.Path, require_relocs: bool = True) -> list[str]:
    """Return a list of layout/relocation violation messages for a linked slot ELF (empty if clean)."""
    b = elf_path.read_bytes()
    if b[:4] != b'\x7fELF' or b[4] != 1 or b[5] != 1:
        return [f'{elf_path}: not a 32-bit little-endian ELF']

    (shoff,) = struct.unpack_from('<I', b, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', b, 0x2E)
    shdrs = [struct.unpack_from('<10I', b, shoff + i * shentsize) for i in range(shnum)]
    shstr_off = shdrs[shstrndx][4]

    sec_by_name: dict[str, tuple[int, ...]] = {}
    sec_names: list[str] = []
    for s in shdrs:
        name = _read_cstr(b, shstr_off + s[0])
        sec_names.append(name)
        sec_by_name[name] = s

    errors: list[str] = []
    for req in (
        '.ows_header',
        '.text.page0.veneers',
        '.text.page0',
        '.text.cold',
        '.text.warm',
        '.text.hot_mid',
        '.text',
        '.data',
    ):
        if req not in sec_by_name:
            errors.append(f'{elf_path.name}: missing required section {req}')
    if errors:
        return errors

    slot_base = sec_by_name['.ows_header'][3]
    if slot_base not in (SLOT_A_BASE, SLOT_B_BASE):
        errors.append(f'{elf_path.name}: unexpected .ows_header VMA {slot_base:#x}')
        return errors

    # Parse symbol table
    symtab_idx = next((i for i, s in enumerate(shdrs) if s[1] == SHT_SYMTAB), -1)
    if symtab_idx < 0:
        return [f'{elf_path.name}: missing .symtab']
    sym_sh = shdrs[symtab_idx]
    str_sh = shdrs[sym_sh[6]]
    symbols: list[tuple[str, int, int, int, int]] = []
    sym_by_name: dict[str, int] = {}
    for off in range(sym_sh[4], sym_sh[4] + sym_sh[5], 16):
        st_name, st_value, st_size, st_info, _other, st_shndx = struct.unpack_from('<IIIBBH', b, off)
        sname = _read_cstr(b, str_sh[4] + st_name) if st_name else ''
        symbols.append((sname, st_value, st_size, st_info, st_shndx))
        if sname:
            sym_by_name[sname] = st_value

    for sym in ('__ows_veneers_start', '__ows_veneers_end', '__data_start__', '__data_end__', '__data_load__'):
        if sym not in sym_by_name:
            errors.append(f'{elf_path.name}: missing linker symbol {sym}')
    if errors:
        return errors

    ven_start = sym_by_name['__ows_veneers_start']
    ven_end = sym_by_name['__ows_veneers_end']
    if ven_end - ven_start != VENEER_BYTES:
        errors.append(f'{elf_path.name}: veneer table size is {ven_end - ven_start} B, expected {VENEER_BYTES} B')
    if not (slot_base < ven_start < ven_end <= slot_base + PAGE_SIZE):
        errors.append(f'{elf_path.name}: veneer table [{ven_start:#x}, {ven_end:#x}) outside Page 0')

    p0_sec = sec_by_name['.text.page0']
    if p0_sec[3] + p0_sec[5] > slot_base + PAGE_SIZE:
        errors.append(f'{elf_path.name}: .text.page0 overflows Page 0 ({p0_sec[3] + p0_sec[5]:#x})')

    data_size = sym_by_name['__data_end__'] - sym_by_name['__data_start__']
    data_lma = sym_by_name['__data_load__']
    hot_mid_sec = sec_by_name['.text.hot_mid']
    hot_core_sec = sec_by_name['.text']
    cold_sec = sec_by_name['.text.cold']

    if cold_sec[3] != slot_base + PAGE_SIZE:
        errors.append(f'{elf_path.name}: .text.cold at {cold_sec[3]:#x}, expected {slot_base + PAGE_SIZE:#x}')
    if data_lma < cold_sec[3] or data_lma + data_size > hot_mid_sec[3]:
        errors.append(
            f'{elf_path.name}: .data LMA [{data_lma:#x}, {data_lma + data_size:#x}) outside Zone 1 '
            f'[{cold_sec[3]:#x}, {hot_mid_sec[3]:#x})'
        )

    is_launchpad = 'launchpad' in elf_path.name
    firewalled = not is_launchpad
    if firewalled:
        if hot_mid_sec[3] % PAGE_SIZE != 0:
            errors.append(f'{elf_path.name}: .text.hot_mid ({hot_mid_sec[3]:#x}) is not 4 KB page-aligned')
        if hot_core_sec[3] % PAGE_SIZE != 0:
            errors.append(f'{elf_path.name}: .text ({hot_core_sec[3]:#x}) is not 4 KB page-aligned')
        total_flash = (hot_core_sec[3] + hot_core_sec[5]) - slot_base
        if total_flash > PROD_MAX_PAGES * PAGE_SIZE:
            errors.append(
                f'{elf_path.name}: total flash {total_flash} B exceeds {PROD_MAX_PAGES} pages '
                f'({PROD_MAX_PAGES * PAGE_SIZE} B)'
            )

    def zone_of_flash(addr: int) -> int:
        a = addr & ~1
        if slot_base <= a < slot_base + PAGE_SIZE:
            return 0
        if cold_sec[3] <= a < hot_mid_sec[3]:
            return 1
        if hot_mid_sec[3] <= a < hot_core_sec[3]:
            return 2
        if hot_core_sec[3] <= a < slot_base + SLOT_SIZE:
            return 3
        return -1

    rel_sections = [i for i, s in enumerate(shdrs) if s[1] == SHT_REL]
    if require_relocs and not rel_sections:
        errors.append(f'{elf_path.name}: no SHT_REL sections found (link with -Wl,--emit-relocs)')
        return errors

    for r_idx in rel_sections:
        r_sh = shdrs[r_idx]
        target_sh_idx = r_sh[7]
        if target_sh_idx >= len(shdrs):
            continue
        t_sh = shdrs[target_sh_idx]
        if not (t_sh[2] & SHF_ALLOC):
            continue
        t_name = sec_names[target_sh_idx]
        for off in range(r_sh[4], r_sh[4] + r_sh[5], 8):
            r_offset, r_info = struct.unpack_from('<II', b, off)
            r_type = r_info & 0xFF
            r_sym = r_info >> 8
            if r_type in IGNORED_RELOC_TYPES or r_sym >= len(symbols):
                continue
            sname, saddr, _ssz, _sinfo, sshndx = symbols[r_sym]
            if sshndx == 0:
                continue  # weak undefined (if any)

            # Determine source flash zone (.data initializers live in Zone 1 at data_lma)
            sz = 1 if t_name == '.data' or t_name.startswith('.data.') else zone_of_flash(r_offset)
            dz = zone_of_flash(saddr)
            if sz < 0 or dz < 0 or sz == dz:
                continue

            rtype_str = RELOC_NAMES.get(r_type, f'type_{r_type}')
            # Rule 1 (all boards): Pages 1..N must never reference mutable Page-0 code/rodata directly
            if sz > 0 and dz == 0 and (saddr & ~1) >= ven_end:
                errors.append(
                    f'{elf_path.name}: un-veneered reference from Zone {sz} ({t_name} @ {r_offset:#x}) '
                    f'into mutable Page 0 symbol {sname or hex(saddr)} ({saddr:#x}, {rtype_str})'
                )
            # Rule 2 (firewalled production boards): Zero direct cross-zone references between Z1, Z2, and Z3
            elif firewalled and sz > 0 and dz in (2, 3):
                errors.append(
                    f'{elf_path.name}: cross-firewall reference from Zone {sz} ({t_name} @ {r_offset:#x}) '
                    f'into Zone {dz} symbol {sname or hex(saddr)} ({saddr:#x}, {rtype_str}); '
                    f'add {sname} to slot_veneers.S & cc1310f128_slot_wraps.rsp'
                )

    return errors


def check_pair(img_a: pathlib.Path, img_b: pathlib.Path) -> list[str]:
    """Verify slot-a.img and slot-b.img have identical size and pure +0xE000 aligned word diffs on Pages 1..N."""
    a = img_a.read_bytes()
    b = img_b.read_bytes()
    errors: list[str] = []
    if len(a) != len(b):
        return [f'{img_a.name} ({len(a)} B) != {img_b.name} ({len(b)} B)']
    max_pages = 14 if 'launchpad' in img_a.name else PROD_MAX_PAGES
    if len(a) > max_pages * PAGE_SIZE:
        errors.append(f'{img_a.name}: {len(a)} B exceeds {max_pages} pages ({max_pages * PAGE_SIZE} B)')

    # Check tail bytes if length is not a multiple of 4
    rem = len(a) % 4
    if rem and a[len(a) - rem :] != b[len(b) - rem :]:
        errors.append(f'{img_a.name}: trailing {rem} unaligned bytes differ between Slot A and Slot B')

    for off in range(PAGE_SIZE, len(a) - rem, 4):
        (wa,) = struct.unpack_from('<I', a, off)
        (wb,) = struct.unpack_from('<I', b, off)
        if wa != wb and (wb - wa) != SLOT_DELTA:
            errors.append(
                f'{img_a.name}: Page {off // PAGE_SIZE} offset {off:#x} has non-+0xE000 diff '
                f'(A={wa:#010x}, B={wb:#010x}, delta={(wb - wa) & 0xFFFFFFFF:#x})'
            )
            if len(errors) >= 10:
                break
    return errors


def _default_arm_gcc() -> str:
    lock = ROOT / 'tools' / 'toolchain.lock'
    for line in lock.read_text().splitlines():
        if line.startswith('ARM_GCC_DIR='):
            gcc_dir = line.split('=', 1)[1].strip()
            cand = ROOT / '.toolchain' / gcc_dir / 'bin' / 'arm-none-eabi-gcc'
            if cand.exists():
                return str(cand)
    return 'arm-none-eabi-gcc'


def probe_arm_struct_offsets(compiler: str) -> dict[str, dict]:
    """Compile an offsetof/sizeof assembly probe with arm-none-eabi-gcc (-mcpu=cortex-m3 -mthumb)."""
    lines = [
        '#include <stddef.h>',
        '#include "sensor_app.h"',
        'void __ows_offset_probe(void) {',
    ]
    for st_name, fields in STRUCT_FIELDS.items():
        lines.append(f'    __asm__ volatile(".ascii \\"OWS_SIZE:{st_name}:%c0\\\\n\\"" : : "i"(sizeof({st_name})));')
        for f in fields:
            lines.append(
                f'    __asm__ volatile(".ascii \\"OWS_OFF:{st_name}:{f}:%c0\\\\n\\"" : : '
                f'"i"(offsetof({st_name}, {f})));'
            )
    lines.append('}')
    src = '\n'.join(lines) + '\n'

    with tempfile.TemporaryDirectory() as td:
        c_file = pathlib.Path(td) / 'probe.c'
        s_file = pathlib.Path(td) / 'probe.s'
        c_file.write_text(src, encoding='utf-8')
        cmd = [
            compiler,
            '-mcpu=cortex-m3',
            '-mthumb',
            '-std=c11',
            f'-I{ROOT / "firmware" / "common"}',
            f'-I{ROOT / "firmware" / "common" / "gateway"}',
            f'-I{ROOT / "firmware" / "common" / "sensor"}',
            f'-I{ROOT / "firmware" / "hal"}',
            f'-I{ROOT / "firmware" / "apps" / "sensor"}',
            '-S',
            str(c_file),
            '-o',
            str(s_file),
        ]
        subprocess.run(cmd, check=True)
        asm = s_file.read_text(encoding='utf-8')

    result: dict[str, dict] = {k: {'sizeof': 0, 'fields': {}} for k in STRUCT_FIELDS}
    for m in re.finditer(r'OWS_SIZE:([a-zA-Z0-9_]+):(\d+)', asm):
        result[m.group(1)]['sizeof'] = int(m.group(2))
    for m in re.finditer(r'OWS_OFF:([a-zA-Z0-9_]+):([a-zA-Z0-9_]+):(\d+)', asm):
        result[m.group(1)]['fields'][m.group(2)] = int(m.group(3))
    return result


def check_structs(compiler: str, baseline_path: pathlib.Path, update: bool = False) -> list[str]:
    current = probe_arm_struct_offsets(compiler)
    if update:
        baseline_path.write_text(json.dumps(current, indent=2) + '\n', encoding='utf-8')
        return []
    if not baseline_path.exists():
        return [f'missing baseline file {baseline_path} (run with --update to create)']

    baseline = json.loads(baseline_path.read_text(encoding='utf-8'))
    errors: list[str] = []
    for st_name, base_info in baseline.items():
        cur_info = current.get(st_name)
        if not cur_info:
            errors.append(f'missing struct {st_name} in probe')
            continue
        cur_fields = cur_info['fields']
        for fname, exp_off in base_info['fields'].items():
            got_off = cur_fields.get(fname)
            if got_off is None:
                errors.append(f'{st_name}.{fname}: removed or renamed (was at offset {exp_off})')
            elif got_off != exp_off:
                errors.append(
                    f'{st_name}.{fname}: offset shifted from {exp_off} to {got_off} '
                    f'(append new fields at the end of {st_name} to avoid cross-page OTA cascades)'
                )
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description='Verify dual-slot CC1310 OTA build-stability invariants.')
    sub = ap.add_subparsers(dest='cmd', required=True)

    p_elf = sub.add_parser('check-elf', help='Verify cross-zone relocations and zone bounds in linked slot ELF(s)')
    p_elf.add_argument('elfs', nargs='+', type=pathlib.Path)
    p_elf.add_argument('--allow-stripped-relocs', action='store_true')

    p_pair = sub.add_parser(
        'check-pair', help='Verify slot-a.img vs slot-b.img size budget and +0xE000 relocation diffs'
    )
    p_pair.add_argument('slot_a', type=pathlib.Path)
    p_pair.add_argument('slot_b', type=pathlib.Path)

    p_st = sub.add_parser('check-structs', help='Verify append-only ARM field offsets of core sensor structs')
    p_st.add_argument('--compiler', default=None)
    p_st.add_argument('--baseline', type=pathlib.Path, default=DEFAULT_BASELINE)
    p_st.add_argument('--update', action='store_true')

    args = ap.parse_args()
    errors: list[str] = []
    if args.cmd == 'check-elf':
        for p in args.elfs:
            errors.extend(check_elf(p, require_relocs=not args.allow_stripped_relocs))
    elif args.cmd == 'check-pair':
        errors.extend(check_pair(args.slot_a, args.slot_b))
    elif args.cmd == 'check-structs':
        compiler = args.compiler or _default_arm_gcc()
        errors.extend(check_structs(compiler, args.baseline, update=args.update))

    if errors:
        for e in errors:
            print(f'slot_layout_check: error: {e}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
