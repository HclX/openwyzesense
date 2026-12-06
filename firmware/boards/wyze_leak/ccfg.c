// Customer configuration for the Wyze Sense Leak Sensor (WS3U, stock dump leak_v2_77C685AE_2026-11-07):
// DC/DC active + recharge enabled (matching stock hardware), LF clock from the RC oscillator (no 32 kHz crystal),
// CPU debug port enabled, ROM bootloader backdoor on DIO1 (UART RX) held low (BL_CONFIG 0xC5FE01C5).
// Power improvement over stock: CCFG_FORCE_VDDR_HH is left at 0 (standard 1.67 V VDDR instead of 1.95 V) because
// sensor-leak-v2 defaults to +12 dBm (0xB818), matching stock climate_v2 and lowering CR2450 peak TX sag.
// The factory MAC lives in Flash Page 29 (0x1D000), not in CCFG (0x1FFCC is erased).
#define SET_CCFG_MODE_CONF_DCDC_RECHARGE     0x0
#define SET_CCFG_MODE_CONF_DCDC_ACTIVE       0x0
#define SET_CCFG_MODE_CONF_SCLK_LF_OPTION    0x3
#define SET_CCFG_BL_CONFIG_BOOTLOADER_ENABLE 0xC5
#define SET_CCFG_BL_CONFIG_BL_LEVEL          0x0
#define SET_CCFG_BL_CONFIG_BL_PIN_NUMBER     1
#define SET_CCFG_BL_CONFIG_BL_ENABLE         0xC5

#include <ti/devices/cc13x0/startup_files/ccfg.c>
