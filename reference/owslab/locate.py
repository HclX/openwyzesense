"""Where a bench's devices are on this machine, read-only: sysfs and /dev/serial/by-id only, never opening a
device (so it is safe while another program holds one, and touches no radio)."""

import pathlib
import re

SYS = pathlib.Path('/sys')
DEV = pathlib.Path('/dev')
PORT_RX = re.compile(r'^\d+-[\d.]+$')  # a USB device's sysfs name: bus-port[.port...]
XDS110 = 'usb-Texas_Instruments_XDS110'  # its /dev/serial/by-id names; the serial follows, then -ifNN


def _read(p):
    try:
        return p.read_text(errors='replace').strip()
    except OSError:
        return ''


def usb_devices(sys_root=SYS):
    """(vid:pid, serial, port) for every USB device"""
    out = []
    base = sys_root / 'bus' / 'usb' / 'devices'
    if not base.is_dir():
        return out
    for d in sorted(base.iterdir()):
        if not PORT_RX.match(d.name):
            continue
        vid, pid = _read(d / 'idVendor'), _read(d / 'idProduct')
        if vid and pid:
            out.append((f'{vid.lower()}:{pid.lower()}', _read(d / 'serial'), d.name))
    return out


def _port_of(path):
    """The USB device a sysfs node hangs off (its bus-port name), or ''"""
    try:
        parts = path.resolve().parts
    except OSError:
        return ''
    ports = [p for p in parts if PORT_RX.match(p)]
    return ports[-1] if ports else ''


def hidraws(usb_id, sys_root=SYS, dev_root=DEV):
    """(/dev/hidrawN, port) for every hidraw node of usb_id"""
    vid, pid = (int(x, 16) for x in usb_id.split(':'))
    out = []
    base = sys_root / 'class' / 'hidraw'
    if not base.is_dir():
        return out
    for e in sorted(base.iterdir(), key=lambda p: int(re.sub(r'\D', '', p.name) or 0)):
        for line in _read(e / 'device' / 'uevent').splitlines():
            if line.startswith('HID_ID='):
                _, v, p = line.split('=', 1)[1].split(':')
                if int(v, 16) == vid and int(p, 16) == pid:
                    out.append((str(dev_root / e.name), _port_of(e / 'device')))
    return out


def _explicit(key, path):
    return {key: str(path)}, None if pathlib.Path(path).exists() else f'its {key} {path} is missing'


def _launchpad(d, dev_root):
    if d.uart:
        return _explicit('uart', d.uart)
    by_id = dev_root / 'serial' / 'by-id'
    names = sorted(by_id.iterdir()) if by_id.is_dir() else []
    # matched by hand, not by a glob: an empty serial would make '**', which Python 3.12's pathlib refuses mid-name
    found = [
        p
        for p in names
        if p.name.startswith(XDS110) and p.name.endswith('-if00') and d.probe_serial in p.name[len(XDS110) :]
    ]
    if not found:
        return {}, 'no XDS110 in /dev/serial/by-id' + (f' with serial {d.probe_serial}' if d.probe_serial else '')
    if len(found) > 1:
        return {'candidates': [p.name for p in found]}, 'several XDS110 probes: set probe_serial'
    return {'uart': str(found[0])}, None


def _dongle(d, sys_root, dev_root):
    if d.hidraw:
        return _explicit('hidraw', d.hidraw)
    found = [h for h in hidraws(d.usb, sys_root, dev_root) if not d.usb_port or h[1] == d.usb_port]
    if not found:
        return {}, f'no {d.usb} hidraw device' + (f' on port {d.usb_port}' if d.usb_port else '')
    if len(found) > 1:
        return {'candidates': found}, 'several dongles: set usb_port (or hidraw)'
    return {'hidraw': found[0][0], 'usb_port': found[0][1]}, None


def _sdr(d, sys_root):
    found = [u for u in usb_devices(sys_root) if u[0] == d.usb and (not d.serial or u[1] == d.serial)]
    if not found:
        return {}, f'no {d.usb} on USB'
    return {'usb_port': found[0][2]}, None if len(found) == 1 else 'several SDRs: set serial'


def locate(device, sys_root=SYS, dev_root=DEV):
    """(what was found: dict, problem: str or None) for one config.Device"""
    if device.kind == 'launchpad':
        return _launchpad(device, dev_root)
    if device.kind == 'wyze-dongle':
        return _dongle(device, sys_root, dev_root)
    if device.kind == 'sdr':
        return _sdr(device, sys_root)
    if device.kind == 'esp-relay':
        return {'url': device.url}, None  # on the network: `tools/lab.py check --probe` asks it
    return {'over the air': device.mac}, None
