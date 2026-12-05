# owslab (docs/lab.md): lab.toml parsing, role resolution and device location, on fake benches and a fake sysfs.
# No hardware.
import pathlib

import owslab
import pytest
from owslab.__main__ import main

ROOT = pathlib.Path(__file__).resolve().parents[2]
tomllib = pytest.importorskip('tomllib')


def bench(networks=None, **devices):
    return owslab.parse(
        {
            'schema': 1,
            'radio': {'test_pans': [0x65FE, 0x65FD], 'forbidden_pans': [0x845B]},
            'devices': devices,
            'networks': networks or {},
        }
    )


LAUNCHPAD = {'kind': 'launchpad'}
DONGLE = {'kind': 'wyze-dongle', 'mac': '77A85A36', 'backup': '/tmp/backup'}
DEBUG_DONGLE = {'kind': 'wyze-dongle', 'mac': '77A85A37', 'backup': '/tmp/b2', 'firmware': 'ows-debug'}
STOCK_DONGLE = {'kind': 'wyze-dongle', 'mac': '77A85A38', 'firmware': 'stock'}
STOCK = {'kind': 'stock-sensor', 'mac': '77BD514D', 'type': 'contact-v2'}
RELAY = {'kind': 'esp-relay', 'url': 'http://relay.local', 'contact_mac': '7779749A'}
SENSOR = {'kind': 'sensor', 'mac': '77FED830', 'product': 'sensor-motion-v1'}


def test_the_example_is_a_valid_lab():
    lab = owslab.load(ROOT / 'lab.example.toml')
    assert {'launchpad', 'dongle', 'debug-dongle', 'stock-dongle', 'relay'} <= set(lab.devices)
    assert set(lab.networks) == {'home', 'stock'}
    for name, specs in owslab.TOPOLOGIES.items():
        if name != 'fleet-ota':  # the example has no nightly sensor
            assert lab.resolve(*specs), name


def test_defaults_and_capabilities():
    lab = bench(lp=LAUNCHPAD, dongle=DONGLE, aa=SENSOR)
    lp, dongle, aa = lab.devices['lp'], lab.devices['dongle'], lab.devices['aa']
    assert lp.buttons == {'input': 13, 'pair': 14} and lp.usb == '0451:bef3'
    assert lp.modes == {'gateway', 'sensor', 'sniffer', 'attacker'} and 'jtag' in lp.caps
    assert dongle.modes == {'gateway'} and 'reflash' in dongle.caps  # firmware = 'ows' by default
    assert aa.protected and not lp.protected and aa.product == 'sensor-motion-v1'


def test_a_dongle_without_its_backup_is_never_reflashed():
    lab = bench(dongle={'kind': 'wyze-dongle', 'mac': '77A85A36'})
    d = lab.devices['dongle']
    assert d.modes == {'gateway'} and 'reflash' not in d.caps


def test_firmware_decides_what_a_gateway_can_be():
    lab = bench(debug=DEBUG_DONGLE, stock=STOCK_DONGLE, relay=RELAY, srelay=dict(RELAY, firmware='stock'))
    assert lab.devices['debug'].modes == {'gateway', 'attacker'}
    stock = lab.devices['stock']
    assert stock.modes == {'stock-gateway'} and 'reflash' not in stock.caps and stock.protected
    assert lab.devices['relay'].modes == {'gateway', 'stock-gateway'}  # gw_fw switches its contact board
    assert lab.devices['srelay'].modes == {'stock-gateway'}


def test_stock_sensors_are_always_protected():
    assert bench(s=STOCK).devices['s'].protected
    with pytest.raises(owslab.LabError, match='always protected'):
        bench(s=dict(STOCK, protected=False))


def test_networks_and_homes():
    nets = {'home': {'pan': 0x65FE, 'gateways': ['a', 'relay'], 'roaming': True}}
    lab = bench(nets, a=DONGLE, relay=RELAY, s=dict(STOCK, home='relay'), aa=dict(SENSOR, home='a'), lp=LAUNCHPAD)
    assert lab.networks['home'].roaming and lab.networks['home'].pan == 0x65FE
    assert lab.devices['s'].network == 'home' and lab.devices['aa'].network == 'home'
    assert lab.devices['lp'].network == ''
    topo = lab.resolve(*owslab.TOPOLOGIES['roaming'])
    assert {topo['gateway@home'].device.name, topo['gateway@home#2'].device.name} == {'a', 'relay'}
    assert topo['stock-sensor@home'].device.name == 's'


