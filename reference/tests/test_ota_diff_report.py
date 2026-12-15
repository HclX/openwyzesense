"""Unit tests for tools/ota_diff_report.py (#177)."""

import importlib.util
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def _load_module():
    spec = importlib.util.spec_from_file_location('ota_diff_report', ROOT / 'tools' / 'ota_diff_report.py')
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules['ota_diff_report'] = mod
    spec.loader.exec_module(mod)
    return mod


def test_compare_slot_images_identical_and_partial():
    mod = _load_module()
    base = bytearray(b'\xaa' * (4 * mod.PAGE_SIZE + 512))
    # Identical: 0 changed pages
    same = mod.compare_slot_images(bytes(base), bytes(base))
    assert same['total_pages'] == 5
    assert same['changed_pages'] == 0
    assert same['skipped_pages'] == 5
    assert same['changed_bytes'] == 0
    assert same['ota_blocks'] == 0
    assert same['saved_pct'] == 100.0

    # Mutate Page 0 and Page 4 (last partial page, 512 B)
    mod_img = bytearray(base)
    mod_img[10] ^= 0xFF
    mod_img[4 * mod.PAGE_SIZE + 100] ^= 0x01
    diff = mod.compare_slot_images(bytes(base), bytes(mod_img))
    assert diff['total_pages'] == 5
    assert diff['changed_pages'] == 2
    assert diff['changed_page_indices'] == [0, 4]
    assert diff['changed_bytes'] == mod.PAGE_SIZE + 512
    assert diff['ota_blocks'] == (mod.PAGE_SIZE + 512 + mod.OTA_BLOCK_SIZE - 1) // mod.OTA_BLOCK_SIZE
    assert abs(diff['saved_pct'] - 60.0) < 0.01


def test_index_and_format_markdown(tmp_path):
    mod = _load_module()
    p_a = tmp_path / 'ows-ota-sensor-contact-v1-slot-a-v0.2.23.img'
    p_b = tmp_path / 'sensor-contact-v1-slot-b.img'
    p_a.write_bytes(b'\x11' * (3 * mod.PAGE_SIZE))
    p_b.write_bytes(b'\x22' * (3 * mod.PAGE_SIZE))
    idx = mod.index_local_images(tmp_path)
    assert set(idx.keys()) == {('sensor-contact-v1', 'slot-a'), ('sensor-contact-v1', 'slot-b')}

    new_a = bytearray(b'\x11' * (3 * mod.PAGE_SIZE))
    new_a[0] = 0x99
    md = mod.format_markdown(
        'v0.2.24',
        {('sensor-contact-v1', 'slot-a'): bytes(new_a)},
        [('v0.2.23', {('sensor-contact-v1', 'slot-a'): p_a.read_bytes()})],
    )
    assert 'v0.2.23' in md
    assert '1/3' in md
    assert '67%' in md
