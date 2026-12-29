// A Wyze sensor: joining a gateway and reporting, as a portable state machine (no hardware). Time comes in
// as now_ms; frames go out through io.tx. One implementation for every sensor type: the per-type differences
// are in sensor_type_t (sensor.c). Protocol: docs/FACTS.md §3-4.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wyze_app.h"

#include "gateway.h"  // gw_io_t-style callbacks

typedef enum {
    SENSOR_IDLE,         // not joined, not trying
    SENSOR_SCANNING,     // beacon request sent, collecting beacons
    SENSOR_ASSOCIATING,  // association request sent, polling for the response
    SENSOR_HANDSHAKE,    // A3 .. A6
    SENSOR_JOINED,
} sensor_state_t;

// Explicit radio-wait phase: RX is on iff joining, WAIT_ACK, or WAIT_FRAME (each bounded by radio_at).
typedef enum {
    SENSOR_RADIO_IDLE = 0,    // RX off (unless joining), no radio action armed
    SENSOR_RADIO_DELAY,       // RX off (unless joining), run `step` at `radio_at`
    SENSOR_RADIO_WAIT_ACK,    // RX on: awaiting MAC ACK for `out[]`, retry at `radio_at`
    SENSOR_RADIO_WAIT_FRAME,  // RX on: ACK had Frame Pending; wait until `radio_at` then run `step`
} sensor_radio_phase_t;

typedef struct {
    uint32_t board_id, version;
    uint32_t size[2], crc[2];  // of the slot-A and slot-B builds, as their slot headers have them
    uint8_t slot;              // the build to take (ota_offer sets it: the slot not running)
    bool sealed;               // it came in an SL_FRAME, from the gateway the sensor shares a session with (#28)
    uint8_t caps;              // negotiated OTA_CAP_* bits from optional offer byte 25 (#183; sits in struct padding)
    uint32_t start_offset;     // initial byte offset to request (0 for fresh, or resumed page boundary / total)
} sensor_ota_offer_t;

typedef struct {
    // a MAC frame to send (the radio adds PHR and FCS); gap_us as in gw_io_t
    void (*tx)(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us);
    // the join ended: joined (true) or gave up (false)
    void (*joined)(void *ctx, bool ok);
    // the 16-byte A5 response to the gateway's A4 token. The stock sensors use XXTEA under a per-sensor key
    // (FACTS.md §4.3, the key is open); NULL: send the token back unchanged
    void (*join_response)(void *ctx, const uint8_t token[16], uint8_t out[16]);
    // the join changed: keep it (sensor_restore after a reset); may be NULL. The message counter is not kept (#38)
    void (*save)(void *ctx);
    void *ctx;
    // OTA updates (common/ota.h, docs/design/ota.md); all NULL: the sensor ignores offers (as a stock one would).
    // ota_offer: an update offered; OTA_DONE_OK to take it (o->slot set to the build wanted), else the refusal
    uint8_t (*ota_offer)(void *ctx, sensor_ota_offer_t *o);
    // ota_write: write the next bytes of the slot image; returns OTA_DONE_OK (0) on success or OTA_DONE_* /
    // OTA_DEFERRED_BATTERY on failure. May advance *next_off past already-matching pages (resumable OTA, #134).
    uint8_t (*ota_write)(void *ctx, uint32_t off, const uint8_t *data, size_t len, uint32_t *next_off);
    // ota_check: all written; OTA_DONE_OK if the slot now holds the offered image, else OTA_DONE_BAD_CRC
    uint8_t (*ota_check)(void *ctx, const sensor_ota_offer_t *o);
    // ota_end: the update is over and the gateway told (or that failed); status OTA_DONE_* (OK: run the new image)
    void (*ota_end)(void *ctx, uint8_t status);
    // ows_info (optional): fill board_id, running version, slot (-1 if single-image), confirmed, ota_window
    bool (*ows_info)(void *ctx, uint32_t *board_id, uint32_t *version, int8_t *slot, bool *confirmed, bool *ota_window);
    // ows_cmd (optional): execute an APP_OWS_CMD (0xC6) opcode not handled by sensor.c itself (e.g. IDENTIFY, REBOOT).
    // Fill out[0..*out_len] (max OWS_CMD_ACK_MAX_DATA) and return OWS_CMD_*. Set *after_ack = true to defer a
    // disruptive action (like chip_reset) to ows_cmd_after_ack() once 0xC7 is ACKed by the gateway.
    uint8_t (*ows_cmd)(void *ctx, uint8_t op, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                       uint8_t *out_len, bool *after_ack);
    void (*ows_cmd_after_ack)(void *ctx, uint8_t op);
} sensor_io_t;

typedef struct {
    uint8_t type;           // SENSOR_* (wyze_app.h)
    uint8_t mac[8];         // ASCII, also the extended address while associating
    uint8_t fw_version;     // in A3 / A5
    uint8_t a3_extra[4];    // A3 bytes 11-14 (open; 14 changes on every join)
    uint16_t only_pan;      // join only this PAN (0: any)
    uint16_t never_pan;     // never join this PAN (0: none)
    uint32_t heartbeat_ms;  // A1 interval; 0: the stock one for the type (sensor.c)
    // OTA build stability (#183): append new fields at the end (checked by tools/slot_layout_check.py).
} sensor_config_t;

