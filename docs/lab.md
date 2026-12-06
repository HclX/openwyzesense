# The hardware lab: one config per bench, the tests shared

The hardware tests (`reference/tests/test_hw*.py`) need real devices: a LaunchPad, a dongle, sometimes a relay or a
sensor on its own battery. Which devices a bench has, and where they are on the machine, goes in **one file per
bench**, `lab.toml`. The tests don't name devices. They ask for **roles** ("our gateway", "a sensor I can reflash and
drive from its console", "an attacker"), and `reference/owslab` picks the devices from the file. To replicate a
bench, you write your own `lab.toml`. The tests and scripts stay the same.

The file **describes**; it enables nothing. Hardware tests stay opt-in (`OWS_HW=1`, and `OWS_HW_TX=1` for those that
transmit: [development.md](development.md)). A bench that cannot fill a test's roles skips that test and says why.

## Set up a bench

1. `cp lab.example.toml lab.toml` (git-ignored), or keep it anywhere and set `OWS_LAB=<path>`.
2. Describe your devices (the example documents every key; paths are relative to the file).
3. `uv run python tools/lab.py check`. It reads only sysfs and `/dev/serial/by-id`: it never opens a device, flashes
   or transmits, so it is safe at any time. It shows each device, where it was found, and which test layouts
   (topologies) the bench can run:

```
network home: PAN 0x65fe, gateways dongle-a, relay, roaming

ok  launchpad        launchpad    uart /dev/serial/by-id/usb-Texas_Instruments_XDS110_..._L20009K7-if00
    modes: attacker, gateway, sensor, sniffer; caps: console, jtag, local-host-link, press, reflash, reset
ok  dongle-a         wyze-dongle  hidraw /dev/hidraw0, usb_port 1-3.1
    modes: gateway; caps: local-host-link, reflash  network home
ok  stock-leak       stock-sensor over the air 77C685AE
    modes: stock-sensor; caps: none  protected  network home

sensor-bench  gateway+local-host-link@home = dongle-a, controllable-sensor = launchpad
attack        cannot run: 2 roles (attacker, victim) need more distinct devices than fit them
fleet-ota     cannot run: nothing can be the fleet-sensor@home: ...
```

`--probe` also asks network devices (an ESP relay's `GET /api/status`). Where `.local` names do not resolve (no mDNS
on the host), give a relay's `url` as an IP address.

## Kinds of device

| `kind` | What it can be (modes) | What a test can do with it (capabilities) |
|---|---|---|
| `launchpad` | gateway, sensor, sniffer, attacker (one at a time, reflashed by JTAG) | console, local-host-link, reflash, reset, press (buttons from the debugger), jtag |
| `wyze-dongle` | by its `firmware`: `ows` gateway; `ows-debug` gateway or attacker; `stock` stock-gateway | local-host-link; reflash only with its `backup`, never when `stock` |
| `esp-relay` | `ows`: gateway or stock-gateway (`gw_fw` switches its contact board); `stock`: stock-gateway | reflash, reset, reset-behind-bridge (its radio restarts while the host connection stays up) |
| `sensor` | sensor: one of ours on its battery, no wires, over the air only | nightly-ota when `ota = 'nightly'`; **protected** by default |
| `stock-sensor` | stock-sensor: paired once by hand, only listened to | none; **always protected** |
| `sdr` | sniffer (an RTL-SDR) | none |

A device's `firmware` says what it runs **between tests**, and so what it can be without a person:
- With several dongles, keep one `ows` (the release build under test), one `ows-debug` (it forges frames for the attack
  tests and serves as another gateway) and one `stock` (our sensors with stock, R1). Then no test has to switch a
  device's firmware to change its role. With two dongles, keep `ows` and `ows-debug`, and let an
  `esp-relay` be the stock gateway: the resolver picks it for `stock-gateway`, and the test switches its contact board
  to stock and back (`gw_fw`), which also exercises the NV migration both ways.
