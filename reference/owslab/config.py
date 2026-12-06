"""A bench, as its lab.toml describes it (lab.example.toml documents the format, docs/lab.md explains it).

The file says what hardware a bench has; it enables nothing. Hardware tests stay opt-in (OWS_HW=1, OWS_HW_TX=1 to
transmit), and the radio section only narrows what they may do (which PANs a test may transmit on).
"""

import hashlib
import os
import pathlib
import re
from dataclasses import dataclass, field

try:
    import tomllib
except ModuleNotFoundError:  # Python 3.10: no lab.toml (the tests that need one skip)
    tomllib = None

from .kinds import KINDS, REQUIRED

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCHEMA = 1
MAC_RX = re.compile(r'^[0-9A-F]{8}$')  # 8 ASCII hex digits, as the sensors and dongles report them
USB_ID_RX = re.compile(r'^[0-9a-f]{4}:[0-9a-f]{4}$')


class LabError(ValueError):
    """lab.toml is missing something, or says something impossible: the message names the file and the key."""


@dataclass
class Radio:
    test_pans: list = field(default_factory=list)  # the PANs a test may transmit on
    forbidden_pans: list = field(default_factory=list)  # never (e.g. the house network), whatever a test says

    def check_tx_pan(self, pan):
        """Raises unless pan is one of this bench's test PANs (and not a forbidden one)."""
        if pan in self.forbidden_pans:
            raise LabError(f'PAN {pan:#06x} is forbidden on this bench (radio.forbidden_pans)')
        if pan not in self.test_pans:
            raise LabError(f"PAN {pan:#06x} is not one of this bench's test PANs (radio.test_pans)")


@dataclass
class Device:
    name: str
    kind: str
    modes: frozenset  # what it can be made to be (kinds.py): its kind, its `firmware`, narrowed by `roles`
    caps: frozenset  # what a test can do with it (kinds.py)
    protected: bool  # never reflashed or attacked by a test (e.g. a sensor that only a person can recover)
    settings: dict  # the kind-specific keys, defaults filled in
    network: str = ''  # the [networks] entry it belongs to: a gateway listed there, a sensor by its home

    def __getattr__(self, key):
        try:
            return self.__dict__['settings'][key]
        except KeyError:
            raise AttributeError(key) from None


@dataclass
class Network:
    """A network the bench keeps up between tests: its gateways (sharing one network when roaming) and, through
    their `home`, the sensors paired with it."""

    name: str
    pan: int | None  # None: whatever its gateway formed (a stock dongle), shown by `check`
    gateways: list
    roaming: bool


@dataclass
class Lab:
    path: pathlib.Path | None  # None: no lab.toml (an empty bench)
    name: str = ''
    radio: Radio = field(default_factory=Radio)
    host: dict = field(default_factory=dict)  # optional paths for full-stack tests (w2m, mosquitto)
    devices: dict = field(default_factory=dict)  # name -> Device, in file order
    networks: dict = field(default_factory=dict)  # name -> Network

    def of_kind(self, kind):
        return [d for d in self.devices.values() if d.kind == kind]

    def net_key(self):
        """The secured link's network key (K_net) the bench's host pushes to its gateways, so the tests push the same
        and leave no sensor secured under another key: OWS_NETWORK_KEY (as wyzesense2mqtt-rs reads it), else
        `openwyzesense.network_key` in host.w2m_config. None when neither gives one."""
        raw = os.environ.get('OWS_NETWORK_KEY', '')
        where = 'OWS_NETWORK_KEY'
        if not raw and self.host.get('w2m_config'):
            where = str(self.host['w2m_config'])
            try:
                text = pathlib.Path(where).read_text()
            except OSError as e:
                raise LabError(f'host.w2m_config: {e}') from None
            m = re.search(r'^\s*network_key:\s*["\']?([^"\'\s#]*)', text, re.M)
            raw = m.group(1) if m else ''
        if not raw:
            return None
        hexkey = raw.removeprefix('0x').removeprefix('0X')
        if not re.fullmatch(r'[0-9A-Fa-f]{32}', hexkey):
            raise LabError(f'{where}: the network key must be 32 hex digits')
        return bytes.fromhex(hexkey)

    def resolve(self, *roles):
        """The devices for these roles (roles.py), or raises roles.Unsatisfiable saying why."""
        from .roles import resolve

        return resolve(self, roles)


