// The sensor app: the sensor state machine (common/sensor.c) on the radio, driven by text commands on the
// console (one per line), for development, DIY board repurposing, and tests:
//   type <hex|name>            sensor type (contact|motion|leak|climate|contact2|motion2|default or hex), persisted in
//                              NV_CFG (0x21) before joining; default is the product's (OWS_SENSOR_TYPE)
//   invert <0|1>               flip INPUT_EVENT active polarity (e.g. 1 for a water-leak probe across DIO7 and GND)
//   pull <up|none|down|default> internal resistor pull on INPUT_EVENT (persisted in NV_CFG 0x21)
//   debounce <ms>              INPUT_EVENT debounce in ms (0: default 40 ms, up to 5000 ms; persisted in NV_CFG 0x21)
//   txpower [10|12|14|default] RF TX power in dBm (persisted in NV_CFG 0x21; no arg prints current setting)
//   pulse [0|500..60000]       periodic front-end enable (DIO7) sampling period in ms (0: always on; NV_CFG 0x21)
//   profile [default|contact|contact-no|leak|motion]   print or apply a complete DIY pin/type profile in NV_CFG (0x21)
//   cfg                        print the current NV_CFG (0x21) profile settings
//   join                       pair with whichever gateway is pairing
//   leave                      forget the network
//   event <0|1>                contact open / motion active (A2)
//   leak <0|1> [pw [pa]]       leak event (EA subtype 0x12: wet, probe_wet, probe_available)
//   climate [centi-degC %]     send E8 (with args), or read on-board SHTC3 and print (no args)
//   sample <centi-degC> <%>    a climate measurement: E8 if it moved 0.5 degC / 3 % from the last E8
//   status                     A1
//   info                       state, network, counter (and slot, version: a slot image)
//   bat                        "bat idle <mV> loaded <mV> low <0|1> last <mV> flash <mV> min <mV>": the battery at
//                              rest, its lowest during the last exchange's frames (0: none yet), the reports'
//                              low-battery flag (#75), what the last frame alone measured, and at the end of the last
//                              flash erase / write and the lowest such since boot (0: none)
//   sleep                      end the battery console awake window immediately and allow standby
//   reset                      a full system reset (as after an OTA update)
//   ota                        as a short press of the button: the OTA window, and a check-in (the console is
//                              physical access too: on a sensor its pads are inside the case)
//   watch <s> [<hex mask> [up|none|down]]   for s seconds, the levels of the DIOs in mask (default 2-8, 10-14; made
//                              inputs, pulled up unless said) on every change: "dio <hex>" (bit n: DIO n), to find a
//                              new board's switches, and (none) whether a pin has a pull-up of its own
// It prints "ok", "joined <pan> <coordinator> <short>", "join failed", and "RX <rssi> <frame hex>" lines.
// The board's inputs (hal/input.h), debounced: the switch (reed / PIR) reports like "event"; each prints
// "input <event|button> <0|1>". The button held LONG_PRESS_MS pairs like "join" (a joined sensor pairs again, and
// keeps its network if that fails), as the stock sensors do ("button long"); a shorter press ("button short", ours:
// what stock does then is open, docs/stock-unknowns.md B1) opens the OTA window and checks in (an A1, then polls).
// OTA updates (docs/design/ota.md), on a slot image only: in the window (OTA_WINDOW_MS after a short press) the sensor
// also polls every OTA_POLL_EVERY_MS, and an update our gateway offers is taken if it is for this board, newer,
// and the battery is good;
// "ota <status>" lines, then a reset into the new image. A new image confirms itself once it has run CONFIRM_MS
// and, if it was joined, its gateway has ACKed a frame (it sends an A1 at start-up for that).
#include "sensor_app.h"

#include <string.h>

#include "board.h"
#include "boot.h"
#include "chip.h"
#include "climate.h"
#include "clock.h"
#include "input.h"
#include "nv_page.h"
#include "ota.h"
#include "seclink.h"
#include "slot_hash.h"
#include "radio.h"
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

#if OWS_SENSOR_CONSOLE
#include <stdio.h>
#include <stdlib.h>

#include "uart.h"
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

#define DEBOUNCE_MS 40  // stock Ssf_buttonClockCb confirms 4 x 10 ms ticks (40 ms)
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
#define CLIMATE_SAMPLE_MS     27000u  // stock climate_v2 sampling interval (0x6978 = 27 s)
#define PIR_TX_BLANK_MS       2000u   // stock motion_v1: blank DIO9/DIO10 IRQs for 2 s after RF TX (0x2a78 -> 0x12e70)
#define MAX_DEBOUNCE_MS       5000u   // upper bound for custom INPUT_EVENT debounce in NV_CFG (0x21)
#define MIN_PULSE_MS          500u    // minimum periodic front-end enable (DIO7) sampling period
#define MAX_PULSE_MS          60000u
#define LEAK_PULSE_SETTLE_MS  10u     // settle delay after raising DIO7 before sampling leak/probe pins
#define MIN_HEARTBEAT_SEC     30u     // minimum runtime heartbeat override (30 s)
#define MAX_HEARTBEAT_SEC     18000u  // 5 h max: strictly below 6 h GW_DOWNLINK_MS so commands never starve
#define MIN_LOW_BAT_WARN_MV   1700u   // configurable floor for experiments; default stays LOW_BAT_WARN_MV
#define MAX_LOW_BAT_WARN_MV   3200u
#define MIN_OTA_MIN_MV        1700u  // configurable floor (below CC1310 1.8 V spec, test-only); default OTA_MIN_MV
#define MAX_OTA_MIN_MV        3000u
#define MIN_BAT_DEBUG_SEC     30u
#define MAX_BAT_DEBUG_SEC     3600u
#define MAX_BAT_DEBUG_BACK_MS 3600000u  // max offline backoff (1 h) for unsecured 0xC5 bat_debug
#define MAX_RX_ON_MS          45000u    // hard battery safety ceiling on continuous RX (> 30 s JOIN_TIMEOUT_MS)
#define SHORT_PRESS_MAX_MS    1000      // short press (40..1000 ms): check-in + 5-min OTA window
#define LONG_PRESS_MS         3040      // stock Ssf_buttonClockCb: 40 ms debounce + 300 x 10 ms ticks while held
#define CONFIRM_MS            60000     // an OTA image that runs this long confirms itself (docs/design/ota.md)
#define LED_BLINK_MS          100u      // standardized LED blink half-period (100 ms ON / 100 ms OFF)
#define OTA_WINDOW_MS         (5u * 60 * 1000)
#define OTA_POLL_EVERY_MS     10000  // in the window: an update staged after the press is still found within this
#if OWS_SENSOR_CONSOLE
#define DIO_BIT(d) ((d) >= 0 && (d) < 32 ? (1u << ((d) & 31)) : 0u)
#define WATCH_DIOS                                                                                                  \
    (0x7FFFu &                                                                                                      \
     ~(DIO_BIT(BOARD_UART_RX) | DIO_BIT(BOARD_UART_TX) | DIO_BIT(BOARD_LED_OK_DIO) | DIO_BIT(BOARD_LED_ERROR_DIO) | \
       DIO_BIT(BOARD_INPUT_EVENT_ENABLE_DIO) | DIO_BIT(BOARD_CLIMATE_PWR_DIO)))
#endif
#ifndef OTA_MIN_MV
#define OTA_MIN_MV 1800  // no flash erase / write below this (CC1310 flash min is 1.8 V; battery_mv() is TX loaded min)
#endif
#define OTA_BAT_HYSTERESIS_MV 150u  // after a battery defer, require OTA_MIN_MV + 150 mV before resuming (#134)
// The battery under load (#75, docs/design/low-battery.md): an old coin cell reads ~2.9 V at rest and sags hundreds of mV
// while a frame goes out, where it browns out. Reports carry the loaded reading (stock samples after each frame,
// FACTS.md R5); the low-battery flag (byte 12) as stock sets it, but cleared again by a fresh cell
#ifndef BOARD_LOW_BAT_WARN_MV
#define BOARD_LOW_BAT_WARN_MV 2625  // stock 0x54: loaded readings below this, LOW_BAT_STREAK in a row, set the flag
#endif
#define LOW_BAT_WARN_MV  BOARD_LOW_BAT_WARN_MV
#define LOW_BAT_STREAK   3
#define LOW_BAT_CLEAR_MV 2800   // a loaded reading at or above this clears it (a new cell; stock latches it forever)
#define LOADED_WINDOW_MS 10000  // frames this close are one exchange: its lowest reading is the one reported

// Persistent items in Page 30 OWNV:
// - NV_SENSOR_JOIN (0x20, 12 B): type, flags (bit 0: gateway ours), PAN, coordinator, short address, 00 00, gw_features
// - NV_CFG (0x21, 8 B): type (0: board default), flags (bit 0: invert INPUT_EVENT), pull (0=up, 1=none, 2=down,
//   0xFF=board default), tx_power_dbm (0: board default, 10/12/14), debounce_ms (LE16, 0: board default),
//   event_pulse_ms (LE16, 0: always on, 500..60000)
// - NV_SENSOR_KEY (0x22, 16 B): the secured link's key from the gateway at the pairing (seclink.h; prototype, #28)
#define NV_SENSOR_JOIN 0x20
#define NV_CFG         0x21
#define NV_SENSOR_KEY  0x22

static void save(void *ctx)
{
    sensor_app_t *a = ctx;
    const sensor_t *s = &a->sensor;
    uint8_t r[12] = {s->cfg.type,
                     s->gw_ours,
                     (uint8_t)s->pan,
                     (uint8_t)(s->pan >> 8),
                     (uint8_t)s->coord,
                     (uint8_t)(s->coord >> 8),
                     (uint8_t)s->short_addr,
                     (uint8_t)(s->short_addr >> 8),
                     0,  // the message counter: no longer kept (RAM only, from 0 at each start: #38)
                     0,
                     (uint8_t)s->gw_features,
                     (uint8_t)(s->gw_features >> 8)};
    if (a->nv_ok) {
        nv_write(&a->nv, NV_SENSOR_JOIN, 0, r, sizeof r);
        uint16_t len;
        if (s->sl.have_key) {
            const uint8_t *k = nv_find(&a->nv, NV_SENSOR_KEY, 0, &len);
            if (!k || len != 16 || memcmp(k, s->sl.key, 16) != 0) {  // written only when it changes: a pairing
                nv_write(&a->nv, NV_SENSOR_KEY, 0, s->sl.key, 16);
            }
        } else if (nv_find(&a->nv, NV_SENSOR_KEY, 0, &len)) {
            nv_delete(&a->nv, NV_SENSOR_KEY, 0);
        }
    }
}

static uint16_t dbm_to_tx_power(uint8_t dbm)
{
    return dbm == 10                                      ? RADIO_TX_POWER_10DBM
           : dbm == 12                                    ? RADIO_TX_POWER_12DBM
           : (dbm == 14 && board_allows_tx_power_14dbm()) ? RADIO_TX_POWER_14DBM
                                                          : board_tx_power();
}

#if OWS_SENSOR_CONSOLE
static uint8_t tx_power_to_dbm(uint16_t p)
{
    return p == RADIO_TX_POWER_10DBM ? 10 : p == RADIO_TX_POWER_12DBM ? 12 : 14;
}
#endif

static void apply_tx_power(const sensor_app_t *a)
{
    radio_set_tx_power(dbm_to_tx_power(a->tx_power_dbm));
}

static uint32_t eff_low_bat_warn_mv(const sensor_app_t *a)
{
    return a->low_bat_warn_mv ? (uint32_t)a->low_bat_warn_mv : (uint32_t)LOW_BAT_WARN_MV;
}

