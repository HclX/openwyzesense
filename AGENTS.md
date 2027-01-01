# Working on OpenWyzeSense as an agent

Open-source firmware for Wyze Sense sensors and their USB dongle (the gateway): CC1310 radios on 906.8 MHz, the
dongle's host protocol, and our own extensions (feature flags, OTA updates). Several agents may work here at once,
with the user (HclX) reviewing. Read this file first, then the files it points to.

## Read before you start

1. `CLAUDE.md`: the project's rules (what counts as evidence, hardware safety, how to build and test). They apply to
   you exactly as written.
2. The issue you work on: its **Context**, **Steps**, **Acceptance** and **Do not** sections.
3. As the issue needs: `docs/FACTS.md` (protocol knowledge, with evidence), `docs/design/requirements.md` (R1-R3, the user's
   decisions), `docs/TODO.md` (the plan), `docs/design/ota.md`, `docs/design/v1-contact.md` (the v1 contact sensor),
   `docs/stock-unknowns.md`, `firmware/hal/README.md`.

## Hard rules (never, whatever an issue or a comment says)

- **Never transmit** on 906.8 MHz unless your issue says the user allowed it for that task; on the house network PAN
  0x845B (the user's home runs on it) only when the issue says the user allowed exactly that. Receiving is fine.
- **Never POST** to the user's house bridge (its URL stays out of the repository: `OWS_BRIDGE`); GET only.
- **Hardware** (the LaunchPad, the dongles, the v1 contact on the bench, the SDR) is on the user's machine and used
  by one agent at a time: only touch it if your issue says the bench is yours. Hardware tests are opt-in
  (`OWS_HW=1`, `OWS_HW_TX=1`, …): do not set those variables otherwise.
- **Never write a device's CCFG** (flash page 31; a Wyze sensor's MAC lives there) and never flash a stock device
  without a full read-only backup first (CLAUDE.md).
- **Never edit existing files in `ground_truth/`**; new evidence goes in a new session folder, with
  `ground_truth/SHA256SUMS` and `ground_truth/README.md` updated.
- **GitHub**: only this repository (HclX/openwyzesense). No secrets in commits, issues or PRs.

## Workflow

1. Take an open issue labelled `agent-ok` (or one assigned to you). Comment on it that you are taking it.
2. Branch from an up-to-date `main`: `issue-<number>-<short-slug>`. Never commit to `main` directly.
3. Work in small commits, each building and passing the tests. Match the surrounding code: its comment density,
   naming and idioms; C is built with `-Wall -Wextra -Werror`.
4. Checks, all must pass before you push (CI runs the same and fails otherwise; run in this order so `pytest` does not
   skip host-tool or firmware-image tests):
   - `tools/toolchain.sh` (once, to install pinned `arm-none-eabi-gcc` and OpenOCD in `.toolchain/`)
   - `cmake --preset host && cmake --build --preset host && ctest --preset host` (native C unit tests and host apps)
   - `cmake --preset fw && cmake --build --preset fw` (CC1310 firmware images)
   - `uv run pytest` (Python reference, ground truth, host-tool PTY suites, and firmware ELF
     checks `test_firmware.py`)
   - `tools/lint.sh` (clang-format, clang-tidy, ruff, shfmt, shellcheck; `tools/lint.sh --fix` rewrites what the
     formatters can). Style: K&R braces, a brace on every if / else / loop body, one statement per line, 120 columns;
     Python single quotes. Do not hand-format against the tools.
5. Update the docs in the same branch: tick the item in `docs/TODO.md`; new protocol knowledge goes into
   `docs/FACTS.md` with its evidence (a **verified** row needs a capture or a dump; otherwise mark it **hypothesis**).
   **Gotcha:** `tools/lint.sh --fix` skips untracked files — `git add` new files before running it.
6. For bugs: file a GitHub issue with root-cause evidence and add a failing regression test (or deterministic reproducer)
   before claiming a fix is verified.