def lab_path(path=None):
    """Which lab.toml: the argument, else OWS_LAB, else lab.toml at the repository's root; None if it doesn't
    exist (an explicitly named file that doesn't exist is an error)."""
    explicit = path or os.environ.get('OWS_LAB')
    if explicit:
        p = pathlib.Path(explicit).expanduser()
        if not p.is_file():
            raise LabError(f'{p}: no such lab file')
        return p
    p = ROOT / 'lab.toml'
    return p if p.is_file() else None


def load(path=None):
    """The bench: lab_path(path) parsed and checked, or an empty one when there is no lab.toml."""
    p = lab_path(path)
    if p is None:
        return Lab(None)
    if tomllib is None:
        raise LabError(f'{p}: reading lab.toml needs Python 3.11 or later (tomllib)')
    with open(p, 'rb') as f:
        try:
            data = tomllib.load(f)
        except tomllib.TOMLDecodeError as e:
            raise LabError(f'{p}: {e}') from None
    return parse(data, p)


def parse(data, path=None):
    where = str(path or 'lab.toml')

    def err(msg):
        return LabError(f'{where}: {msg}')

    unknown = set(data) - {'schema', 'name', 'radio', 'host', 'devices', 'networks'}
    if unknown:
        raise err(f'unknown top-level keys {sorted(unknown)}')
    if data.get('schema') != SCHEMA:
        raise err(f'schema = {SCHEMA} expected (got {data.get("schema")!r})')
    radio = _radio(data.get('radio', {}), err)
    host = _host(data.get('host', {}), path, err)
    devices = {}
    for name, d in data.get('devices', {}).items():
        if not isinstance(d, dict):
            raise err(f'devices.{name} must be a table')
        devices[name] = _device(name, d, path, err)
    networks = _networks(data.get('networks', {}), devices, radio, err)
    _homes(devices, err)
    return Lab(path, str(data.get('name', '')), radio, host, devices, networks)


GATEWAY_MODES = {'gateway', 'stock-gateway'}


def _networks(nets, devices, radio, err):
    out = {}
    for name, n in nets.items():
        unknown = set(n) - {'pan', 'gateways', 'roaming'}
        if unknown:
            raise err(f'networks.{name}: unknown keys {sorted(unknown)}')
        pan = _pan(n['pan'], f'networks.{name}.pan', err) if 'pan' in n else None
        if pan is not None and pan not in radio.test_pans:
            raise err(f'networks.{name}.pan {pan:#06x} is not in radio.test_pans: tests transmit on it')
        gateways = list(n.get('gateways', []))
        if not gateways:
            raise err(f'networks.{name}.gateways: at least one gateway')
        for g in gateways:
            d = devices.get(g)
            if d is None or not d.modes & GATEWAY_MODES:
                raise err(f'networks.{name}.gateways: {g!r} is not a gateway in [devices]')
            if d.network:
                raise err(f'networks.{name}.gateways: {g!r} is already in network {d.network!r}')
            d.network = name
        roaming = bool(n.get('roaming', False))
        if roaming and len(gateways) < 2:
            raise err(f'networks.{name}: roaming needs two gateways or more')
        out[name] = Network(name, pan, gateways, roaming)
    return out


def _homes(devices, err):
    for d in devices.values():
        home = d.settings.get('home')
        if not home:
            continue
        g = devices.get(home)
        if g is None or not g.modes & GATEWAY_MODES:
            raise err(f'devices.{d.name}.home: {home!r} is not a gateway in [devices]')
        d.network = g.network


def _pan(v, key, err):
    if not isinstance(v, int) or isinstance(v, bool) or not 0 <= v <= 0xFFFE:
        raise err(f'{key}: a PAN is a number 0..0xFFFE (got {v!r})')
    return v


def _radio(r, err):
    unknown = set(r) - {'test_pans', 'forbidden_pans'}
    if unknown:
        raise err(f'radio: unknown keys {sorted(unknown)}')
    test = [_pan(v, 'radio.test_pans', err) for v in r.get('test_pans', [])]
    forbidden = [_pan(v, 'radio.forbidden_pans', err) for v in r.get('forbidden_pans', [])]
    both = set(test) & set(forbidden)
    if both:
        raise err(f'radio: {sorted(hex(p) for p in both)} both a test PAN and forbidden')
    return Radio(test, forbidden)


