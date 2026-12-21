# Wyze Sense Contact Sensor V2 (`wyze_contact_v2` / `DWS2U`)

Hardware and protocol analyzed from stock dump `contact_v2/77BD514D` (`0.0.0.33 V1.5 Sensor DWS2U`, battery bay silkscreen `LR03 SIZE AAA 1.5V`).

## Hardware

- **MCU**: TI CC1310F128, 5×5 mm RHB package (`FCFG1 USER_ID = 0x20018000`, `ICEPICK = 0x2B9BE02F`, `MAC_15_4 = 00124B0020E029D8`), LF RCOSC (no 32 kHz crystal), single 1.5 V AAA battery (boosted internally).
- **CCFG**: `MODE_CONF = 0xF9FFFF3A` (`DCDC_RECHARGE = 1` disabled in standby recharge, `DCDC_ACTIVE = 0` enabled in active, `VDDR_HH` ON), `MODE_CONF_1 = 0xFFC80010`.
- **Factory MAC & key**: 8-byte ASCII MAC at **Flash Page 29 (`0x1D000–0x1D007`)** (16-byte ASCII XXTEA key at `0x1D010–0x1D01F`). CCFG `0x1FFCC–0x1FFD3` is erased. OWS dual-slot images occupy Pages 0–28 (`0x00000–0x1CFFF`) and NV uses Page 30 (`0x1E000–0x1EFFF`), so Page 29 is preserved automatically.
- **ROM SBL**: Enabled out of factory (`BL_CONFIG = 0xC5FE01C5`) — hold **`R` (`DIO1`, UART0 RX) LOW** across power-on to enter the TI CC1310 ROM Serial Bootloader over UART (`T`/`DIO0` TX, `R`/`DIO1` RX).

### Battery-Bay Test Pads (No Disassembly Needed)

![Wyze Sense Contact Sensor V2 battery-bay test pads](pads.jpg)

Inside the AAA battery bay (2×4 pad grid at the positive end):
- **`VCC` (+1.5 V)**: Top positive terminal & row 1 left pad. (Internally boosted — bench-tested dumping via ESP32 GPIO current-limited supply, but prefer 1.5 V / current-limited power rather than unregulated 3.3 V.)
- **`T` (DIO0)**: Row 4 left pad (UART0 TX).
- **`R` (DIO1)**: Row 4 right pad (UART0 RX / active-low ROM SBL backdoor).
- **`GND (−)`**: Bottom AAA negative spring.
- The other 5 pads in the 2×4 grid are unlabeled (cJTAG `M`/`C` pads not yet mapped).

### Pinout (from stock `PIN_Config` tables)

| DIO | Function | Polarity / Pull | Notes |
| --- | --- | --- | --- |
| DIO0 | UART0 TX | Pull-up at init | Console & ROM SBL (`T` pad) |
| DIO1 | UART0 RX | Pull-up, active-low SBL | Console & ROM SBL backdoor (`R` pad, `0xC5FE01C5`) |
| DIO2 | LED | Push-pull output, active-high, LOW, `DRV_MAX` | — |
| DIO3 | External input #1 *(verify reed/hall vs button)* | `PULLUP` in init, `NOPULL` in app | Strong candidate for reed/hall switch |
| DIO4 | Factory test `W` pad | Input, hyst, pull-up | Flag match to `wyze_leak` `DIO14` |
| DIO12 | External input #2 *(verify button vs reed/hall)* | `IRQ_NEGEDGE`, no pull, wakeup `0x9000000C` | Strong candidate for pairing button |

## Protocol (`sensor_type = 0x0E`, `fw_version = 0x21`)

- **Join (`0xA3`)**: `[A3][MAC(8)][0E][21][bat][extra(2)]` (air captures show `2c 01 00`).
- **Contact open/close (`0xA2` / `APP_ALARM`, 17 B plaintext)**: `[A2][MAC(8)][0E][temp][bat][low_bat][01][state][counter_be16]` (not `0xEA`).
- **Heartbeat (`0xA1`)**: Same 17-byte layout with opcode `0xA1`; polls ~10× 0.7 s apart after each `0xA1` (no `0xB0` seen on stock).
- **RF**: GFSK 50 kbps, `centerFreq = 915 MHz`, `CMD_FS = 920 MHz`, `syncWord = 0x0055904E`, `txPower = 0xA73F` (`+14 dBm`).

## Bench Status (`77BD514D`)

- **Verified**: Dual-slot boot (Slot A `v0.2.24+1` / `137217`), Page 29 factory MAC (`0x1D000`), **`DIO12` pairing button**, **`DIO3` reed/hall switch** (magnet open/close), pairing and secured link.
- **Open**:
  1. **Battery ADC pin not wired yet**: `AON_BATMON` reports boosted `VDDS` (`raw = 114` / `3.56 V`, `100%`), whereas the single AAA measured **`1.344 V`** on a multimeter (stock firmware reported `raw = 42` -> `1.3125 V`, 1 LSB away). Trace the battery-sense ADC DIO from the stock `contact_v2/77BD514D` dump and configure `BOARD_BATTERY_ADC_DIO` / `BOARD_BATTERY_ADC_INPUT`.
  2. Decide `MODE_CONF` (`DCDC_RECHARGE = 1` as stock, vs `0`) and default `txPower` (`+12` vs `+14 dBm`) on a single 1.5 V AAA boost rail.
  3. Preserve Page 29 (`0x1D000`) when flashing — never erase it.
