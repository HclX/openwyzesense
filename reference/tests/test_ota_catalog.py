"""Unit tests for tools/ota_catalog.py."""

import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))

import ota_catalog  # noqa: E402


def _write_manifest(directory: pathlib.Path, version: str, product: str, filename: str):
    directory.mkdir(parents=True, exist_ok=True)
    manifest = {
        'format': 'openwyzesense-release',
        'version': version,
        'files': [
            {
                'file': filename,
                'device': 'test',
                'what': 'test',
                'board': None,
                'product': product,
                'size': 4,
                'sha256': '0' * 64,
            }
        ],
    }
    (directory / 'manifest.json').write_text(json.dumps(manifest), encoding='utf-8')


def test_parse_version_u32():
    assert ota_catalog.parse_version_u32('v0.2.8') == (0 << 24) | (2 << 16) | (8 << 8)
    assert ota_catalog.parse_version_u32('v1.2.3-rc1') == (1 << 24) | (2 << 16) | (3 << 8)
    assert ota_catalog.parse_version_u32('not-a-version') is None


def test_build_catalog_from_local_dirs_and_rules(tmp_path):
    ows_old = tmp_path / 'ows-0.2.7'
    ows_new = tmp_path / 'ows-0.2.8'
    relay_rel = tmp_path / 'relay-0.1.0'
    _write_manifest(ows_old, 'v0.2.7', 'gateway-dongle', 'ows-gateway-dongle-v0.2.7.bin')
    _write_manifest(ows_new, 'v0.2.8', 'gateway-dongle', 'ows-gateway-dongle-v0.2.8.bin')
    _write_manifest(relay_rel, 'v0.1.0', 'relay-esp32-ota', 'ows-relay-esp32-ota-v0.1.0.bin')

    out = tmp_path / 'ota-catalog.json'
    ota_catalog.main(
        [
            '--rules',
            str(ROOT / 'ota' / 'rules.json'),
            '--local-ows',
            str(ows_old),
            '--local-ows',
            str(ows_new),
            '--local-relay',
            str(relay_rel),
            '--out',
            str(out),
        ]
    )
    doc = json.loads(out.read_text(encoding='utf-8'))
    assert doc['format'] == 'openwyzesense-ota-catalog'
    assert doc['schema'] == 1
    assert [r['version'] for r in doc['releases']['openwyzesense']] == ['v0.2.8', 'v0.2.7']
    assert [r['version'] for r in doc['releases']['wyzesenserelay']] == ['v0.1.0']
    assert doc['rules'][0]['id'] == 'legacy-pre-buttonless-hint'
