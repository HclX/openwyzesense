"""tools/lab.py (python -m owslab): check a bench's lab.toml without touching any radio or flash.

    uv run python tools/lab.py check [--lab PATH] [--probe]   the devices, where they are, which topologies fit
    uv run python tools/lab.py resolve ROLE [ROLE...]         which device would fill each role
    uv run python tools/lab.py roles                          the roles and topologies tests use

--probe also asks network devices (an ESP relay's GET /api/status); it never opens a USB device.
"""

import argparse
import json
import sys
import urllib.request

from . import ROLES, TOPOLOGIES, LabError, Unsatisfiable, load, locate
from .config import key_fingerprint


def _probe_relay(url):
    try:
        with urllib.request.urlopen(url.rstrip('/') + '/api/status', timeout=3) as r:
            s = json.loads(r.read().decode(errors='replace'), strict=False)
        return f'up: {s.get("chip", "?")} build {s.get("build", "?")}'
    except (OSError, ValueError) as e:
        return f'no answer ({e})'


def check(lab, probe):
    ok = True
    print(f'bench: {lab.name or "(unnamed)"}  ({lab.path})')
    r = lab.radio
    print(f'radio: test PANs {", ".join(f"{p:#06x}" for p in r.test_pans) or "none (no test may transmit)"}', end='')
    print(f'; forbidden {", ".join(f"{p:#06x}" for p in r.forbidden_pans) or "none"}')
    for k, v in lab.host.items():
        print(f'host.{k}: {v}{"" if k == "w2m_url" or v.exists() else "  (missing)"}')
    try:
        key = lab.net_key()
        print(f'network key: {"fingerprint " + key_fingerprint(key) if key else "none (tests push a random one)"}')
    except LabError as e:
        ok = False
        print(f'ERR network key: {e}')
    for n in lab.networks.values():
        pan = f'PAN {n.pan:#06x}' if n.pan is not None else 'PAN as its gateway formed it'
        print(f'network {n.name}: {pan}, gateways {", ".join(n.gateways)}{", roaming" if n.roaming else ""}')
    print()
    for d in lab.devices.values():
        found, problem = locate(d)
        where = ', '.join(f'{k} {v}' for k, v in found.items())
        if d.kind == 'esp-relay' and probe:
            where += f'  [{_probe_relay(d.url)}]'
        mark = 'ok ' if problem is None else 'ERR'
        ok &= problem is None
        print(f'{mark} {d.name:<16} {d.kind:<12} {where}{"  -- " + problem if problem else ""}')
        extra = ('  protected' if d.protected else '') + (f'  network {d.network}' if d.network else '')
        print(f'    modes: {", ".join(sorted(d.modes))}; caps: {", ".join(sorted(d.caps)) or "none"}{extra}')
    print()
    for name, specs in TOPOLOGIES.items():
        try:
            topo = lab.resolve(*specs)
            print(f'{name:<13} ' + ', '.join(f'{label} = {a.device.name}' for label, a in topo))
        except Unsatisfiable as e:
            print(f'{name:<13} cannot run: {str(e).split(": ", 1)[-1]}')
    return ok


def main(argv=None):
    ap = argparse.ArgumentParser(prog='owslab', description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument('--lab', help='lab file (default: OWS_LAB, else lab.toml at the repository root)')
    sub = ap.add_subparsers(dest='cmd', required=True)
    c = sub.add_parser('check')
    c.add_argument('--probe', action='store_true', help='also ask network devices (GET only)')
    r = sub.add_parser('resolve')
    r.add_argument('roles', nargs='+')
    sub.add_parser('roles')
    a = ap.parse_args(argv)
    if a.cmd == 'roles':
        for name, role in ROLES.items():
            print(f'{name:<20} {role.help}')
        print()
        for name, specs in TOPOLOGIES.items():
            print(f'{name:<20} {" + ".join(specs)}')
        return 0
    try:
        lab = load(a.lab)
    except LabError as e:
        print(f'error: {e}', file=sys.stderr)
        return 2
    if lab.path is None:
        print('error: no lab.toml (copy lab.example.toml, or set OWS_LAB)', file=sys.stderr)
        return 2
    if a.cmd == 'check':
        return 0 if check(lab, a.probe) else 1
    try:
        topo = lab.resolve(*a.roles)
    except Unsatisfiable as e:
        print(f'error: {e}', file=sys.stderr)
        return 1
    for label, assigned in topo:
        found, problem = locate(assigned.device)
        print(f'{label:<28} {assigned.device.name} as {assigned.mode}  {found}{"  -- " + problem if problem else ""}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
