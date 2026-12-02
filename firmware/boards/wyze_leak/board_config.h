// The Wyze Sense Leak Sensor (WS3U, sensor_type 0x03): a CC1310F128, 5x5 RHB package, verified from stock dump
// leak_v2_77C685AE_2026-11-07 (v0.0.0.06).
// Pins (stock BoardGpioInitTable and .data PIN_Config table):
//   DIO0  UART0 TX
//   DIO1  UART0 RX + ROM SBL backdoor (BL_CONFIG 0xC5FE01C5, active low)
//   DIO2  Pairing button (active low, external pull-up, no internal pull)
//   DIO7  Leak front-end enable/power (push-pull output, active high, PIN_DRVSTR_MAX)
//   DIO8  Main water-leak input (active low: wet = !DIO8, no internal pull, 250 ms debounce)
//   DIO10 LED (push-pull output, active high)
//   DIO11 External probe water-leak input (active low: probe_wet = !DIO11, no internal pull; disabled when unplugged)
//   DIO13 External probe presence detect (active low: probe_available = !DIO13, no internal pull)
//   DIO14 Factory test W pad (input, pull-up)
// Factory MAC (8 ASCII hex) is at Flash Page 29 (0x1D000), untouched by OWS slots (Pages 0-28) and NV (Page 30).
#pragma once

#define BOARD_NAME                           "Wyze Sense v2 leak"
#define BOARD_UART_RX                        1   // UART0 RX and ROM SBL backdoor (active low)
#define BOARD_UART_TX                        0   // UART0 TX
#define BOARD_LED_OK_DIO                     10  // LED (active high)
#define BOARD_LED_ERROR_DIO                  -1
#define BOARD_INPUT_EVENT_DIO                8  // main leak detector (active low, wet = 0)
#define BOARD_INPUT_EVENT_ENABLE_DIO         7  // external leak front-end enable/power (active high, PIN_DRVSTR_MAX)
#define BOARD_INPUT_EVENT_ACTIVE_LOW         1
#define BOARD_INPUT_EVENT_PULL               1    // BOARD_PULL_NONE (external circuit drives pin)
#define BOARD_INPUT_EVENT_DEBOUNCE_MS        250  // stock leak_v2 debounce clock (250 ms)
#define BOARD_INPUT_BUTTON_DIO               2    // pairing button (active low, external pull-up)
#define BOARD_INPUT_BUTTON_ACTIVE_LOW        1
#define BOARD_INPUT_BUTTON_PULL              1   // BOARD_PULL_NONE (matches stock 0x80050002)
#define BOARD_INPUT_PROBE_EVENT_DIO          11  // external probe water detector (active low, gated by DIO13)
#define BOARD_INPUT_PROBE_EVENT_ACTIVE_LOW   1
#define BOARD_INPUT_PROBE_EVENT_PULL         1   // BOARD_PULL_NONE
#define BOARD_INPUT_PROBE_PRESENT_DIO        13  // external probe presence detect (active low, plugged = 0)
#define BOARD_INPUT_PROBE_PRESENT_ACTIVE_LOW 1
#define BOARD_INPUT_PROBE_PRESENT_PULL       1  // BOARD_PULL_NONE
#define BOARD_HAS_FACTORY_MAC                1  // 8 ASCII hex MAC at Flash Page 29 (0x1D000)
#define BOARD_MAC_ADDR                       0x1D000u
#define BOARD_TX_POWER                       0xB818u  // RADIO_TX_POWER_12DBM (+12 dBm, standard VDDR, ~17 mA)
#define BOARD_BOOT_LOW_BAT_MV                2375     // stock leak_v2 boot low-battery cutoff (0x4C = 76/32 V)
#define BOARD_LOW_BAT_WARN_MV                2500     // stock leak_v2 low-battery warning (0x50 = 80/32 V)
#define BOARD_LOW_POWER                      1        // CR2450 coin cell: standby between events
