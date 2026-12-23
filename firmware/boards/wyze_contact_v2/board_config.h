// The Wyze Sense Contact Sensor V2 (DWS2U, sensor_type 0x0E): a CC1310F128, 5x5 RHB package,
// verified from stock dumps contact_v2/77BD514D and 77BD5111 (0.0.0.33 V1.5 Sensor DWS2U).
// Pins (stock BoardGpioInitTable at 0x15758, wakeup table at 0x15824, and SRAM tables at 0x20001FE0/2078):
//   DIO0  UART0 TX (T pad in AAA battery bay)
//   DIO1  UART0 RX + ROM SBL backdoor (R pad, BL_CONFIG 0xC5FE01C5, active low)
//   DIO2  LED (push-pull output, active high, initial LOW, PIN_DRVSTR_MAX)
//   DIO3  External input #1 (reed/hall switch candidate — PULLUP in init, NOPULL in app; verify vs DIO12 on bench)
//   DIO4  Factory test W pad (input, hysteresis, pull-up)
//   DIO12 External input #2 (pairing button candidate — IRQ_NEGEDGE, wakeup 0x9000000C; verify vs DIO3 on bench)
// Factory MAC (8 ASCII hex) is at Flash Page 29 (0x1D000), untouched by OWS slots (Pages 0-28) and NV (Page 30).
#pragma once

#define BOARD_NAME                    "Wyze Sense v2 contact"
#define BOARD_UART_RX                 1  // UART0 RX and ROM SBL backdoor (active low)
#define BOARD_UART_TX                 0  // UART0 TX
#define BOARD_LED_OK_DIO              2  // LED (active high)
#define BOARD_LED_ERROR_DIO           -1
#define BOARD_INPUT_EVENT_DIO         3  // reed/hall switch candidate (verify vs DIO12 on bench)
#define BOARD_INPUT_EVENT_ACTIVE_LOW  1
#define BOARD_INPUT_EVENT_PULL        0  // BOARD_PULL_UP (safe default; verify polarity/pull on bench)
#define BOARD_INPUT_EVENT_DEBOUNCE_MS 50
#define BOARD_INPUT_BUTTON_DIO        12  // pairing button candidate (verify vs DIO3 on bench)
#define BOARD_INPUT_BUTTON_ACTIVE_LOW 1
#define BOARD_INPUT_BUTTON_PULL       0  // BOARD_PULL_UP (verify on bench if external pull-up present)
#define BOARD_HAS_FACTORY_MAC         1  // 8 ASCII hex MAC at Flash Page 29 (0x1D000)
#define BOARD_MAC_ADDR                0x1D000u
#define BOARD_TX_POWER                0xB818u  // +12 dBm (standard VDDR; stock uses +14 dBm 0xA73F)
#define BOARD_LOW_BAT_WARN_MV         1150     // single 1.5 V AAA (avoid default 2625 mV 3V-cell threshold)
#define BOARD_LOW_BAT_CLEAR_MV        1250     // clear low_bat on a fresh AAA (>= 1.25 V loaded)
#define BOARD_MIN_LOW_BAT_WARN_MV     1000     // allow TLV tuning for 1xAAA
#define BOARD_MAX_LOW_BAT_WARN_MV     1300     // a fresh AAA under load must clear it (+ 75 mV)
#define BOARD_OTA_MIN_MV              900      // aggressive 1xAAA loaded flash/OTA floor (VDDS backstop >= 1.8 V)
#define BOARD_MIN_OTA_MIN_MV          850      // allow TLV tuning for 1xAAA
#define BOARD_OTA_BAT_HYSTERESIS_MV   75       // resume at 975 mV after a battery defer
#define BOARD_BATTERY_ADC_DIO         10       // raw 1xAAA sense pin (stock ADC[4]; VDDS is boosted to ~3.56 V)
#define BOARD_BATTERY_ADC_INPUT       0x0Du    // ADC_COMPB_IN_AUXIO3 (DIO10 on 5x5 RHB)
#define BOARD_LOW_POWER               1        // single AAA cell (internally boosted): standby between events