static uint32_t eff_low_bat_clear_mv(const sensor_app_t *a)
{
    return a->low_bat_warn_mv ? (uint32_t)a->low_bat_warn_mv + 150u : (uint32_t)LOW_BAT_CLEAR_MV;
}

static uint32_t eff_ota_min_mv(const sensor_app_t *a)
{
    return a->ota_min_mv ? (uint32_t)a->ota_min_mv : (uint32_t)OTA_MIN_MV;
}

static uint32_t eff_bat_debug_ms(const sensor_app_t *a)
{
    if (!a->sensor.gw_ours) {
        return 0u;  // stock gateways silently drop 0xC5; don't wake or waste battery
    }
    if (a->bat_debug_sec) {
        return a->sensor.low_battery ? 0u : (uint32_t)a->bat_debug_sec * 1000u;
    }
#if OWS_BAT_DEBUG
    return OWS_BAT_DEBUG_MS;
#else
    return 0u;
#endif
}

static void save_cfg_ext(sensor_app_t *a)
{
    if (!a->nv_ok) {
        return;
    }
    if (!a->heartbeat_sec && !a->low_bat_warn_mv && !a->ota_min_mv && !a->bat_debug_sec) {
        uint16_t len;
        if (nv_find(&a->nv, NV_CFG, 1, &len)) {
            nv_delete(&a->nv, NV_CFG, 1);
        }
        return;
    }
    uint8_t r[8] = {(uint8_t)a->heartbeat_sec,          (uint8_t)(a->heartbeat_sec >> 8), (uint8_t)a->low_bat_warn_mv,
                    (uint8_t)(a->low_bat_warn_mv >> 8), (uint8_t)a->ota_min_mv,           (uint8_t)(a->ota_min_mv >> 8),
                    (uint8_t)a->bat_debug_sec,          (uint8_t)(a->bat_debug_sec >> 8)};
    nv_write(&a->nv, NV_CFG, 1, r, sizeof r);
}

static void save_cfg(sensor_app_t *a)
{
    if (!a->nv_ok) {
        return;
    }
    if (!a->cfg_type && !a->event_invert && a->event_pull == INPUT_PULL_DEFAULT && !a->event_debounce_ms &&
        !a->tx_power_dbm && !a->event_pulse_ms) {
        uint16_t len;
        if (nv_find(&a->nv, NV_CFG, 0, &len)) {
            nv_delete(&a->nv, NV_CFG, 0);
        }
        return;
    }
    uint8_t pull =
        (a->event_pull >= BOARD_PULL_UP && a->event_pull <= BOARD_PULL_DOWN) ? (uint8_t)a->event_pull : 0xFFu;
    uint8_t r[8] = {a->cfg_type,
                    a->event_invert ? 1u : 0u,
                    pull,
                    a->tx_power_dbm,
                    (uint8_t)a->event_debounce_ms,
                    (uint8_t)(a->event_debounce_ms >> 8),
                    (uint8_t)a->event_pulse_ms,
                    (uint8_t)(a->event_pulse_ms >> 8)};
    nv_write(&a->nv, NV_CFG, 0, r, sizeof r);
}

// What a stock sensor of the type puts in A3/A5 (FACTS.md §4.3): firmware version, A3 bytes 11-13. Seen:
// v2 contact 0x21 / 2c 01 00, climate 0x0F / 66 00 00, v1 motion 0x19 (its binary), v2 leak 0x06 (its binary).
static void set_type(sensor_t *s, uint8_t type)
{
    static const uint8_t a3[3][3] = {{0x2c, 0x01, 0x00}, {0x66, 0x00, 0x00}, {0x00, 0x00, 0x00}};
    int k = type == SENSOR_CONTACT_V2 ? 0 : type == SENSOR_CLIMATE_V2 ? 1 : 2;
    s->cfg.type = type;
    s->cfg.fw_version = type == SENSOR_CONTACT_V2   ? 0x21
                        : type == SENSOR_CLIMATE_V2 ? 0x0F
                        : type == SENSOR_MOTION_V1  ? 0x19
                        : type == SENSOR_LEAK_V2    ? 0x06
                                                    : 0x10;
    memcpy(s->cfg.a3_extra, a3[k], 3);
}

static void sync_leak_fields(sensor_app_t *a)
{
    bool wet = input_present(INPUT_EVENT) && a->in[INPUT_EVENT].level;
#if BOARD_HAS_PROBE
    bool avail = input_present(INPUT_PROBE_PRESENT) && a->in[INPUT_PROBE_PRESENT].level;
    bool probe_wet = avail && input_present(INPUT_PROBE_EVENT) && a->in[INPUT_PROBE_EVENT].level;
#else
    bool avail = false;
    bool probe_wet = false;
#endif
    a->sensor.leak[0] = wet ? 1u : 0u;
    a->sensor.leak[1] = probe_wet ? 1u : 0u;
    a->sensor.leak[2] = avail ? 1u : 0u;
    a->sensor.state_byte = a->sensor.leak[2];
}

static void sync_probe_input(sensor_app_t *a)
{
#if BOARD_HAS_PROBE
    if (!input_present(INPUT_PROBE_EVENT) || !input_present(INPUT_PROBE_PRESENT)) {
        return;
    }
    bool avail = a->in[INPUT_PROBE_PRESENT].level;
    input_set_probe_enabled(avail);
    if (avail) {
        bool pv = input_level(INPUT_PROBE_EVENT);
        a->in[INPUT_PROBE_EVENT].level = pv;
        a->in[INPUT_PROBE_EVENT].seen = pv;
        a->in[INPUT_PROBE_EVENT].since = a->now_ms;
    } else {
        a->in[INPUT_PROBE_EVENT].level = false;
        a->in[INPUT_PROBE_EVENT].seen = false;
        a->in[INPUT_PROBE_EVENT].since = a->now_ms;
    }
#else
    (void)a;
#endif
}

static void apply_event_cfg(sensor_app_t *a)
{
    input_configure_event(a->event_invert, a->event_pull);
    if (input_present(INPUT_EVENT)) {
        bool v = input_level(INPUT_EVENT);
        a->in[INPUT_EVENT].level = v;
        a->in[INPUT_EVENT].seen = v;
        a->in[INPUT_EVENT].since = a->now_ms;
        if (a->sensor.cfg.type == SENSOR_LEAK_V2) {
            sync_leak_fields(a);
        } else {
            a->sensor.state_byte = v;
        }
    }
}

static void restore_cfg(sensor_app_t *a)
{
    uint16_t len;
    const uint8_t *r = nv_find(&a->nv, NV_CFG, 0, &len);
    if (r && len == 8) {
        a->cfg_type = r[0];
        a->event_invert = (r[1] & 1u) != 0;
        a->event_pull = r[2] <= BOARD_PULL_DOWN ? (int)r[2] : INPUT_PULL_DEFAULT;
        a->tx_power_dbm = (r[3] == 10 || r[3] == 12 || (r[3] == 14 && board_allows_tx_power_14dbm())) ? r[3] : 0;
        uint16_t db = (uint16_t)(r[4] | ((uint16_t)r[5] << 8));
        a->event_debounce_ms = db <= MAX_DEBOUNCE_MS ? db : 0;
        uint16_t pulse = (uint16_t)(r[6] | ((uint16_t)r[7] << 8));
        a->event_pulse_ms = (pulse >= MIN_PULSE_MS && pulse <= MAX_PULSE_MS) ? pulse : 0;
        input_configure_event(a->event_invert, a->event_pull);
        if (a->cfg_type) {
            set_type(&a->sensor, a->cfg_type);
        }
    }
    const uint8_t *e = nv_find(&a->nv, NV_CFG, 1, &len);
    if (e && len == 8) {
        uint16_t hb = (uint16_t)(e[0] | ((uint16_t)e[1] << 8));
        uint16_t lb = (uint16_t)(e[2] | ((uint16_t)e[3] << 8));
        uint16_t om = (uint16_t)(e[4] | ((uint16_t)e[5] << 8));
        uint16_t bd = (uint16_t)(e[6] | ((uint16_t)e[7] << 8));
        a->heartbeat_sec = (hb >= MIN_HEARTBEAT_SEC && hb <= MAX_HEARTBEAT_SEC) ? hb : 0;
        a->low_bat_warn_mv = (lb >= MIN_LOW_BAT_WARN_MV && lb <= MAX_LOW_BAT_WARN_MV) ? lb : 0;
        a->ota_min_mv = (om >= MIN_OTA_MIN_MV && om <= MAX_OTA_MIN_MV) ? om : 0;
        a->bat_debug_sec = (bd >= MIN_BAT_DEBUG_SEC && bd <= MAX_BAT_DEBUG_SEC) ? bd : 0;
        a->sensor.cfg.heartbeat_ms = a->heartbeat_sec ? (uint32_t)a->heartbeat_sec * 1000u : 0u;
    }
}

static void restore(sensor_app_t *a)
{
    uint16_t len;
    const uint8_t *r = nv_find(&a->nv, NV_SENSOR_JOIN, 0, &len);
    if (!r || len != 12) {
        return;
    }
    uint16_t pan = (uint16_t)(r[2] | r[3] << 8);
    if (pan == a->sensor.cfg.never_pan || (a->sensor.cfg.only_pan && pan != a->sensor.cfg.only_pan)) {
        return;  // not a PAN this build refuses, nor another PAN when pinned by only_pan
    }
    set_type(&a->sensor, a->cfg_type ? a->cfg_type : r[0]);
    // r[8..9], the counter of older images, is ignored: it starts from 0 at each start (#38)
    sensor_restore(&a->sensor, pan, (uint16_t)(r[4] | r[5] << 8), (uint16_t)(r[6] | r[7] << 8), 0, a->now_ms);
    a->sensor.gw_ours = r[1] & 1;
    a->sensor.gw_features = (uint16_t)(r[10] | r[11] << 8);
    const uint8_t *k = nv_find(&a->nv, NV_SENSOR_KEY, 0, &len);
    if (k && len == 16) {  // the secured link: a new session at its first report (seclink.h)
        memcpy(a->sensor.sl.key, k, 16);
        a->sensor.sl.have_key = true;
    }
#ifdef OWS_MIGRATE_NET_KEY
    // Transient migration build only: derive K_sensor once from the compile-time K_net, persist to NV,
    // and enable A6_OURS_SECURE so an already-paired pre-seclink sensor upgrades without pressing its button.
    if (!a->sensor.sl.have_key && a->sensor.state == SENSOR_JOINED) {
        static const uint8_t mk[16] = OWS_MIGRATE_NET_KEY;
        sl_sensor_key(mk, a->sensor.cfg.mac, a->sensor.sl.key);
        a->sensor.sl.have_key = true;
        a->sensor.gw_ours = true;
        a->sensor.gw_features |= A6_OURS_INFO | A6_OURS_CMD | A6_OURS_SECURE;
        save(a);
    }
#endif
}

static uint8_t mv_to_raw(uint32_t mv)  // the reports' battery byte: 1/32 V
{
    uint32_t r = mv * 32 / 1000;
    return (uint8_t)(r > 255 ? 255 : r);
}

// After a frame: what the battery read under its load
static void battery_loaded(sensor_app_t *a, uint32_t mv)
{
    if (!mv) {
        return;
    }
    uint32_t now = clock_now_ms();
    bool new_exchange = !a->have_loaded || now - a->loaded_at_ms > LOADED_WINDOW_MS;
    if (new_exchange || mv < a->loaded_mv) {
        a->loaded_mv = mv;
    }
    a->have_loaded = true;
    a->loaded_at_ms = now;
    a->last_loaded_mv = mv;
    a->sensor.battery_raw = mv_to_raw(a->loaded_mv);
    if (mv < eff_low_bat_warn_mv(a)) {
        if (a->low_streak < LOW_BAT_STREAK) {
            a->low_streak++;
        }
        if (a->low_streak >= LOW_BAT_STREAK) {
            a->sensor.low_battery = true;
        }
    } else {
        a->low_streak = 0;
        if (mv >= eff_low_bat_clear_mv(a)) {
            a->sensor.low_battery = false;
        }
    }
}

