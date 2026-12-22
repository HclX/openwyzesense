# Wyze Sense Motion Sensor V2 (`wyze_motion_v2` / `PIR2U`)

Hardware and protocol analyzed from stock dump `motion_v2/77BD52EE` (`0.0.0.18 V1.4 Sensor PIR2U`, PCB silkscreen `PIR3U-V2-P01 V1.4`, `2020-12-30`).

## Hardware

- **MCU**: TI CC1310F128, 5×5 mm RHB package (`FCFG1 USER_ID = 0x20018000`, `ICEPICK = 0x2B9BE02F`, `MAC_15_4 = 00124B0020E02AEA`), DC/DC enabled (`MODE_CONF = 0xF1FFFF3A`, `MODE_CONF_1 = 0xFFC80010`), LF RCOSC (no 32 kHz crystal), 2×AAA batteries.
- **Factory MAC & key**: 8-byte ASCII MAC at **Flash Page 29 (`0x1D000–0x1D007`)** (16-byte ASCII XXTEA key at `0x1D010–0x1D01F`). CCFG `0x1FFCC–0x1FFD3` is erased. OWS dual-slot images occupy Pages 0–28 (`0x00000–0x1CFFF`) and NV uses Page 30 (`0x1E000–0x1EFFF`), so Page 29 is preserved automatically.
- **ROM SBL**: Enabled out of factory (`BL_CONFIG = 0xC5FE01C5`) — hold **`R` (`DIO1`, UART0 RX) LOW** across power-on to enter the TI CC1310 ROM Serial Bootloader over UART (`T`/`DIO0` TX, `R`/`DIO1` RX).

### Test Pads (`PIR3U-V2-P01 V1.4`)

![Wyze Sense Motion Sensor V2 test pads](pads.jpg)

Unplug the 2×AAA battery header before probing: **`C`** (TCKC), **`M`** (TMSC), **`R`** (DIO1 RX / SBL backdoor), **`T`** (DIO0 TX), and **`GND (−)`** (left of the `W216B` PIR sensor).

### Pinout (from stock `PIN_Config` tables)

| DIO | Function | Polarity / Pull | Notes |
| --- | --- | --- | --- |
| DIO0 | UART0 TX | Output, high | Console & ROM SBL (`T` pad) |
| DIO1 | UART0 RX | Pull-up, active-low SBL | Console & ROM SBL backdoor (`R` pad, `0xC5FE01C5`) |
| DIO5 | Pairing button | Input, hyst, pull-up, `IRQ_NEG` | Bench-verified (short press + long-press pairing) |
| DIO7 | Battery voltage sense | Analog (`ADC_COMPB_IN_AUXIO0`), no pull | Fixed 4.3 V ref, 10.9 ms sample (`VDDS` is regulated at `~3.56 V`) |
| DIO8 | PIR / front-end enable | Push-pull output, HIGH, `DRV_MAX` | Bench-verified (motion triggers cleanly) |
| DIO9 | PIR comparator output A | Input, no pull, `IRQ_POS` | Dual-window `W216B` PIR IRQ (bench-verified) |
| DIO10 | PIR comparator output B | Input, no pull, `IRQ_POS` | Dual-window `W216B` PIR IRQ (bench-verified) |
| DIO11 | LED | Push-pull output, LOW, `DRV_MAX` | Bench-verified |
| DIO12 | PIR mode/sensitivity control | Output high/low or Hi-Z | Toggled with `DIO13` (modes `0..3`) |
| DIO13 | PIR mode/sensitivity control | Output high/low or Hi-Z | Toggled with `DIO12` (modes `0..3`) |

## Protocol (`sensor_type = 0x0F`, `fw_version = 0x12`)

- **Join (`0xA3`)**: `[A3][MAC(8)][0F][12][bat][cfg[6]][cfg[7]][state[0xA]]`
- **Heartbeat (`0xA1`)**: Every 120 min (polls ~10× after `0xA1`, no `0xB0` seen on stock).
- **Motion event (`0xEA` / `APP_ALARM2`)**: Variants with subtype `0x10` and `0x07` (32 B padded AES-128-ECB); disables `DIO9`/`DIO10` IRQs while sending and re-arms after cooldown.
- **RF**: GFSK 50 kbps, `centerFreq = 915 MHz`, `CMD_FS = 920 MHz`, `txPower = 0xA73F` (`+14 dBm`).
- **Low battery (stock)**: ADC channel 7 (`bat_byte = V * 32.0f`); latches `low_bat = 1` after 3 readings `< 0x42` (**`2.0625 V`** for 2×AAA series cells) and starts a periodic LED blink.

## Bench Status (`77BD52EE`)

- **Verified**: `DIO11` LED, `DIO8` `W216B` PIR enable, `DIO9`/`DIO10` motion detection (via `sensor_pir` + TX blanking, stable after OTA `v0.2.24+1` / `137217`), `DIO5` button (short + long press), Page 29 factory MAC (`0x1D000`), pairing and secured link, and **`DIO7` (`AUXIO0`) ADC battery sensing** (`raw = 86` -> `2.6875 V` / `63%`, vs `2.72 V` multimeter reading — 1 LSB of `1/32 V`, confirming 1:1 direct scaling with fixed 4.3 V reference).
- **Open**:
  1. Measure stock `DIO12`/`DIO13` voltages for the default sensitivity mode if tuning is needed.
  2. Preserve Page 29 (`0x1D000`) when flashing — never erase it.