def _rel(path, v):
    """A path in lab.toml: relative to the file's directory."""
    p = pathlib.Path(v).expanduser()
    return p if p.is_absolute() or path is None else (pathlib.Path(path).parent / p).resolve()


def _host(h, path, err):
    known = {'w2m': 'path', 'w2m_config': 'path', 'mosquitto': 'path', 'mosquitto_sub': 'path', 'w2m_url': 'str'}
    unknown = set(h) - set(known)
    if unknown:
        raise err(f'host: unknown keys {sorted(unknown)}')
    return {k: _rel(path, v) if known[k] == 'path' else str(v) for k, v in h.items()}


def _device(name, d, path, err):
    kind_name = d.get('kind')
    kind = KINDS.get(kind_name)
    if kind is None:
        raise err(f'devices.{name}.kind: one of {sorted(KINDS)} expected (got {kind_name!r})')
    common = {'kind', 'roles', 'protected', 'notes'}
    unknown = set(d) - common - set(kind.keys)
    if unknown:
        raise err(f'devices.{name}: unknown keys {sorted(unknown)} for kind {kind_name!r}')
    settings = {}
    for key, (typ, default) in kind.keys.items():
        if key not in d:
            if default is REQUIRED:
                raise err(f'devices.{name}.{key} is required for kind {kind_name!r}')
            settings[key] = default
            continue
        settings[key] = _value(d[key], typ, f'devices.{name}.{key}', path, err)
    modes, caps = set(kind.modes), set(kind.caps)
    if kind.firmware:  # what it runs between tests decides what it can be
        fw_modes, lost = kind.firmware[settings['firmware']]
        modes, caps = set(fw_modes), caps - lost
    if 'roles' in d:
        asked = set(d['roles'])
        if not asked <= modes:
            raise err(f'devices.{name}.roles: {sorted(asked - modes)} not possible for kind {kind_name!r} as it is')
        modes = asked
    for cap, needs in kind.needs.items():  # e.g. a dongle is reflashed only with its backup
        if not settings.get(needs):
            caps.discard(cap)
    for cap, (key, value) in kind.flags.items():
        if settings.get(key) == value:
            caps.add(cap)
    protected = bool(d.get('protected', kind.protected))
    if kind.always_protected and not protected:
        raise err(f'devices.{name}.protected: a {kind_name} is always protected (only a person can re-pair it)')
    if settings.get('firmware') == 'stock':
        protected = True  # kept stock: no test reflashes it
    return Device(name, kind_name, frozenset(modes), frozenset(caps), protected, settings)


def _value(v, typ, key, path, err):
    if typ == 'mac':
        if not isinstance(v, str) or not MAC_RX.match(v):
            raise err(f'{key}: 8 upper-case hex digits expected (got {v!r})')
        return v
    if typ == 'usb':
        if not isinstance(v, str) or not USB_ID_RX.match(v.lower()):
            raise err(f'{key}: "vvvv:pppp" expected (got {v!r})')
        return v.lower()
    if typ == 'path':
        return _rel(path, v)
    if typ == 'dios':
        if not isinstance(v, dict) or not all(isinstance(x, int) and 0 <= x <= 31 for x in v.values()):
            raise err(f'{key}: a table of name = DIO number (0..31) expected')
        return dict(v)
    if typ == 'str':
        if not isinstance(v, str):
            raise err(f'{key}: a string expected')
        return v
    if isinstance(typ, tuple) and typ[0] == 'enum':
        if v not in typ[1]:
            raise err(f'{key}: one of {list(typ[1])} expected (got {v!r})')
        return v
    if typ == 'device':  # another device's name, checked once all are read
        if not isinstance(v, str):
            raise err(f'{key}: a device name expected')
        return v
    if typ == 'product':
        if v not in SENSOR_PRODUCTS:
            raise err(f'{key}: one of {sorted(SENSOR_PRODUCTS)} expected (got {v!r})')
        return v
    raise AssertionError(typ)


SENSOR_PRODUCTS = {'sensor-contact-v1', 'sensor-motion-v1', 'sensor-launchpad'}  # firmware/products.cmake


def key_fingerprint(key):
    """What `check` shows of a key: never the key"""
    return hashlib.sha256(b'owslab' + key).hexdigest()[:8]