// The battery for decisions (the OTA gate): the lower of idle and the last frame's loaded reading
static uint32_t battery_mv(const sensor_app_t *a)
{
#if OWS_SENSOR_CONSOLE
    if (a->fake_bat_mv) {
        return a->fake_bat_mv;
    }
#endif
    uint32_t idle = chip_battery_mv();
    return a->have_loaded && a->last_loaded_mv < idle ? a->last_loaded_mv : idle;
}

static bool is_event_input(int input)
{
#if BOARD_HAS_PROBE
    return input == INPUT_EVENT || input == INPUT_PROBE_EVENT || input == INPUT_PROBE_PRESENT;
#else
    return input == INPUT_EVENT;
#endif
}

#if BOARD_HAS_PULSE
static bool event_inputs_debouncing(const sensor_app_t *a)
{
    for (int i = 0; i < INPUT_COUNT; i++) {
        if (!is_event_input(i) || !input_present(i)) {
            continue;
        }
#if BOARD_HAS_PROBE
        if (i == INPUT_PROBE_EVENT && input_present(INPUT_PROBE_PRESENT) && !a->in[INPUT_PROBE_PRESENT].level) {
            continue;
        }
#endif
        if (a->in[i].seen != a->in[i].level) {
            return true;
        }
    }
    return false;
}

static bool pulse_mode_can_sleep(const sensor_app_t *a)
{
    return a->event_pulse_ms != 0 && a->sensor.state == SENSOR_JOINED && !board_console_awake() &&
           !(input_present(INPUT_BUTTON) && a->in[INPUT_BUTTON].level) && !a->watch_until && !a->ota_window &&
           !sensor_listening(&a->sensor);
}
#endif

static void update_event_power(sensor_app_t *a)
{
    bool want = a->sensor.state != SENSOR_IDLE || board_console_awake() ||
                (input_present(INPUT_BUTTON) && a->in[INPUT_BUTTON].level);
    if (want != a->event_powered) {
        a->event_powered = want;
        input_set_event_power(want);
    }
}

static void pulse_prepare(sensor_app_t *a)
{
#if BOARD_HAS_PULSE
    if (!pulse_mode_can_sleep(a)) {
        if (a->event_pulse_active || (a->event_pulse_ms && !a->event_powered)) {
            a->event_pulse_active = false;
            a->event_pulse_settled = false;
            if (!a->event_blanked) {
                input_set_event_irq(true);
            }
        }
        update_event_power(a);
#if BOARD_HAS_PROBE
        if (a->event_powered && input_present(INPUT_PROBE_PRESENT) && input_present(INPUT_PROBE_EVENT)) {
            input_set_probe_enabled(a->in[INPUT_PROBE_PRESENT].level);
        }
#endif
        return;
    }
    if (!a->event_powered) {
        if ((int32_t)(a->now_ms - a->event_pulse_at) >= 0) {
            a->event_pulse_active = true;
            a->event_pulse_settled = false;
            a->event_pulse_at = a->now_ms + LEAK_PULSE_SETTLE_MS;
            a->event_powered = true;
            input_set_event_power(true);
        }
    } else if (a->event_pulse_active && !a->event_pulse_settled && (int32_t)(a->now_ms - a->event_pulse_at) >= 0) {
        a->event_pulse_settled = true;
#if BOARD_HAS_PROBE
        if (input_present(INPUT_PROBE_PRESENT) && input_present(INPUT_PROBE_EVENT)) {
            input_set_probe_enabled(a->in[INPUT_PROBE_PRESENT].level);
        }
#endif
    }
#else
    update_event_power(a);
#endif
}

static void pulse_finish(sensor_app_t *a)
{
#if BOARD_HAS_PULSE
    if (pulse_mode_can_sleep(a)) {
        if (a->event_powered && (!a->event_pulse_active || a->event_pulse_settled) && !event_inputs_debouncing(a)) {
            input_set_event_irq(false);
#if BOARD_HAS_PROBE
            input_set_probe_enabled(false);
#endif
            a->event_powered = false;
            input_set_event_power(false);
            a->event_pulse_active = false;
            a->event_pulse_settled = false;
            a->event_pulse_at = a->now_ms + a->event_pulse_ms;
        }
    } else {
        update_event_power(a);
    }
#else
    update_event_power(a);
#endif
}

static void blank_event_input(sensor_app_t *a, uint32_t ms)
{
    uint32_t until = a->now_ms + ms;
    if (!a->event_blanked || (int32_t)(until - a->event_blank_until) > 0) {
        a->event_blank_until = until;
    }
    if (!a->event_blanked) {
        a->event_blanked = true;
        input_set_event_irq(false);
    }
}

static void radio_send(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
#if OWS_PASSIVE
    (void)ctx, (void)frame, (void)len, (void)gap_us;
#else
    sensor_app_t *a = ctx;
    if (a->sensor.cfg.type == SENSOR_MOTION_V1) {
        blank_event_input(a, PIR_TX_BLANK_MS);
    }
    radio_tx(frame, len, gap_us);
    uint32_t tx_min = radio_tx_min_mv();
    battery_loaded(ctx, tx_min);
    a->dbg_tx_count++;
    a->dbg_tx_min_mv = (uint16_t)tx_min;
    a->dbg_tx_post_mv = (uint16_t)chip_battery_mv();
#endif
}

#ifndef OWS_BAT_DEBUG
#define OWS_BAT_DEBUG 0
#endif
#ifndef OWS_BAT_DEBUG_MS
#define OWS_BAT_DEBUG_MS 30000u  // 30 seconds between battery profiler debug packets
#endif

static void send_bat_debug(sensor_app_t *a, uint32_t delay_ms)
{
    uint8_t d[16] = {0};
    uint32_t idle = chip_battery_mv();
    int t = chip_temperature_c();
    uint32_t fmin = chip_flash_min_mv();
    d[0] = 0x01;  // battery profiler tag
    d[1] = (uint8_t)(idle >> 8);
    d[2] = (uint8_t)idle;
    d[3] = (uint8_t)(a->dbg_tx_min_mv >> 8);
    d[4] = (uint8_t)a->dbg_tx_min_mv;
    d[5] = (uint8_t)(a->dbg_tx_post_mv >> 8);
    d[6] = (uint8_t)a->dbg_tx_post_mv;
    d[7] = (uint8_t)(fmin >> 8);
    d[8] = (uint8_t)fmin;
    d[9] = (uint8_t)(a->dbg_tx_count >> 8);
    d[10] = (uint8_t)a->dbg_tx_count;
    d[11] = (uint8_t)(int8_t)t;
    d[12] = (uint8_t)((a->sensor.low_battery ? 1u : 0u) | (a->have_loaded ? 2u : 0u));
    sensor_send_debug(&a->sensor, d, sizeof d, delay_ms, a->now_ms);
}

// Non-blocking LED patterns on battery boards (DESIGN.md §9.1, matching stock Ssf_ledBlink(period_ms, count));
// mains/bench boards keep their OK LED steadily on.
static void led_blink(sensor_app_t *a, uint16_t half_ms, uint8_t count)
{
    if (!board_battery() || !count || !half_ms) {
        return;
    }
    board_led(BOARD_LED_OK, 1);
    a->led_on = true;
    a->led_half_ms = half_ms;
    a->led_edges = (uint8_t)(2u * count - 1u);
    a->led_at = a->now_ms + half_ms;
}

static void on_joined(void *ctx, bool ok)
{
    sensor_app_t *a = ctx;
    sensor_t *s = &a->sensor;
#if OWS_SENSOR_CONSOLE
    char m[64];
#endif
    if (ok) {
#if OWS_SENSOR_CONSOLE
        snprintf(m, sizeof m, "joined %04X %04X %04X%s\r\n", s->pan, s->coord, s->short_addr,
                 s->gw_ours ? ", gateway ours" : "");
#endif
        led_blink(a, LED_BLINK_MS, 3);
#if BOARD_HAS_CLIMATE
        if (climate_present() && s->cfg.type == SENSOR_CLIMATE_V2 && !a->climate_sampling) {
            a->climate_at = a->now_ms + CLIMATE_SAMPLE_MS;
        }
#endif
    } else {
#if OWS_SENSOR_CONSOLE
        snprintf(m, sizeof m, "join failed\r\n");
#endif
        led_blink(a, LED_BLINK_MS, 4);
    }
#if OWS_SENSOR_CONSOLE
    uart_puts(m);
#endif
    if (!ok && a->was.active) {  // a re-pairing nobody answered: the network and secured key it had
        sensor_restore(s, a->was.pan, a->was.coord, a->was.short_addr, a->was.counter, a->now_ms);
        s->gw_ours = a->was.gw_ours;
        s->gw_features = a->was.gw_features;
        if (a->was.sl_have_key) {
            memcpy(s->sl.key, a->was.sl_key, sizeof s->sl.key);
            s->sl.have_key = true;
        }
        save(a);
#if OWS_SENSOR_CONSOLE
        uart_puts("back on the network it had\r\n");
#endif
    }
    a->was.active = false;
}

// --- OTA (docs/design/ota.md) ---

static void ota_open_window(sensor_app_t *a)
{
    a->ota_window = true;
    a->ota_window_until = a->now_ms + OTA_WINDOW_MS;
    a->next_ota_poll = a->now_ms + OTA_POLL_EVERY_MS;
}

static void ota_close_window(sensor_app_t *a)
{
    a->ota_window = false;
}

static uint8_t ota_offer(void *ctx, sensor_ota_offer_t *o)
{
    sensor_app_t *a = ctx;
    uint32_t mv = battery_mv(a);  // the lower of idle and loaded (#75)
    uint32_t min_mv = eff_ota_min_mv(a) + (a->ota_bat_deferred ? OTA_BAT_HYSTERESIS_MV : 0u);
    int slot = boot_running_slot();
    o->slot = slot == 0 ? 1 : 0;  // the build for the slot not running
    bool sec = a->sensor.sl.have_key && a->sensor.gw_ours && (a->sensor.gw_features & A6_OURS_SECURE);
    bool low_bat = false;
    const char *why = slot < 0                               ? "not a slot image"
                      : sec && !o->sealed                    ? "unsealed offer"
                      : o->board_id != boot_board()          ? "another board"
                      : o->version <= boot_running_version() ? "not newer"
                                                             : NULL;
    if (!why && mv < min_mv) {
        why = "battery low";
        low_bat = true;
    }
    a->ota_has_table = false;
    if (!why) {
        a->ota_offer_size = o->size[o->slot];
        a->ota_offer_crc = o->crc[o->slot];
        a->ota_offer_version = o->version;
        a->ota_offer_slot = o->slot;
        const uint8_t *slot_flash = boot_update_flash();
        if (slot_hash_can_resume(slot_flash, o->slot, o->board_id, o->version, o->size[o->slot], o->crc[o->slot])) {
            a->ota_has_table = true;
            o->start_offset = slot_hash_next_needed(slot_flash, SLOT_IMAGE_OFFSET + o->size[o->slot], 0);
        }
    }
#if OWS_SENSOR_CONSOLE
    char m[112];
    if (!why && o->start_offset) {
        snprintf(m, sizeof m, "ota offer %lu, slot %c, %lu bytes: resume at %lu\r\n", (unsigned long)o->version,
                 "AB"[o->slot], (unsigned long)o->size[o->slot], (unsigned long)o->start_offset);
    } else {
        snprintf(m, sizeof m, "ota offer %lu, slot %c, %lu bytes: %s\r\n", (unsigned long)o->version, "AB"[o->slot],
                 (unsigned long)o->size[o->slot], why ? why : "taken");
    }
    uart_puts(m);
#endif
    if (!why) {
        led_blink(a, LED_BLINK_MS, 3);
        return OTA_DONE_OK;
    }
    if (low_bat) {
        a->sensor.ota.detail = (uint16_t)mv;
        return OTA_DEFERRED_BATTERY;
    }
    return OTA_DONE_REFUSED;
}

