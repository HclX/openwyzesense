// The Wyze Sense Climate Sensor (TH3U, sensor_type 0x07): a CC1310F128, 5x5 RHB package, verified from stock dump
// climate_77c68193 (0.0.0.15 V1.7 Sensor TH3U).
// Pins (stock BoardGpioInitTable 0x084C, UART hwAttrs 0x0760, I2C hwAttrs 0x0894, SRAM PIN tables):
//   DIO0  UART0 TX
//   DIO1  UART0 RX + ROM SBL backdoor (BL_CONFIG 0xC5FE01C5, active low)
//   DIO6  Factory test W pad (input, pull-up)
//   DIO8  LED (push-pull output, active high)
//   DIO9  I2C0 SDA (Sensirion SHTC3 at 0x70)
//   DIO10 I2C0 SCL (Sensirion SHTC3 at 0x70)
//   DIO11 SHTC3 power enable (push-pull output, active high, PIN_DRVSTR_MAX; driven LOW between samples)
//   DIO12 Pairing button (active low, internal pull-up)
// Factory MAC (8 ASCII hex) is at Flash Page 29 (0x1D000), untouched by OWS slots (Pages 0-28) and NV (Page 30).
#pragma once

#define BOARD_NAME                    "Wyze Sense v2 climate"
#define BOARD_UART_RX                 1  // UART0 RX and ROM SBL backdoor (active low)
#define BOARD_UART_TX                 0  // UART0 TX
#define BOARD_LED_OK_DIO              8  // LED (active high)
#define BOARD_LED_ERROR_DIO           -1
#define BOARD_INPUT_BUTTON_DIO        12  // pairing button (active low, internal pull-up)
#define BOARD_INPUT_BUTTON_ACTIVE_LOW 1
#define BOARD_INPUT_BUTTON_PULL       0   // BOARD_PULL_UP (matches stock 0x8005200C)
#define BOARD_CLIMATE_SDA_DIO         9   // I2C0 SDA -> SHTC3
#define BOARD_CLIMATE_SCL_DIO         10  // I2C0 SCL -> SHTC3
#define BOARD_CLIMATE_PWR_DIO         11  // SHTC3 VDD enable (active high, 0 uA when LOW)
#define BOARD_HAS_FACTORY_MAC         1   // 8 ASCII hex MAC at Flash Page 29 (0x1D000)
#define BOARD_MAC_ADDR                0x1D000u
#define BOARD_TX_POWER                0xB818u  // RADIO_TX_POWER_12DBM (+12 dBm, standard VDDR, matching stock)
#define BOARD_BOOT_LOW_BAT_MV         2590     // 83/32 V
#define BOARD_LOW_BAT_WARN_MV         2625     // stock climate_v2 0x54 (84/32 V)
#define BOARD_LOW_POWER               1        // CR2450 coin cell: standby between samples
