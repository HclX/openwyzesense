"""The kinds of hardware a bench can have: what each can be made to be (its modes), what a test can do with it
(its capabilities), and the keys lab.toml takes for it.

Modes (one at a time per device):
  gateway        our gateway firmware, answering a host
  stock-gateway  the stock gateway firmware (a stock dongle, or a relay's contact board switched to it)
  sensor         our sensor firmware
  stock-sensor   a stock Wyze sensor
  sniffer        receiving only, every frame to the host
  attacker       a debug gateway build (OWS_DEBUG) that injects forged frames

Capabilities:
  console              a text console to the firmware (the sensor app's commands)
  local-host-link      the host protocol on a local device (HostLink: /dev/hidraw*, /dev/ttyACM*)
  reflash              a test may write a new image to it, unattended, and recover it
  reset                a test may restart it
  press                a test may press its buttons (the LaunchPad: from the debugger)
  jtag                 memory and flash readable by a debugger (white-box checks)
  reset-behind-bridge  its radio restarts while the host connection stays up (a relay's contact board)
  nightly-ota          a sensor that takes each night's build over the air, not only vetted releases
"""

from dataclasses import dataclass, field


@dataclass(frozen=True)
class Kind:
    modes: frozenset
    caps: frozenset
    keys: dict  # key -> (type, default or REQUIRED)
    needs: dict = field(default_factory=dict)  # capability -> the key it needs set (e.g. reflash -> backup)
    firmware: dict = field(default_factory=dict)  # `firmware` value -> (its modes, capabilities it loses)
    flags: dict = field(default_factory=dict)  # capability -> (key, value) that grants it
    protected: bool = False  # the default for `protected`
    always_protected: bool = False  # only a person can recover it: `protected = false` is refused


REQUIRED = object()  # a key lab.toml must give
FIRMWARE = ('enum', ('ows', 'ows-debug', 'stock'))

STOCK_TYPES = ('contact-v1', 'motion-v1', 'contact-v2', 'motion-v2', 'leak', 'climate', 'keypad')

KINDS = {
    # TI LAUNCHXL-CC1310 with its XDS110: any of our images, by JTAG
    'launchpad': Kind(
        frozenset({'gateway', 'sensor', 'sniffer', 'attacker'}),
        frozenset({'console', 'local-host-link', 'reflash', 'reset', 'press', 'jtag'}),
        {
            'usb': ('usb', '0451:bef3'),
            'probe_serial': ('str', ''),  # the XDS110's serial (in /dev/serial/by-id) when there are several
            'uart': ('path', None),  # explicit application UART; default: found by the probe's serial
            'buttons': ('dios', {'input': 13, 'pair': 14}),  # BTN-1 (reed / PIR), BTN-2 (pairing)
        },
    ),
    # The Wyze USB dongle (CC1310 behind a CH554): our gateway (release or debug build) or stock, as it is kept
    'wyze-dongle': Kind(
        frozenset({'gateway', 'stock-gateway', 'attacker'}),
        frozenset({'local-host-link', 'reflash'}),
        {
            'mac': ('mac', REQUIRED),
            'firmware': (FIRMWARE, 'ows'),
            'usb': ('usb', '1a86:e024'),
            'hidraw': ('path', None),  # explicit device; default: found by USB ID (and usb_port)
            'usb_port': ('str', ''),  # sysfs USB port (e.g. "1-2.3") when there are several dongles
            'backup': ('path', None),  # its full stock backup (ows-flash backup): needed to reflash it at all
        },
        needs={'reflash': 'backup'},
        firmware={
            'ows': (frozenset({'gateway'}), frozenset()),
            'ows-debug': (frozenset({'gateway', 'attacker'}), frozenset()),
            'stock': (frozenset({'stock-gateway'}), frozenset({'reflash'})),  # kept stock: never flashed
        },
    ),
    # An ESP32 relay (HclX/wyzesenserelay) with a v1 contact board as its radio
    'esp-relay': Kind(
        frozenset({'gateway', 'stock-gateway'}),
        frozenset({'reflash', 'reset', 'reset-behind-bridge'}),
        {
            'url': ('str', REQUIRED),  # its web interface: http://<ip or name>
            'contact_mac': ('mac', REQUIRED),
            'firmware': (FIRMWARE, 'ows'),
            'chip': ('str', ''),  # ESP32, ESP32-S3 (informational)
        },
        firmware={
            'ows': (frozenset({'gateway', 'stock-gateway'}), frozenset()),  # gw_fw switches its contact board
            'stock': (frozenset({'stock-gateway'}), frozenset()),
        },
    ),
    # One of our sensors on its own battery, with no wires: reached over the air only
    'sensor': Kind(
        frozenset({'sensor'}),
        frozenset(),
        {
            'mac': ('mac', REQUIRED),
            'product': ('product', REQUIRED),
            'home': ('device', ''),  # the gateway it is paired with when no test has moved it
            'ota': (('enum', ('vetted', 'nightly')), 'vetted'),  # which images it may be given over the air
        },
        flags={'nightly-ota': ('ota', 'nightly')},
        protected=True,
    ),
    # A stock Wyze sensor: paired once by hand, never unpaired or reflashed by a test
    'stock-sensor': Kind(
        frozenset({'stock-sensor'}),
        frozenset(),
        {
            'mac': ('mac', REQUIRED),
            'type': (('enum', STOCK_TYPES), REQUIRED),
            'home': ('device', ''),
        },
        protected=True,
        always_protected=True,
    ),
    # An RTL-SDR (rtl_433 recordings; FACTS.md §1)
    'sdr': Kind(
        frozenset({'sniffer'}),
        frozenset(),
        {'usb': ('usb', '0bda:2838'), 'serial': ('str', '')},
    ),
}