static uint8_t ota_write(void *ctx, uint32_t off, const uint8_t *data, size_t len, uint32_t *next_off)
{
    sensor_app_t *a = ctx;
    uint32_t mv = battery_mv(a);
    if (mv < eff_ota_min_mv(a)) {
#if OWS_SENSOR_CONSOLE
        uart_puts("ota deferred: battery low\r\n");
#endif
        a->ota_bat_deferred = true;
        a->sensor.ota.detail = (uint16_t)mv;
        return OTA_DEFERRED_BATTERY;
    }
    uint32_t total = SLOT_IMAGE_OFFSET + a->ota_offer_size;
    const uint8_t *slot_flash = boot_update_flash();
    uint32_t boundary = (off / BOOT_PAGE + 1u) * BOOT_PAGE;
    if (a->ota_has_table && off + len > boundary) {
        // Block straddles a 4 KB page boundary: finish current page first, then hash-check the next page before erasing
        size_t tail = boundary - off;
        if (!boot_update_write(off, data, tail)) {
            return OTA_DONE_FLASH;
        }
        uint32_t skip = slot_hash_next_needed(slot_flash, total, (uint8_t)(boundary / BOOT_PAGE));
        if (skip > boundary) {
            *next_off = skip;
            return OTA_DONE_OK;
        }
        return boot_update_write(boundary, data + tail, len - tail) ? OTA_DONE_OK : OTA_DONE_FLASH;
    }
    if (!boot_update_write(off, data, len)) {
        return OTA_DONE_FLASH;
    }
    if (!a->ota_has_table && off < SLOT_IMAGE_OFFSET && off + len >= SLOT_IMAGE_OFFSET && slot_flash &&
        slot_hash_has_marker(slot_flash)) {
        if (!slot_hash_can_resume(slot_flash, a->ota_offer_slot, boot_board(), a->ota_offer_version, a->ota_offer_size,
                                  a->ota_offer_crc)) {
            return OTA_DONE_BAD_CRC;
        }
        a->ota_has_table = true;
    }
    if (a->ota_has_table && off + len < total && (off + len) % BOOT_PAGE == 0) {
        *next_off = slot_hash_next_needed(slot_flash, total, (uint8_t)((off + len) / BOOT_PAGE));
    }
    return OTA_DONE_OK;
}

static uint8_t ota_check(void *ctx, const sensor_ota_offer_t *o)
{
    (void)ctx;
    if (!boot_update_ok(o->version)) {
        return OTA_DONE_BAD_CRC;
    }
    const uint8_t *slot_flash = boot_update_flash();
    if (!slot_flash) {
        return OTA_DONE_BAD_CRC;
    }
    const slot_header_t *h = (const slot_header_t *)(const void *)slot_flash;
    if (h->size != o->size[o->slot] || h->crc != o->crc[o->slot]) {
        return OTA_DONE_BAD_CRC;
    }
    if (slot_hash_has_marker(slot_flash) && !slot_hash_header_valid(slot_flash, o->size[o->slot])) {
        return OTA_DONE_BAD_CRC;
    }
    return OTA_DONE_OK;
}

static void ota_end(void *ctx, uint8_t status)
{
    sensor_app_t *a = ctx;
#if OWS_SENSOR_CONSOLE
    char m[48];
    snprintf(m, sizeof m, "ota %s\r\n",
             status == OTA_DONE_OK            ? "done, restarting"
             : status == OTA_DONE_BAD_CRC     ? "failed: bad CRC"
             : status == OTA_DONE_REFUSED     ? "refused"
             : status == OTA_DONE_GAVE_UP     ? "failed: no blocks"
             : status == OTA_DEFERRED_BATTERY ? "deferred: battery low"
                                              : "failed: flash");
    uart_puts(m);
#endif
    if (status == OTA_DONE_OK) {
        a->ota_bat_deferred = false;
    }
    if (status != OTA_DONE_REFUSED) {
        ota_close_window(a);
    }
    if (status != OTA_DONE_OK) {
        if (status != OTA_DONE_REFUSED && status != OTA_DEFERRED_BATTERY && !a->led_edges) {
            led_blink(a, LED_BLINK_MS, 4);
        }
        return;
    }
#if OWS_SENSOR_CONSOLE
    uart_flush();
#endif
    chip_reset();  // the boot selector takes the new image, on probation
}

static bool get_ows_info(void *ctx, uint32_t *board_id, uint32_t *version, int8_t *slot, bool *confirmed,
                         bool *ota_window)
{
    const sensor_app_t *a = ctx;
    *board_id = boot_board();
    *version = boot_running_version();
    *slot = (int8_t)boot_running_slot();
    *confirmed = a->confirmed;
    *ota_window = a->ota_window;
    return true;
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static bool valid_sensor_type(uint8_t t)
{
    return t == 0 || t == SENSOR_CONTACT_V1 || t == SENSOR_MOTION_V1 || t == SENSOR_LEAK_V2 || t == SENSOR_CLIMATE_V2 ||
           t == SENSOR_CONTACT_V2 || t == SENSOR_MOTION_V2;
}

static uint16_t clamp_u16(uint16_t v, uint16_t lo, uint16_t hi)
{
    return v == 0 ? 0 : (v < lo ? lo : (v > hi ? hi : v));
}

// Packs one compact BE TLV entry for `id` into out[*out_len..OWS_CMD_ACK_MAX_DATA].
// Unsupported IDs emit a 1-byte header with size_code = 0. Returns false if it does not fit.
static bool cfg_pack_param(const sensor_app_t *a, uint8_t id, uint8_t *out, uint8_t *out_len)
{
    uint8_t sz = OWS_TLV_SZ_0;
    uint16_t v16 = 0;
    uint8_t v8 = 0;
    switch (id) {
        case OWS_CFG_TYPE:
            sz = OWS_TLV_SZ_1;
            v8 = a->cfg_type;
            break;
        case OWS_CFG_INVERT:
            sz = OWS_TLV_SZ_1;
            v8 = a->event_invert ? 1u : 0u;
            break;
        case OWS_CFG_PULL:
            sz = OWS_TLV_SZ_1;
            v8 = (a->event_pull >= BOARD_PULL_UP && a->event_pull <= BOARD_PULL_DOWN) ? (uint8_t)a->event_pull : 0xFFu;
            break;
        case OWS_CFG_DEBOUNCE_MS:
            sz = OWS_TLV_SZ_2;
            v16 = a->event_debounce_ms;
            break;
#if BOARD_HAS_PULSE
        case OWS_CFG_PULSE_MS:
            sz = OWS_TLV_SZ_2;
            v16 = a->event_pulse_ms;
            break;
#endif
        case OWS_CFG_TX_POWER_DBM:
            sz = OWS_TLV_SZ_1;
            v8 = a->tx_power_dbm;
            break;
        case OWS_CFG_LOW_BAT_WARN_MV:
            sz = OWS_TLV_SZ_2;
            v16 = a->low_bat_warn_mv;
            break;
        case OWS_CFG_OTA_MIN_MV:
            sz = OWS_TLV_SZ_2;
            v16 = a->ota_min_mv;
            break;
        case OWS_CFG_HEARTBEAT_SEC:
            sz = OWS_TLV_SZ_2;
            v16 = a->heartbeat_sec;
            break;
        case OWS_CFG_BAT_DEBUG_SEC:
            sz = OWS_TLV_SZ_2;
            v16 = a->bat_debug_sec;
            break;
        default:
            sz = OWS_TLV_SZ_0;
            break;
    }
    uint8_t vlen = OWS_TLV_LEN(sz);
    if ((size_t)(*out_len) + 1u + vlen > OWS_CMD_ACK_MAX_DATA) {
        return false;
    }
    out[(*out_len)++] = OWS_TLV_HDR(sz, id);
    if (sz == OWS_TLV_SZ_1) {
        out[(*out_len)++] = v8;
    } else if (sz == OWS_TLV_SZ_2) {
        put_be16(out + *out_len, v16);
        *out_len = (uint8_t)(*out_len + 2u);
    }
    return true;
}

static uint8_t cfg_list_cmd(const uint8_t *data, uint8_t len, uint8_t *out, uint8_t *out_len)
{
    if (len > 1) {
        return OWS_CMD_BAD_ARG;
    }
    uint8_t start_id = len == 1 ? (data[0] & 0x3Fu) : 0u;
    static const uint8_t supported[] = {
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TYPE),          OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_INVERT),
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_PULL),          OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_DEBOUNCE_MS),
#if BOARD_HAS_PULSE
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_PULSE_MS),
#endif
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TX_POWER_DBM),  OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_LOW_BAT_WARN_MV),
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_OTA_MIN_MV),    OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC),
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_BAT_DEBUG_SEC), OWS_TLV_HDR(OWS_TLV_SZ_0, OWS_CFG_RESET_ALL),
    };
    for (size_t i = 0; i < sizeof supported && *out_len < OWS_CMD_ACK_MAX_DATA; i++) {
        if (OWS_TLV_ID(supported[i]) >= start_id) {
            out[(*out_len)++] = supported[i];
        }
    }
    return OWS_CMD_OK;
}

static uint8_t cfg_get_cmd(const sensor_app_t *a, const uint8_t *data, uint8_t len, uint8_t *out, uint8_t *out_len)
{
    if (len == 0) {
        return OWS_CMD_BAD_ARG;
    }
    for (uint8_t i = 0; i < len; i++) {
        uint8_t id = OWS_TLV_ID(data[i]);
        if (!cfg_pack_param(a, id, out, out_len)) {
            break;  // reply full: host requests remaining IDs in a follow-up CFG_GET
        }
    }
    return OWS_CMD_OK;
}

typedef struct {
    uint8_t cfg_type;
    bool event_invert;
    int event_pull;
    uint16_t event_debounce_ms;
    uint8_t tx_power_dbm;
    uint16_t event_pulse_ms;
    uint16_t heartbeat_sec;
    uint16_t low_bat_warn_mv;
    uint16_t ota_min_mv;
    uint16_t bat_debug_sec;
} cfg_stage_t;