- `roles = [...]` narrows a device further, e.g. `['sensor']` for a LaunchPad you keep as a sensor.
- `protected = true`: no test may reflash or attack it. That is the default for sensors (only a person can re-pair or
  recover one) and for anything kept `stock`.
- A dongle without a `backup` is never reflashed (CLAUDE.md: back up before flashing). Point `backup` at a **copy**
  of the backup, never into `ground_truth/`: `ows-flash` writes `nv.json` into it.
- A `sensor`'s `ota` sets which images it may get over the air:
  - `vetted`: releases that have passed the nightly run, for a reference sensor;
  - `nightly`: each night's build, for a fleet of spare sensors.

`[host] w2m_config` points at the bench's wyzesense2mqtt-rs config. The tests push its `openwyzesense.network_key`
(or `OWS_NETWORK_KEY`) to the gateways instead of a random one. With a random key, a sensor paired during a test stays
marked secured under a key the host doesn't have, and goes dark once the host pushes its own (`check` shows only a
fingerprint of the key).

`[radio]` lists the PANs tests may transmit on (`test_pans`) and those they never may (`forbidden_pans`, e.g. your
house network). Tests call `check_tx_pan()` before transmitting.

## Networks

`[networks.<name>]` lists the networks the bench keeps up between tests:
- each network's `gateways` (with `roaming = true` they share one network);
- its `pan`, which must be one of the test PANs. Leave it out for a stock dongle until you know what it formed:
  `check` shows it.

A sensor belongs to the network of its `home` gateway. Tests move only sensors they may reflash (a LaunchPad, by its
console) and leave the bench as they found it. The stock sensors and the reference sensor stay paired for good: the
bench is a small house that is always running, and its soak test counts every event end to end.

## Roles and topologies

`uv run python tools/lab.py roles` lists them:

| Role | Mode | Needs |
|---|---|---|
| `gateway` | gateway | |
| `stock-gateway` | stock-gateway | |
| `sensor` | sensor | used as in service (events, check-ins, OTA with vetted images): a protected sensor may fill it |
| `controllable-sensor` | sensor | console, reflash; not protected |
| `untethered-sensor` | sensor | kind `sensor` |
| `fleet-sensor` | sensor | kind `sensor` with `ota = 'nightly'` |
| `stock-sensor` | stock-sensor | |
| `victim` | sensor | reflash; not protected (the test attacks it, then recovers it) |
| `attacker` | attacker | not protected |
| `sniffer` | sniffer | |

A role can ask for more capabilities with `+`, and for a network with `@`:
- `gateway+local-host-link` is a gateway the test reaches through `HostLink` (a dongle, or a LaunchPad gateway on its
  UART).
- `gateway@home` is one of `[networks.home]`'s gateways. For a sensor, `@home` means its home gateway is one of them.

Each role gets a different device. Among the devices that fit, the resolver takes the least versatile one, so the
LaunchPad stays free for the roles only it can fill. With an `ows`, an `ows-debug` and a `stock` dongle, the LaunchPad
is always the sensor, and none of the topologies below reflashes it.

The layouts the tests are written for (`TOPOLOGIES` in `reference/owslab/roles.py`):

| Topology | Roles | For |
|---|---|---|
| `sensor-bench` | gateway+local-host-link@home, controllable-sensor | pairing, events, the secured link, downlink commands, OTA |
| `stock-compat` | stock-gateway, controllable-sensor | our sensor with stock firmware (R1) |
| `roaming` | gateway@home ×2, controllable-sensor, untethered-sensor@home, stock-sensor@home | handovers (stock and ours), a gateway restart behind its host link, failover |
| `attack` | attacker, victim | forged and replayed frames (test PANs only) |
| `fleet-ota` | gateway@home, fleet-sensor@home, stock-sensor@home | OTA waves over check-ins, stock sensors as bystanders |
| `soak` | gateway@home, controllable-sensor, untethered-sensor@home, stock-sensor@home | days of events, counted end to end |

