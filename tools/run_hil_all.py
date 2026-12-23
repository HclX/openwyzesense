#!/usr/bin/env python3
"""Run the complete OpenWyzeSense real-hardware RF HIL suite in fixed order:

  1. tools/bench_test.py --require-ota           (plaintext + OTA matrix + 300 s motion_profile)
  2. tools/bench_secure_test.py --with-ota       (secured link + WDT + sealed OTA + rollback)

This suite is intentionally slow (~20 min, including the full 300 s PIR clear wait in `motion_profile`).
Verify unit tests, firmware builds, pytest, and lint first, then run this once at the end.
Stop the local test `wyzesense2mqtt-rs` daemon before running (it owns `/dev/hidraw0`), and restore it after.
"""

import argparse
import pathlib
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--dongle', default='dongle', help='Gateway device path or "dongle" (auto-detect /dev/hidraw*)')
    ap.add_argument('--dongle-mac', default=None, help='Expected gateway MAC (8-char ASCII)')
    ap.add_argument('--sensor-tty', default=None, help='LaunchPad sensor UART (/dev/ttyACM*)')
    ap.add_argument('--sensor-mac', default=None, help='Expected LaunchPad sensor MAC (8-char ASCII)')
    ap.add_argument(
        '--fw-dir',
        default=str(ROOT / 'build' / 'fw' / 'firmware'),
        help='Directory containing sensor-launchpad-slot-{a,b}.raw (default: build/fw/firmware)',
    )
    ap.add_argument('--restore-slot', action='store_true', help='Erase upgraded slots via OpenOCD after OTA cases')
    ap.add_argument(
        '--with-motion-backoff',
        action='store_true',
        help='Also run optional motion_offline_backoff case (requires PR #197 sensor_profile)',
    )
    args = ap.parse_args()

    fw_dir = pathlib.Path(args.fw_dir)
    for name in ('sensor-launchpad-slot-a.raw', 'sensor-launchpad-slot-b.raw'):
        if not (fw_dir / name).exists():
            sys.exit(f'run_hil_all: missing {fw_dir / name} (run cmake --preset fw && cmake --build --preset fw)')

    common = ['--dongle', args.dongle, '--fw-dir', str(fw_dir)]
    if args.dongle_mac:
        common += ['--dongle-mac', args.dongle_mac]
    if args.sensor_tty:
        common += ['--sensor-tty', args.sensor_tty]
    if args.sensor_mac:
        common += ['--sensor-mac', args.sensor_mac]
    if args.restore_slot:
        common.append('--restore-slot')

    sec_cmd = [sys.executable, str(ROOT / 'tools' / 'bench_secure_test.py'), *common, '--with-ota']
    if args.with_motion_backoff:
        sec_cmd.append('--with-motion-backoff')

    suites = [
        ('bench_test', [sys.executable, str(ROOT / 'tools' / 'bench_test.py'), *common, '--require-ota']),
        ('bench_secure_test', sec_cmd),
    ]

    results = []
    overall_ok = True
    for label, cmd in suites:
        print(f'\n==================== {label} ====================', flush=True)
        print(f'CMD: {" ".join(cmd)}', flush=True)
        t0 = time.monotonic()
        rc = subprocess.run(cmd, check=False).returncode
        dt = time.monotonic() - t0
        results.append((label, rc, dt))
        if rc != 0:
            overall_ok = False
            break

    print('\n==================== HIL SUMMARY ====================')
    for label, rc, dt in results:
        status = 'PASS' if rc == 0 else f'FAIL (exit {rc})'
        print(f'  {label:20s} {status:16s} {dt:6.1f} s')
    if not overall_ok:
        sys.exit(1)
    print('ALL HIL SUITES PASSED!')


if __name__ == '__main__':
    main()