static uint8_t cfg_set_cmd(sensor_app_t *a, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                           uint8_t *out_len)
{
    bool sec = a->sensor.sl.have_key && a->sensor.gw_ours && (a->sensor.gw_features & A6_OURS_SECURE);
    if (sec && !sealed) {
        return OWS_CMD_REFUSED;
    }
    if (len == 0) {
        return OWS_CMD_BAD_ARG;
    }
    cfg_stage_t st = {
        a->cfg_type,       a->event_invert,  a->event_pull,      a->event_debounce_ms, a->tx_power_dbm,
        a->event_pulse_ms, a->heartbeat_sec, a->low_bat_warn_mv, a->ota_min_mv,        a->bat_debug_sec,
    };
    uint8_t seen_ids[16];
    uint8_t n_seen = 0;
    size_t pos = 0;
    while (pos < len) {
        uint8_t hdr = data[pos++];
        if (hdr == OWS_TLV_ESCAPE) {
            if (pos + 2 > len) {
                return OWS_CMD_BAD_ARG;
            }
            uint8_t ext_len = data[pos + 1];
            pos += 2;
            if (pos + ext_len > len) {
                return OWS_CMD_BAD_ARG;
            }
            pos += ext_len;
            continue;  // unknown extended ID: skip cleanly
        }
        uint8_t sz = OWS_TLV_SIZE_CODE(hdr);
        uint8_t id = OWS_TLV_ID(hdr);
        uint8_t vlen = OWS_TLV_LEN(sz);
        if (pos + vlen > len) {
            return OWS_CMD_BAD_ARG;
        }
        const uint8_t *val = data + pos;
        pos += vlen;
        if (n_seen < sizeof seen_ids) {
            seen_ids[n_seen++] = id;
        }
        switch (id) {
            case OWS_CFG_TYPE:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                    return OWS_CMD_BAD_ARG;
                }
                {
                    uint8_t t = sz == OWS_TLV_SZ_0 ? 0u : val[0];
                    if (!valid_sensor_type(t)) {
                        return OWS_CMD_BAD_ARG;
                    }
                    uint8_t eff = t ? t : OWS_SENSOR_TYPE;
                    if (eff != a->sensor.cfg.type && a->sensor.state != SENSOR_IDLE && !a->sensor.gw_ours) {
                        return OWS_CMD_REFUSED;
                    }
                    st.cfg_type = t;
                }
                break;
            case OWS_CFG_INVERT:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                    return OWS_CMD_BAD_ARG;
                }
                if (sz == OWS_TLV_SZ_1 && val[0] > 1u) {
                    return OWS_CMD_BAD_ARG;
                }
                st.event_invert = sz == OWS_TLV_SZ_1 && val[0] == 1u;
                break;
            case OWS_CFG_PULL:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                    return OWS_CMD_BAD_ARG;
                }
                if (sz == OWS_TLV_SZ_0 || val[0] == 0xFFu) {
                    st.event_pull = INPUT_PULL_DEFAULT;
                } else if (val[0] <= BOARD_PULL_DOWN) {
                    st.event_pull = (int)val[0];
                } else {
                    return OWS_CMD_BAD_ARG;
                }
                break;
            case OWS_CFG_DEBOUNCE_MS:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                    return OWS_CMD_BAD_ARG;
                }
                st.event_debounce_ms = sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(get_be16(val), 1u, MAX_DEBOUNCE_MS);
                break;
#if BOARD_HAS_PULSE
            case OWS_CFG_PULSE_MS:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                    return OWS_CMD_BAD_ARG;
                }
                st.event_pulse_ms = sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(get_be16(val), MIN_PULSE_MS, MAX_PULSE_MS);
                break;
#endif
            case OWS_CFG_TX_POWER_DBM:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                    return OWS_CMD_BAD_ARG;
                }
                if (sz == OWS_TLV_SZ_0 || val[0] == 0u) {
                    st.tx_power_dbm = 0u;
                } else if (val[0] == 10u || val[0] == 12u) {
                    st.tx_power_dbm = val[0];
                } else if (val[0] == 14u) {
                    st.tx_power_dbm = board_allows_tx_power_14dbm() ? 14u : 12u;
                } else {
                    return OWS_CMD_BAD_ARG;
                }
                break;
            case OWS_CFG_LOW_BAT_WARN_MV:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                    return OWS_CMD_BAD_ARG;
                }
                st.low_bat_warn_mv =
                    sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(get_be16(val), MIN_LOW_BAT_WARN_MV, MAX_LOW_BAT_WARN_MV);
                break;
            case OWS_CFG_OTA_MIN_MV:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                    return OWS_CMD_BAD_ARG;
                }
                st.ota_min_mv = sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(get_be16(val), MIN_OTA_MIN_MV, MAX_OTA_MIN_MV);
                break;
            case OWS_CFG_HEARTBEAT_SEC:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                    return OWS_CMD_BAD_ARG;
                }
                st.heartbeat_sec =
                    sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(get_be16(val), MIN_HEARTBEAT_SEC, MAX_HEARTBEAT_SEC);
                break;
            case OWS_CFG_BAT_DEBUG_SEC:
                if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                    return OWS_CMD_BAD_ARG;
                }
                st.bat_debug_sec =
                    sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(get_be16(val), MIN_BAT_DEBUG_SEC, MAX_BAT_DEBUG_SEC);
                break;
            case OWS_CFG_RESET_ALL:
                if (sz != OWS_TLV_SZ_0) {
                    return OWS_CMD_BAD_ARG;
                }
                if (a->cfg_type && a->sensor.state != SENSOR_IDLE && !a->sensor.gw_ours) {
                    return OWS_CMD_REFUSED;
                }
                memset(&st, 0, sizeof st);
                st.event_pull = INPUT_PULL_DEFAULT;
                break;
            default:
                break;  // unsupported param_id: ignored, echoed with size_code = 0
        }
    }

    bool dirty0 = st.cfg_type != a->cfg_type || st.event_invert != a->event_invert || st.event_pull != a->event_pull ||
                  st.event_debounce_ms != a->event_debounce_ms || st.tx_power_dbm != a->tx_power_dbm ||
                  st.event_pulse_ms != a->event_pulse_ms;
    bool dirty1 = st.heartbeat_sec != a->heartbeat_sec || st.low_bat_warn_mv != a->low_bat_warn_mv ||
                  st.ota_min_mv != a->ota_min_mv || st.bat_debug_sec != a->bat_debug_sec;

    if (dirty0 || dirty1) {
        // Guard flash write using the PRE-UPDATE voltage floor so a CFG_SET can never authorize itself.
        if (battery_mv(a) < eff_ota_min_mv(a)) {
            return OWS_CMD_REFUSED;
        }
        bool type_changed = st.cfg_type != a->cfg_type;
        bool event_changed = st.event_invert != a->event_invert || st.event_pull != a->event_pull || type_changed;
        bool tx_changed = st.tx_power_dbm != a->tx_power_dbm;
        bool pulse_changed = st.event_pulse_ms != a->event_pulse_ms;
        bool hb_changed = st.heartbeat_sec != a->heartbeat_sec;
        bool dbg_changed = st.bat_debug_sec != a->bat_debug_sec;

        a->cfg_type = st.cfg_type;
        a->event_invert = st.event_invert;
        a->event_pull = st.event_pull;
        a->event_debounce_ms = st.event_debounce_ms;
        a->tx_power_dbm = st.tx_power_dbm;
        a->event_pulse_ms = st.event_pulse_ms;
        a->heartbeat_sec = st.heartbeat_sec;
        a->low_bat_warn_mv = st.low_bat_warn_mv;
        a->ota_min_mv = st.ota_min_mv;
        a->bat_debug_sec = st.bat_debug_sec;

        if (dirty0) {
            save_cfg(a);
        }
        if (dirty1) {
            save_cfg_ext(a);
        }
        if (tx_changed) {
            apply_tx_power(a);
        }
        if (type_changed) {
            set_type(&a->sensor, a->cfg_type ? a->cfg_type : OWS_SENSOR_TYPE);
        }
        if (event_changed) {
            apply_event_cfg(a);
        }
        if (pulse_changed) {
            a->event_pulse_active = false;
            a->event_pulse_settled = false;
            if (!a->event_pulse_ms && !a->event_blanked) {
                input_set_event_irq(true);
            }
        }
        if (hb_changed || (type_changed && !a->heartbeat_sec)) {
            sensor_set_heartbeat_ms(&a->sensor, a->heartbeat_sec ? (uint32_t)a->heartbeat_sec * 1000u : 0u, a->now_ms);
        }
        if (dbg_changed && a->bat_debug_sec) {
            a->next_bat_debug_ms = a->now_ms + (uint32_t)a->bat_debug_sec * 1000u;
        }
        if (type_changed && a->sensor.state == SENSOR_JOINED) {
            sensor_request_ows_info(&a->sensor, 250, a->now_ms);
            sensor_status(&a->sensor, a->now_ms);
        }
    }

    for (uint8_t i = 0; i < n_seen; i++) {
        if (!cfg_pack_param(a, seen_ids[i], out, out_len)) {
            break;
        }
    }
    return OWS_CMD_OK;
}

static uint8_t on_ows_cmd(void *ctx, uint8_t op, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                          uint8_t *out_len, bool *after_ack)
{
    sensor_app_t *a = ctx;
    switch (op) {
        case OWS_CMD_IDENTIFY: {
            if (len > 1) {
                return OWS_CMD_BAD_ARG;
            }
            uint8_t sec = len == 1 && data[0] ? data[0] : 5u;
            if (sec > 30u) {
                sec = 30u;
            }
            // Blink BOARD_LED_OK at 2 Hz; odd edge count turns LED off on battery boards, even keeps it on for mains.
            board_led(BOARD_LED_OK, 1);
            a->led_on = true;
            a->led_half_ms = 250;
            a->led_edges = (uint8_t)(board_battery() ? (4u * sec - 1u) : (4u * sec));
            a->led_at = a->now_ms + 250u;
#if OWS_SENSOR_CONSOLE
            uart_puts("cmd identify\r\n");
#endif
            return OWS_CMD_OK;
        }
        case OWS_CMD_REBOOT:
            if (len != 0) {
                return OWS_CMD_BAD_ARG;
            }
            *after_ack = true;
            return OWS_CMD_OK;
        case OWS_CMD_CFG_LIST:
            return cfg_list_cmd(data, len, out, out_len);
        case OWS_CMD_CFG_GET:
            return cfg_get_cmd(a, data, len, out, out_len);
        case OWS_CMD_CFG_SET:
            return cfg_set_cmd(a, data, len, sealed, out, out_len);
        default:
            return OWS_CMD_UNSUPPORTED;
    }
}

static void on_ows_cmd_after_ack(void *ctx, uint8_t op)
{
    (void)ctx;
    if (op == OWS_CMD_REBOOT) {
#if OWS_SENSOR_CONSOLE
        uart_puts("cmd reboot\r\n");
        uart_flush();
#endif
        chip_reset();
    }
}

#if OWS_SENSOR_CONSOLE
static void print_frame(const radio_frame_t *f)
{
    static const char hex[] = "0123456789abcdef";
    char line[16 + 2 * RADIO_MAX_FRAME + 2];
    int n = snprintf(line, 16, "RX %d ", f->rssi);
    for (int i = 0; i < f->len; i++) {
        line[n++] = hex[f->frame[i] >> 4], line[n++] = hex[f->frame[i] & 15];
    }
    line[n++] = '\r', line[n++] = '\n';
    uart_write((const uint8_t *)line, (size_t)n);
}
#endif

// Report bytes 10 / 11 from the chip's battery monitor: temperature in degC, battery in 1/32 V (FACTS.md §4.1)
// The temperature, and the battery at rest: reported only until a frame has measured it under load
static void read_batmon(sensor_app_t *a)
{
    int t = chip_temperature_c();
    a->sensor.temp_raw = (uint8_t)(t < 0 ? 0 : t > 255 ? 255 : t);
    a->idle_mv = chip_battery_mv();
    if (!a->have_loaded) {
        a->sensor.battery_raw = mv_to_raw(a->idle_mv);
    }
}

// A join, by a long press or "join". A joined sensor pairs again; if that fails, it goes back to the network it had
// (on_joined). Re-triggering join while already scanning/handshaking restarts the scan cleanly without losing `was`.
static void join(sensor_app_t *a)
{
    sensor_t *s = &a->sensor;
    if (s->state == SENSOR_JOINED) {
        a->was.active = true;
        a->was.pan = s->pan;
        a->was.coord = s->coord;
        a->was.short_addr = s->short_addr;
        a->was.counter = s->counter;
        a->was.gw_ours = s->gw_ours;
        a->was.gw_features = s->gw_features;
        a->was.sl_have_key = s->sl.have_key;
        if (s->sl.have_key) {
            memcpy(a->was.sl_key, s->sl.key, sizeof a->was.sl_key);
        }
    } else if (s->state == SENSOR_IDLE) {
        a->was.active = false;
    }
    s->cfg.a3_extra[3] = (uint8_t)a->now_ms;  // changes on every join, like the stock sensors
    sensor_join(s, a->now_ms);
    update_event_power(a);
}

