// Customer configuration for the Wyze Sense Climate Sensor (TH3U, stock dump climate_77c68193):
// matches stock CCFG byte-for-byte (MODE_CONF 0xF3FFFF3A, MODE_CONF_1 0xFF880010, BL_CONFIG 0xC5FE01C5,
// TAP_DAP_0 0xFFC500C5): DC/DC active + recharge enabled, standard 1.67 V VDDR (VDDR_HH off, +12 dBm TX),
// LF clock from the RC oscillator (no 32 kHz crystal), CPU debug port enabled, ROM bootloader backdoor on
// DIO1 (UART RX) held low.
// The factory MAC lives in Flash Page 29 (0x1D000), not in CCFG (0x1FFCC is erased).
#define SET_CCFG_MODE_CONF_DCDC_RECHARGE     0x0
#define SET_CCFG_MODE_CONF_DCDC_ACTIVE       0x0
#define SET_CCFG_MODE_CONF_SCLK_LF_OPTION    0x3
#define SET_CCFG_BL_CONFIG_BOOTLOADER_ENABLE 0xC5
#define SET_CCFG_BL_CONFIG_BL_LEVEL          0x0
#define SET_CCFG_BL_CONFIG_BL_PIN_NUMBER     1
#define SET_CCFG_BL_CONFIG_BL_ENABLE         0xC5

#include <ti/devices/cc13x0/startup_files/ccfg.c>
