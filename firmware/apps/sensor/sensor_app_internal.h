// Internal declarations and shared configuration constants across apps/sensor/sensor_*.c.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board.h"
#include "radio.h"
#include "sensor_app.h"
#include "wyze_app.h"

#ifndef BOARD_SENSOR_CONSOLE
#define BOARD_SENSOR_CONSOLE 0
#endif
#ifndef OWS_DEBUG
#define OWS_DEBUG 0
#endif
#ifndef OWS_SENSOR_CONSOLE
#define OWS_SENSOR_CONSOLE (BOARD_SENSOR_CONSOLE || OWS_DEBUG)
#endif

#ifndef OWS_SENSOR_TYPE
#define OWS_SENSOR_TYPE SENSOR_CONTACT_V2  // the product's (firmware/products.cmake)
#endif
#ifndef OWS_VERSION
#define OWS_VERSION "unknown"
#endif
#ifndef OWS_PAN
#define OWS_PAN 0  // for the sensor: join only this PAN (0: any)
#endif
#ifndef OWS_PASSIVE
#define OWS_PASSIVE 0
#endif
#ifndef OWS_BAT_DEBUG
#define OWS_BAT_DEBUG 0
#endif
#ifndef OWS_BAT_DEBUG_MS
#define OWS_BAT_DEBUG_MS 30000u  // 30 seconds between battery profiler debug packets
#endif

#define DEBOUNCE_MS 40u  // stock Ssf_buttonClockCb confirms 4 x 10 ms ticks (40 ms)
#ifndef BOARD_INPUT_EVENT_DEBOUNCE_MS
#define BOARD_INPUT_EVENT_DEBOUNCE_MS DEBOUNCE_MS
#endif
#ifndef BOARD_INPUT_EVENT_ENABLE_DIO
#define BOARD_INPUT_EVENT_ENABLE_DIO (-1)
#endif
#ifndef BOARD_CLIMATE_PWR_DIO
#define BOARD_CLIMATE_PWR_DIO (-1)
#endif
#ifndef BOARD_HAS_CLIMATE
#if defined(BOARD_CLIMATE_SDA_DIO) && BOARD_CLIMATE_SDA_DIO >= 0
#define BOARD_HAS_CLIMATE 1
#else
#define BOARD_HAS_CLIMATE 0
#endif
#endif
#ifndef BOARD_HAS_EVENT  // INPUT_EVENT: reed, PIR or leak probes; not on the climate board
#if defined(BOARD_INPUT_EVENT_DIO) && BOARD_INPUT_EVENT_DIO >= 0
#define BOARD_HAS_EVENT 1
#else
#define BOARD_HAS_EVENT 0
#endif
#endif
#ifndef BOARD_HAS_PROBE
#if defined(BOARD_INPUT_PROBE_EVENT_DIO) && BOARD_INPUT_PROBE_EVENT_DIO >= 0
#define BOARD_HAS_PROBE 1
#else
#define BOARD_HAS_PROBE 0
#endif
#endif
#ifndef BOARD_HAS_PULSE
#define BOARD_HAS_PULSE BOARD_HAS_PROBE
#endif

#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
#define BOARD_HAS_BAT_ADC 1
#else
#define BOARD_HAS_BAT_ADC 0
#endif

#define CHIP_FLASH_MIN_MV 1800u  // CC1310 silicon flash erase/write floor on VDDS (backstop on boosted boards)