@pytest.mark.parametrize(
    'nets, msg',
    [
        ({'n': {'pan': 0x1234, 'gateways': ['a']}}, 'not in radio.test_pans'),
        ({'n': {'gateways': []}}, 'at least one gateway'),
        ({'n': {'gateways': ['nope']}}, 'not a gateway'),
        ({'n': {'gateways': ['s']}}, 'not a gateway'),
        ({'n': {'gateways': ['a']}, 'm': {'gateways': ['a']}}, 'already in network'),
        ({'n': {'gateways': ['a'], 'roaming': True}}, 'two gateways'),
        ({'n': {'gateways': ['a'], 'pans': 1}}, 'unknown keys'),
    ],
)
def test_network_mistakes_are_named(nets, msg):
    with pytest.raises(owslab.LabError, match=msg):
        bench(nets, a=DONGLE, s=STOCK)


def test_a_home_must_be_a_gateway():
    with pytest.raises(owslab.LabError, match='home'):
        bench(s=dict(STOCK, home='s2'), s2=STOCK)


def test_a_network_role_outside_it_is_refused():
    lab = bench({'home': {'gateways': ['a']}, 'other': {'gateways': ['b']}}, a=DONGLE, b=dict(DONGLE, mac='77A85A39'))
    assert lab.resolve('gateway@other')['gateway@other'].device.name == 'b'
    with pytest.raises(owslab.Unsatisfiable, match=r'no \[networks.nowhere\]'):
        lab.resolve('gateway@nowhere')


def test_only_nightly_sensors_join_the_fleet():
    lab = bench(aa=SENSOR, f=dict(SENSOR, mac='77000009', ota='nightly'))
    assert lab.resolve('fleet-sensor')['fleet-sensor'].device.name == 'f'
    assert 'nightly-ota' not in lab.devices['aa'].caps


def test_roles_key_narrows_what_a_device_may_be():
    lab = bench(lp={'kind': 'launchpad', 'roles': ['sensor']})
    assert lab.devices['lp'].modes == {'sensor'}
    with pytest.raises(owslab.Unsatisfiable, match='cannot be a gateway'):
        lab.resolve('gateway')


@pytest.mark.parametrize(
    'data, msg',
    [
        ({'devices': {}}, 'schema = 1'),
        ({'schema': 1, 'devices': {'x': {'kind': 'toaster'}}}, 'devices.x.kind'),
        ({'schema': 1, 'devices': {'x': {'kind': 'launchpad', 'probe_serail': 'A'}}}, 'unknown keys'),
        ({'schema': 1, 'devices': {'x': {'kind': 'wyze-dongle'}}}, 'devices.x.mac is required'),
        ({'schema': 1, 'devices': {'x': {'kind': 'wyze-dongle', 'mac': '77a85a36'}}}, 'upper-case hex'),
        ({'schema': 1, 'devices': {'x': {'kind': 'sensor', 'mac': '77FED830', 'product': 'toaster'}}}, 'product'),
        (
            {
                'schema': 1,
                'devices': {'x': {'kind': 'esp-relay', 'url': 'u', 'contact_mac': '7779749A', 'roles': ['sensor']}},
            },
            'not possible',
        ),
        ({'schema': 1, 'radio': {'test_pans': [0x845B], 'forbidden_pans': [0x845B]}}, 'both a test PAN and forbidden'),
        ({'schema': 1, 'radio': {'test_pans': [0x10000]}}, 'a PAN is a number'),
        ({'schema': 1, 'radios': {}}, 'unknown top-level'),
    ],
)
def test_mistakes_are_named(data, msg):
    with pytest.raises(owslab.LabError, match=msg):
        owslab.parse(data)


def test_tx_pan_check():
    radio = bench().radio
    radio.check_tx_pan(0x65FE)
    with pytest.raises(owslab.LabError, match='forbidden'):
        radio.check_tx_pan(0x845B)
    with pytest.raises(owslab.LabError, match='not one of'):
        radio.check_tx_pan(0x1234)


