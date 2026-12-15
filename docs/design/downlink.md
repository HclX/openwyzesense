# Generic Sensor Downlink & Frame-Pending Wakeup

This document specifies how an OpenWyzeSense gateway delivers arbitrary downlink packets (OTA offers, info requests, and extensible host-to-sensor commands) to sleepy sensors with **zero extra battery cost when idle**, while preserving full forward and backward compatibility with stock dongles and older sensor firmware.

## 1. Motivation

Stock Wyze sensors only send an IEEE 802.15.4 `DATA_REQ` poll after an `A1` (`APP_STATUS`) heartbeat (every 2–4 hours) or a manual button check-in. Normal event uplinks (`A2` contact/motion, `E8` climate, `EA` leak/keypad, `AB` PIR summary, `C4` info, `C5` debug) receive a 5-byte `MAC_ACK` and immediately return to deep sleep.

Waiting up to 4 hours for every OTA offer, version query, or remote command makes interactive operations sluggish—yet unconditionally polling after every `A2` would roughly double RF energy on active doors and motion sensors and diverge from stock dongle expectations.

## 2. Transport Layer: IEEE 802.15.4 Frame Pending (`FP`) Wakeup

Every uplink `MAC_DATA` frame from a sensor already waits for a `MAC_ACK`. IEEE 802.15.4 reserves bit 4 of the Frame Control Field (`Frame Pending`, `0x12` vs `0x02`) specifically to tell a sleepy end device whether the coordinator has data waiting.

### 2.1 Gateway Behavior (`firmware/common/gateway.c`)

1. **Unified Downlink Predicate (`gw_has_downlink`)**: Returns `true` for a joined sensor `src` when any of the following is ready:
   - `next_pending(gw, src) != NULL` — any entry in `gw->pending[]` (`PEND_DOWNLINK`, keypad replies, etc.).
   - `ota_can_offer_now(gw, src)` — an OTA wave is staged for `src`, `src` is not already in an active block transfer, and the gateway's single block buffer is free.
   - `has_info_req(gw, src)` — `OWS_SUB_REQ_SENSOR_INFO (0x25)` is pending for `src` (with `GW_FLAG_ANNOUNCE` enabled).
2. **Uplink `MAC_ACK` Signaling**: When replying to an uplink `MAC_DATA` from a sensor we own, the gateway sets `pending = gw_has_downlink(gw, src)`. When nothing is queued (99.99% of uplinks), `FP = 0` (`0x02`) — identical to stock.
3. **Multi-Frame Drain (`send_data_fp`)**: When replying to a `DATA_REQ` with a downlink `MAC_DATA` (`PEND_DOWNLINK`, `PEND_KEYPAD_REPLY`, or `B0`), the gateway pops the sent entry first and sets `FP = 1` on the outgoing `MAC_DATA` header if `gw_has_downlink(gw, dst)` is still `true`.
4. **Sleepy-Sensor Queue Persistence, Priority & Fair Headroom**: `PEND_DOWNLINK` entries use a 6-hour TTL (`GW_DOWNLINK_MS`), exceeding the 4-hour `HEARTBEAT_V1_MS` interval, and support multiple FIFO commands per sensor in `gw->pending[16]`. `PEND_DOWNLINK` occupancy is capped at `GW_MAX_PENDING - 4` (12 slots) so sleepy-sensor commands can never starve pairing handshakes or keypad replies (which keep the 30 s `GW_PENDING_MS` TTL). In `next_pending()`, protocol replies (`SL_SESSION`, `SL_RESYNC`, pairing, keypad) always take priority over queued `PEND_DOWNLINK` commands so a secured sensor waking up without a session completes `SL_SESSION` before receiving sealed downlinks.
5. **OTA Concurrency Precedence**: While a sensor is actively fetching OTA blocks (`gw->ota.active_src == src && gw->ota.started`), `ota_poll()` takes precedence over `PEND_DOWNLINK` and `gw_has_downlink()` suppresses `FP=1` for `src`, so commands queued mid-OTA stay safely in `gw->pending[]` until the transfer finishes.
6. **v2 Sensor `0x25` Support**: An explicit `info_req_bits` request permits `B0_REQ_INFO` delivery even for `SENSOR_CONTACT_V2` / `SENSOR_MOTION_V2` (which otherwise omit periodic `B0` time-sync per `FACTS.md §3`).

