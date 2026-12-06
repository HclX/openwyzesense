# Wyze Sense Leak Sensor (`wyze_leak` / `sensor-leak-v2`)

Hardware and protocol verified from stock dump `leak_v2_77C685AE_2026-11-07` (`0.0.0.06 V2.0 Sensor WS3U`).

## Hardware

- **MCU**: TI CC1310F128, 5×5 mm RHB package (`FCFG1 USER_ID = 0x20018000`, `ICEPICK = 0x2B9BE02F`), DC/DC enabled, LF RCOSC (no 32 kHz crystal), CR2450 coin cell.
- **Factory MAC & key**: 8-byte ASCII MAC at **Flash Page 29 (`0x1D000–0x1D007`)** (16-byte XXTEA key at `0x1D010–0x1D01F`). CCFG `0x1FFCC–0x1FFD3` is erased. OWS dual-slot images occupy Pages 0–28 (`0x00000–0x1CFFF`) and NV uses Page 30 (`0x1E000–0x1EFFF`), so Page 29 is preserved automatically.
- **ROM SBL**: Enabled out of factory (`BL_CONFIG = 0xC5FE01C5`) — hold **DIO1 (UART RX) LOW** across reset to enter the TI CC1310 ROM Serial Bootloader over UART (DIO0 TX / DIO1 RX) without needing a JTAG probe.

### Battery-Bay Test Pads

![Wyze Sense Leak Sensor V2 battery-bay test pads](pads.png)

Remove the CR2450 battery to access the 6 circular test pads inside the battery compartment (`VCC`, `GND`, `TX`/`DIO0`, and `RX`/`DIO1` SBL backdoor).

### Pinout

| DIO | Function | Polarity / Pull | Notes |
| --- | --- | --- | --- |
| DIO0 | UART0 TX | — | Console & ROM SBL |
| DIO1 | UART0 RX | Active-low SBL | Console & ROM SBL backdoor (`0xC5FE01C5`) |
| DIO2 | Pairing button | Active-low, no internal pull | Short press: OTA check-in; 3 s hold: pair |
| DIO7 | Front-end enable | Push-pull output, active-high (`PIN_DRVSTR_MAX`) | Powers the external leak-detection comparator/front-end |
| DIO8 | Main leak detect | Active-low (`wet = !DIO8`), no internal pull | 250 ms debounce |
| DIO10 | LED | Push-pull output, active-high | Status / event blink |
| DIO11 | External probe leak | Active-low (`probe_wet = !DIO11`), no internal pull | Input buffer & IRQ disabled whenever `DIO13` says unplugged |
| DIO13 | External probe detect | Active-low (`probe_available = !DIO13`), no internal pull | 250 ms debounce |
| DIO14 | Factory test `W` pad | Input, pull-up | Unused by OWS |

## Protocol (`sensor_type = 0x03`, `fw_version = 0x06`)

- **Leak event (`0xEA` / `APP_ALARM2`, subtype `0x12`)**: 20-byte plaintext (`[EA][MAC(8)][03][09][temp][bat][low_bat][12][wet][probe_wet][probe_avail][counter_be16]`), zero-padded to 32-byte AES-128-ECB. Forwarded by the gateway as `HOST_ALARM2 (0x5355)`.
- **Heartbeat (`0xA1` / `APP_STATUS`)**: Every 120 min, byte 14 carries `probe_available` (`0` or `1`), followed by 1 poll (`0xB0` time sync).
- **Join (`0xA3`..`0xA6`)**: Immediately reports initial `0xEA` followed by `0xA1`.

## Power Optimizations & Bench Testing

Compared to stock `0.0.0.06`:
1. **No low-battery LED death spiral**: Stock flashes the LED 3×100 ms every 10 s forever once loaded battery drops below 2.50 V (~105 µA average drain). OWS reports `low_battery = 1` without periodic LED flashing and clears the flag when a fresh cell is installed.
2. **No 20 s periodic software clock**: OWS sleeps in CC1310 Standby (~0.7 µA) until a GPIO edge or the 120 min heartbeat.
3. **`DIO11` floating-pin protection**: When no external probe is plugged in (`DIO13` high), OWS disables `DIO11`'s CMOS input buffer (`PIN_INPUT_DIS | PIN_IRQ_DIS`) to eliminate floating-input shoot-through current.
4. **Lower default TX power (`+12 dBm`, `0xB818`)**: Matches stock `climate_v2` (~17 mA vs ~24.5 mA at `+14 dBm`), cutting CR2450 IR drop during RF bursts. Runtime adjustable via `txpower <10|12|14|default>` (persisted in `NV_CFG`).
5. **Unpaired front-end shutdown**: `DIO7` is driven LOW when unpaired and the console is asleep.
6. **Optional pulsed `DIO7` duty-cycling**: Default is `pulse 0` (continuous `DIO7` when joined, instant IRQ wakeup). For A/B bench current measurement of the external front-end, run `pulse 5000` (500–60000 ms, persisted in `NV_CFG`) followed by `sleep`: `DIO7` is powered HIGH for 10 ms every period to sample `DIO8/11/13` (~0.2% duty cycle at 5 s).

## Flashing (Preserve Page 29 MAC!)

Always back up all 128 KB (`0x00000–0x1FFFF`) before flashing. When flashing slot images via UART SBL or cJTAG:
- Write `boot-wyze_leak.bin` to `0x00000` (Page 0)
- Write `sensor-leak-v2-slot-a.img` to `0x01000` (Pages 1–14)
- **Do NOT erase Page 29 (`0x1D000`)** — it holds the unit's factory MAC and stock XXTEA key.
- Leaving Page 31 (`0x1F000`, stock CCFG) untouched is safe (`BL_CONFIG = 0xC5FE01C5`, DC/DC ON, LF RCOSC). Writing `wyze_leak/ccfg.c` additionally clears `CCFG_FORCE_VDDR_HH` to `0` (standard 1.67 V VDDR).