#define SENSOR_QUEUE_LEN 4

typedef struct {
    uint8_t msg;      // APP_STATUS / APP_EVENT / APP_CLIMATE / APP_ALARM2 / APP_MOTION_SUMMARY
    uint8_t data[3];  // state_byte (1B), climate[3] (3B), or leak[3] (wet, probe_wet, probe_available)
} sensor_queued_t;

typedef struct {
    sensor_config_t cfg;
    sensor_io_t io;
    sensor_state_t state;
    uint16_t pan, coord, short_addr;  // the network, once found / joined
    uint8_t seq;                      // MAC sequence number
    uint16_t counter;                 // message counter (A2/E8 advance it, A1 repeats it)
    uint8_t temp_raw, battery_raw;    // what the reports carry in bytes 10 / 11
    bool low_battery;                 // byte 12 (stock: set after 3 loaded readings below 2.625 V, FACTS.md R5)
    uint8_t state_byte;               // A1/A2 data: open / active (leak v2 A1: probe_available)
    uint8_t leak[3];                  // EA leak data: wet, probe_wet, probe_available
    uint8_t climate[3];               // E8 data: degC, hundredths, humidity %
    int16_t sent_centi_c;             // the last E8 sent, for sensor_climate_sample
    uint8_t sent_humidity;
    bool sent_climate;
    uint32_t next_heartbeat;
    uint64_t clock_ms;  // from the gateway's B0 / A6 (0: never set)

    // MAC: one frame awaiting its ACK (9-byte MAC header + up to APP_MAX_PAYLOAD encrypted bytes)
    uint8_t out[9 + APP_MAX_PAYLOAD];
    uint8_t out_len;
    sensor_radio_phase_t radio_phase;
    uint32_t radio_at;  // retry time (WAIT_ACK), frame ceiling (WAIT_FRAME), or action time (DELAY)
    uint8_t tries;
    uint8_t step;  // current or pending action (kept after it runs, for on_ack)
    uint8_t polls_left;
    sensor_queued_t queued[SENSOR_QUEUE_LEN];  // reports waiting to be sent
    uint8_t n_queued;
    uint8_t token[16];  // A4
    bool got_beacon;
    uint8_t join_tries;
    uint32_t join_deadline;

    struct {  // an OTA update in progress (common/ota.h)
        bool active;
        sensor_ota_offer_t offer;
        uint32_t offset, total;  // bytes of the slot image written / to write (header + image)
        uint8_t rounds;          // block requests in a row without a block
        uint8_t status;          // the C3 to send
        uint16_t detail;         // optional 16-bit detail for APP_OTA_DONE (e.g. battery_mv for OTA_DEFERRED_BATTERY)
    } ota;
    uint32_t acks;         // frames of ours ACKed since the start (the app: has it talked to its gateway)
    bool check_in;         // the A1 queued by sensor_check_in: JOIN_POLLS polls after it, any type
    bool gw_ours;          // the gateway's A6/B0 said it is ours (wyze_app.h A6_OURS_*)
    uint16_t gw_features;  // ... and these features
    bool info_pending;     // APP_OWS_INFO (0xC4) scheduled for info_at
    uint32_t info_at;
    uint8_t heartbeat_info_count;
    uint8_t stock_b0_streak;  // RAM-only backoff if 0xB0 lacks "OW" (never erases NV gw_ours)
    bool debug_pending;       // APP_OWS_DEBUG (0xC5) scheduled for debug_at
    uint8_t dbg_miss;         // consecutive ACT_OWS_DEBUG ACK timeouts (#193); fills padding so sensor_t stays 520 B
    uint32_t debug_at;
    uint8_t debug_len;
    uint8_t debug_data[18];
    // The host may not have our state (a report given up, a start): sent again with next_heartbeat. Counts the times
    // given up, for the retry gaps; 0: the host has it. Fills padding, so sensor_t keeps its size.
    uint8_t unsynced;
    struct {            // the secured link (seclink.h, docs/design/security.md), with a gateway that has A6_OURS_SECURE
        bool have_key;  // its key, from the gateway at the pairing (kept with the join: the app saves key[])
        bool session;   // a session with the gateway since this start
        bool hello_sent;  // waiting for the gateway's SL_SESSION
        uint8_t key[16];
        uint8_t sess[16];  // the session key
        uint8_t snonce[8];
        uint32_t tx_ctr, rx_ctr;
        uint8_t fails;         // hellos / secured reports in a row nobody answered: the backoff
        bool event_expedited;  // a physical edge report already pulled this backoff step forward once
        uint8_t polls;         // of any link: polls since the last report, hello or window poll (POLLS_MAX)
        uint32_t retry_at;     // no hello before this
    } sl;
    struct {  // generic downlink command (APP_OWS_CMD 0xC6 -> APP_OWS_CMD_ACK 0xC7)
        bool has_last;
        bool after_ack;
        uint8_t last_seq, last_op, last_status, last_len;
        uint32_t last_ms;
        uint8_t last_data[OWS_CMD_ACK_MAX_DATA];
    } cmd;
    struct {           // rollback-protected cross-PAN migration (OWS_CMD_SET_NETWORK 0x08)
        bool armed;    // staged by handle_ows_cmd, activates in cmd_run_after_ack
        bool pending;  // switched in RAM, awaiting first ACK (or SL_SESSION) on target PAN
        uint16_t old_pan, old_coord, old_short;
        uint16_t new_pan, new_coord, new_short;
    } net_mig;
    struct {  // Motion sensor PIR: optional 12 x 10 s buckets (0xAB) + retriggerable clear (default 5 min, stock B0[9])
        bool active;
        bool pin_high;
        uint8_t idx;
        uint8_t pulses;
        uint8_t buckets[12];
        uint8_t summary[12];
        uint32_t bucket_at;
        uint32_t summary_at;
        uint32_t clear_at;
        uint32_t clear_ms;  // 0: default PIR_CLEAR_MS (5 min), else stock gateway B0[9] * 1000
    } pir;
    // OTA build stability (#183): append new fields at the end (checked by tools/slot_layout_check.py).
} sensor_t;