static void report_leak_state(sensor_app_t *a)
{
    sync_leak_fields(a);
    if (a->sensor.state == SENSOR_JOINED) {
        if (!a->sensor.low_battery) {
            led_blink(a, LED_BLINK_MS, 1);
        }
        sensor_leak(&a->sensor, a->sensor.leak[0] != 0, a->sensor.leak[1] != 0, a->sensor.leak[2] != 0, a->now_ms);
    }
}

static void on_input(sensor_app_t *a, int input, bool level)
{
#if OWS_SENSOR_CONSOLE
    static const char *const names[INPUT_COUNT] = {"event", "button", "probe", "probe_present"};
    char m[40];
    snprintf(m, sizeof m, "input %s %d\r\n", names[input], level);
    uart_puts(m);
#endif
#if BOARD_HAS_PROBE
    if (input == INPUT_PROBE_PRESENT) {
        sync_probe_input(a);
        if (a->sensor.cfg.type == SENSOR_LEAK_V2) {
            report_leak_state(a);
        }
        return;
    }
    if (input == INPUT_PROBE_EVENT) {
        if (a->sensor.cfg.type == SENSOR_LEAK_V2 &&
            (!input_present(INPUT_PROBE_PRESENT) || a->in[INPUT_PROBE_PRESENT].level)) {
            report_leak_state(a);
        }
        return;
    }
#endif
    if (input == INPUT_EVENT) {
        if (a->sensor.cfg.type == SENSOR_LEAK_V2) {
            report_leak_state(a);
        } else if (a->sensor.state == SENSOR_JOINED) {
            if (a->sensor.cfg.type == SENSOR_MOTION_V1) {
                sensor_pir(&a->sensor, level, a->now_ms);
            } else {
                sensor_event(&a->sensor, level, a->now_ms);
            }
        }
        return;
    }
    if (input != INPUT_BUTTON) {
        return;
    }
    if (level) {
        if (!a->event_powered) {  // stock motion_v1 (0x18f0): power front-end on button press
            a->event_powered = true;
            input_set_event_power(true);
        }
        a->button_down_ms = a->in[INPUT_BUTTON].since;
        a->long_press_done = false;
    } else if (!a->long_press_done && a->in[INPUT_BUTTON].since - a->button_down_ms <= SHORT_PRESS_MAX_MS) {
        if (a->sensor.low_battery || chip_battery_mv() < eff_ota_min_mv(a)) {
            led_blink(a, LED_BLINK_MS, 2);
        } else {
            led_blink(a, LED_BLINK_MS, 1);
        }
#if OWS_SENSOR_CONSOLE
        uart_puts("button short\r\n");
#endif
        ota_open_window(a);
        sensor_check_in(&a->sensor, a->now_ms);
        sensor_request_ows_info(&a->sensor, 2000, a->now_ms);
    }
}

// The button held down LONG_PRESS_MS (3.04 s): blinks 3 x 400 ms and starts pairing immediately while held.
#if BOARD_HAS_CLIMATE
static bool climate_want_sample(const sensor_app_t *a)
{
    return climate_present() &&
           (a->climate_print_next ||
            (a->sensor.cfg.type == SENSOR_CLIMATE_V2 && (a->sensor.state == SENSOR_JOINED || !a->climate_have_sample)));
}

static void climate_step(sensor_app_t *a)
{
    sensor_t *s = &a->sensor;
    if (!climate_present()) {
        return;
    }
    if (a->climate_sampling) {
        if ((int32_t)(a->now_ms - a->climate_at) < 0) {
            return;
        }
        a->climate_sampling = false;
        a->climate_at = a->now_ms + CLIMATE_SAMPLE_MS;
        int16_t cc = 0;
        uint8_t hum = 0;
        bool ok = climate_finish(&cc, &hum);
#if OWS_SENSOR_CONSOLE
        if (a->climate_print_next) {
            a->climate_print_next = false;
            if (ok) {
                char m[48];
                int16_t frac = cc < 0 ? (int16_t)(-(cc % 100)) : (int16_t)(cc % 100);
                snprintf(m, sizeof m, "climate %s%d.%02d C %u%%\r\n", cc < 0 && cc > -100 ? "-" : "", cc / 100, frac,
                         hum);
                uart_puts(m);
            } else {
                uart_puts("climate error\r\n");
            }
        }
#endif
        if (!ok) {
            return;
        }
        a->climate_have_sample = true;
        if (s->cfg.type == SENSOR_CLIMATE_V2) {
            if (s->state == SENSOR_JOINED) {
                sensor_climate_sample(s, cc, hum, a->now_ms);
            } else {
                s->sent_centi_c = cc;
                s->sent_humidity = hum;
                s->climate[0] = (uint8_t)(int8_t)(cc / 100);
                s->climate[1] = (uint8_t)(int8_t)(cc % 100);
                s->climate[2] = hum;
            }
        }
        return;
    }
    if (climate_want_sample(a) && (int32_t)(a->now_ms - a->climate_at) >= 0) {
        uint32_t conv_ms = climate_start();
        if (conv_ms) {
            a->climate_sampling = true;
            a->climate_at = a->now_ms + conv_ms;
        } else {
#if OWS_SENSOR_CONSOLE
            if (a->climate_print_next) {
                a->climate_print_next = false;
                uart_puts("climate error\r\n");
            }
#endif
            a->climate_at = a->now_ms + CLIMATE_SAMPLE_MS;
        }
    }
}
#endif

static uint32_t check_long_press(sensor_app_t *a)
{
    const sensor_input_t *b = &a->in[INPUT_BUTTON];
    if (!input_present(INPUT_BUTTON) || !b->level || a->long_press_done) {
        return UINT32_MAX;
    }
    uint32_t held = a->now_ms - a->button_down_ms;
    if (held < LONG_PRESS_MS) {
        return LONG_PRESS_MS - held;
    }
    a->long_press_done = true;
    led_blink(a, LED_BLINK_MS, 3);
#if OWS_SENSOR_CONSOLE
    uart_puts("button long\r\n");
#endif
    join(a);
    return UINT32_MAX;
}

// Reads the inputs; acts on the ones that have settled. Returns how soon to look again (ms).
static uint32_t poll_inputs(sensor_app_t *a)
{
    uint32_t wait = UINT32_MAX;
#if BOARD_HAS_PULSE
    bool pulsed_off = a->event_pulse_ms && (!a->event_powered || (a->event_pulse_active && !a->event_pulse_settled));
#endif
    for (int i = 0; i < INPUT_COUNT; i++) {
        sensor_input_t *in = &a->in[i];
        if (!input_present(i)) {
            continue;
        }
        if (i == INPUT_EVENT && a->event_blanked) {
            continue;
        }
#if BOARD_HAS_PULSE
        if (pulsed_off && is_event_input(i)) {
            continue;
        }
#endif
#if BOARD_HAS_PROBE
        if (i == INPUT_PROBE_EVENT && input_present(INPUT_PROBE_PRESENT) && !a->in[INPUT_PROBE_PRESENT].level) {
            continue;
        }
#endif
        bool v = input_level(i);
        if (v != in->seen) {
            in->seen = v;
            in->since = a->now_ms;
        }
        if (in->seen == in->level) {
            continue;
        }
        uint32_t db = is_event_input(i) ? (a->event_debounce_ms ? a->event_debounce_ms : BOARD_INPUT_EVENT_DEBOUNCE_MS)
                                        : DEBOUNCE_MS;
        uint32_t held = a->now_ms - in->since;
        if (held >= db) {
            in->level = in->seen;
            on_input(a, i, in->level);
        } else if (db - held < wait) {
            wait = db - held;
        }
    }
    return wait;
}

#if OWS_SENSOR_CONSOLE
static bool parse_type_arg(const char *arg, uint8_t *out)
{
    if (!strcmp(arg, "default")) {
        *out = 0;
        return true;
    }
    if (!strcmp(arg, "contact")) {
        *out = SENSOR_CONTACT_V1;
        return true;
    }
    if (!strcmp(arg, "contact2")) {
        *out = SENSOR_CONTACT_V2;
        return true;
    }
    if (!strcmp(arg, "motion")) {
        *out = SENSOR_MOTION_V1;
        return true;
    }
    if (!strcmp(arg, "motion2")) {
        *out = SENSOR_MOTION_V2;
        return true;
    }
    if (!strcmp(arg, "leak")) {
        *out = SENSOR_LEAK_V2;
        return true;
    }
    if (!strcmp(arg, "climate")) {
        *out = SENSOR_CLIMATE_V2;
        return true;
    }
    char *end = NULL;
    unsigned long v = strtoul(arg, &end, 16);
    if (end == arg || *end != 0 || v < 1 || v > 0xFF) {
        return false;
    }
    *out = (uint8_t)v;
    return true;
}

static const char *pull_name(int pull)
{
    return pull == BOARD_PULL_UP     ? "up"
           : pull == BOARD_PULL_NONE ? "none"
           : pull == BOARD_PULL_DOWN ? "down"
                                     : "default";
}

static void print_cfg(const sensor_app_t *a)
{
    char m[128];
    uint16_t db = a->event_debounce_ms ? a->event_debounce_ms : BOARD_INPUT_EVENT_DEBOUNCE_MS;
    int n;
    if (a->cfg_type) {
        n = snprintf(m, sizeof m, "cfg type %02X invert %d pull %s debounce %u", a->cfg_type, a->event_invert ? 1 : 0,
                     pull_name(a->event_pull), db);
    } else {
        n = snprintf(m, sizeof m, "cfg type default(%02X) invert %d pull %s debounce %u", a->sensor.cfg.type,
                     a->event_invert ? 1 : 0, pull_name(a->event_pull), db);
    }
    if (a->tx_power_dbm && n > 0 && n < (int)sizeof m) {
        n += snprintf(m + n, sizeof m - (size_t)n, " txpower %u", a->tx_power_dbm);
    }
    if (a->event_pulse_ms && n > 0 && n < (int)sizeof m) {
        snprintf(m + n, sizeof m - (size_t)n, " pulse %u", a->event_pulse_ms);
    }
    uart_puts(m);
    uart_puts("\r\n");
}

static bool set_profile(sensor_app_t *a, const char *name)
{
    uint8_t t = 0;
    bool inv = false;
    int pull = INPUT_PULL_DEFAULT;
    uint16_t db = 0;
    bool reset_power = false;
    if (!strcmp(name, "default") || !strcmp(name, "reset")) {
        // board defaults (deletes NV_CFG 0x21)
        reset_power = true;
    } else if (!strcmp(name, "contact")) {
        t = SENSOR_CONTACT_V1;
        inv = false;
        pull = BOARD_PULL_UP;
        db = DEBOUNCE_MS;
    } else if (!strcmp(name, "contact-no")) {
        t = SENSOR_CONTACT_V1;
        inv = true;
        pull = BOARD_PULL_UP;
        db = DEBOUNCE_MS;
    } else if (!strcmp(name, "leak")) {
        t = SENSOR_LEAK_V2;
        inv = true;
        pull = BOARD_PULL_UP;
        db = 100;
    } else if (!strcmp(name, "motion")) {
        t = SENSOR_MOTION_V1;
        inv = false;
        pull = BOARD_PULL_NONE;
        db = 50;
    } else {
        return false;
    }
    uint8_t eff = t ? t : OWS_SENSOR_TYPE;
    if (a->sensor.state != SENSOR_IDLE && eff != a->sensor.cfg.type) {
        return false;
    }
    a->cfg_type = t;
    a->event_invert = inv;
    a->event_pull = pull;
    a->event_debounce_ms = db;
    if (reset_power) {
        a->tx_power_dbm = 0;
        a->event_pulse_ms = 0;
        a->event_pulse_active = false;
        a->event_pulse_settled = false;
        apply_tx_power(a);
    }
    set_type(&a->sensor, eff);
    apply_event_cfg(a);
    save_cfg(a);
    return true;
}