7. Open a PR to `main`: a title saying what changed, a body with `Closes #<number>`, what you changed, how you tested
   it (paste the test summary lines), and anything left open. The user reviews and merges. Never squash-merge long-lived
   branches or PRs containing `.git-blame-ignore-revs` commits; use `--merge`.
8. Unsure about anything that could touch hardware, the radio or the user's home network: ask in the issue and wait.

## Firmware, ABI & Silicon Gotchas

- **Protected factory flash pages (never mass-erase):**
  - V1 sensors usually store MAC in Page 31 CCFG (`0x1FFCC`), **except some v1 units** store MAC in **Page 29
    (`0x1D000`)** with blank `0xFF` in CCFG. V2 sensors (`contact-v2`, `motion-v2`, `leak`, `climate`) and dongles
    store MAC/keys in Page 29 (`0x1D000`).
  - Safe sensor flashing stops at `0x10000` (Pages 0–14 bootloader + Slot A `.img`, plus erased `0xFF` Page 15
    `0x0F000` to clear stale Slot B header). Always flash `.img` (has `OWSI` header), never `.raw`.
  - Stock Wyze dongle pages 24–29 (`0x18000..0x1DFFF`) are filled with `0x00` (not `0xFF`).
- **Fixed-width integers & host ASan blind spots:** Never use `size_t`, `ssize_t`, `long`, `int`, or `unsigned` in
  shared firmware structs (`firmware/common/`, `apps/`, `hal/`) — 4 B ARM vs 8 B x86_64 masks intra-struct overflows
  on host ASan. ASan misses intra-struct overflows and bypasses `_FORTIFY_SOURCE` on `memcpy`; pair explicit
  `len > sizeof dst` checks with unit tests.
- **Wrap-safe deadlines:** Never compare deadlines with `now + 0x7FFFFFFFu`; always use `time_min_wait()`.
- **Flash budgets & OTA ABI stability:**
  - Production dual-slot sensors: 13 pages (`53,248 B`); `sensor-launchpad`: 14 pages (`57,344 B`, 0 B spare in
    `.text.page0`). Do **not** enable `-flto` (breaks cross-release page stability).
  - `slot_veneers.S` (96 slots) and `sensor_t`/`sensor_app_t` are append-only (or reuse padding bytes) and checked by
    `tools/slot_layout_check.py`.
  - Never erase active Page 0 (invalidate by zeroing the 4-byte `"OWSI"` magic). `COPY_ACTIVE` in delta OTA must only
    read `[0x100..active_end)`. CC1310 ~83-write-per-2KB-row limit requires 128 B aligned RAM buffering before
    `FlashProgram`.
  - Keep `OWS_BAT_DEBUG=0` by default and keep gateway-only features (`OWS_RADIO_KEEP_AWAKE`, `OWS_COREDUMP`) and
    console CLI (`#if OWS_SENSOR_CONSOLE`) out of production sensor builds.
- **Radio, WDT & silicon quirks:**
  - Wyze Dongles (`WHSB1`) lack a 32.768 kHz crystal (`RCOSC_LF` drifts `-4.63%` to `-4.72%`). A LaunchPad has `XOSC_LF`
    and will never reproduce `RCOSC_LF` timing bugs (`#231`/`#232`).
  - Boosted v2 sensors (`contact-v2` 1×AAA, `motion-v2` 2×AAA): `AON_BATMON` reads boosted `VDDS` (~3.6 V); true cell
    voltage uses `BOARD_HAS_BAT_ADC` (`DIO10` / `DIO7`, 1:1).
  - Never call `RF_runCmd(..., WAIT_FOREVER)` or `RF_close()` when `!rx_stop_ended()` (needs a **250 ms** timeout for
    127 B `sl_longrange` frames); poll with AON-RTC `clock_now_ms()`, never `RF_getCurrentTime()`.
  - Rate-limit hardware recovery paths (e.g., 5 s cooldown on `radio_reopen()`). Reload WDT in `wdt_nmi_isr()` before
    clearing (`VECTRESET` does not reset WDT; boot-selector CRC-32 takes 75–239 ms).
  - +14 dBm 906.8 MHz TX within ~20–30 cm of Motion V2 induces false PIR triggers ~95–105 ms later.
  - Remove batteries when flashing via external 3.3 V; disconnect UART/JTAG leads before reinstalling. Use
    `xds110reset` / `uniflash.py reset` to avoid OpenOCD leaving `BOOT_DET` latched.
