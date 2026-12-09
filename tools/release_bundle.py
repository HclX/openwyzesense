#!/usr/bin/env python3
"""The release bundle (#89, #140): CI's build outputs organized by purpose into:

  1. Standalone OTA binaries (`ows-ota-*.bin` / `ows-ota-*.img`) at the release root, indexed by
     `manifest.json` (#42: device, board, product, size, SHA-256) so `wyzesense2mqtt-rs` and
     `ows-flash ota` can download individual OTA images directly.
  2. A single `ows-flash-bundle-{version}.zip` archive containing all initial-flash images
     (`firmware/ows-flash-*`), `ows-flash` (Linux x86-64), Linux udev rules, internal `SHA256SUMS`,
     and quick-start instructions.

    uv run tools/release_bundle.py --version v0.1.0 --firmware build/fw/firmware --out dist

Every image that carries a version string must carry --version: a bundle never mixes builds.
--ows-flash adds the ows-flash binary (crates/ows-flash, Linux x86-64) into the flash zip.
The ESP32 / ESP8266 relay images are released from HclX/wyzesenserelay, which carries
ows-gateway-contact-v1.
"""

import argparse
import hashlib
import json
import pathlib
import shutil
import sys
import zipfile

# Standalone OTA assets placed at the release root and indexed in manifest.json.
# (source in --firmware, release filename, device, what, how); {v} is the version.
# Note: sensor OTA filenames must retain `-slot-a` / `-slot-b` for wyzesense2mqtt-rs catalog lookup.
OTA_FIRMWARE = [
    (
        'gateway-dongle-app.bin',
        'ows-ota-gateway-dongle-{v}.bin',
        'Wyze USB dongle',
        'OTA: gateway',
        'wyzesense2mqtt-rs Firmware Manager (or `ows-flash flash` from the flash bundle)',
    ),
    (
        'gateway-contact-v1-app.bin',
        'ows-ota-gateway-contact-v1-{v}.bin',
        'Wyze v1 contact (IP relay gateway)',
        'OTA: bridged CC1310 gateway',
        'wyzesense2mqtt-rs Firmware Manager (streams over Wi-Fi via relay `POST /contact/flash?keep=1`)',
    ),
    (
        'sensor-contact-v1-slot-a.img',
        'ows-ota-sensor-contact-v1-slot-a-{v}.img',
        'Wyze v1 contact',
        'OTA: sensor slot A',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-contact-v1-slot-b.img',
        'ows-ota-sensor-contact-v1-slot-b-{v}.img',
        'Wyze v1 contact',
        'OTA: sensor slot B',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-motion-v1-slot-a.img',
        'ows-ota-sensor-motion-v1-slot-a-{v}.img',
        'Wyze v1 motion',
        'OTA: sensor slot A',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-motion-v1-slot-b.img',
        'ows-ota-sensor-motion-v1-slot-b-{v}.img',
        'Wyze v1 motion',
        'OTA: sensor slot B',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-leak-v2-slot-a.img',
        'ows-ota-sensor-leak-v2-slot-a-{v}.img',
        'Wyze v2 leak',
        'OTA: sensor slot A',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-leak-v2-slot-b.img',
        'ows-ota-sensor-leak-v2-slot-b-{v}.img',
        'Wyze v2 leak',
        'OTA: sensor slot B',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-climate-v2-slot-a.img',
        'ows-ota-sensor-climate-v2-slot-a-{v}.img',
        'Wyze v2 climate',
        'OTA: sensor slot A',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
    (
        'sensor-climate-v2-slot-b.img',
        'ows-ota-sensor-climate-v2-slot-b-{v}.img',
        'Wyze v2 climate',
        'OTA: sensor slot B',
        'wyzesense2mqtt-rs OTA (or `ows-flash ota MAC SLOT_A SLOT_B`)',
    ),
]

# Initial-flash images packed into `ows-flash-bundle-{v}.zip` under `firmware/`.
# (source in --firmware, zip path, device, what, how); {v} is the version.
FLASH_FIRMWARE = [
    (
        'gateway-dongle-app.bin',
        'firmware/ows-flash-gateway-dongle-{v}.bin',
        'Wyze USB dongle',
        'flash: gateway',
        '`./ows-flash backup backups/dongle-1`, then `./ows-flash flash FILE --backup backups/dongle-1 --yes`',
    ),
    (
        'gateway-contact-v1-app.bin',
        'firmware/ows-flash-gateway-contact-v1-{v}.bin',
        'Wyze v1 contact',
        'flash: gateway (for an ESP relay)',
        'carried by HclX/wyzesenserelay; or `./ows-flash v1 provision --gateway --app FILE`',
    ),
    (
        'boot-wyze_contact_v1.bin',
        'firmware/ows-flash-sensor-contact-v1-boot-{v}.bin',
        'Wyze v1 contact',
        'flash: sensor boot selector',
        '`./ows-flash v1 provision --sensor --boot FILE --slot-a <slot A>`',
    ),
    (
        'sensor-contact-v1-slot-a.img',
        'firmware/ows-flash-sensor-contact-v1-slot-a-{v}.img',
        'Wyze v1 contact',
        'flash: sensor slot A',
        '`./ows-flash v1 provision --sensor --boot <boot> --slot-a FILE`',
    ),
    (
        'boot-wyze_motion_v1.bin',
        'firmware/ows-flash-sensor-motion-v1-boot-{v}.bin',
        'Wyze v1 motion',
        'flash: sensor boot selector',
        '`./ows-flash v1 provision --sensor --board wyze_motion_v1 --boot FILE --slot-a <slot A>`',
    ),
    (
        'sensor-motion-v1-slot-a.img',
        'firmware/ows-flash-sensor-motion-v1-slot-a-{v}.img',
        'Wyze v1 motion',
        'flash: sensor slot A',
        '`./ows-flash v1 provision --sensor --board wyze_motion_v1 --boot <boot> --slot-a FILE`',
    ),
    (
        'boot-wyze_leak.bin',
        'firmware/ows-flash-sensor-leak-v2-boot-{v}.bin',
        'Wyze v2 leak',
        'flash: sensor boot selector',
        '`./ows-flash v1 provision --sensor --board wyze_leak --boot FILE --slot-a <slot A>`',
    ),
    (
        'sensor-leak-v2-slot-a.img',
        'firmware/ows-flash-sensor-leak-v2-slot-a-{v}.img',
        'Wyze v2 leak',
        'flash: sensor slot A',
        '`./ows-flash v1 provision --sensor --board wyze_leak --boot <boot> --slot-a FILE`',
    ),
    (
        'boot-wyze_climate.bin',
        'firmware/ows-flash-sensor-climate-v2-boot-{v}.bin',
        'Wyze v2 climate',
        'flash: sensor boot selector',
        '`./ows-flash v1 provision --sensor --board wyze_climate --boot FILE --slot-a <slot A>`',
    ),
    (
        'sensor-climate-v2-slot-a.img',
        'firmware/ows-flash-sensor-climate-v2-slot-a-{v}.img',
        'Wyze v2 climate',
        'flash: sensor slot A',
        '`./ows-flash v1 provision --sensor --board wyze_climate --boot <boot> --slot-a FILE`',
    ),
]

# All required build outputs from --firmware (deduplicated, preserving order).
FIRMWARE = list(dict.fromkeys([*(r[0] for r in OTA_FIRMWARE), *(r[0] for r in FLASH_FIRMWARE)]))

# (source name in --firmware) -> (product, board directory), as firmware/products.cmake names them
PRODUCT_BOARD = {
    'gateway-dongle-app.bin': ('gateway-dongle', 'wyze_dongle'),
    'gateway-contact-v1-app.bin': ('gateway-contact-v1', 'wyze_contact_v1'),
    'boot-wyze_contact_v1.bin': ('boot', 'wyze_contact_v1'),
    'sensor-contact-v1-slot-a.img': ('sensor-contact-v1', 'wyze_contact_v1'),
    'sensor-contact-v1-slot-b.img': ('sensor-contact-v1', 'wyze_contact_v1'),
    'boot-wyze_motion_v1.bin': ('boot', 'wyze_motion_v1'),
    'sensor-motion-v1-slot-a.img': ('sensor-motion-v1', 'wyze_motion_v1'),
    'sensor-motion-v1-slot-b.img': ('sensor-motion-v1', 'wyze_motion_v1'),
    'boot-wyze_leak.bin': ('boot', 'wyze_leak'),
    'sensor-leak-v2-slot-a.img': ('sensor-leak-v2', 'wyze_leak'),
    'sensor-leak-v2-slot-b.img': ('sensor-leak-v2', 'wyze_leak'),
    'boot-wyze_climate.bin': ('boot', 'wyze_climate'),
    'sensor-climate-v2-slot-a.img': ('sensor-climate-v2', 'wyze_climate'),
    'sensor-climate-v2-slot-b.img': ('sensor-climate-v2', 'wyze_climate'),
}

ROOT = pathlib.Path(__file__).resolve().parents[1]
GUIDE = 'https://github.com/HclX/openwyzesense'
ZIP_MTIME = (2020, 1, 1, 0, 0, 0)

QUICK_START = [
    '## Without the repository: a Wyze USB dongle',
    '',
    'Download and unzip `ows-flash-bundle-<version>.zip` (Linux x86-64):',
    '',
    '1. Install `udev/99-wyze-dongle.rules` (or run `./ows-flash` with `sudo`).',
    '2. Back up the dongle (its stock firmware and sensor list; keep this directory, it is the way back):',
    '   `./ows-flash backup backups/dongle-1`',
    '3. Flash our gateway; the paired sensors are carried over (`--nv migrate`; it lists any it has to drop, and',
    '   saves the list as `nv.json` in the backup):',
    '   `./ows-flash flash firmware/ows-flash-gateway-dongle-<version>.bin --backup backups/dongle-1 --yes`',
    '   If it says so, unplug the dongle and plug it back in.',
    '4. Back to stock at any time: `./ows-flash restore --backup backups/dongle-1 --yes`.',
    '',
    'Moving the sensors to an ESP relay instead: `./ows-flash nv export backups/dongle-1/flash.bin -o nv.json`, then',
    "Import `nv.json` on the relay's page (the relay: HclX/wyzesenserelay).",
    '',
    '## Without the repository: sensors and the contact-board gateway',
    '',
    'Prepared once on the bench, wired to a LaunchPad (the wiring: the user guide, levels 2-4):',
    "`./ows-flash fetch-uniflash` (TI UniFlash from TI, ~380 MB, once; TI's own tool, not redistributed here),",
    'install `udev/71-ti-xds110.rules`, then:',
    '`./ows-flash v1 provision --sensor --boot firmware/ows-flash-sensor-<board>-boot-<version>.bin \\',
    '  --slot-a firmware/ows-flash-sensor-<board>-slot-a-<version>.img`',
    'or `./ows-flash v1 provision --gateway --app firmware/ows-flash-gateway-contact-v1-<version>.bin`.',
    'It backs the unit up first (`backups/<board>/<MAC>`). Later updates go over the air via `wyzesense2mqtt-rs`',
    'or `./ows-flash ota MAC <ows-ota-...-slot-a.img> <ows-ota-...-slot-b.img>`.',
    '',
]

UDEV = [
    ('99-wyze-dongle.rules', 'Wyze USB dongle'),
    ('71-ti-xds110.rules', 'LaunchPad XDS110 (v1/v2 sensor bench)'),
]
MANIFEST_FORMAT = 'openwyzesense-release'
NO_VERSION = {
    'boot-wyze_contact_v1.bin',
    'boot-wyze_motion_v1.bin',
    'boot-wyze_leak.bin',
    'boot-wyze_climate.bin',
}  # boot selectors carry no version string


def _zip_write_bytes(zf: zipfile.ZipFile, arcname: str, data: bytes, mode: int = 0o644) -> None:
    info = zipfile.ZipInfo(arcname, date_time=ZIP_MTIME)
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = (0o100000 | mode) << 16
    zf.writestr(info, data)


def bundle(version, firmware, out, ows_flash=None):
    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    firmware = pathlib.Path(firmware)
    rows, errors, files = [], [], []

    def read_verified(src_path: pathlib.Path, versioned: bool) -> bytes | None:
        if not src_path.is_file():
            errors.append(f'missing: {src_path}')
            return None
        data = src_path.read_bytes()
        want = version.encode()
        if versioned and want not in data:
            errors.append(
                f'{src_path}: does not carry {version} (a different build, or one that did not know its version?)'
            )
            return None
        return data

    # Validate every required firmware input once up front.
    fw_data: dict[str, bytes] = {}
    for src_name in FIRMWARE:
        data = read_verified(firmware / src_name, src_name not in NO_VERSION)
        if data is not None:
            fw_data[src_name] = data

    # Validate udev rules and optional ows-flash tool.
    udev_data: dict[str, bytes] = {}
    for rule, _ in UDEV:
        data = read_verified(ROOT / 'tools' / 'udev' / rule, versioned=False)
        if data is not None:
            udev_data[rule] = data

    tool_data: bytes | None = None
    if ows_flash:
        tool_data = read_verified(pathlib.Path(ows_flash), versioned=False)

    if errors:
        raise SystemExit('release bundle not made:\n  ' + '\n  '.join(errors))

    # 1. Assemble single flash bundle zip (`ows-flash-bundle-{version}.zip`).
    zip_name = f'ows-flash-bundle-{version}.zip'
    zip_path = out / zip_name
    zip_rows: list[tuple[str, str, str, str]] = []
    zip_entries: list[tuple[str, bytes, int]] = []

    for src_name, arc_tpl, device, what, how in FLASH_FIRMWARE:
        arcname = arc_tpl.format(v=version)
        zip_entries.append((arcname, fw_data[src_name], 0o644))
        zip_rows.append((arcname, device, what, how))

    if tool_data is not None:
        zip_entries.append(('ows-flash', tool_data, 0o755))
        zip_rows.append(
            (
                'ows-flash',
                'Linux PC (x86-64)',
                'tool: back up, flash, restore, provision, OTA',
                '`./ows-flash --help`',
            )
        )

    for rule, device in UDEV:
        arcname = f'udev/{rule}'
        zip_entries.append((arcname, udev_data[rule], 0o644))
        zip_rows.append(
            (
                arcname,
                device,
                'Linux udev rule: access without root',
                f'`sudo cp {arcname} /etc/udev/rules.d/ && sudo udevadm control --reload && sudo udevadm trigger`',
            )
        )

    zip_sums = ''.join(f'{hashlib.sha256(data).hexdigest()}  {arcname}\n' for arcname, data, _ in zip_entries)
    zip_readme = '\n'.join(
        [
            f'# OpenWyzeSense {version} — Flash Bundle',
            '',
            'All initial-flash firmware images, Linux `ows-flash` tool, and udev rules in one archive.',
            'Verify with `sha256sum -c SHA256SUMS`.',
            '',
            '| File | Device | What | How to use |',
            '|---|---|---|---|',
            *(f'| `{n}` | {dev} | {what} | {how} |' for n, dev, what, how in zip_rows),
            '',
            *QUICK_START,
        ]
    )

    with zipfile.ZipFile(zip_path, 'w') as zf:
        for arcname, data, mode in zip_entries:
            _zip_write_bytes(zf, arcname, data, mode)
        _zip_write_bytes(zf, 'SHA256SUMS', zip_sums.encode('utf-8'), 0o644)
        _zip_write_bytes(zf, 'README.md', zip_readme.encode('utf-8'), 0o644)

    zip_bytes = zip_path.read_bytes()
    rows.append(
        (
            zip_name,
            'All supported hardware',
            'flash bundle: all initial-flash images, `ows-flash`, udev rules',
            'Unzip and follow `README.md` inside (see Quick Start below)',
        )
    )
    files.append(
        {
            'file': zip_name,
            'device': 'All supported hardware',
            'what': 'flash bundle: all initial-flash images, ows-flash, udev rules',
            'board': None,
            'product': 'flash-bundle',
            'size': len(zip_bytes),
            'sha256': hashlib.sha256(zip_bytes).hexdigest(),
        }
    )

    # 2. Emit standalone OTA binaries at the release root.
    for src_name, name_tpl, device, what, how in OTA_FIRMWARE:
        name = name_tpl.format(v=version)
        data = fw_data[src_name]
        shutil.copyfile(firmware / src_name, out / name)
        product, board = PRODUCT_BOARD[src_name]
        rows.append((name, device, what, how))
        files.append(
            {
                'file': name,
                'device': device,
                'what': what,
                'board': board,
                'product': product,
                'size': len(data),
                'sha256': hashlib.sha256(data).hexdigest(),
            }
        )

    sums = ''.join(f'{hashlib.sha256((out / n).read_bytes()).hexdigest()}  {n}\n' for n, *_ in rows)
    (out / 'SHA256SUMS').write_text(sums)
    manifest = {'format': MANIFEST_FORMAT, 'version': version, 'files': files}
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    lines = [
        f'# OpenWyzeSense {version}',
        '',
        'Firmware for Wyze Sense v1/v2 hardware (the ESP32/ESP8266 IP relay: HclX/wyzesenserelay), and the',
        '`ows-flash` tool. Step by step,',
        f'with only these files: the user guide, {GUIDE}/tree/{version}/docs/guide. Check the files with',
        "`sha256sum -c SHA256SUMS`; manifest.json lists the same with each file's board and product, for programs",
        '(crates/ows-host, wyzesense2mqtt-rs).',
        '',
        '- **First-time flashing**: download `ows-flash-bundle-' + version + '.zip` (contains all initial-flash',
        '  images, `ows-flash`, and udev rules).',
        '- **Over-the-air updates (OTA)**: `ows-ota-*` files are kept standalone for direct download by',
        '  `wyzesense2mqtt-rs` and `ows-flash ota`.',
        '',
        'Before the first write to a Wyze device, back up its stock firmware (the tools do this, or refuse',
        'without one).',
        '',
        '| File | Device | What | How to install |',
        '|---|---|---|---|',
        *(f'| `{n}` | {dev} | {what} | {how} |' for n, dev, what, how in rows),
        '',
        *QUICK_START,
    ]
    (out / 'README.md').write_text('\n'.join(lines))
    return [r[0] for r in rows]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--version', required=True)
    ap.add_argument('--firmware', required=True, help='build/fw/firmware (CI: the firmware artifact)')
    ap.add_argument('--ows-flash', help='the ows-flash binary (cargo build --release -p ows-flash)')
    ap.add_argument('--out', required=True)
    a = ap.parse_args(argv)
    names = bundle(a.version, a.firmware, a.out, a.ows_flash)
    print(f'{len(names)} files in {a.out}', file=sys.stderr)


if __name__ == '__main__':
    main()