def test_the_least_versatile_device_is_chosen_so_the_launchpad_stays_free():
    lab = bench(lp=LAUNCHPAD, dongle=DONGLE, debug=DEBUG_DONGLE, aa=SENSOR)
    topo = lab.resolve('gateway+local-host-link', 'controllable-sensor')
    assert topo['gateway+local-host-link'].device.name == 'dongle'
    assert topo['controllable-sensor'].device.name == 'lp' and topo['controllable-sensor'].mode == 'sensor'
    assert lab.resolve('sensor')['sensor'].device.name == 'aa'  # the AA sensor, not the LaunchPad
    attack = lab.resolve('attacker', 'victim')
    assert attack['attacker'].device.name == 'debug' and attack['victim'].device.name == 'lp'
    stock = bench(lp=LAUNCHPAD, relay=RELAY, sd=STOCK_DONGLE).resolve('stock-gateway', 'controllable-sensor')
    assert stock['stock-gateway'].device.name == 'sd'  # kept stock, before switching the relay


def test_without_a_second_gateway_the_launchpad_can_be_one():
    topo = bench(lp=LAUNCHPAD, dongle=DONGLE, aa=SENSOR).resolve('gateway', 'gateway', 'sensor')
    assert {topo['gateway'].device.name, topo['gateway#2'].device.name} == {'dongle', 'lp'}
    assert topo['sensor'].device.name == 'aa'
    assert topo.radio.test_pans == [0x65FE, 0x65FD]


def test_a_protected_sensor_is_never_a_victim_or_reflashed():
    lab = bench(dongle=DONGLE, aa=SENSOR)
    with pytest.raises(owslab.Unsatisfiable, match='nothing can be the victim.*aa is kind sensor|aa lacks reflash'):
        lab.resolve('victim')
    lab = bench(lp={'kind': 'launchpad', 'protected': True})
    with pytest.raises(owslab.Unsatisfiable, match='lp is protected'):
        lab.resolve('controllable-sensor')


def test_one_device_one_role():
    lab = bench(lp=LAUNCHPAD)
    with pytest.raises(owslab.Unsatisfiable, match='more distinct devices'):
        lab.resolve('gateway', 'controllable-sensor')
    with pytest.raises(owslab.Unsatisfiable, match='unknown role'):
        lab.resolve('toaster')


def test_load_finds_no_lab_or_the_named_one(tmp_path, monkeypatch):
    monkeypatch.delenv('OWS_LAB', raising=False)
    monkeypatch.setattr(owslab.config, 'ROOT', tmp_path)
    assert owslab.load().path is None and not owslab.load().devices
    monkeypatch.setenv('OWS_LAB', str(tmp_path / 'missing.toml'))
    with pytest.raises(owslab.LabError, match='no such lab file'):
        owslab.load()
    f = tmp_path / 'mine.toml'
    f.write_text("schema = 1\n[devices.d]\nkind = 'wyze-dongle'\nmac = '77A85A36'\nbackup = 'b'\n")
    monkeypatch.setenv('OWS_LAB', str(f))
    assert owslab.load().devices['d'].backup == tmp_path / 'b'  # relative to the lab file
    f.write_text('schema = 1\n[devices.d\n')
    with pytest.raises(owslab.LabError, match='mine.toml'):
        owslab.load()


def fake_sysfs(root, hidraws=(), ttys=()):
    """hidraws: (name, vid:pid, usb port); ttys: by-id names"""
    sys_root, dev_root = root / 'sys', root / 'dev'
    for name, usb, port in hidraws:
        dev = sys_root / 'devices' / 'pci0000:00' / 'usb1' / port / f'{port}:1.0' / f'0003:{name}' / 'hidraw' / name
        (dev / 'device').mkdir(parents=True)
        v, p = usb.split(':')
        (dev / 'device' / 'uevent').write_text(f'HID_ID=0003:0000{v.upper()}:0000{p.upper()}\n')
        (sys_root / 'class' / 'hidraw').mkdir(parents=True, exist_ok=True)
        (sys_root / 'class' / 'hidraw' / name).symlink_to(dev)
    (dev_root / 'serial' / 'by-id').mkdir(parents=True)
    for t in ttys:
        (dev_root / 'serial' / 'by-id' / t).touch()
    return sys_root, dev_root