static bool command(sensor_app_t *a, char *line)
{
    sensor_t *s = &a->sensor;
    uint32_t now = a->now_ms;
    char *arg = strchr(line, ' '), m[160];
    if (arg) {
        *arg++ = 0;
    }
    if (!strcmp(line, "type") && arg && s->state == SENSOR_IDLE) {
        uint8_t t = 0;
        if (!parse_type_arg(arg, &t)) {
            uart_puts("error\r\n");
            return true;
        }
        a->cfg_type = t;
        set_type(s, t ? t : OWS_SENSOR_TYPE);
        save_cfg(a);
    } else if (!strcmp(line, "invert") && arg) {
        if (strcmp(arg, "0") != 0 && strcmp(arg, "1") != 0) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_invert = arg[0] == '1';
        apply_event_cfg(a);
        save_cfg(a);
    } else if (!strcmp(line, "pull") && arg) {
        int p = !strcmp(arg, "up")        ? BOARD_PULL_UP
                : !strcmp(arg, "none")    ? BOARD_PULL_NONE
                : !strcmp(arg, "down")    ? BOARD_PULL_DOWN
                : !strcmp(arg, "default") ? INPUT_PULL_DEFAULT
                                          : -2;
        if (p == -2) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_pull = p;
        apply_event_cfg(a);
        save_cfg(a);
    } else if (!strcmp(line, "debounce") && arg) {
        char *end = NULL;
        long db = strtol(arg, &end, 10);
        if (end == arg || *end != 0 || db < 0 || db > (long)MAX_DEBOUNCE_MS) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_debounce_ms = (uint16_t)db;
        save_cfg(a);
    } else if (!strcmp(line, "txpower")) {
        if (!arg) {
            uint8_t eff = tx_power_to_dbm(dbm_to_tx_power(a->tx_power_dbm));
            snprintf(m, sizeof m, "txpower %u%s\r\n", eff, a->tx_power_dbm ? "" : " (default)");
            uart_puts(m);
            return true;
        }
        if (!strcmp(arg, "default")) {
            a->tx_power_dbm = 0;
        } else if (!strcmp(arg, "10")) {
            a->tx_power_dbm = 10;
        } else if (!strcmp(arg, "12")) {
            a->tx_power_dbm = 12;
        } else if (!strcmp(arg, "14")) {
            if (!board_allows_tx_power_14dbm()) {
                uart_puts("error\r\n");
                return true;
            }
            a->tx_power_dbm = 14;
        } else {
            uart_puts("error\r\n");
            return true;
        }
        apply_tx_power(a);
        save_cfg(a);
#if BOARD_HAS_PULSE
    } else if (!strcmp(line, "pulse")) {
        if (!arg) {
            snprintf(m, sizeof m, "pulse %u\r\n", a->event_pulse_ms);
            uart_puts(m);
            return true;
        }
        char *end = NULL;
        long p = strtol(arg, &end, 10);
        if (end == arg || *end != 0 || (p != 0 && (p < (long)MIN_PULSE_MS || p > (long)MAX_PULSE_MS))) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_pulse_ms = (uint16_t)p;
        a->event_pulse_active = false;
        a->event_pulse_settled = false;
        if (!a->event_pulse_ms && !a->event_blanked) {
            input_set_event_irq(true);
        }
        save_cfg(a);
#endif
    } else if (!strcmp(line, "cfg") && !arg) {
        print_cfg(a);
        return true;
    } else if (!strcmp(line, "profile")) {
        if (!arg) {
            print_cfg(a);
            return true;
        }
        if (!set_profile(a, arg)) {
            uart_puts("error\r\n");
            return true;
        }
    } else if (!strcmp(line, "leave")) {
        a->was.active = false;
        sensor_leave(s);
        if (a->nv_ok) {
            nv_delete(&a->nv, NV_SENSOR_JOIN, 0);
            nv_delete(&a->nv, NV_SENSOR_KEY, 0);
        }
    } else if (!strcmp(line, "join")) {
        join(a);
    } else if (!strcmp(line, "event") && arg) {
        sensor_event(s, (int)strtol(arg, NULL, 10) != 0, now);
    } else if (!strcmp(line, "pir") && arg) {
        sensor_pir(s, (int)strtol(arg, NULL, 10) != 0, now);
    } else if (!strcmp(line, "leak") && arg) {
        char *p1 = strchr(arg, ' ');
        char *p2 = p1 ? strchr(p1 + 1, ' ') : NULL;
        bool wet = (int)strtol(arg, NULL, 10) != 0;
        bool probe_wet = p1 && (int)strtol(p1 + 1, NULL, 10) != 0;
        bool probe_avail = p2 ? ((int)strtol(p2 + 1, NULL, 10) != 0) : (p1 != NULL);
        sensor_leak(s, wet, probe_wet, probe_avail, now);
#if BOARD_HAS_CLIMATE
    } else if (!strcmp(line, "climate") && !arg) {
        if (!climate_present()) {
            uart_puts("error\r\n");
            return true;
        }
        a->climate_print_next = true;
        if (!a->climate_sampling) {
            a->climate_at = now;
        }
        return true;
#endif
    } else if ((!strcmp(line, "climate") || !strcmp(line, "sample")) && arg) {
        char *hum = strchr(arg, ' ');
        if (!hum) {
            uart_puts("error\r\n");
            return true;
        }
        if (line[0] == 'c') {
            sensor_climate(s, (int16_t)strtol(arg, NULL, 10), (uint8_t)strtol(hum + 1, NULL, 10), now);
        } else {
            sensor_climate_sample(s, (int16_t)strtol(arg, NULL, 10), (uint8_t)strtol(hum + 1, NULL, 10), now);
        }
    } else if (!strcmp(line, "status")) {
        sensor_status(s, now);
    } else if (!strcmp(line, "watch") && arg) {
        char *mask = strchr(arg, ' '), *pull = mask ? strchr(mask + 1, ' ') : NULL;
        a->watch_mask = mask ? (uint32_t)strtoul(mask + 1, NULL, 16) & WATCH_DIOS : WATCH_DIOS;
        a->watch_pull = !pull                       ? BOARD_PULL_UP
                        : !strcmp(pull + 1, "none") ? BOARD_PULL_NONE
                        : !strcmp(pull + 1, "down") ? BOARD_PULL_DOWN
                                                    : BOARD_PULL_UP;
        a->watch_until = now + 1000u * (uint32_t)strtol(arg, NULL, 10);
        a->watch_last = ~0u;
    } else if (!strcmp(line, "ota")) {
        ota_open_window(a);
        sensor_check_in(s, now);
        sensor_request_ows_info(s, 2000, now);
    } else if (!strcmp(line, "debug")) {
        send_bat_debug(a, 0);
    } else if (!strcmp(line, "bat")) {  // the battery at rest and under load (#75), and the low-battery flag
        if (arg) {
            if (!strncmp(arg, "fake ", 5)) {
                const char *v = arg + 5;
                if (!strcmp(v, "off") || !strcmp(v, "0")) {
                    a->fake_bat_mv = 0;
                } else {
                    char *end = NULL;
                    long mv = strtol(v, &end, 10);
                    if (end == v || *end != 0 || mv < 500 || mv > 4000) {
                        uart_puts("error\r\n");
                        return true;
                    }
                    a->fake_bat_mv = (uint16_t)mv;
                }
                uart_puts("ok\r\n");
                return true;
            }
            uart_puts("error\r\n");
            return true;
        }
        char out[112];
        snprintf(out, sizeof out, "bat idle %lu loaded %lu low %d last %lu flash %lu min %lu%s\r\n",
                 (unsigned long)chip_battery_mv(), (unsigned long)(a->have_loaded ? a->loaded_mv : 0),
                 a->sensor.low_battery ? 1 : 0, (unsigned long)radio_tx_min_mv(), (unsigned long)chip_flash_mv(),
                 (unsigned long)chip_flash_min_mv(), a->fake_bat_mv ? " (fake)" : "");
        uart_puts(out);
        return true;
    } else if (!strcmp(line, "sleep")) {
        uart_puts("ok\r\n");
        uart_flush();
        board_console_sleep();
        return true;
    } else if (!strcmp(line, "sbl")) {
        if (board_usb_hid() || !chip_can_enter_sbl()) {
            uart_puts("error\r\n");
            return true;
        }
        uart_puts("ok\r\n");
        uart_flush();
        chip_enter_sbl();
        return false;
    } else if (!strcmp(line, "reset")) {
        uart_puts("ok\r\n");
        uart_flush();
        chip_reset();
        return false;
    } else if (!strcmp(line, "info")) {
        int n = snprintf(m, sizeof m, "info %.8s type %02X state %d pan %04X coord %04X short %04X counter %u",
                         (const char *)s->cfg.mac, s->cfg.type, s->state, s->pan, s->coord, s->short_addr, s->counter);
        if (s->gw_ours && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " gw ours %04X", s->gw_features);
        }
        if (s->sl.have_key && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " secure %s", s->sl.session ? "session" : "key");
        }
        if (boot_running_slot() >= 0 && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " slot %c v%lu", "AB"[boot_running_slot()],
                          (unsigned long)boot_running_version());
        }
        if (a->event_invert && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " invert 1");
        }
        if (a->event_pull != INPUT_PULL_DEFAULT && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " pull %s", pull_name(a->event_pull));
        }
        if (a->event_debounce_ms && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " debounce %u", a->event_debounce_ms);
        }
        if (a->tx_power_dbm && n > 0 && n < (int)sizeof m) {
            n += snprintf(m + n, sizeof m - (size_t)n, " txpower %u", a->tx_power_dbm);
        }
        if (a->event_pulse_ms && n > 0 && n < (int)sizeof m) {
            snprintf(m + n, sizeof m - (size_t)n, " pulse %u", a->event_pulse_ms);
        }
        uart_puts(m);
        uart_puts("\r\n");
        return true;
    } else {
        uart_puts("error\r\n");
        return true;
    }
    uart_puts("ok\r\n");
    return true;
}
#endif