## The hardware tests

What each needs, and what it leaves behind (#123 is about making them all leave the bench as they found it). The
latest results are in [lab-report.md](lab-report.md).

| Test | Needs | Transmits | Takes | Leaves |
|---|---|---|---|---|
| `test_hw_boot.py` | the LaunchPad | no | ~1.5 min | the boot selector in page 0, an unjoined sensor |
| `test_hw_inputs.py` | the LaunchPad | a beacon request (long press) | 25 s | the LaunchPad's NV erased (unpaired) |
| `test_hw_sensor.py` | `sensor-bench` (from `lab.toml`) | test PAN | ~2 min | the LaunchPad deleted from the gateway |
| `test_hw_secure.py` | `sensor-bench` (from `lab.toml`); the bench's key | test PAN | ~30 s | the LaunchPad deleted; the gateway's flags restored |
| `test_hw_ota.py` (`plain`, `secured`) | `sensor-bench` (from `lab.toml`); the bench's key | test PAN | ~6.5 min each | the LaunchPad deleted and on slot B; the gateway's flags at 0 |
| `tools/bench_test.py` | a gateway dongle and the LaunchPad paired with it (`tools/lab_pair.py`) | test PAN | ~1 min, +6 min with its OTA case | DEDUP, OTA and ANNOUNCE on; the LaunchPad on the other slot unless `--restore-slot` |
| `tools/bench_secure_test.py` | as `bench_test.py` | test PAN | not timed yet | the gateway without a key, the LaunchPad paired unsecured (unless `--keep-secured`) |
| `test_hw_ccfg.py` | the LaunchPad | no | not timed yet | page 31 rewritten, then restored |
| `test_hw.py`, `test_hw_gateway.py` | the LaunchPad and an RTL-SDR | no | `OWS_HW_SECONDS` | the sniffer image |
| `test_hw_tx.py` | the LaunchPad (a debug gateway build), an RTL-SDR | test PAN | not timed yet | that build |
| `test_hw_contact_*.py` | a v1 contact wired to the LaunchPad's cJTAG | some (`OWS_HW_TX`) | minutes | see each file |
| `test_host_e2e.py` | nothing (host programs); `OWS_W2M`, mosquitto, `mosquitto_sub`, optionally `OWS_RELAY` | no (simulated air) | 40-90 s | nothing |

`tools/lab_pair.py` pairs the LaunchPad with the home network's gateway dongle by its console, no button. It first
gives the gateway the bench's key and turns ANNOUNCE on, so the sensor comes out secured as the bench's host expects.
Run it before `bench_test.py`, or to put the bench back after a test deleted the pairing.

The tests that need a gateway to themselves can't share it with the bench's host. Stop wyzesense2mqtt-rs before
them, and start it again afterwards: it puts its managed flags and its key back within about 45 s.

## Writing a test

```python
@pytest.mark.lab_roles('gateway+local-host-link', 'controllable-sensor', tx=True)
def test_something(bench):
    gw, sensor = bench['gateway+local-host-link'], bench['controllable-sensor']
    bench.radio.check_tx_pan(0x65FE)
    found, _ = owslab.locate(sensor.device)  # {'uart': '/dev/serial/by-id/...'}
    ...
```

The `bench` fixture (`reference/tests/conftest.py`) skips without `OWS_HW=1` (and `OWS_HW_TX=1` with `tx=True`), skips
when the bench cannot fill the roles, and fails when a device it picked is not found on the machine.

`test_hw_sensor.py`, `test_hw_secure.py` and `test_hw_ota.py` take their dongle, LaunchPad, buttons, test PAN and
network key from `lab.toml` through `hw.sensor_bench()`. Without a `lab.toml` they behave as before (the first XDS110 and dongle
found; the dongle must be 77A85A36). `OWS_HW_UART` / `OWS_HW_DONGLE` still override. The other hardware tests
still use their environment variables (#125).