#define CLIMATE_SAMPLE_MS    27000u  // stock climate_v2 sampling interval (0x6978 = 27 s)
#define PIR_TX_BLANK_MS      2000u   // stock motion_v1: blank DIO9/DIO10 IRQs for 2 s after RF TX
#define PIR_SETTLE_MS        1000u   // high at the end of the blank and this much later: motion, not our own TX
#define MAX_DEBOUNCE_MS      5000u   // upper bound for custom INPUT_EVENT debounce in NV_CFG (0x21)
#define MIN_PULSE_MS         500u    // minimum periodic front-end enable (DIO7) sampling period
#define MAX_PULSE_MS         60000u
#define LEAK_PULSE_SETTLE_MS 10u     // settle delay after raising DIO7 before sampling leak/probe pins
#define MIN_HEARTBEAT_SEC    30u     // minimum runtime heartbeat override (30 s)
#define MAX_HEARTBEAT_SEC    18000u  // 5 h max: strictly below 6 h GW_DOWNLINK_MS so commands never starve
#ifndef BOARD_MIN_LOW_BAT_WARN_MV
#define BOARD_MIN_LOW_BAT_WARN_MV 1700u  // configurable floor for experiments; default stays LOW_BAT_WARN_MV
#endif
#define MIN_LOW_BAT_WARN_MV BOARD_MIN_LOW_BAT_WARN_MV
#ifndef BOARD_MAX_LOW_BAT_WARN_MV
#define BOARD_MAX_LOW_BAT_WARN_MV 2700u  // the flag clears OTA_BAT_HYSTERESIS_MV above it: a new cell must get there
#endif
#define MAX_LOW_BAT_WARN_MV BOARD_MAX_LOW_BAT_WARN_MV
#ifndef BOARD_MIN_OTA_MIN_MV
#define BOARD_MIN_OTA_MIN_MV 1700u  // configurable floor (below CC1310 1.8 V spec, test-only); default OTA_MIN_MV
#endif
#define MIN_OTA_MIN_MV        BOARD_MIN_OTA_MIN_MV
#define MAX_OTA_MIN_MV        3000u
#define MIN_BAT_DEBUG_SEC     30u
#define MAX_BAT_DEBUG_SEC     3600u
#define MAX_BAT_DEBUG_BACK_MS 3600000u  // max offline backoff (1 h) for 0xC5 bat_debug
#define MAX_RX_ON_MS          45000u    // hard battery safety ceiling on continuous RX (> 30 s JOIN_TIMEOUT_MS)
#define SENSOR_WATCHDOG_MS    120000u   // 120 s at 1.5 MHz (2 min NMI reset; ~1.53 h in 32 kHz Standby > 1 h MAX_WAIT)
#define SHORT_PRESS_MAX_MS    1000u     // short press (40..1000 ms): check-in + 5-min OTA window
#define LONG_PRESS_MS         3040u     // stock Ssf_buttonClockCb: 40 ms debounce + 300 x 10 ms ticks while held
#define CONFIRM_MS            60000u    // an OTA image that runs this long confirms itself (docs/design/ota.md)
#define LED_BLINK_MS          100u      // standardized LED blink half-period (100 ms ON / 100 ms OFF)
#define OTA_WINDOW_MS         (5u * 60 * 1000)
#define BOOT_REPORT_MS        3000u             // after a start: the current state, then an A1
#define QUIET_BOOT_REPORT_MS  (5u * 60 * 1000)  // after a brownout or watchdog reset: the state report waits this long
#define OTA_POLL_EVERY_MS     10000u  // in the window: an update staged after the press is still found within this

#ifndef BOARD_OTA_MIN_MV
#define BOARD_OTA_MIN_MV 1800u  // no flash erase / write below this (CC1310 flash min is 1.8 V; battery_mv() is TX min)
#endif
#ifndef OTA_MIN_MV
#define OTA_MIN_MV BOARD_OTA_MIN_MV
#endif
#ifndef BOARD_OTA_BAT_HYSTERESIS_MV
#define BOARD_OTA_BAT_HYSTERESIS_MV \
    150u  // after a battery defer, require OTA_MIN_MV + hysteresis before resuming (#134)
#endif
#define OTA_BAT_HYSTERESIS_MV BOARD_OTA_BAT_HYSTERESIS_MV

#ifndef BOARD_LOW_BAT_WARN_MV
#define BOARD_LOW_BAT_WARN_MV 2625u  // stock 0x54: loaded readings below this, LOW_BAT_STREAK in a row, set the flag
#endif
#define LOW_BAT_WARN_MV BOARD_LOW_BAT_WARN_MV
#define LOW_BAT_STREAK  3u
#ifndef BOARD_LOW_BAT_CLEAR_MV
#define BOARD_LOW_BAT_CLEAR_MV 2800u  // a loaded reading at or above this clears it (a new cell; stock latches forever)
#endif
#define LOW_BAT_CLEAR_MV BOARD_LOW_BAT_CLEAR_MV
#define LOADED_WINDOW_MS 10000u  // frames this close are one exchange: its lowest reading is the one reported

// Persistent items in Page 30 OWNV:
// - NV_SENSOR_JOIN (0x20, 12 B): type, flags (bit 0: gw_ours), PAN, coord, short, 00 00, gw_features
// - NV_CFG (0x21, sub 0: 8 B): type, flags (bit 0: invert), pull, tx_power_dbm, debounce_ms (LE16), pulse_ms (LE16)
// - NV_CFG (0x21, sub 1: 8 B): heartbeat_sec, low_bat_warn_mv, ota_min_mv, bat_debug_sec (all LE16)
// - NV_SENSOR_KEY (0x22, 16 B): secured link sensor key from pairing
#define NV_SENSOR_JOIN 0x20
#define NV_CFG         0x21
#define NV_SENSOR_KEY  0x22

// Core app helpers (sensor_app.c)
uint32_t sensor_app_battery_mv(const sensor_app_t *a);
// The battery (the lower of idle and loaded, #75) or its rail is too low for a flash write; ota.detail gets its mV. An
// update under way is then put off, and the next one needs OTA_BAT_HYSTERESIS_MV more to start (#134).
bool sensor_app_ota_bat_low(sensor_app_t *a);
#if BOARD_HAS_BAT_ADC
uint32_t chip_battery_mv(void);  // already declared in chip.h; kept explicit for inline guard below
#endif
static inline uint32_t sensor_app_rail_mv_if_low(void)
{
#if BOARD_HAS_BAT_ADC
    uint32_t v = chip_battery_mv();
    return v < CHIP_FLASH_MIN_MV ? v : 0u;
#else
    return 0u;
#endif
}
void sensor_app_led_blink(sensor_app_t *a, uint16_t half_ms, uint8_t count);
void sensor_app_join(sensor_app_t *a);
void sensor_app_send_bat_debug(sensor_app_t *a, uint32_t delay_ms);

