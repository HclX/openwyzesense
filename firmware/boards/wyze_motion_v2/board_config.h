// The Wyze Sense Motion Sensor V2 (PIR2U / PIR3U-V2-P01 V1.4, sensor_type 0x0F): a CC1310F128, 5x5 RHB package,
// verified from stock dump motion_v2/77BD52EE (0.0.0.18 V1.4 Sensor PIR2U).
// Pins (stock BoardGpioInitTable at 0x14EA4 and decompressed .data PIN_Config tables at 0x20001EB0/1F40/1F98):
//   DIO0  UART0 TX
//   DIO1  UART0 RX + ROM SBL backdoor (BL_CONFIG 0xC5FE01C5, active low)
//   DIO5  Pairing button (active low, internal pull-up, hysteresis, IRQ_NEG)
//   DIO7  Battery voltage sense (ADC_COMPB_IN_AUXIO0, fixed 4.3 V ref; VDDS is regulated at ~3.56 V)
//   DIO8  PIR front-end enable/power (push-pull output, HIGH, PIN_DRVSTR_MAX) — bench-verified
//   DIO9  PIR comparator output A (active high, no pull, IRQ_POS)
//   DIO10 PIR comparator output B (active high, no pull, IRQ_POS)
//   DIO11 LED (push-pull output, active high, initial LOW, PIN_DRVSTR_MAX) — bench-verified
//   DIO12 PIR mode/sensitivity control (toggled with DIO13, modes 0..3)
//   DIO13 PIR mode/sensitivity control (toggled with DIO12, modes 0..3)
// Factory MAC (8 ASCII hex) is at Flash Page 29 (0x1D000), untouched by OWS slots (Pages 0-28) and NV (Page 30).
#pragma once

#define BOARD_NAME                    "Wyze Sense v2 motion"
#define BOARD_UART_RX                 1   // UART0 RX and ROM SBL backdoor (active low)
#define BOARD_UART_TX                 0   // UART0 TX
#define BOARD_LED_OK_DIO              11  // LED (active high; bench-verified)
#define BOARD_LED_ERROR_DIO           -1
#define BOARD_INPUT_EVENT_DIO         9   // W216B PIR comparator output A (active high, push-pull)
#define BOARD_INPUT_EVENT_ALT_DIO     10  // W216B PIR comparator output B (ORed with DIO9)
#define BOARD_INPUT_EVENT_ENABLE_DIO  8   // PIR front-end enable (active high; bench-verified)
#define BOARD_INPUT_EVENT_ACTIVE_LOW  0
#define BOARD_INPUT_EVENT_PULL        1   // BOARD_PULL_NONE: comparator drives push-pull
#define BOARD_INPUT_EVENT_DEBOUNCE_MS 50  // matches motion_v1 PIR debounce window
#define BOARD_INPUT_BUTTON_DIO        5   // pairing button (active low, internal pull-up)
#define BOARD_INPUT_BUTTON_ACTIVE_LOW 1
#define BOARD_INPUT_BUTTON_PULL       0         // BOARD_PULL_UP (matches stock 0xC0072005 / 0x80052005)
#define BOARD_HAS_FACTORY_MAC         1         // 8 ASCII hex MAC at Flash Page 29 (0x1D000)
#define BOARD_MAC_ADDR                0x1D000u
#define BOARD_TX_POWER                0xB818u   // +12 dBm (standard VDDR; stock uses +14 dBm 0xA73F)
#define BOARD_LOW_BAT_WARN_MV         2063      // stock motion_v2 threshold 0x42/32.0 = 2.0625 V (2xAAA)
#define BOARD_LOW_BAT_CLEAR_MV        2213      // clear low_bat on fresh 2xAAA (warn + 150 mV)
#define BOARD_OTA_MIN_MV              1800      // aggressive 2xAAA loaded flash/OTA floor (0.90 V/cell; VDDS >= 1.8 V)
#define BOARD_OTA_BAT_HYSTERESIS_MV   150       // resume at 1950 mV after a battery defer
#define BOARD_BATTERY_ADC_DIO         7         // raw 2xAAA sense pin (VDDS is regulated at ~3.56 V)
#define BOARD_BATTERY_ADC_INPUT       0x10u     // ADC_COMPB_IN_AUXIO0 (DIO7 on 5x5 RHB)
#define BOARD_LOW_POWER               1         // 2xAAA cells: standby between events
