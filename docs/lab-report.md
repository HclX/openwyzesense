# Hardware lab report

The latest run of the hardware tests on the lab bench ([lab.md](lab.md)), newest first. One entry per run: the bench,
the code, each test's result, and what it found. Devices are named by their role in `lab.toml`.

## 2026-12-05: first run on the lab config (#121)

**Code:** `main` at 1ce992e, plus branch `issue-121-lab-config` (the lab library, the tests moved onto it). Firmware
built from that tree (preset `fw`). There is no tag after v0.2.7, so it reports `v0.2.7-79` (#124).

**Bench:**

| Device | Kind | Running | Notes |
|---|---|---|---|
| `launchpad` | launchpad | `sensor-launchpad` from this tree (flashed by the tests) | the controllable sensor |
| `dongle-a` | wyze-dongle, `firmware = 'ows'` | `gateway-dongle` reporting v0.2.14 (image ID 755afbfb56e47a1a), **not reflashed** | home network, PAN 0x65FE |
| `relay` | esp-relay (ESP32 + v1 contact) | `gateway-contact-v1` v0.2.14 | still on its own PAN; not used by these tests |
| stock and reference sensors | stock-sensor, sensor | as paired | stayed paired; not used by these tests |

The bench's host, wyzesense2mqtt-rs, was stopped for the tests that need `dongle-a` to themselves, and restarted
afterwards. The bench was then checked against a snapshot taken before: every gateway had the same sensors, flags
(`00000008`), network key and firmware.

**Results:**

| Test | What it covers | Took | Result |
|---|---|---|---|
| `test_hw_boot.py` | two-slot boot: probation, back to A after three unconfirmed boots, self-confirmation after 60 s, a corrupt slot never chosen | ~1.5 min | pass |
| `test_hw_inputs.py` | buttons pressed from the debugger, wake from sleep, short / long press, a join from the long press | 25 s | pass, after a fix to the test (below) |
| `test_hw_sensor.py` | the LaunchPad pairs with `dongle-a` as all six sensor types; reports reach the host | 2 min (with the next) | pass |
| `test_hw_secure.py` | key, session, sealed events; a gateway restart, the key pushed again, events still arrive (the bench's own key, from `host.w2m_config`) | (with the previous) | pass |
| `test_hw_ota.py[plain]` | an update started by a check-in, no button: slot B, reported, confirmed | 6.5 min | pass |
| `test_hw_ota.py[secured]` | the same, sealed | 6.5 min | pass |
| `tools/bench_test.py` 1-7 | downlink: frame-pending wakeup, PING, a five-command burst, the queue cap and cancel, REBOOT, the legacy info request | ~1 min | pass |
| `tools/bench_test.py` 8 `ota_mid_cmd` | a command queued during an OTA, delivered after it | 6 min | **fail**, twice: the command is lost after the sensor's restart (#122) |
| `test_host_e2e.py` | no hardware: wyzesense2mqtt-rs, mosquitto, our gateway and sensor as host programs; with `ws_bridge.py`, and with the relay's `ows-relay` | 40 s / 90 s | pass |
| `ctest --preset host` | the C unit suites | 4 s | pass (7 / 7) |
| `uv run pytest` | everything without hardware, including the lab library's tests | 52 s | pass (162 passed, 38 skipped: the hardware tests without `OWS_HW`) |

**Found:**
- **#122**: on a secured sensor, a downlink queued before the sensor renews its session goes out ahead of
  `SL_SESSION`, sealed under a session the sensor doesn't have yet, and is lost. This is the `ota_mid_cmd` failure;
  the case passed before the secured link.
- **#123**: the hardware tests leave the bench changed. `test_hw_ota` sets the gateway's flags to 0, several tests
  delete the LaunchPad's pairing, and `bench_test.py` leaves `FLAG_OTA` on.
- **#124**: no tag or release after v0.2.7. The bench devices run v0.2.11 / v0.2.14 builds that can't be traced to a
  commit, and `main` builds below them.
- **`test_hw_inputs.py` timing**, fixed in this branch. After pressing a button, the test waited out a fixed second
  before releasing it. With the debugger's own delay, the press always lasted longer than `SHORT_PRESS_MAX_MS` (1 s),
  so the firmware rightly saw no short press. The test now releases as soon as the press shows on the console.

**Not run, and why:**

| Test | Why |
|---|---|
| `test_hw_ccfg.py` | rewrites the LaunchPad's CCFG (page 31) before restoring it: left out of unattended runs for now |
| `test_hw.py`, `test_hw_gateway.py`, `test_hw_tx.py` | need the RTL-SDR or special builds (the bench avoids the SDR) |
| `test_hw_contact_*.py` | need a v1 contact wired to the LaunchPad's cJTAG |
| `tools/bench_secure_test.py` | its teardown leaves the gateway without the bench's key and the sensor unsecured (#123) |
| roaming, stock-compat, attack, fleet OTA | the bench's second and third dongles and the relay's move to the home network come first (#125) |

**Reproduce:** with a `lab.toml` for your bench and nothing else holding the gateway,

```
uv run python tools/lab.py check
OWS_HW=1 OWS_HW_TX=1 uv run pytest -v reference/tests/test_hw_boot.py reference/tests/test_hw_inputs.py \
    reference/tests/test_hw_sensor.py reference/tests/test_hw_secure.py reference/tests/test_hw_ota.py
uv run python tools/lab_pair.py
uv run python tools/bench_test.py --dongle <hidraw> --sensor-tty <uart> --fw-dir build/fw/firmware --restore-slot
OWS_W2M=<wyzesense2mqtt-rs> [OWS_RELAY=<ows-relay>] uv run pytest reference/tests/test_host_e2e.py
```
