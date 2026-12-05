"""Roles: what a test asks the bench for, instead of naming devices.

A role is a mode (kinds.py) plus the capabilities the test needs, e.g. "controllable-sensor" is a sensor the test can
reflash and drive from a console. A role may add capabilities with "+": "gateway+local-host-link" is a gateway the
test reaches through HostLink; and ask for a network with "@": "gateway@home" is one of the gateways of [networks.home]
(for a sensor: one whose home gateway is in it). resolve() gives each role a different device. Among the devices
that fit a role it prefers the least versatile one, so a LaunchPad, which can be anything, stays free for the roles
only it can fill.
"""

from dataclasses import dataclass, field


@dataclass(frozen=True)
class Role:
    mode: str
    help: str
    caps: frozenset = frozenset()
    kinds: frozenset = frozenset()  # empty: any kind
    modifies: bool = False  # the test reflashes or attacks it: never a protected device
    network: str = ''  # '@net': it must belong to that network


ROLES = {
    'gateway': Role('gateway', 'our gateway, answering a host'),
    'stock-gateway': Role('stock-gateway', 'the stock gateway firmware'),
    'sensor': Role('sensor', 'one of our sensors, used as in service (events, check-ins, OTA with vetted images)'),
    'controllable-sensor': Role(
        'sensor',
        'a sensor the test drives from its console and reflashes at will',
        frozenset({'console', 'reflash'}),
        modifies=True,
    ),
    'untethered-sensor': Role(
        'sensor', 'a sensor on its own battery, reached over the air only', kinds=frozenset({'sensor'})
    ),
    'fleet-sensor': Role(
        'sensor',
        'an untethered sensor that takes each night\'s build over the air (ota = "nightly")',
        frozenset({'nightly-ota'}),
        kinds=frozenset({'sensor'}),
    ),
    'stock-sensor': Role('stock-sensor', 'a stock Wyze sensor, paired once by hand (only heard, never changed)'),
    'victim': Role(
        'sensor', 'a sensor the test attacks, then recovers by reflashing', frozenset({'reflash'}), modifies=True
    ),
    'attacker': Role('attacker', 'a debug gateway that injects forged frames', modifies=True),
    'sniffer': Role('sniffer', 'a receiver that reports every frame'),
}

# The bench layouts the hardware tests are written for (docs/lab.md)
TOPOLOGIES = {
    'sensor-bench': ('gateway+local-host-link@home', 'controllable-sensor'),
    'stock-compat': ('stock-gateway', 'controllable-sensor'),
    'roaming': ('gateway@home', 'gateway@home', 'controllable-sensor', 'untethered-sensor@home', 'stock-sensor@home'),
    'attack': ('attacker', 'victim'),
    'fleet-ota': ('gateway@home', 'fleet-sensor@home', 'stock-sensor@home'),
    'soak': ('gateway@home', 'controllable-sensor', 'untethered-sensor@home', 'stock-sensor@home'),
}


class Unsatisfiable(LookupError):
    """The bench cannot fill these roles; the message says which role failed and why each device did not fit."""


@dataclass(frozen=True)
class Assigned:
    device: object  # config.Device
    mode: str  # what the test makes it

    def __getattr__(self, key):
        return getattr(self.__dict__['device'], key)


@dataclass
class Topology:
    roles: dict = field(default_factory=dict)  # label -> Assigned; a role asked twice: "gateway", "gateway#2"
    radio: object = None  # the bench's config.Radio: check_tx_pan() before transmitting

    def __getitem__(self, label):
        return self.roles[label]

    def __iter__(self):
        return iter(self.roles.items())


def parse(spec):
    """'gateway+local-host-link@home' -> the gateway Role, with the extra capability, in network home"""
    spec, _, network = spec.partition('@')
    name, *extra = spec.split('+')
    role = ROLES.get(name)
    if role is None:
        raise Unsatisfiable(f'unknown role {name!r} (one of {sorted(ROLES)})')
    return Role(role.mode, role.help, role.caps | frozenset(extra), role.kinds, role.modifies, network)


def why_not(device, role):
    """Why device cannot fill role, or None if it can."""
    if role.kinds and device.kind not in role.kinds:
        return f'is kind {device.kind}'
    if role.mode not in device.modes:
        return f'cannot be a {role.mode} (modes: {", ".join(sorted(device.modes)) or "none"})'
    missing = role.caps - device.caps
    if missing:
        return f'lacks {", ".join(sorted(missing))}'
    if role.modifies and device.protected:
        return 'is protected'
    if role.network and device.network != role.network:
        return f'is not in network {role.network}' + (f' (in {device.network})' if device.network else '')
    return None


def resolve(lab, specs):
    labels = []
    for s in specs:
        n = sum(1 for x in labels if x.split('#')[0] == s)
        labels.append(s if n == 0 else f'{s}#{n + 1}')
    roles = [parse(s) for s in specs]
    devices = list(lab.devices.values())
    fits = [[d for d in devices if why_not(d, r) is None] for r in roles]
    for f in fits:
        f.sort(key=lambda d: len(d.modes))  # stable: file order among equals
    order = sorted(range(len(roles)), key=lambda i: len(fits[i]))  # the hardest role first
    chosen = {}

    def place(k):
        if k == len(order):
            return True
        i = order[k]
        for d in fits[i]:
            if d.name in {c.name for c in chosen.values()}:
                continue
            chosen[i] = d
            if place(k + 1):
                return True
            del chosen[i]
        return False

    if not place(0):
        raise Unsatisfiable(_explain(lab, specs, roles, fits))
    return Topology({labels[i]: Assigned(chosen[i], roles[i].mode) for i in range(len(roles))}, lab.radio)


def _explain(lab, specs, roles, fits):
    where = lab.path or 'no lab.toml'
    for r in roles:
        if r.network and r.network not in lab.networks:
            return f'{where}: no [networks.{r.network}]'
    if not lab.devices:
        return f'{where}: no devices (copy lab.example.toml to lab.toml, or set OWS_LAB)'
    for spec, role, f in zip(specs, roles, fits, strict=True):
        if not f:
            reasons = '; '.join(f'{d.name} {why_not(d, role)}' for d in lab.devices.values())
            return f'{where}: nothing can be the {spec}: {reasons}'
    return f'{where}: {len(specs)} roles ({", ".join(specs)}) need more distinct devices than fit them'