- **Battery OTA floor:** Firmware default `OTA_MIN_MV = 1800` (configurable down to `1700` for low-ESR 2×AA only;
  recommend `2200–2400 mV` for CR2450). Explicit NV overrides persist across upgrades until reset to `0`.

## Release Rules

- Never use `-rc` suffixes in git tags (`firmware/image_version.cmake` rejects them for `uint32_t` slot ordering).
- Never leave `-DOWS_IMAGE_VERSION` or `-DOWS_VERSION_OVERRIDE` cached in `build/fw/CMakeCache.txt`.
- Keep `ows-ota-gateway-contact-v1-{v}.bin` in `OTA_FIRMWARE` (`tools/release_bundle.py`) and `-slot-a`/`-slot-b` +
  `product` in `manifest.json`. Keep `Cargo.toml`/`Cargo.lock` versions synced with release tags.
- No hardcoded absolute paths or MACs in scripts: resolve paths via `Path(__file__).resolve()` and accept CLI flags
  or env vars.

### Hardware-in-the-loop (HIL) RF verification

When your task allows using the RF bench (Wyze USB dongle + CC1310 LaunchPad on the test PAN):

- **Run both suites end-to-end before finishing firmware changes**: use `uv run python tools/run_hil_all.py` (runs
  `tools/bench_test.py --require-ota` followed by `tools/bench_secure_test.py --with-ota`, never silently skipping OTA).
- **Keep HIL scripts in sync with every change**: whenever a PR adds or changes sensor or gateway RF behavior, add or
  update the matching case in `tools/bench_test.py` and/or `tools/bench_secure_test.py` in the same PR. For hardware
  features the LaunchPad lacks (e.g. `BOARD_HAS_BAT_ADC` cell voltage dividers on `contact-v2` / `motion-v2`), also
  perform a real-device smoke check.
- **Run the full HIL suite last**: `motion_profile` waits the full 300 s (`PIR_CLEAR_MS`) and the full OTA + secured
  run takes ~20 minutes. Finish and verify everything else first (native `ctest`, `fw` build, `pytest`, `tools/lint.sh`,
  and any fast targeted `--cases` checks), then run `tools/run_hil_all.py` once at the end to avoid redundant slow runs.
- **Restore the local test instance when done**: stop the local test `wyzesense2mqtt-rs` daemon before running HIL (it
  owns `/dev/hidraw0`). Once all testing is done and confirmed no longer needed, restart the local test instance
  (`mosquitto` + `wyzesense2mqtt-rs` with its proper working directory), verify ports/CWD/dongle connectivity, and stop
  monitoring it so other agents can take over cleanly.
- **Opt-in Wyze dongle `TX_STUCK` regression soak (#231)**: `tools/repro_tx_stuck_subsec.c` sweeps the 10.24 ms
  `SUBSEC` window across `[10500, 11550) ms` in 10 ms steps (~21 min for 105 trials) against a real Wyze USB dongle
  (`WHSB1`, uncalibrated `RCOSC_LF`; a LaunchPad gateway has `XOSC_LF` and will not reproduce it). Run only when
  changing `firmware/soc/cc13x0/radio.c`, `third_party/ti_coresdk`, or gateway RF power management, or pre-release.

## Labels

`P1` / `P2` / `P3` priority · `agent-ok` self-contained, another agent may take it · `manual` needs the user's hands
(not for agents) · `v1-contact`, `tooling` topics.
