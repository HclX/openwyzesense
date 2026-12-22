// Customer configuration for the Wyze Sense Contact Sensor V2 (DWS2U, stock dump contact_v2/77BD514D):
// Matches stock MODE_CONF DC/DC bits (DCDC_RECHARGE = 1 disabled in standby recharge, DCDC_ACTIVE = 0 enabled
// in active), LF clock from the RC oscillator (no 32 kHz crystal), CPU debug port enabled, and ROM bootloader
// backdoor on DIO1 (UART RX) held low (BL_CONFIG 0xC5FE01C5).
// CCFG_FORCE_VDDR_HH is left at 0 (standard 1.67 V VDDR) to match default +12 dBm (0xB818).
// The factory MAC lives in Flash Page 29 (0x1D000), not in CCFG (0x1FFCC is erased).
#define SET_CCFG_MODE_CONF_DCDC_RECHARGE     0x1
#define SET_CCFG_MODE_CONF_DCDC_ACTIVE       0x0
#define SET_CCFG_MODE_CONF_SCLK_LF_OPTION    0x3
#define SET_CCFG_BL_CONFIG_BOOTLOADER_ENABLE 0xC5
#define SET_CCFG_BL_CONFIG_BL_LEVEL          0x0
#define SET_CCFG_BL_CONFIG_BL_PIN_NUMBER     1
#define SET_CCFG_BL_CONFIG_BL_ENABLE         0xC5

#include <ti/devices/cc13x0/startup_files/ccfg.c>
