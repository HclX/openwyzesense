# Wyze Sense Climate Sensor (`wyze_climate` / `sensor-climate-v2`)

Hardware and protocol verified from stock dump `climate_77c68193` (`0.0.0.15 V1.7 Sensor TH3U`).

## Hardware

- **MCU**: TI CC1310F128, 5×5 mm RHB package (`FCFG1 USER_ID = 0x20018000`, `ICEPICK = 0x2B9BE02F`), DC/DC enabled, standard 1.67 V VDDR (`VDDR_HH` off), LF RCOSC (no 32 kHz crystal), CR2450 coin cell.
- **Temperature & humidity sensor**: **Sensirion SHTC3** on I2C0 (`0x70`), power-gated via `DIO11` (driven LOW between samples for 0 µA sensor standby current).
- **Factory MAC & key**: 8-byte ASCII MAC at **Flash Page 29 (`0x1D000–0x1D007`)** (16-byte XXTEA key at `0x1D010–0x1D01F`). CCFG `0x1FFCC–0x1FFD3` is erased. OWS dual-slot images occupy Pages 0–28 (`0x00000–0x1CFFF`) and NV uses Page 30 (`0x1E000–0x1EFFF`), so Page 29 is preserved automatically.
- **ROM SBL**: Enabled out of factory (`BL_CONFIG = 0xC5FE01C5`) — hold **DIO1 (UART RX) LOW** across reset to enter the TI CC1310 ROM Serial Bootloader over UART (DIO0 TX / DIO1 RX).

### Pinout

| DIO | Function | Polarity / Pull | Notes |
| --- | --- | --- | --- |
| DIO0 | UART0 TX | — | Console & ROM SBL |
| DIO1 | UART0 RX | Active-low SBL | Console & ROM SBL backdoor (`0xC5FE01C5`) |
| DIO6 | Factory test `W` pad | Input, pull-up | Unused by OWS |
| DIO8 | LED | Push-pull output, active-high | Status / pairing blink |
| DIO9 | I2C0 SDA | Open-drain, parked Hi-Z when idle | SHTC3 SDA (`0x70`) |
| DIO10 | I2C0 SCL | Open-drain, parked Hi-Z when idle | SHTC3 SCL (`0x70`) |
| DIO11 | SHTC3 power enable | Push-pull output, active-high (`PIN_DRVSTR_MAX`) | Powered only during ~17 ms measurement window |
| DIO12 | Pairing button | Active-low, internal pull-up | Short press: OTA check-in; 3 s hold: pair |

## Protocol (`sensor_type = 0x07`, `fw_version = 0x0F`, `a3_extra = 66 00 00`)

- **Climate report (`0xE8` / `APP_CLIMATE`)**: Sampled every 27 s; sends `0xE8` whenever temperature moves ≥ 0.5 °C or humidity moves ≥ 3 % from the last transmitted `0xE8`.
- **Heartbeat (`0xA1` / `APP_STATUS`)**: Every 120 min, followed by 1 poll (`0xB0` time sync).
- **Join (`0xA3`..`0xA6`)**: Immediately sends `0xA1` followed by `0xE8` carrying the boot SHTC3 reading.

## Improvements Over Stock `0.0.0.15`

1. **No low-battery LED death spiral or 30-min heartbeat storm**: Stock blinks 2×100 ms every 10 s (~70 µA) and quadruples `0xA1` heartbeats once loaded voltage drops below 2.625 V (3×), latched forever. OWS reports `low_battery = 1` cleanly without LED drain and clears it on a fresh cell.
2. **Standby during conversion & shorter power-up**: Stock waits 100 ms after raising `DIO11` and uses I2C clock-stretching (`0x5C24`). OWS waits 2 ms (SHTC3 `t_PU` max is 240 µs), triggers non-clock-stretching measurement (`0x58E0`), sleeps in CC1310 Standby during the 15 ms conversion, reads 6 bytes, and cuts `DIO11` + parks `DIO9/DIO10` Hi-Z immediately.
3. **Full SHTC3 CRC-8 validation**: Both temperature and humidity CRC-8 bytes (polynomial `0x31`, init `0xFF`) are verified before accepting a reading.
4. **Runtime console diagnostics**: Run `climate` (with no arguments) on UART to trigger and print a live SHTC3 reading; `txpower <10|12|14|default>` adjusts RF TX power (default `+12 dBm`, matching stock).

## Flashing (Preserve Page 29 MAC!)

Always back up all 128 KB (`0x00000–0x1FFFF`) before flashing. When flashing slot images via UART SBL or cJTAG:
- Write `boot-wyze_climate.bin` to `0x00000` (Page 0)
- Write `sensor-climate-v2-slot-a.img` to `0x01000` (Pages 1–14)
- **Do NOT erase Page 29 (`0x1D000`)** — it holds the unit's factory MAC and stock XXTEA key.
- Page 31 (`0x1F000`, stock CCFG) already matches `wyze_climate/ccfg.c` byte-for-byte, so it does not need to be touched.