// NV persistence & effective config helpers (sensor_nv.c)
void sensor_app_save(void *ctx);
void sensor_app_save_cfg(sensor_app_t *a);
void sensor_app_save_cfg_ext(sensor_app_t *a);
void sensor_app_restore_cfg(sensor_app_t *a);
void sensor_app_restore(sensor_app_t *a);
void sensor_app_set_type(sensor_t *s, uint8_t type);
uint16_t sensor_app_dbm_to_tx_power(uint8_t dbm);
void sensor_app_apply_tx_power(const sensor_app_t *a);
uint32_t sensor_app_eff_low_bat_warn_mv(const sensor_app_t *a);
uint32_t sensor_app_eff_low_bat_clear_mv(const sensor_app_t *a);
uint32_t sensor_app_eff_ota_min_mv(const sensor_app_t *a);
uint32_t sensor_app_eff_bat_debug_ms(const sensor_app_t *a);

// Downlink commands & TLV runtime config (sensor_cfg.c)
uint8_t sensor_app_on_ows_cmd(void *ctx, uint8_t op, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                              uint8_t *out_len, bool *after_ack);
void sensor_app_on_ows_cmd_after_ack(void *ctx, uint8_t op);

// OTA slot callbacks & sensor info (sensor_ota.c)
void sensor_app_ota_open_window(sensor_app_t *a);
void sensor_app_ota_close_window(sensor_app_t *a);
uint8_t sensor_app_ota_offer(void *ctx, sensor_ota_offer_t *o);
uint8_t sensor_app_ota_write(void *ctx, uint32_t off, const uint8_t *data, size_t len, uint32_t *next_off);
uint8_t sensor_app_ota_check(void *ctx, const sensor_ota_offer_t *o);
void sensor_app_ota_end(void *ctx, uint8_t status);
bool sensor_app_get_ows_info(void *ctx, uint32_t *board_id, uint32_t *version, int8_t *slot, bool *confirmed,
                             bool *ota_window);

// Inputs, front-end pulsing, PIR blanking & SHTC3 climate (sensor_inputs.c)
void sensor_app_sync_leak_fields(sensor_app_t *a);
void sensor_app_sync_probe_input(sensor_app_t *a);
void sensor_app_apply_event_cfg(sensor_app_t *a);
void sensor_app_update_event_power(sensor_app_t *a);
bool sensor_app_pulse_can_sleep(const sensor_app_t *a);
void sensor_app_pulse_prepare(sensor_app_t *a);
void sensor_app_pulse_finish(sensor_app_t *a);
void sensor_app_blank_event_input(sensor_app_t *a, uint32_t ms);
void sensor_app_unblank_if_due(sensor_app_t *a);
uint32_t sensor_app_poll_inputs(sensor_app_t *a);
uint32_t sensor_app_check_long_press(sensor_app_t *a);
bool sensor_app_climate_want_sample(const sensor_app_t *a);
void sensor_app_climate_step(sensor_app_t *a);

// Console UI & diagnostics (sensor_console.c when OWS_SENSOR_CONSOLE=1; zero-cost no-ops otherwise)
#if OWS_SENSOR_CONSOLE
void sensor_console_puts(const char *s);
void sensor_console_flush(void);
void sensor_console_boot_banner(const uint8_t mac[8]);
void sensor_console_joined(const sensor_t *s, bool ok);
void sensor_console_ota_offer(const sensor_ota_offer_t *o, const char *why);
void sensor_console_ota_end(uint8_t status);
void sensor_console_input(int input, bool level);
void sensor_console_climate(bool ok, int16_t cc, uint8_t hum);
void sensor_console_frame(const radio_frame_t *f);
bool sensor_console_poll(sensor_app_t *a);
void sensor_console_watch_step(sensor_app_t *a, uint32_t *input_wait);
#else
static inline void sensor_console_puts(const char *s)
{
    (void)s;
}
static inline void sensor_console_flush(void)
{
}
static inline void sensor_console_boot_banner(const uint8_t mac[8])
{
    (void)mac;
}
static inline void sensor_console_joined(const sensor_t *s, bool ok)
{
    (void)s;
    (void)ok;
}
static inline void sensor_console_ota_offer(const sensor_ota_offer_t *o, const char *why)
{
    (void)o;
    (void)why;
}
static inline void sensor_console_ota_end(uint8_t status)
{
    (void)status;
}
static inline void sensor_console_input(int input, bool level)
{
    (void)input;
    (void)level;
}
static inline void sensor_console_climate(bool ok, int16_t cc, uint8_t hum)
{
    (void)ok;
    (void)cc;
    (void)hum;
}
static inline void sensor_console_frame(const radio_frame_t *f)
{
    (void)f;
}
static inline bool sensor_console_poll(sensor_app_t *a)
{
    (void)a;
    return true;
}
static inline void sensor_console_watch_step(sensor_app_t *a, uint32_t *input_wait)
{
    (void)a;
    (void)input_wait;
}
#endif