def test_locate_a_dongle_and_a_launchpad(tmp_path):
    sys_root, dev_root = fake_sysfs(
        tmp_path,
        hidraws=[('hidraw0', '1a86:e024', '1-3.1'), ('hidraw1', '0451:bef3', '1-3.3')],
        ttys=[
            'usb-Texas_Instruments_XDS110__03.00.00.45__Embed_with_CMSIS-DAP_L20009K7-if00',
            'usb-Texas_Instruments_XDS110__03.00.00.45__Embed_with_CMSIS-DAP_L20009K7-if03',
        ],
    )
    lab = bench(lp=LAUNCHPAD, dongle=DONGLE)
    found, problem = owslab.locate(lab.devices['dongle'], sys_root, dev_root)
    assert problem is None and found == {'hidraw': str(dev_root / 'hidraw0'), 'usb_port': '1-3.1'}
    found, problem = owslab.locate(lab.devices['lp'], sys_root, dev_root)
    assert problem is None and found['uart'].endswith('L20009K7-if00')


def test_locate_says_when_it_cannot_tell_devices_apart(tmp_path):
    sys_root, dev_root = fake_sysfs(
        tmp_path,
        hidraws=[('hidraw0', '1a86:e024', '1-3.1'), ('hidraw2', '1a86:e024', '1-3.2')],
        ttys=['usb-Texas_Instruments_XDS110_AAA-if00', 'usb-Texas_Instruments_XDS110_BBB-if00'],
    )
    lab = bench(
        lp=LAUNCHPAD, dongle=DONGLE, lp2={'kind': 'launchpad', 'probe_serial': 'BBB'}, d2=dict(DONGLE, usb_port='1-3.2')
    )
    assert 'set usb_port' in owslab.locate(lab.devices['dongle'], sys_root, dev_root)[1]
    assert owslab.locate(lab.devices['d2'], sys_root, dev_root)[0]['hidraw'] == str(dev_root / 'hidraw2')
    assert 'set probe_serial' in owslab.locate(lab.devices['lp'], sys_root, dev_root)[1]
    assert owslab.locate(lab.devices['lp2'], sys_root, dev_root)[0]['uart'].endswith('BBB-if00')
    empty = fake_sysfs(tmp_path / 'none')
    assert 'no 1a86:e024' in owslab.locate(lab.devices['dongle'], *empty)[1]


def test_cli(tmp_path, capsys, monkeypatch):
    assert main(['roles']) == 0
    assert 'controllable-sensor' in capsys.readouterr().out
    f = tmp_path / 'lab.toml'
    f.write_text("schema = 1\n[devices.aa]\nkind = 'sensor'\nmac = '77FED830'\nproduct = 'sensor-motion-v1'\n")
    assert main(['--lab', str(f), 'resolve', 'sensor']) == 0
    assert 'aa as sensor' in capsys.readouterr().out
    assert main(['--lab', str(f), 'resolve', 'gateway']) == 1
    assert 'nothing can be the gateway' in capsys.readouterr().err
    monkeypatch.delenv('OWS_LAB', raising=False)
    monkeypatch.setattr(owslab.config, 'ROOT', tmp_path / 'nowhere')
    assert main(['check']) == 2


def test_the_network_key_comes_from_the_hosts_config(tmp_path, monkeypatch):
    monkeypatch.delenv('OWS_NETWORK_KEY', raising=False)
    cfg = tmp_path / 'config.yaml'
    cfg.write_text('openwyzesense:\n  roam: true\n  network_key: "00112233445566778899AABBCCDDEEFF"  # K_net\n')
    lab = owslab.parse({'schema': 1, 'host': {'w2m_config': str(cfg)}})
    assert lab.net_key() == bytes.fromhex('00112233445566778899aabbccddeeff')
    monkeypatch.setenv('OWS_NETWORK_KEY', '0x' + 'ab' * 16)  # as wyzesense2mqtt-rs takes it
    assert lab.net_key() == b'\xab' * 16
    monkeypatch.delenv('OWS_NETWORK_KEY')
    cfg.write_text('openwyzesense:\n  network_key: "0011"\n')
    with pytest.raises(owslab.LabError, match='32 hex digits'):
        lab.net_key()
    cfg.write_text('openwyzesense:\n  roam: true\n')
    assert lab.net_key() is None
    assert owslab.parse({'schema': 1}).net_key() is None
    assert owslab.config.key_fingerprint(b'\xab' * 16) != (b'\xab' * 16).hex()[:8]