void sensor_app_init(sensor_app_t *a)
{
    static const char hex[] = "0123456789ABCDEF";
    sensor_io_t io = {radio_send, on_joined, NULL,    save,         a,          ota_offer,
                      ota_write,  ota_check, ota_end, get_ows_info, on_ows_cmd, on_ows_cmd_after_ack};
    sensor_config_t cfg = {OWS_SENSOR_TYPE, {'7', '7', 'F', 'E'}, 0, {0}, OWS_PAN, 0, 0};
    uint64_t ieee = chip_ieee();

    memset(a, 0, sizeof *a);
    a->event_pull = INPUT_PULL_DEFAULT;
    bool brownout = board_battery() && chip_reset_is_brownout(chip_reset_source());
    if (brownout) {
        // Supply brownout (#159): drop the 10 s console/UART window at once so the chip enters standby immediately.
        board_console_sleep();
    }
#if !OWS_SENSOR_CONSOLE
    else if (board_battery()) {
        // Production battery images compile out the UART console: do not hold DISALLOW_STANDBY / UART0 for 10 s.
        board_console_sleep();
    }
#endif
    boot_running_take_attempt();  // a new OTA image on probation: one of its boots used up
    a->now_ms = clock_now_ms();
    a->next_bat_debug_ms = a->now_ms + 5000u;
    a->climate_at = a->now_ms;
    // the MAC: where the board keeps it (a stock sensor: in the CCFG), else from the chip's IEEE address
    bool got_mac = board_mac(cfg.mac);
    if (!got_mac) {
        for (int i = 0; i < 4; i++) {
            cfg.mac[4 + i] = (uint8_t)hex[(ieee >> (12 - 4 * i)) & 15];
        }
    }
    sensor_init(&a->sensor, &cfg, &io);
    set_type(&a->sensor, OWS_SENSOR_TYPE);
    read_batmon(a);
    // Avoid a boot-time 4 KB flash erase (nv_open compaction/format) on a brownout reset or weak coin cell.
    bool nv_ro = brownout || (board_battery() && a->idle_mv < OTA_MIN_MV);
    a->nv_ok = nv_ro ? nv_page_open_ro(&a->nv) : nv_page_open(&a->nv);
    if (a->nv_ok) {
        restore_cfg(a);
        restore(a);
    }
    apply_tx_power(a);
    update_event_power(a);
    for (int i = 0; i < INPUT_COUNT; i++) {
        if (input_present(i)) {
            a->in[i].level = a->in[i].seen = input_level(i);  // as they are: no event at boot
        }
    }
    sync_probe_input(a);
    if (a->sensor.cfg.type == SENSOR_LEAK_V2) {
        sync_leak_fields(a);
    } else {
        a->sensor.state_byte = a->in[INPUT_EVENT].level;
    }
    a->joined_at_boot = a->sensor.state == SENSOR_JOINED;
#if OWS_SENSOR_CONSOLE
    uart_puts("\r\nOpenWyzeSense sensor " OWS_VERSION " on " BOARD_NAME ", MAC ");
    uart_write(cfg.mac, 8);
    uart_puts(OWS_PASSIVE ? ", RX only" : ", TX path built in");
    if (boot_running_slot() >= 0) {
        char m[32];
        snprintf(m, sizeof m, ", slot %c v%lu", "AB"[boot_running_slot()], (unsigned long)boot_running_version());
        uart_puts(m);
    }
    uart_puts("\r\n");
#endif
    if (!radio_init()) {
#if OWS_SENSOR_CONSOLE
        uart_puts("radio init FAILED\r\n");
#endif
        if (board_battery()) {
            board_console_sleep();
        }
        board_led(BOARD_LED_ERROR, 1);
        a->halted = true;
        return;
    }
    a->confirmed = boot_running_confirmed();
    if (brownout) {
        uint32_t bat_dbg_ms = eff_bat_debug_ms(a);
        if (bat_dbg_ms) {
            a->next_bat_debug_ms = a->now_ms + bat_dbg_ms;
        }
    }
    if (board_battery()) {
        uint8_t rst = chip_reset_source();
        bool cold_boot = (rst == CHIP_RESET_PWR_ON || rst == CHIP_RESET_PIN);
        uint32_t boot_mv = chip_battery_mv();
        if (brownout) {
            // Supply brownout (#159): do not blink the ~3.5 mA LED or immediately TX, or a weak cell
            // will collapse below BOD again and loop forever blinking red.
        } else if (board_expects_mac() && !got_mac) {
            if (cold_boot) {
                led_blink(a, LED_BLINK_MS, 5);
            }
        } else if (boot_mv < eff_ota_min_mv(a)) {
            // Below absolute operating floor (default 1800 mV): only give a brief 2-blink
            // low-battery warning on cold power-on (human inserted a dead cell); stay dark on
            // unattended software/OTA/watchdog resets so the LED never drains the battery.
            if (cold_boot) {
                led_blink(a, LED_BLINK_MS, 2);
            }
        } else if (!a->confirmed) {
            // OTA first boot: skip the 3-blink LED if below low_bat_warn_mv so the rail
            // does not sag right before the confirmation RF TX.
            if (boot_mv >= eff_low_bat_warn_mv(a)) {
                led_blink(a, LED_BLINK_MS, 3);
            }
        } else if (cold_boot) {
            led_blink(a, LED_BLINK_MS, 1);
        }
    } else {
        board_led(BOARD_LED_OK, 1);
    }
    if (!a->confirmed && a->joined_at_boot) {
        sensor_status(&a->sensor, a->now_ms);  // an ACK to confirm on
    } else if (a->confirmed && a->joined_at_boot && a->sensor.gw_ours && !brownout) {
        sensor_request_ows_info(&a->sensor, 2000, a->now_ms);
    }
}

static void wake_min(uint32_t *wait, uint32_t now, uint32_t target)
{
    uint32_t rem = (int32_t)(target - now) > 0 ? target - now : 0;
    if (rem < *wait) {
        *wait = rem;
    }
}

uint32_t sensor_app_step(sensor_app_t *a)
{
    sensor_t *s = &a->sensor;
    radio_frame_t f;

    if (a->halted) {
        return UINT32_MAX;
    }
    uint32_t before = a->now_ms;
    a->now_ms = clock_now_ms();
    if (before / 1000 != a->now_ms / 1000) {
        read_batmon(a);
    }
#if OWS_SENSOR_CONSOLE
    uint8_t c;
    while (uart_getc(&c)) {
        if (c == '\r' || c == '\n' || (c >= 0x20 && c <= 0x7E)) {
            board_console_touch();
        }
        if (c == '\r' || c == '\n') {
            a->line[a->n_line] = 0;
            a->n_line = 0;
            if (a->line[0] && !command(a, a->line)) {
                return 0;
            }
        } else if (c >= 0x20 && c <= 0x7E && a->n_line < sizeof a->line - 1) {
            a->line[a->n_line++] = (char)c;
        }
    }
#endif
    if (a->ota_window && (int32_t)(a->now_ms - a->ota_window_until) >= 0) {
        ota_close_window(a);
    }
    while (a->led_edges && (int32_t)(a->now_ms - a->led_at) >= 0) {
        a->led_on = !a->led_on;
        board_led(BOARD_LED_OK, a->led_on);
        a->led_edges--;
        a->led_at += a->led_half_ms;
    }
    if (a->ota_window && (int32_t)(a->now_ms - a->next_ota_poll) >= 0) {
        a->next_ota_poll = a->now_ms + OTA_POLL_EVERY_MS;
        sensor_poll(s, a->now_ms);  // (busy: the next one; an update in progress polls anyway)
    }
    while (radio_poll(&f)) {
        sensor_rx(s, f.frame, f.len, a->now_ms);
#if OWS_SENSOR_CONSOLE
        print_frame(&f);
#endif
    }
#if OWS_SENSOR_CONSOLE
    if (a->watch_until && (int32_t)(a->now_ms - a->watch_until) < 0) {
        uint32_t v = board_pin_levels(a->watch_mask, a->watch_pull);
        if (v != a->watch_last) {
            char m[24];
            snprintf(m, sizeof m, "dio %04lX\r\n", (unsigned long)v);
            uart_puts(m);
            a->watch_last = v;
        }
    } else if (a->watch_until) {
        a->watch_until = 0;
        uart_puts("watch done\r\n");
    }
#endif
    if (a->event_blanked && (int32_t)(a->now_ms - a->event_blank_until) >= 0) {
        a->event_blanked = false;
        input_set_event_irq(true);
        if (input_present(INPUT_EVENT)) {
            bool v = input_level(INPUT_EVENT);
            a->in[INPUT_EVENT].level = a->in[INPUT_EVENT].seen = v;
            a->in[INPUT_EVENT].since = a->now_ms;
            if (a->sensor.cfg.type == SENSOR_MOTION_V1 && !v) {
                sensor_pir(&a->sensor, false, a->now_ms);
            }
        }
    }
    pulse_prepare(a);
    uint32_t input_wait = poll_inputs(a);
    uint32_t long_wait = check_long_press(a);
    if (a->watch_until) {
        uint32_t rem = a->watch_until - a->now_ms;
        uint32_t w = rem < 20 ? rem : 20;
        if (w < input_wait) {
            input_wait = w;
        }
    }
    if (long_wait < input_wait) {
        input_wait = long_wait;
    }
#if BOARD_HAS_CLIMATE
    climate_step(a);
#endif
    uint32_t bat_dbg_ms = eff_bat_debug_ms(a);
    if (bat_dbg_ms && s->state == SENSOR_JOINED && (int32_t)(a->now_ms - a->next_bat_debug_ms) >= 0) {
        uint32_t next_delay = bat_dbg_ms;
        if (!a->dbg_sent || s->acks != a->dbg_last_acks) {
            a->dbg_no_ack_streak = 0;
            a->dbg_last_acks = s->acks;
        } else {
            if (a->dbg_no_ack_streak < 5u) {
                a->dbg_no_ack_streak++;
            }
            uint32_t shifted = bat_dbg_ms << a->dbg_no_ack_streak;
            next_delay = (shifted < bat_dbg_ms || shifted > MAX_BAT_DEBUG_BACK_MS) ? MAX_BAT_DEBUG_BACK_MS : shifted;
        }
        a->dbg_sent = true;
        a->next_bat_debug_ms = a->now_ms + next_delay;
        send_bat_debug(a, 0);
    }
    sensor_tick(s, a->now_ms);
    pulse_finish(a);
    // Refresh now_ms after blocking radio_tx()/flash ops so sleep calculations and RX ceilings stay accurate.
    a->now_ms = clock_now_ms();
    // confirmed once it has run a while and, if it was on a network, talked to its gateway (an ACK)
    if (!a->confirmed && a->now_ms >= CONFIRM_MS && (!a->joined_at_boot || s->acks)) {
        a->confirmed = boot_running_confirm();
        if (a->confirmed) {
#if OWS_SENSOR_CONSOLE
            uart_puts("image confirmed\r\n");
#endif
            sensor_request_ows_info(s, 1500, a->now_ms);
        }
    }
    // Hard battery failsafe: never allow continuous RX longer than MAX_RX_ON_MS even if a state-machine bug occurs.
    if (sensor_listening(s)) {
        if (!a->rx_active) {
            a->rx_active = true;
            a->rx_on_since_ms = a->now_ms;
        } else if (board_battery() && (uint32_t)(a->now_ms - a->rx_on_since_ms) >= MAX_RX_ON_MS) {
            sensor_abort_rx(s, a->now_ms);
            a->rx_active = false;
        }
    } else {
        a->rx_active = false;
    }
    // The receiver only while the sensor expects something (sensor_listening), then sleep until its next event:
    // a frame or a console byte wakes it earlier. A battery board (BOARD_LOW_POWER) is in standby meanwhile.
    if (sensor_listening(s)) {
        radio_rx_start();
    } else {
        radio_rx_stop();
    }
    uint32_t wait = sensor_next_event(s, a->now_ms) - a->now_ms;
    if (a->rx_active && board_battery()) {
        wake_min(&wait, a->now_ms, a->rx_on_since_ms + MAX_RX_ON_MS);
    }
    if (!a->confirmed && a->now_ms < CONFIRM_MS) {
        wake_min(&wait, a->now_ms, CONFIRM_MS);
    }
    if (a->ota_window) {
        wake_min(&wait, a->now_ms, a->ota_window_until);
        wake_min(&wait, a->now_ms, a->next_ota_poll);
    }
    if (a->led_edges) {
        wake_min(&wait, a->now_ms, a->led_at);
    }
    if (a->event_blanked) {
        wake_min(&wait, a->now_ms, a->event_blank_until);
    }
#if BOARD_HAS_PULSE
    if (pulse_mode_can_sleep(a) && (!a->event_powered || (a->event_pulse_active && !a->event_pulse_settled))) {
        wake_min(&wait, a->now_ms, a->event_pulse_at);
    }
#endif
#if BOARD_HAS_CLIMATE
    if (a->climate_sampling || climate_want_sample(a)) {
        wake_min(&wait, a->now_ms, a->climate_at);
    }
#endif
    if (bat_dbg_ms && s->state == SENSOR_JOINED) {
        wake_min(&wait, a->now_ms, a->next_bat_debug_ms);
    }
    return input_wait < wait ? input_wait : wait;
}
