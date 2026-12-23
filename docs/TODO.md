# Task list

The project's one task list: what is still open. Discussion happens in GitHub issues (`#n` below refers to this
repository's issues unless it says "archive"); done items go to the commit log, facts to [FACTS.md](FACTS.md), stock
behaviour still to find out to [stock-unknowns.md](stock-unknowns.md).

On 2026-11-03 (#67) this file took over what was open in `tasks.md` (the TASK-01…25 backlog), `docs/project-review-issues.md`
(the code review those tasks came from) and DESIGN.md §10.4 / §11.2; those were removed, and are in git history.
`TASK-nn` names below refer to that backlog.

## Next

- **Roaming, host side** (#41): ownership, cross-gateway dedup and handover in wyzesense2mqtt-rs. The gateway side is
  done and verified on hardware ([roaming.md](design/roaming.md)). Only after it: moving the house network onto our
  gateways, and only on the user's explicit go.
- **Battery** (`TASK-25`, [low-battery.md](design/low-battery.md), #40): reports under load and the low-battery flag
  are done (archive #75). Left: a run on the battery rig with a simulated weak cell, the battery check before the join
  record is written, an RF-silent `load <ms>` console command, and a battery-life estimate per sensor (#40).
- **Radio link security** (#28, [security.md](design/security.md)): prototype on PR #78, verified on the LaunchPad
  and the spare dongle (§7). Left: roaming with two of our gateways on the air (the LaunchPad as a second gateway);
  wyzesense2mqtt-rs pushing `K_net`, carrying the secured mark in handovers and taking only the RSSI from
  `OWS_SUB_OVERHEARD` for secured sensors ([roaming.md](design/roaming.md)); the ESP relay's `gwnv.c` carrying
  `secure` in `nv.json` (`GET_SENSOR [.., 1]`, `ADD_SENSOR` flags); a plain B0 still accepted by a secured sensor.
- **The hardware lab** (#121, [lab.md](lab.md), latest run: [lab-report.md](lab-report.md)): `lab.toml`, roles and
  `tools/lab_pair.py` are in; `test_hw_sensor`, `_secure` and `_ota` use them. Left (#125): the other hardware tests
  and bench scripts on roles, a nightly runner (one LaunchPad flash per run), runtime test hooks, state restore (#123).
- **For discussion with the user, nothing to build yet**: #63 (a sensor's LED on trigger), #64 (recovering a dongle
  left in update mode, see `TASK-20` below).
- **`ows-flash` on the bench**: `ows-flash ota` (LaunchPad sensor through the spare dongle) and `ows-flash v1
  provision` (a v1 contact on the LaunchPad) have only run against simulated hardware.
- **The user guide on hardware** ([guide/](guide/README.md), #65): walk it through with release files only. Check the
  LaunchPad jumper-block order in `wiring-contact-launchpad.svg` (GND 5V 3V3 RXD TXD RST TMS TCK TDO TDI SWO, drawn
  from memory of the silkscreen), the second `S` / `V−` pads in `contact_v1.jpg` (read from the photo's colours), and
  sensor OTA from the wyzesense2mqtt-rs dashboard.

## Bench checklist

Hardware checks of changes so far tested only headless (DESIGN.md §10.4 as of 2026-10-29). Tick with the date and
the evidence.

- The relay's bench items (#81 wiring, `TASK-01`, `TASK-02`, the relay half of `TASK-08` and `TASK-11`): moved to
  HclX/wyzesense_relay `docs/TODO.md` (2026-11-08).
- `TASK-03`, `TASK-05`: `test_hw.py` and `test_hw_tx.py` on the LaunchPad.
- #216, #217: two sensors triggered together, 20 times: the host gets every report (a sensor's resends are now 250-745 ms
  apart). A stock sensor pairs with our gateway as before, also while another sensor is being triggered.
- `TASK-04`: `test_hw_sensor.py`; on a coin cell, fast magnet toggles while the gateway is out of reach: the settled
  state is never dropped or inverted.
- #199, #200: on a battery sensor without the secured link, move the magnet with the gateway unplugged, plug it in
  within 5 min: the state arrives without touching the sensor (by 6 min after the change). Take the cell out, move the
  magnet, put it back: the new state arrives within 10 s. `bench_test.py --cases reboot` checks the second by console.
- `TASK-06`: a contact gateway keeps `BL_CONFIG` `0xC5FE0AC5`; `/contact/flash` refuses an image with a bad
  `BL_CONFIG`.
- `TASK-07`: `test_hw_tx.py::test_gateway_keeps_its_table_in_flash` and a 35-cycle pair / delete loop (real page 30
  compactions).
- `TASK-08`: `test_hw_boot.py`, `test_hw_ota.py`, `test_hw_contact_ota.py`; OTA refused below 1.8 V (a short press blinks twice).
- `TASK-09`: `test_hw_contact_battery.py`; standby current on a coin cell with no wires (~1-2 µA expected).
- `TASK-10`: every `0x53F0` sub-ID through the dongle's CH554 (no truncation of the 63-byte reports); `test_hw_ccfg.py`.
- `TASK-11` / `TASK-21`: `ENTER_SBL` with no bootloader traffic recovers by the watchdog; `sbl` on a sensor's
  console, then `uart_sbl.py info` without touching `W` or `S`.
- `TASK-12`: the LED and button patterns by eye (guide level 3 table, plus 2 × 100 ms / 3 × 250 ms around an OTA); a
  gateway's scan blink and RX pulse; stock sensors pair and report.
- #203: a v2 contact on our gateway takes a config change, a command and an OTA offer staged between two heartbeats, now
  that it polls once after its A1 and not ten times.
- #204: the current of a secured sensor whose gateway is unplugged for two days (one hello every 2 h on the second).
- #220: a secured leak sensor made wet while its gateway is unplugged; plugged in again after more than 8 h: the host
  gets the leak.
- [x] `TASK-14`: a stock dongle's sensors moved to a relay by `nv.json` without re-pairing (2026-11-01, archive #90
  phase 1).

**Manual, for the user at the bench**: a second LaunchPad (so the LaunchPad tests and the v1 contact bench run side
by side); the battery image's button and magnet by hand; a unit kept on stock firmware for remaining stock checks,
with the SDR running.

## Stock compatibility (R1)

- Forward what the stock gateway v1.8 forwards and ours does not yet (FACTS.md §4.0, #79): `0xD1` / `0xD3` / `0xE1` /
  `0xE3` → `0x5319` (18 / 15 / 21 / 19 plaintext bytes, MAC in the table), `0xB2` → `0x5359`, `0xB4` → `0x535B`
  (repeated sequence number → `0x535E`), `0xB6` → `0x535D`, `0xAE` → `0x5338`, `0xAF` → `0x533B`, and the downlink
  `0xB3` / `0xB5` (unencrypted), `0xC0`, `0xD0`, `0xD2`, `0xE0`, `0xE2`. For devices we do not have (keypad, chime?):
  what they are is unknown, so test only against the binary's layouts.

## Hardware research

- `TASK-20`: the dongle's CH554 with frames over 63 bytes, and leaving update mode (`0x4312`) without a replug (#64).
- v2 contact (77BD514D): compare the cell voltage the sensor reports (`DIO10`, from the stock dump) with a multimeter.
- `TASK-22`: the A6 mark (`GW_FLAG_ANNOUNCE`) with the remaining stock v2 sensors: v2 leak and v2 motion (v2 contact
  and climate took it, 2026-10-24).
- v1 motion (`sensor-motion-v1`, `TASK-13`): built and simulated, never run on hardware.
- #202, on a real PIR (v1 or v2 motion, or an AM312): nobody in view for a day gives no motion report after a
  heartbeat (our own TX must not count: `PIR_SETTLE_MS`), and walking about right after a heartbeat gives one within
  3-4 s.
- #84 follow-up (archive): two of our gateways pairing at once can still collide; carrier sense before a beacon, as
  stock seems to do, would fix it.
- Who left the LaunchPad UART at divisor 0 with a full FIFO (FACTS.md §5): `uart_init` copes; the cause is open (seen
  once, after an OTA run and a JTAG flash).
- `test_hw_boot.py` fails about one run in four on the XDS110's flakiness; a harness reading only over JTAG would be
  steadier.
- A long soak test (days) of our gateway with sensors on the test network.
- A battery's charge per OTA update.

## Small fixes (left from the code review)

- `test_hw_inputs.py` fails on the LaunchPad on 2026-11-07, the same with `main`'s sensor (620b5eb) and the #28
  prototype, so not a firmware change: after BTN-2's release from the debugger, "button short" does not come (or a
  press is not seen at all). Suspects: the press/release timing over OpenOCD, or the 1 s read in the test.

- `tools/host_link.py` `--pair` sends `VERIFY_SENSOR` with a hard-coded type `ff 04`.
- `firmware/tests/test_gateway.c` `window()`: the frame-count check only catches more expected frames than sent.

## Ideas

- Shared-identity gateways as one network with several radios: done as roaming; an RF mesh backhaul without Wi-Fi
  only if needed (much harder).
- Full TX power on a v1 contact gateway (#29: its CCFG does not force VDDR HH).

## Safety

- `ccfg_is_safe()`: the bootloader backdoor pin must be below the package's GPIO count - 1 (TI errata SWRZ062F
  Advisory 13: DIO14 max on the 5x5 dongle/v1 chip, DIO9 on 4x4, DIO30 on 7x7). It now accepts up to 31; read the
  package from FCFG1 USER_ID and refuse more. (The CCFGs we ship use pins 1 (`wyze_dongle`, `wyze_motion_v1`), 10
  (`wyze_contact_v1`), and 13 (`launchxl_cc1310`): all fine.)

## Back burner

- **CH554** (the dongle's USB chip): where it keeps the dongle MAC (likely its data flash, provisioned at the
  factory; no EEPROM on the board, per the user's 2019 blog), and what commands it supports beyond the ones Wyze
  uses. Leads: `set_ch554_upgrade` = sync 0x430E with payload `ff` (the user's notes, WyzeCamStudy/Indoor), probably
  its WCH bootloader; `dongle_get_ch554_hard_ver_req` in `dongle_app`; unknown async 0x5333 / 0x5334 / 0x5336.
  Static analysis of `dongle_app` / `iCamera` first. Live probing only on a dongle we can lose, never 77A85A36.
- **Get Key (0x4306)**: answered on a stock dongle (2019), not with our CC1310 firmware, so probably the CH554's or
  stock CC1310's. Confirm on a stock dongle; implement if anything needs it (Wyze's cloud auth; wyzesense2mqtt skips it).
- **Stock dongle firmware on the LaunchPad** stops at start-up with RTOS error 4 (7x7 vs the dongle's 5x5 package
  is a suspect). Not pursued.
- **Bootloader entry after a CCFG repair, as behaviour** (not just bytes): the UART-break test on the LaunchPad was
  inconclusive (the chip did not come up after a JTAG-triggered system reset).

## Protocol, still open

Stock behaviour still open: [stock-unknowns.md](stock-unknowns.md) (resolved items: [stock-re/](stock-re/README.md)).

- Play Chime (0x5370): its RF side is unknown (absent from `gateway_v1.4` and `gateway_v1.8`); our gateway ACKs it
  with `HOST_ACK` (`0x53FF`) as a no-op.
- The A5 XXTEA key: stock reads it from page 30 (`NVOCTP` item `(6, 8, 0)` bytes `0..15`, written at the factory by
  command `0x0A`); how the factory derives it per unit stays open.
- Stock types not yet joined to our gateway: v2 motion, leak, v1 contact.
