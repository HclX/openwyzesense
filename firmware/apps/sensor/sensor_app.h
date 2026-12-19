// The sensor app: the sensor state machine (common/sensor.c) on the radio, its join in the NV page, driven by
// text commands on the console (sensor_app.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "input.h"
#include "nvstore.h"
#include "sensor.h"

typedef struct {
    bool level;      // debounced
    bool seen;       // as last read
    uint32_t since;  // when it last changed
} sensor_input_t;

typedef struct {
    sensor_t sensor;
    nvstore_t nv;
    bool nv_ok;
    uint32_t now_ms;
    // the battery (#75): idle (BATMON at rest) and loaded (the lowest during a frame, radio_tx_min_mv): the loaded
    // one, the lowest of the current exchange (frames LOADED_WINDOW_MS apart at most), goes into the reports
    uint32_t idle_mv, loaded_mv, loaded_at_ms;
    uint32_t last_loaded_mv;  // the last frame's alone: for decisions (the OTA gate)
    bool have_loaded;
    uint16_t fake_bat_mv;  // console-only RAM override for HIL battery/OTA tests (0: off, #125)
    uint8_t low_streak;    // loaded readings in a row below LOW_BAT_WARN_MV
    uint16_t dbg_tx_min_mv, dbg_tx_post_mv, dbg_tx_count;
    uint32_t next_bat_debug_ms;
    uint32_t dbg_last_acks;
    uint8_t dbg_no_ack_streak;
    bool dbg_sent;
    bool rx_active;  // battery safety net: tracks continuous sensor_listening() duration
    uint32_t rx_on_since_ms;
    char line[64];
    uint8_t n_line;
    sensor_input_t in[INPUT_COUNT];
    bool halted;          // the radio failed
    bool confirmed;       // a slot image that has run well (docs/design/ota.md): no longer on probation
    bool joined_at_boot;  // its join restored from flash at start-up
    // OTA (docs/design/ota.md): updates are taken only for OTA_WINDOW_MS after a press of the button (or "join")
    bool ota_window;
    uint32_t ota_window_until;
    uint32_t next_ota_poll;  // while the window is open: a poll every OTA_POLL_EVERY_MS
    bool ota_bat_deferred;   // RAM hysteresis flag (#134): require OTA_MIN_MV + 150 mV after a battery defer
    bool ota_has_table;      // current OTA transfer has a verified per-page AES-MMO hash table (#134)
    uint32_t ota_offer_size;
    uint32_t ota_offer_crc;
    uint32_t ota_offer_version;
    uint8_t ota_offer_slot;
    bool long_press_done;
    uint32_t button_down_ms;
    bool led_on;                       // current OK LED level during a non-blocking blink sequence (battery boards)
    uint8_t led_edges;                 // remaining LED transitions (odd -> ends OFF)
    uint16_t led_half_ms;              // half-period (ms) of the active blink pattern
    uint32_t led_at;                   // next LED transition timestamp (ms)
    uint32_t watch_until, watch_last;  // "watch": DIO levels, printed on every change until then
    uint32_t watch_mask;
    int watch_pull;              // BOARD_PULL_*
    uint8_t cfg_type;            // NV_CFG (0x21, 0): overridden SENSOR_* type (0: board default OWS_SENSOR_TYPE)
    bool event_invert;           // NV_CFG (0x21, 0): flip INPUT_EVENT active level
    int event_pull;              // NV_CFG (0x21, 0): BOARD_PULL_* or INPUT_PULL_DEFAULT (-1)
    uint16_t event_debounce_ms;  // NV_CFG (0x21, 0): INPUT_EVENT debounce in ms (0: board default)
    uint8_t tx_power_dbm;        // NV_CFG (0x21, 0): TX power override in dBm (0: board default, 10/12/14)
    uint16_t event_pulse_ms;     // NV_CFG (0x21, 0): pulsed front-end sampling period in ms (0: always on, 500..60000)
    uint16_t heartbeat_sec;      // NV_CFG (0x21, 1): A1 heartbeat override in s (0: board default, 30..18000)
    uint16_t low_bat_warn_mv;    // NV_CFG (0x21, 1): low-battery warn threshold in mV (0: board default, 1900..3200)
    uint16_t ota_min_mv;         // NV_CFG (0x21, 1): OTA/flash min voltage in mV (0: board default, >= OTA_MIN_MV)
    uint16_t bat_debug_sec;      // NV_CFG (0x21, 1): periodic 0xC5 bat-debug period in s (0: off, 30..3600)
    bool event_powered;          // current state of input_set_event_power()
    bool event_blanked;          // INPUT_EVENT masked during/after RF TX (SENSOR_MOTION_V1)
    uint32_t event_blank_until;  // ms deadline to re-enable INPUT_EVENT IRQs
    bool event_pulse_active;     // currently inside a pulsed DIO7 settle/sample window
    bool event_pulse_settled;    // pulsed DIO7 settle delay elapsed; sampling inputs
    uint32_t event_pulse_at;     // ms deadline for next pulse wakeup or settle completion
    bool climate_sampling;       // waiting for climate_finish() after climate_start()
    bool climate_have_sample;    // at least one on-board climate reading succeeded since boot
    bool climate_print_next;     // console "climate" (no arg): print next completed reading
    uint32_t climate_at;         // ms deadline for next climate_start() or climate_finish()
    struct {  // a re-pairing of a joined sensor: its network and secured key, back if the new join fails
        bool active;
        uint16_t pan, coord, short_addr, counter;
        bool gw_ours;
        uint16_t gw_features;
        bool sl_have_key;
        uint8_t sl_key[16];
    } was;
    // Ephemeral per-page cross-slot relocation state (#183 Item 2; discarded after each page, never written to flash)
    bool ota_reloc;
    uint8_t ota_reloc_filled;
    uint16_t ota_reloc_tried;
    uint8_t ota_reloc_bmap[128];
    // Ephemeral unified multi-page sparse-reloc + bindiff delta stream state (#183 OTA_CAP_DELTA; appended at end)
    struct {
        bool active;
        bool is_patch;
        bool skip;
        uint8_t state;
        uint8_t page;
        uint8_t idx;
        uint8_t fill;
        uint8_t src_lo;
        uint16_t op_len;
        uint16_t out;
        uint16_t crc14;
        uint8_t l1[16];
        uint32_t words[32];
    } ota_d;
    // OTA build stability (#183): append new fields at the end (checked by tools/slot_layout_check.py).
} sensor_app_t;

void sensor_app_init(sensor_app_t *a);

// Does what is due; returns how long it may sleep (ms).
uint32_t sensor_app_step(sensor_app_t *a);
