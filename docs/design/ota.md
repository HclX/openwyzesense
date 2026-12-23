# OTA updates for our sensors: design (built; verified over the air on the LaunchPad)

Updating our own sensor firmware over the air, after the first install by wire. Between our gateway and our sensors
only; off unless the host asks for it (R3). Stock sensors are never offered anything.

## Who may update a sensor

Originally a sensor accepted an update only inside a 5-minute window opened by a short press of its pairing button.
With link-layer integrity (#28, `docs/design/security.md` §4.4) authenticating gateway → sensor commands, the button
gate is removed: a paired sensor accepts a newer staged offer on any normal check-in (`A1` heartbeat + poll). Link-layer
integrity remains optional for backward compatibility — if no network key is configured, OTA runs in plaintext and the
host warns the user on confirmation. A short press (`< 1 s`; stock ignores short presses; long press `>= 3.04 s` pairs)
still triggers an immediate check-in and 5-minute fast-polling window when the user wants to start an update right away
instead of waiting for the next heartbeat. The gateway offers an update only when its host has enabled `GW_FLAG_OTA`
and staged an offer for that sensor.

**Integrity** (not security) is still checked: the offer carries the image's size and CRC32; the sensor checks the
CRC32 of what it wrote before it ever runs it. Each frame already has its own CRC-32 (FCS) and each block its offset.

## Flash layout (CC1310F128, 32 pages of 4 KB)

| Pages | Address | What | Written by |
|---|---|---|---|
| 0 | 0x00000 | **boot selector** (vector table at 0x0 for the ROM): picks a slot and jumps to it | wire only, never OTA |
| 1-14 | 0x01000 | **slot A** (56 KB) | wire (first install) or OTA |
| 15-28 | 0x0F000 | **slot B** (56 KB) | OTA |
| 29 | 0x1D000 | spare | - |
| 30 | 0x1E000 | NV page: the sensor's join (and a stock table where there is one) | the app |
| 31 | 0x1F000 | CCFG (and stock code on Wyze units): **never written** | nobody |

Our sensor image is currently ~53 KB (13 pages of 4 KB on production boards; 14 pages on `sensor-launchpad`): a 56 KB slot leaves room to grow.

Each slot starts with a 256-byte header region (`slot_header_t`, 80 bytes at `+0x00` in `firmware/common/boot_slot.h`,
padded with `0xFF` to `+0x100`): `0x00` magic (`"OWSI"`), `0x04` board ID (CRC-32 of the board name), `0x08` version,
`0x0C` size, `0x10` CRC-32 of the image, and a 6th word at `0x14` **`slot`** (`0` = Slot A, `1` = Slot B, `0xFFFFFFFF` =
any, filled in after the link by `tools/slot_image.py`), followed by `0x18..0x3F` `reserved[10]`, then words left
all-ones in the image and programmed to 0 later, never erased: `0x40` **confirmed**, and `0x44..0x4F` three
**attempts**. Bytes `0x50..0xD3` carry an optional per-page AES-128-MMO hash table (`firmware/common/slot_hash.h`:
`0x50..0x53` `'P','H', format=1, page_count=1..14`, `0x54..0xC3` 14×8 B page hashes, `0xC4..0xD3` 16 B root hash over
`"OWSR" || 0^12 || header[0x00..0x3F] || table[0x54..0xC3]`) enabling **resumable / delta-skip OTA** across battery
deferrals or resets (already-matching 4 KB pages in the target slot are skipped without erasing). The image itself starts
at `+0x100` (its Cortex-M3 vector table). Both `boot_slot_valid()` and `boot_written_ok()` verify the `slot` word and
check that the vector table's reset handler falls strictly inside `[slot_base + 0x100, slot_base + SLOT_SIZE)`, so a
Slot A build can never be booted or confirmed in Slot B. The **boot selector** (`firmware/boot/selector.c`, ~500 bytes,
never links AES) only reads:
it runs the intact (CRC) slot for its board with the higher version among those still usable, sets VTOR and jumps;
as a last resort an intact image out of attempts, never a broken one. The **app** does the writing, after its own
start-up (flash writes need the device trimmed): first thing, an unconfirmed image uses up an attempt; it confirms
itself after 60 s of running and, if it was on a network, once its gateway has ACKed a frame. An image that fails three boots in a row is dropped for the other slot. Images are
linked for their slot (`cc1310f128_slot_{a,b}.ld`); a product built with `SLOTS` gives `<product>-slot-{a,b}.img`
and `boot-<board>.bin`. Verified on the LaunchPad: `reference/tests/test_hw_boot.py` (probation, the fallback after
three boots, confirmation, a slot with one wrong byte skipped).

### The version number (#57)

The header's version is a `uint32_t`, compared unsigned ("newer" = higher, by the sensor and the boot selector). It is
encoded from the release tag (`firmware/image_version.cmake`, from `git describe`):

    major << 24 | minor << 16 | patch << 8 | commits since the tag

so v0.2.2 is `0x00020200`, three commits after it `0x00020203`. Each release field is one byte (a tag above 255 stops
the build); the commit count saturates at 255 (a warning), so it never carries into the patch byte. Every release is
above every build numbered the old way (the commit count: the archive repository's builds reach a few hundred, the
public repository's first releases 5-21), so those sensors take a release. A pre-release tag (`v0.3.0-rc1`) would
sort equal to its release and stops the build; `-DOWS_IMAGE_VERSION=<n>` sets any number by hand. Without a tag (a
clone without tags) a build is `0.0.0` + the commit count (saturated), below every release.

## On the air

Our own application messages `4F 10`–`13` (`firmware/common/ota.h`; they were C0-C3, which collide with the stock
gateway's `0xC0` command), sealed in a secured link's frame when there is one, else encrypted as all the others, on
the existing poll /
pending-frame mechanism, so the sensor drives everything and its receiver is on only around its own frames.
Nothing a stock peer sees changes (R3): our sensor joins exactly as before (an early version flagged itself in an
A3 byte, which a stock dongle would have seen: dropped), and our gateway offers an update only with `GW_FLAG_OTA`
on and only to the sensor its host names.

1. The host (which has the update's two builds, for slot A and slot B) stages it via `0x53F0` sub-ID `0x10`
   (`OWS_SUB_OTA_OFFER`) for up to **8 explicit sensor MACs** at once (`GW_MAX_OTA_TARGETS = 8`), or wildcard
   `"********"` for all paired sensors of that board (`ows-flash ota`, crates/ows-host's `ota` module, and `tools/host_link.py --ota` default to `--seconds 360`,
   dynamically extending while blocks advance, and snapshots + restores active `gw->flags` on exit rather than clearing
   them).
2. The user gives each target (paired) sensor's button a short press: its 5-minute window opens and it **checks in**:
   an A1 (a stock message), then ten polls; in the window it also polls every 10 s, so an update staged after the press
   — or queued behind another sensor currently receiving blocks — is picked up automatically without pressing the
   button again. Our gateway answers a poll of the active sensor with **`4F 10`** (`APP_OTA_OFFER`): board ID, version, size and CRC of each
   build (and again after each A1 from it, so a sensor reset half-way gets it again on its next press).
3. The sensor takes it if: in its window (or over a secured link without a button press), a slot image, same board ID, newer version, battery >= **1800 mV** (default `OTA_MIN_MV = 1800u`, configurable via `OWS_CFG_OTA_MIN_MV` down to `1700 mV` test floor, read under load; after a low-battery defer, **`OTA_BAT_HYSTERESIS_MV = 150u`** requires `effective_min_mv + 150 mV` before resuming). Else it answers **`4F 13`** (`APP_OTA_DONE`) with `"refused"` (or `OTA_DEFERRED_BATTERY = 5` plus optional `detail_be16` battery mV when low battery defers the transfer). It writes the build for its free slot, skipping any 4 KB pages whose flash contents already match the `0x50..0xD3` per-page AES-MMO hashes. When both host and gateway advertise `OTA_CAP_RELOC` (`0x01`, optional 33rd byte on `OWS_SUB_OTA_OFFER`, falling back transparently to 32-byte V1 offers if a legacy gateway replies `0xE0`), for each remaining page `p >= 1` the sensor first requests a 128-byte (1,024-bit) word-relocation bitmap at virtual offset `0x80000000 + p * 128` (computed on-the-fly by the host from `[slot_a, slot_b]`, never stored in `.img` or flash), pre-checks the `±0x0000E000`-relocated active-slot page against `slot_hash[p]` in RAM before erasing flash, and either programs the page locally in 128-byte RAM chunks or falls back seamlessly to `p * 4096` raw RF download on mismatch (#183). When `OTA_CAP_DELTA` (`0x02`) is also negotiated, after writing Page 0 the sensor instead streams a single linear self-identifying virtual segment at `0xC0000000 | ((active_slot_crc32 & 0x3FFF) << 16) | stream_off_16` combining a two-level sparse relocation matrix (`16 B` L1 byte-presence mask + `K` non-zero L2 bitmap bytes per page) with self-delimiting pre-unrelocated `COPY_ACTIVE` (`4..131 B` from `[0x100..active_end)`) + `LITERAL` (`1..128 B`) bindiff patches when the host recognizes the sensor's active build in its base catalog, falling back per page to raw RF download only for incompressible pages (#183).
4. It asks for each block with **`4F 11`** (`APP_OTA_REQUEST`: slot, offset); the gateway asks its host (`0x53F1` sub-ID `0x11`
   `OWS_SUB_OTA_NEED`), collects the block in `<= 32`-byte pieces (`0x53F0` sub-ID `0x12` `OWS_SUB_OTA_DATA`, `OTA_HOST_CHUNK = 32`), and sends it as **`4F 12`** (`APP_OTA_BLOCK`, `OTA_BLOCK = 80` bytes so a sealed block fits in one frame) on the sensor's next poll
   (60 ms later, then every 150 ms). The sensor re-checks battery >= `OTA_MIN_MV` before writing each block, and again before erasing each 4 KB page it
   rebuilds itself (one delta block can finish several pages, #205), aborting cleanly with `OTA_DEFERRED_BATTERY` if voltage sags. A lost block comes again from the gateway's buffer; a lost
   request is sent again by the MAC; 12 requests in a row without a block: it gives up.
5. At the end: the slot's CRC, header (board, version, `slot` index), and vector-table slot address range are checked;
   **`4F 13`** with the result (forwarded to the host as `0x53F1` sub-ID `0x13` `OWS_SUB_OTA_DONE`, with optional 2-byte `detail_be16` on battery defer); good -> reset into the
   new image, on probation. It sends an A1 at start-up, and confirms itself once its gateway has ACKed a frame and it
   has run 60 s.

The gateway keeps no image (the dongle has 20 KB of RAM): one 80-byte block buffer, one active stream at a time, while
up to 8 queued sensor MACs (`GW_MAX_OTA_TARGETS = 8`, or `"********"` fleet wildcard) wait in their 5-minute poll
windows and automatically begin one after another.

Simulated (`firmware/tests/test_apps.c`, host board, the air at 5 kbps as measured): a 9 KB build in 43 s from the
button press (~0.44 s per block); staged 4 s after the press, found by the window's next poll; the same with frames lost every 1.5 s; a reset half-way (version 10 keeps running,
a new press starts over); a byte wrong (CRC: refused, no switch); battery low at the offer and half-way; not newer;
no window; flag off; a sensor that is no slot image. A second update goes from slot B back to slot A.

## Cost & Measured Performance

Per block: request (~55 ms on the air) + ACK + data request + ACK + 33.5 ms gap + data frame + ACK: **~0.44 s for 80 bytes** (`OTA_BLOCK = 80`, reduced from 96 so a sealed `SL_FRAME` fits in a single 127-byte IEEE 802.15.4 frame). Actual live-RF measurements on 53 KB (`sensor-contact-v1`, 13 pages) AA Leak sensors through `wyzesense2mqtt-rs` + USB dongle `77A855AB`:

| Mode | Active Capabilities | Typical RF Time | RF Bytes / Image | Savings | Sensor TX Frames |
|---|---|---|---|---|---|
| **Raw V1** (legacy `G1` gateway or sensor) | `0x00` | ~320 s | ~53,112 B | 0 % *(skips matching pages if hash table present)* | ~665 |
| **Per-page relocation** (`G2`, `CAP_RELOC`) | `0x01` | ~200 s *(199.6–201.2 s measured)* | ~30,000 B | ~43 % | ~375 |
| **Unified sparse + bindiff** (`G3`, `CAP_DELTA`) | `0x03` | **~30 s** *(30.0–32.0 s measured)* | **4,480 B** *(4,160 B Page 0 + 320 B = 4 delta blocks)* | **91.6 %** | **7–14** |

Other sensors keep reporting meanwhile; the gateway serves them between blocks.

## Capability Negotiation, Wire Formats & Delta Stream (#183)

### End-to-End 3-Way Capability Intersection

Effective capabilities are `caps(host) & caps(gateway) & caps(sensor)` via an optional trailing byte on `OWS_SUB_OTA_OFFER` (host → gw: 33 B payload = 8 B MAC + 24 B offer + 1 B `caps`) and `APP_OTA_OFFER` (gw → sensor: 25 B after sub-ID):

- `OTA_CAP_RELOC` = `0x01` — ephemeral per-page 128 B word-relocation bitmap at `0x80000000 + page * 128`.
- `OTA_CAP_DELTA` = `0x02` — unified whole-image sparse-relocation + intra-page bindiff stream at `0xC0000000`.
- `OTA_CAPS_SUPPORTED` = `0x03` on current firmware (`main`), `ows-host`, and `tools/host_link.py`.
- Legacy gateways reject 33 B host offers with `0xE0`; `ows-host` (`ota.rs`) and `host_link.py` transparently fall back to 32 B V1 offers (`caps = 0`) for the entire wave. Sensors from `v0.2.4+` check `n >= 25` and ignore any trailing `caps` byte they do not understand.

### Compatibility Matrix (G0–G3)

| Generation | Versions | Behavior |
|---|---|---|
| **G0** (Plaintext) | `v0.2.4–v0.2.7` / stock `0.0.0.47` | Plaintext `0xC0..0xC3`, button press required. Stock gateway cannot speak `0x53F0`. |
| **G1** (Seclink + Page Hash) | `v0.2.8–v0.2.23`, `w2m <= v1.1.0` | Sealed `4F 10..13`, buttonless OTA, `v0.2.19+` AES-MMO resume & `OTA_DEFERRED_BATTERY`. Gateway rejects 33 B offers (`0xE0`). |
| **G2** (`CAP_RELOC`) | `v0.2.23+1..+13` (PR #185/#186) | 33 B offer, `caps = 0x01`, `0x80000000` per-page 128 B bitmaps (~200 s). |
| **G3** (`CAP_DELTA`) | `main` (`v0.2.23+14+`), `w2m` PR #134 | 33 B offer, `caps = 0x03`, `0xC0000000` sparse matrix + bindiff (~30 s). |

Any mix of `w2m` / `dongle` / `sensor` automatically downgrades to the lowest common capability without bricking. The only hard incompatibility is a **secured sensor (`K_net` provisioned)** talking to a stock/`G0` gateway or unkeyed `w2m`.

### Virtual Offset Windows (`firmware/common/ota.h`)

- **`0x00000000 .. total - 1`**: raw target slot image bytes (256 B `OWSI` header + linked code).
- **`0x80000000 + page * 128`** (`OTA_RELOC_BASE`, `page` in `1..13`): ephemeral 128 B (1,024-bit) relocation bitmap indicating which 4-byte words in `page` differ by `±0x0000E000` between Slot A and Slot B. Never stored in `.img` or flash.
- **`0xC0000000 | ((active_crc32 & 0x3FFF) << 16) | stream_off_16`** (`OTA_DELTA_BASE`, `<= 64 KB`): self-identifying linear delta stream for `pages = 1..last_page`, terminated by `0xFF`. The 14-bit CRC tag identifies the sensor's currently running slot image to the host without extra handshake packets.

### Delta Stream Binary Encoding (`OTA_CAP_DELTA`)

Each page `p = 1..N-1` starts with a 1-byte mode tag:

| Mode | Byte | Following Bytes | Sensor Behavior |
|---|---|---|---|
| `OTA_DELTA_MODE_RAW` | `0x00` | *(none)* | Skip page `p` in delta stream; downloaded later as raw `p * 4096`. |
| `OTA_DELTA_MODE_RELOC_SPARSE` | `0x01` | `16 B` L1 mask + `K B` L2 non-zero bitmap bytes (`K = popcount(L1)`) | Reconstruct page `p` from `active_flash + p * 4096` with `±0xE000` relocation. **Pass-0 verifies AES-MMO page hash in RAM before erasing flash**; mismatch falls back to raw RF. |
| `OTA_DELTA_MODE_PATCH` | `0x02` | `16 B` L1 + `K B` L2 + sequence of self-delimiting ops until `valid_len` output bytes emitted | Decode pre-unrelocated bytes from ops into 128 B aligned RAM buffer (`d->words`), re-apply `±0xE000` word relocation, flush 128 B chunks to flash (32 writes/page ≪ CC1310 83-writes/row cap). |
| `OTA_DELTA_MODE_END` | `0xFF` | *(none)* | Terminate delta stream; request `slot_hash_next_needed(slot_flash, total, 1)` for any remaining raw pages. |

Patch opcodes (`MODE_PATCH`):
- `0x00..0x7F`: **`LITERAL`** — copy `op + 1` (`1..128`) literal bytes from stream.
- `0x80..0xFF`: **`COPY_ACTIVE`** — followed by `src_off_le16`; copy `(op & 0x7F) + 4` (`4..131`) bytes from `active_flash[src_off]`. Source range is strictly restricted to **`[0x100 .. active_end)`** because `[0x00 .. 0xFF)` holds `slot_header_t` words (`confirmed`, `attempts[]`) mutated in-place on live flash after boot.

Host & sensor safety invariants:
- **RAM budget**: 128 B write-chunk buffer (`d->words`, reused across `ota_try_reloc_page` and `ota_write_delta`), 128 B `ota_reloc_bmap`, 16 B L1 mask (net peak RAM +32 B vs `CAP_RELOC`).
- **Stateless resume**: On power loss / battery defer mid-delta, sensor resets to `ota_delta_offset(crc14)` and streams from offset 0 with `d->skip = slot_hash_page_matches(slot_flash, d->page)`, skipping already-written pages without touching flash.
- **Base-catalog deduplication (#189)**: Host keys `base_slots` by `(active_slot, crc14)` and compares only **`[0x100..]`** payloads (ignoring header `version` differences). Truly distinct payloads sharing a `crc14` mark the entry `Ambiguous` and degrade safely to `MODE_RELOC_SPARSE`.
- **Monotonic progress**: `CAP_RELOC` credits only completed pages `< p` while probing the 128 B bitmap. `CAP_DELTA` caps intermediate progress at `first_raw_page * 4096` (or `4096` for pure sparse mode), and `wyzesense2mqtt-rs` snaps `done = total` (100%) on `OTA_DONE_OK`.

## Build-Stable Dual-Slot Layout (#177, #181, #183, #184)

To keep page-by-page binary diffs tiny across releases without adding extra 4 KB pages, production dual-slot sensors use a **4-zone linker layout** (`firmware/chips/cc1310f128/cc1310f128_slot_sections.ld`, `SLOT_ZONE_ALIGN = 4096`; LaunchPad uses `4` to keep 56 KB headroom):

- **Zone 0 (Page 0, `0x000..0xFFF`)**: `.ows_header`, `.resetVecs`, `.ows_info`, fixed-offset cross-zone jump veneers (`.text.page0.veneers`, **96 × 4 B = 384 B** Thumb-2 `b.w` trampolines in `firmware/soc/cc13x0/slot_veneers.S` via `-Wl,--wrap=` from `cc1310f128_slot_wraps.rsp`), startup/main, and Page-0 hot modules (`radio.c`, `sensor_cmd.c`). Page 0 transfers on every OTA anyway, so veneer target updates cost zero extra pages.
- **Zone 1 (Pages 1–8)**: Cold (`libti_sdk.a`, `phy_settings.c`, `libgcc`, `libc_nano`) + Warm (`aes_cc13x0`, `boot_hal`, HAL, `seclink`, `board.c`, `slot_hash`) + `.ARM.exidx` + `.data` Flash LMA (pinned ahead of Hot firewalls so Hot edits never shift invariant SDK/PHY `.data` initializers).
- **Zone 2 (Pages 9–10, Hot-Mid)**: `climate`, `sensor_seclink`, `sensor_nv`, `sensor_ota`, `sensor_inputs`, `sensor_cfg` (high-churn `sensor_app_on_ows_cmd` last).
- **Zone 3 (Pages 11–12, Hot-Core)**: `sensor_pir`, anchored small helpers of `sensor_app.c` & `sensor.c`, `.rodata*`, high-churn state machines last, and wildcards at zone tail so new functions append without shifting earlier code.
- **`.bss` & struct anchoring**: Existing `.bss` symbols are ordered explicitly in the linker script so new globals append at `__bss_end__`. `tools/slot_layout_check.py` enforces three CI invariants (`reference/tests/test_slot_layout.py`): `check-elf` (zero un-veneered cross-zone relocations), `check-pair` (13-page cap, 100% of Pages 1+ diffs are 4 B-aligned `±0xE000` words), and `check-structs` (field offsets in `slot_struct_offsets.json` never shift; new fields append at end). `tools/ota_diff_report.py` reports release-to-release changed-page counts in CI.

## Protocol Evolution Milestones

| Milestone | Tag / PR | Date | What Changed |
|---|---|---|---|
| Dual-slot boot selector + `C0..C3` OTA | `v0.2.3–v0.2.4` | 2026-10 | Read-only Page-0 selector, `OWSI` header, `confirmed` + `attempts[3]`, plaintext `C0..C3` (button required). |
| `4F 10..13` + sealed buttonless OTA | `#28` / `v0.2.8` | 2026-11 | Moved under `APP_OURS (0x4F)` inside `SL_FRAME`; dropped button gate on secured links; `OTA_BLOCK = 80 B`. |
| Multi-target staging & buttonless catalog | `#100` / `v0.2.15` | 2026-12-01 | Up to 8 explicit MACs (`GW_MAX_OTA_TARGETS = 8`) or `"********"` wildcard; 8 B MAC in `0x25`; OTA catalog builder. |
| Resumable per-page AES-MMO + battery defer | `#134` / `#136` / `v0.2.19` | 2026-12-06 | `0x50..0xD3` page hash table (`'P','H'`), `OTA_DEFERRED_BATTERY = 5` + `detail_be16` mV, `+150 mV` hysteresis. |
| 1800 mV default floor (1700 mV test) | `#168` | 2026-12-12 | `OTA_MIN_MV` lowered `2500 → 2000 → 1800 mV` (`1700 mV` configurable via TLV); standardized 100 ms LED blinks. |
| Authenticated `OWS_CMD_ROLLBACK` (`0x09`) | `#180` | 2026-12-15 | Remote safe rollback by invalidating active slot header magic after `0xC7` ACK. |
| Build-stable 4-zone layout + veneers | `#181` / `#184` | 2026-12-15–17 | Page-0 96-slot `B.W` veneers, 4 KB zone firewalls, `.data`/`.bss` anchoring, `slot_layout_check.py`, `ota_diff_report.py`. |
| Ephemeral per-page `CAP_RELOC` (`0x01`) | `#185` | 2026-12-18 | 33 B offer `caps`, `0x80000000` 128 B bitmaps, ~320 s → ~200 s (~43 % saved), `0xE0` V1 fallback. |
| Two-stage sensor WDT + outage storm fix | `#186` | 2026-12-18 | 120 s NMI-then-reset WDT, `disarm_halt_in_boot()`, `SL_HELLO` 30 min backoff cap, monotonic reloc progress. |
| Unified `CAP_DELTA` (`0x02`) sparse + bindiff | `#187` | 2026-12-18 | `0xC0000000` sparse matrix + `COPY_ACTIVE`/`LITERAL` stream, ~200 s → **~30 s (91.6 % saved)**. |
| `host_link.py` parity + HIL matrix | `#188` | 2026-12-19 | Full `CAP_DELTA` in `host_link.py`; `ota_delta_matrix` & `sealed_ota_delta` added to bench suites. |
| Base-slot `[0x100..]` dedup | `#189` | 2026-12-19 | Ignore header-only `version` diffs during `crc14` collision check so identical payloads keep `MODE_PATCH`. |

## Bugs, Pitfalls & Fixes

| Symptom | Root Cause | Fix | Ref |
|---|---|---|---|
| Sensor permanently dead after WDT or brownout reset with JTAG/noise | `AON_SYSCTL:RESETCTL.BOOT_DET` latched `0b01`/`0b11` caused CC1310 ROM **Halt-In-Boot** | `disarm_halt_in_boot()` transitions `0b01/0b11 → 0b10` with `SysCtrlAonSync()` on WDT start & feed | `#186` |
| WDT NMI loops inside `boot_choose()` | Short reload (e.g. `150 ms` `wdt test`) expired again during dual-slot CRC-32 (~150 ms) | `wdt_nmi_isr()` widens reload to `7.5 s` (`SBL_WDT_RELOAD`) before `VECTRESET` | `#186` |
| Exception priority stuck after NMI reset | Calling normal `VECTRESET` jump from NMI (`IPSR = 2`) left `SHCSR.NMIACT` active | `chip_reset_internal(true)` synthesizes 8-word `EXC_RETURN (0xFFFFFFF9)` frame to return to Thread Mode | `#186` |
| Brownout boot-loop draining weak cell | Repeated reset → LED blink → TX attempts below operating floor | Suppress boot LED/TX on brownout; mount NV read-only when `idle_mv < OTA_MIN_MV` | `#160` |
| Dead RF after `rf == NULL` or mid-packet `CMD_ABORT` wedge | `RF_open` failure left radio handle NULL with no recovery; `CMD_ABORT` wedged RX | Bounded `awaiting_frame` RX, `radio_ensure_open()` reopen cooldown, reopen on `rf_error` | `#104`, `#160`, `#175` |
| Large secured frame truncated / dropped | `sensor_t.out` too small for sealed `SL_FRAME` payloads | Enlarged `sensor_t.out` to `9 + APP_MAX_PAYLOAD` | `#156` |
| Unkeyed-outage battery storm | Repeated `SL_HELLO` retries with no gateway key drained sensor | Cap `SL_HELLO` backoff at 30 min, clear on check-in, suppress `SL_RESYNC` when `!have_net_key`, expedite cooled-down alarms | `#170`, `#175`, `#186` |
| OTA progress bar jumping backwards on `CAP_RELOC` miss | Host credited `page * 4096 + 128` before knowing if relocation matched | Credit only completed pages prior to `page` until the next request advances | `#186` |
| `COPY_ACTIVE` mismatch on live flash | Live `slot_header_t` words (`confirmed`, `attempts[]`) mutate in `[0..0x100)` after boot | Restrict `COPY_ACTIVE` sources strictly to `[0x100 .. active_end)` | `#187` |
| Sub-optimal `COPY_ACTIVE` matches on repetitive runs | Hash-chain inserted forward so short tail matches sat at bucket head | Insert `ActiveIndex` chains in reverse so earliest maximal-runway positions sit at head | `#188` |
| Version-only bump degraded `CAP_DELTA` to pure sparse | `add_base_slot` compared full image incl. 256 B header instead of `[0x100..]` | Compare `existing[0x100..] != img[0x100..]` for `crc14` collision detection | `#189` |
| CC1310 flash row write exhaustion / long ROM lock | Writing small RF chunks directly to flash exceeded 83 writes/row limit | Buffer into 128 B aligned RAM chunks (`d->words`), 32 writes/page, feed WDT per page | `#187` |
| LaunchPad UART drops first char after Standby | RX wake edge swallowed first command byte | `RawSerial.cmd()` in `bench_test.py` sends `\r\n` + 15 ms pause before command | `#188` |
| Dongle SBL auto-baud miss after backup reset | First `0x55 0x55` missed immediately after USB reset | 1.5 s settle in `w2m` (`#122`) + retry loop in rollout scripts | `#122` |

## Automated & Live-RF Test Catalog

- **Native C (`firmware/tests/`)**: `test_boot.c`, `test_nvstore.c` (7 tests incl. power cuts & large compaction), `test_roam.c` (10 tests), `test_sensor.c` (13 tests incl. `test_sl_backoff_cap_and_event_expedite`), `test_gateway.c`, `test_apps.c` (40+ tests incl. `test_ota_update`, `test_ota_lossy`, `test_ota_reset_midway`, `test_ota_bad_crc`, `test_ota_battery`, `test_ota_resumable`, `test_ota_cross_slot_reloc`, `test_ota_unified_delta`, `test_ota_multi_sensor_and_wildcard`, `test_ows_sensor_rollback`, `test_brownout_boot_suppression`, `test_battery_reliability`, `test_unkeyed_outage_and_watchdog`).
- **libFuzzer (`firmware/tests/fuzz/`)**: `fuzz_host_proto.c`, `fuzz_parsers.c`, `fuzz_gateway.c`, `fuzz_sensor.c` (CI job `fuzz` + scheduled `fuzz-corpus.yml`).
- **Rust host (`crates/ows-host/tests/`)**: `dongle.rs` (14), `golden.rs` (5), `uniflash.rs` (8), `ota.rs` (9 incl. `reloc_bitmaps_and_virtual_offsets_stream_monotonically`, `legacy_v1_gateway_refusing_33b_offer_retries_transparently_as_32b`, `unified_delta_stream_reconstructs_both_directions_with_and_without_base_catalog`).
- **Python host & layout (`reference/tests/`)**: `test_host.py`, `test_host_roam.py`, `test_host_e2e.py` (`test_wyzesense2mqtt_pairs_and_hears_our_sensor_over_ip`, `test_resumable_ota_with_w2m_cooldown_retry`), `test_slot_layout.py` (4), `test_ota_diff_report.py` (2), `test_ota_catalog.py`, `test_ows_flash_ota.py`, `test_release_bundle.py`.
- **Hardware / Live-RF (`reference/tests/test_hw_*.py`)**: `test_hw_boot.py`, `test_hw_ccfg.py`, `test_hw_contact_{battery,gateway,ota,v1}.py`, `test_hw_gateway.py`, `test_hw_inputs.py`, `test_hw_ota.py`, `test_hw_secure.py`, `test_hw_sensor.py`, `test_hw_tx.py`.
- **Bench HIL Suites (`tools/`)** *(orchestrated by `.test-instance/run_lab_suite.py [--with-ota] [--with-secure] [--with-roaming]`)*:
  - `bench_test.py`: `idle_a2`, `unknown_mac`, `ping`, `multi_drain`, `cap_cancel`, `reboot`, `legacy_info`, `cfg_tlv`, plus OTA cases `ota_mid_cmd`, `ota_resumable`, and **`ota_delta_matrix`** (6 sub-cases: refusal guards, corrupt `CAP_RELOC` Pass-0 recovery, `CAP_DELTA` unknown-base sparse matrix, known-base `MODE_PATCH` with intra-page shift/+160 B growth/header immunity/dirty opposite slot, bad-CRC guard + mixed `MODE_RAW`/corrupt `MODE_PATCH` self-healing + `-160 B` shrink, mid-delta 1700/1900 mV battery hysteresis + hard reboot + stateless `d->skip` resume).
  - `bench_secure_test.py`: `pair_secure`, `sealed_events`, `sealed_downlink`, `sealed_cfg_tlv`, `sensor_restart`, `gw_restart_repush`, `wrong_key_reject`, `checkin_backoff_clear`, `unkeyed_outage_and_wdt`, plus `sealed_ota` and **`sealed_ota_delta`** (encrypted `CAP_DELTA` + mid-OTA `PING` + authenticated `OWS_CMD_ROLLBACK` + 2nd rollback refusal).
- **CI (`.github/workflows/ci.yml`)**: `lint`, `build-and-test`, `rust`, `release`, `ota-catalog`, `fuzz` (plus `fuzz-corpus.yml` & `ota-catalog.yml`).

## Safety rules

- Nothing over the air writes page 0 (boot selector), 30 (NV) or 31 (CCFG and the sensor's MAC).
- No erase or write when the battery is weak under load (the zero-MAC failure mode is a flash write at low battery).
- The new image runs only after its CRC32 checks out; it stays on probation until it confirms itself.
- Off unless the host enables it; tested on test PANs only.

## Steps

1. Done: the boot selector, two-slot link scripts, the app's attempt / confirm; `test_boot` (native) and
   `test_hw_boot.py` (LaunchPad).
2. Done: the protocol in `common/` (sensor.c, gateway.c), the app's policy (sensor_app.c), the host board's slots;
   tests as above.
3. Done on the LaunchPad: `HostLink.ota_update()` (`tools/host_link.py`) serves the two builds; `test_hw_ota.py`
   (transmits, test PAN): the sensor in slot A pairs by its button with our gateway on the spare dongle, takes
   version N+1 (36,304 bytes, the slot-B build) in **194 s from the button press** (~0.5 s per 96-byte block),
   restarts into slot B, reports, confirms itself, and stays on B across a reset.
4. Done on a Wyze board: the v1 contact 777B42DF (`test_hw_contact_ota.py`, 2026-10-24): 37 KB in 196 s, slot B,
   confirmed; `chip_reset` through the selector works there too. Left: the charge of an update, on a battery.

The restart after an update: a software **system** reset on the LaunchPad (its debugger attached since power-up) left
the ROM boot code waiting in WFI every other time (FACTS.md §5), so `chip_reset` restarts the way a debugger's reset
does: interrupts off and cleared, VTOR 0, the selector's stack pointer and reset vector. The app's start-up already
copes with what survives that (board.c: RF core, HF crystal; uart.c: the UART).
