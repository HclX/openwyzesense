"""The hardware lab: a bench described once in lab.toml, and roles that tests ask it for (docs/lab.md).

lab = owslab.load()                                    # lab.toml, OWS_LAB, or an empty bench
topo = lab.resolve('gateway+local-host-link', 'controllable-sensor')
topo['gateway+local-host-link'].mac
owslab.locate(topo['controllable-sensor'].device)      # ({'uart': '/dev/serial/by-id/...'}, None)
"""

from .config import Device, Lab, LabError, Radio, lab_path, load, parse
from .locate import locate
from .roles import ROLES, TOPOLOGIES, Topology, Unsatisfiable

__all__ = [
    'ROLES',
    'TOPOLOGIES',
    'Device',
    'Lab',
    'LabError',
    'Radio',
    'Topology',
    'Unsatisfiable',
    'lab_path',
    'load',
    'locate',
    'parse',
]
