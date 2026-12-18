# Checks on the dual-slot OTA build-stability layout, Page-0 veneer isolation, +0xE000 slot pair property,
# and append-only core sensor struct field offsets (issue #183, tools/slot_layout_check.py).
import importlib.util
import json
import pathlib

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
FW_DIR = ROOT / 'build' / 'fw' / 'firmware'

_SPEC = importlib.util.spec_from_file_location('slot_layout_check', ROOT / 'tools' / 'slot_layout_check.py')
assert _SPEC and _SPEC.loader
slc = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(slc)

SLOT_PRODUCTS = [
    'sensor-contact-v1',
    'sensor-motion-v1',
    'sensor-leak-v2',
    'sensor-climate-v2',
    'sensor-launchpad',
]


@pytest.mark.parametrize('product', SLOT_PRODUCTS)
def test_slot_elf_zones_and_pair_relocations(product):
    elf_a = FW_DIR / f'{product}-slot-a.elf'
    elf_b = FW_DIR / f'{product}-slot-b.elf'
    img_a = FW_DIR / f'{product}-slot-a.img'
    img_b = FW_DIR / f'{product}-slot-b.img'
    if not elf_a.exists():
        pytest.skip(f'{product} not built')

    # Full SHT_REL relocation checks run at CMake POST_BUILD before image_id.py stamps .ows_info;
    # here we re-verify section/veneer/.data LMA geometry on the final stamped ELFs and +0xE000 on .img pairs.
    assert slc.check_elf(elf_a, require_relocs=False) == []
    assert slc.check_elf(elf_b, require_relocs=False) == []
    assert slc.check_pair(img_a, img_b) == []


def test_core_sensor_struct_offsets_match_baseline():
    compiler = slc._default_arm_gcc()
    if not pathlib.Path(compiler).exists():
        pytest.skip('pinned arm-none-eabi-gcc toolchain not installed')
    assert slc.check_structs(compiler, slc.DEFAULT_BASELINE) == []


def test_check_pair_rejects_non_reloc_byte_diff(tmp_path):
    # Page 0 may differ arbitrarily; Pages 1..N must differ only by +0x0000E000 on 4-byte aligned words.
    page0_a = b'\x11' * 4096
    page0_b = b'\x22' * 4096
    page1_a = bytearray(b'\x00' * 4096)
    page1_b = bytearray(b'\x00' * 4096)
    page1_a[16:20] = (0x00002345).to_bytes(4, 'little')
    page1_b[16:20] = (0x00010345).to_bytes(4, 'little')

    a_path = tmp_path / 'sensor-contact-v1-slot-a.img'
    b_path = tmp_path / 'sensor-contact-v1-slot-b.img'
    a_path.write_bytes(page0_a + bytes(page1_a))
    b_path.write_bytes(page0_b + bytes(page1_b))
    assert slc.check_pair(a_path, b_path) == []

    # Introduce a 4-byte BL-like shift (-8) in Page 1 -> must be rejected!
    page1_b[24:28] = (0xFFF8F7FF).to_bytes(4, 'little')
    b_path.write_bytes(page0_b + bytes(page1_b))
    errs = slc.check_pair(a_path, b_path)
    assert len(errs) == 1 and 'non-+0xE000 diff' in errs[0]


def test_check_structs_detects_mid_struct_insertion(tmp_path):
    compiler = slc._default_arm_gcc()
    if not pathlib.Path(compiler).exists():
        pytest.skip('pinned arm-none-eabi-gcc toolchain not installed')

    tampered = json.loads(slc.DEFAULT_BASELINE.read_text(encoding='utf-8'))
    # Simulate an existing field having had a different baseline offset (as if a new field were inserted ahead of it)
    tampered['sensor_app_t']['fields']['ota_bat_deferred'] += 4
    bad_baseline = tmp_path / 'bad_offsets.json'
    bad_baseline.write_text(json.dumps(tampered), encoding='utf-8')
    errs = slc.check_structs(compiler, bad_baseline)
    assert len(errs) == 1 and 'sensor_app_t.ota_bat_deferred' in errs[0]
