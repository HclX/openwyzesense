#!/usr/bin/env python3
"""Pairs the bench's controllable sensor (lab.toml, docs/lab.md: the LaunchPad running sensor-launchpad) with its
gateway, by the sensor's console: no button. It TRANSMITS on the bench's test PAN: run it only on a bench you may
transmit on (lab.toml's radio.test_pans).

Before pairing it gives the gateway the bench's network key (lab.toml host.w2m_config, or OWS_NETWORK_KEY) and turns
GW_FLAG_ANNOUNCE on, so the sensor comes out secured under the same key the bench's host pushes; with no key it pairs
unsecured. The gateway is the role gateway+local-host-link@home (a dongle), and nothing else may hold it meanwhile.

    uv run python tools/lab_pair.py [--type 0E] [--lab PATH]
"""

import argparse
import os
import pathlib
import sys
import termios
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'reference'), str(ROOT / 'tools')]
import owslab  # noqa: E402
from host_link import HostLink  # noqa: E402
from wyzesense_ref import host  # noqa: E402


class Console:
    """The sensor app's text console (115200 8N1)"""

    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        a = termios.tcgetattr(self.fd)
        a[0] = a[1] = 0
        a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        a[3] = 0
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
        self.buf = ''

    def say(self, line):
        os.write(self.fd, (line + '\r\n').encode())

    def lines(self, seconds):
        end, out = time.time() + seconds, []
        while time.time() < end:
            try:
                self.buf += os.read(self.fd, 4096).decode(errors='replace')
            except BlockingIOError:
                time.sleep(0.02)
            *done, self.buf = self.buf.split('\n')
            out += [x.strip() for x in done if x.strip()]
        return out

    def wait(self, prefix, seconds, pump=None):
        end = time.time() + seconds
        while time.time() < end:
            for line in self.lines(0.1):
                if line.startswith(prefix):
                    return line
            if pump:
                pump()
        return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--lab', help='lab file (default: OWS_LAB, else lab.toml)')
    ap.add_argument('--type', default=None, help='sensor type to pair as (hex, e.g. 0E); default: as the board is')
    a = ap.parse_args(argv)
    lab = owslab.load(a.lab)
    topo = lab.resolve('gateway+local-host-link@home', 'controllable-sensor')
    gw, lp = topo['gateway+local-host-link@home'], topo['controllable-sensor']
    pan = lab.networks['home'].pan
    if pan is None:
        sys.exit('lab.toml: [networks.home] needs its pan')
    lab.radio.check_tx_pan(pan)
    (gw_where, p1), (lp_where, p2) = owslab.locate(gw.device), owslab.locate(lp.device)
    if p1 or p2:
        sys.exit(f'{gw.name}: {p1}' if p1 else f'{lp.name}: {p2}')
    key = lab.net_key()

    board = Console(lp_where['uart'])
    board.say('info')
    info = board.wait('info ', 3)
    if not info:
        sys.exit(f'{lp.name}: no answer to "info" on its console (is it running sensor-launchpad?)')
    mac = info.split()[1].encode()
    dongle = HostLink(gw_where['hidraw'])
    try:
        hs = dongle.handshake()
        if hs['mac'].decode() != gw.mac:
            sys.exit(f'{gw.name}: answers as {hs["mac"].decode()}, lab.toml says {gw.mac}')
        if key:
            assert dongle.net_key(key), 'the gateway did not take the network key'
        flags = dongle.flags()
        dongle.flags((flags[0] if flags else 0) | host.FLAG_ANNOUNCE)
        if mac in dongle.sensors():
            dongle.call(host.DELETE_SENSOR, mac)
        board.say('leave')
        if a.type:
            board.say(f'type {a.type}')
        token = os.urandom(16)
        assert dongle.call(host.SET_SCAN, b'\x01')[0]['payload'] == b''
        try:
            board.say('join')
            scan = dongle.wait_for(host.SCAN_RESULT, 10)
            assert scan, 'no scan result: the sensor did not ask to join'
            assert dongle.call(host.GET_R1, mac + token, timeout=10), 'no R1 reply'
        finally:
            dongle.call(host.SET_SCAN, b'\x00')
        dongle.call(host.VERIFY_SENSOR, mac + b'\xff\x04')
        joined = board.wait('joined', 10, pump=lambda: dongle.packets(0.1))
        assert joined and int(joined.split()[1], 16) == pan, f'not joined on {pan:#06x}: {joined}'
        secure = board.wait('secure session', 10, pump=lambda: dongle.packets(0.1)) if key else None
        print(f'{lp.name} {mac.decode()} paired with {gw.name} on PAN {pan:#06x}' + (', secured' if secure else ''))
        if key and not secure:
            print('  (no "secure session" yet: it says hello with its first report)')
    finally:
        dongle.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