void sensor_init(sensor_t *s, const sensor_config_t *cfg, const sensor_io_t *io);

// Starts a join (as when the user holds the button): beacon request, association, A3..A6.
void sensor_join(sensor_t *s, uint32_t now_ms);

// Forgets the network (as a sensor reset does).
void sensor_leave(sensor_t *s);

// Restores a join made earlier (from flash): no handshake.
void sensor_restore(sensor_t *s, uint16_t pan, uint16_t coord, uint16_t short_addr, uint16_t counter, uint32_t now_ms);

// Reports. sensor_event: contact open / motion active (A2); sensor_pir: v1 motion PIR pulse (A2=1 on trigger,
// 12 x 10 s buckets -> optional 0xAB summary, retriggerable clear -> A2=0, default 5 min or stock B0[9]); sensor_leak: leak state
// (EA subtype 0x12: wet, probe_wet, probe_available); sensor_climate: E8; sensor_status: A1.
void sensor_event(sensor_t *s, bool active, uint32_t now_ms);
void sensor_pir(sensor_t *s, bool active, uint32_t now_ms);
void sensor_leak(sensor_t *s, bool wet, bool probe_wet, bool probe_available, uint32_t now_ms);
void sensor_climate(sensor_t *s, int16_t centi_c, uint8_t humidity, uint32_t now_ms);

// A climate measurement (the stock sensors take one every 25.86 s): sends an E8 when it has moved by 0.5 degC
// or 3 % humidity from the last one sent (FACTS.md §4.1).
void sensor_climate_sample(sensor_t *s, int16_t centi_c, uint8_t humidity, uint32_t now_ms);
void sensor_status(sensor_t *s, uint32_t now_ms);

// Updates cfg.heartbeat_ms (0: stock default for the type) and reschedules next_heartbeat if joined.
void sensor_set_heartbeat_ms(sensor_t *s, uint32_t ms, uint32_t now_ms);

// A check-in (ours, on a short press of the button: docs/design/ota.md): an A1, then polls (as many as a v2 contact
// sensor makes after its A1, whatever the type), so the gateway can deliver what it has for the sensor.
void sensor_check_in(sensor_t *s, uint32_t now);

// Schedules an APP_OWS_INFO (0xC4) report after delay_ms (no-op if io.ows_info is NULL or not joined).
void sensor_request_ows_info(sensor_t *s, uint32_t delay_ms, uint32_t now_ms);

// Schedules an APP_OWS_DEBUG (0xC5) arbitrary payload uplink (len <= 18) after delay_ms.
bool sensor_send_debug(sensor_t *s, const uint8_t *data, uint8_t len, uint32_t delay_ms, uint32_t now_ms);

// One data request, if the sensor is joined and idle (nothing being sent, nothing queued); false otherwise.
bool sensor_poll(sensor_t *s, uint32_t now);

// A frame from the air (MAC frame without FCS), and the passing of time. Call sensor_tick often.
void sensor_rx(sensor_t *s, const uint8_t *frame, size_t len, uint32_t now_ms);
void sensor_tick(sensor_t *s, uint32_t now_ms);

// Whether the sensor is paired with one of our gateways with the secured link enabled and holds its key.
bool sensor_is_secured(const sensor_t *s);

// Whether the receiver must be on now. A joined sensor hears its gateway only in answer to its own frames (an
// ACK ~2 ms after them, or the frame a pending ACK announces), so it listens only while joining, while awaiting
// an ACK, and while awaiting an announced frame; the radio can sleep the rest of the time.
bool sensor_listening(const sensor_t *s);

// Hard failsafe: abandons any stuck RX/handshake wait so sensor_listening(s) immediately becomes false.
void sensor_abort_rx(sensor_t *s, uint32_t now_ms);

// When sensor_tick has something to do next (ms; now_ms + 0xFFFFFFFF/2 if nothing): the time to wake up.
uint32_t sensor_next_event(const sensor_t *s, uint32_t now_ms);