### 2.2 Sensor Behavior (`firmware/common/sensor.c`)

1. **Zero-Cost Idle Path**: On `MAC_ACK(FP=0)` for non-`A1` uplinks, the sensor behaves identically to stock and returns to sleep immediately.
2. **Immediate Poll on `FP=1`**: On `MAC_ACK(FP=1)` for any joined non-OTA uplink (`A2`, `AB`, `E8`, `EA`, `C4`, `C5`, `C7`) once the sensor's outbound report queue (`s->n_queued`) is drained, the sensor schedules a single `ACT_POLL` (`DATA_REQ`) after `OTA_POLL_MS` (60 ms). Queued real-time events always finish transmitting first.
3. **One-at-a-Time Execution & Draining**:
   - Commands that emit an application reply (`APP_OWS_CMD_ACK 0xC7`) naturally discover the next queued downlink via the `MAC_ACK(FP=1)` returned for `0xC7`.
   - Downlinks without a `0xC7` reply (e.g. `B0` or stock replies) drain the next queued frame via `MAC_DATA(FP=1)` in `sensor_rx()`.
   - Because each downlink is handled immediately before pulling the next, sensor RAM overhead stays minimal (~32 bytes on CC1310's 20 KB SRAM).

## 3. Application Layer: Generic Downlink Command Envelope (`0xC6` / `0xC7`)

To avoid burning `B0` feature bits or adding gateway state machines for every new feature, OpenWyzeSense defines an extensible command/response pair inside the existing AES-128-ECB application channel (and sealed inside `SL_FRAME` when `#28` link-layer security is active; secured sensors reject unsealed `0xC6` frames).

### 3.1 Over-the-Air Frames (`firmware/common/wyze_app.h`)

**Downlink `APP_OWS_CMD = 0xC6`** (plaintext `5 + len <= 32` B, 1–2 AES blocks):

| Byte(s) | Field | Description |
|---|---|---|
| `0` | `0xC6` | `APP_OWS_CMD` |
| `1` | `seq` | Host-chosen sequence number (correlation & retry dedup) |
| `2` | `op` | Opcode (`OWS_CMD_*`) |
| `3` | `flags` | Bit 0: `OWS_CMD_FLAG_NO_ACK` (suppress `0xC7`) |
| `4` | `len` | Payload length (`0..27`) |
| `5..5+len` | `data` | Opcode-specific arguments |

**Uplink `APP_OWS_CMD_ACK = 0xC7`** (plaintext `13 + len <= 32` B, 1–2 AES blocks):

| Byte(s) | Field | Description |
|---|---|---|
| `0` | `0xC7` | `APP_OWS_CMD_ACK` |
| `1..8` | `mac[8]` | 8-byte ASCII sensor MAC |
| `9` | `seq` | Echoed from `0xC6` |
| `10` | `op` | Echoed from `0xC6` |
| `11` | `status` | `0=OK`, `1=UNSUPPORTED`, `2=BAD_ARG`, `3=REFUSED` |
| `12` | `len` | Result payload length (`0..19`) |
| `13..13+len` | `data` | Opcode-specific result bytes |

### 3.2 Host ↔ Gateway Subcommands (`firmware/common/host_proto.h`)

Both fit comfortably under the CH554 USB-HID 56-byte payload ceiling:

- **`OWS_SUB_SENSOR_CMD = 0x28`** (Host → GW, `12 + len <= 39` B sub-payload, `<= 40` B total):
  - Request: `[0x28, mac[8], seq, op, flags, len, data[0..len]]`
  - Reply (`0x53F1`): `[0x28, status]` (`0x00` queued/cancelled, `0x03` refused: unknown MAC, invalid length, or pending queue full)
  - `op = 0x00` (`OWS_CMD_CANCEL`) purges all queued `PEND_DOWNLINK` commands for `mac`.
  - Re-sending the same `(mac, seq)` replaces the existing queued entry idempotently.
- **`OWS_SUB_SENSOR_CMD_RSP = 0x29`** (GW → Host async, `21 + len <= 40` B sub-payload, `<= 41` B total):
  - Notification (`0x53F1`): `[0x29, time_be64(8), mac[8], seq, op, status, len, data[0..len], rssi(1)]`

### 3.3 Built-In Opcodes

| `op` | Name | Request `data` | Result & Behavior |
|---|---|---|---|
| `0x00` | `OWS_CMD_CANCEL` | — | Gateway-only: drops queued downlinks for `mac` |
| `0x01` | `OWS_CMD_PING` | arbitrary (`0..27` B) | Echoes `data[0..min(len,19)]` in `0xC7 (OK)` |
| `0x02` | `OWS_CMD_REQ_INFO` | empty | Replies `0xC7 (OK)` and schedules immediate `APP_OWS_INFO (0xC4)` |
| `0x03` | `OWS_CMD_IDENTIFY` | optional `seconds` (`1..30`, default 5) | Blinks sensor LED at 2 Hz; replies `0xC7 (OK)` |
| `0x04` | `OWS_CMD_REBOOT` | empty | Replies `0xC7 (OK)` first, then calls `chip_reset()` once `0xC7` receives its MAC ACK |
| `0x05` | `OWS_CMD_CFG_GET` | 1-byte param IDs | Reads runtime config parameters; returns compact 1-byte header big-endian TLV entries |
| `0x06` | `OWS_CMD_CFG_SET` | compact BE TLV entries | Applies and persists runtime config (`NV_CFG` `0x21`); echoes effective clamped values in `0xC7` |
| `0x07` | `OWS_CMD_CFG_LIST` | optional `start_id` | Lists up to 19 supported config parameter TLV headers |
| `0x08` | `OWS_CMD_SET_NETWORK` | `pan_be16`, `coord_be16`, `short_be16` (6 B) | Replies `0xC7 (OK)`, then switches network in RAM after ACK with probation & automatic rollback on failure (`net_mig_begin`/`commit`/`rollback`) |
| `0x09` | `OWS_CMD_ROLLBACK` | empty | Requires sealed link when secured, `bat_mv >= eff_ota_min_mv`, and valid bootable inactive slot (`boot_slot_ok`); replies `0xC7 (OK)` with `[target_slot, target_version_be32]` (5 B), then clears running slot header magic (`boot_rollback()`) and calls `chip_reset()` after ACK |

### 3.4 Reliability & Safety Guarantees

- **Retry Deduplication**: The sensor caches its last executed `(seq, op)` and result; wireless retries of the same `0xC6` resend the cached `0xC7` without re-running side effects (e.g. a retried `REBOOT` cannot reboot twice).
- **Safe Disruptive Actions**: Commands that set `*after_ack = true` (`OWS_CMD_REBOOT`, `OWS_CMD_SET_NETWORK`, `OWS_CMD_ROLLBACK`) wait until `0xC7` is ACKed by the gateway (or exhausts MAC retries) before executing, matching OTA's `APP_OTA_DONE` reset pattern.
- **No Breaking Changes**:
  - Existing `0x25` (`B0_REQ_INFO`), `0x24` (`APP_OWS_INFO`), and `4F 10`–`4F 13` OTA are untouched.
  - Older or stock sensors ignore `FP=1` on `A2` ACKs and ignore unknown `0xC6` frames (`default: return false`).
  - Older or stock gateways always send `FP=0` on `A2` ACKs; new sensors behave identically to before.
  - Gateways advertise `A6_OURS_CMD (1 << 3)` in `A6` / `B0` when `GW_FLAG_ANNOUNCE` is enabled.
  - Subcommand IDs `0x28` / `0x29` do not collide with `#28` link-layer security (`0x07` / `0x21`).
