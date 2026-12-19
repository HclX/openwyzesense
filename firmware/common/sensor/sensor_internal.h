// Internal helpers shared across the modular sensor state-machine files (common/sensor/).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sensor.h"

// Protocol timing constants (ground_truth/rf/2026-10-22_18*, FACTS.md §3.1)
#define SENSOR_REPORT_GAP_MS   130u  // between back-to-back reports
#define SENSOR_OTA_POLL_MS     60u
#define SENSOR_OTA_POLLS       4u
#define SENSOR_OTA_POLL_GAP_MS 150u
#define SENSOR_OTA_MAX_ROUNDS  12u  // block requests in a row without a block: give up
#define SENSOR_OTA_GAP_MS      10u  // block received -> the next request

// Action codes stored in sensor_t.step (numeric order preserved for existing tests: ACT_REPORT == 7).
enum {
    ACT_NONE = 0,
    ACT_ASSOC = 1,
    ACT_POLL_EXT = 2,
    ACT_PRE_A3 = 3,
    ACT_A3 = 4,
    ACT_POLL = 5,
    ACT_A5 = 6,
    ACT_REPORT = 7,
    ACT_RESCAN = 8,
    ACT_OTA_REQ = 9,
    ACT_OTA_DONE = 10,
    ACT_OWS_INFO = 11,
    ACT_OWS_DEBUG = 12,
    ACT_HELLO = 13,
    ACT_OWS_CMD_ACK = 14,
};

// Core helpers (sensor.c)
uint32_t sensor_heartbeat_ms(const sensor_t *s);
void sensor_schedule(sensor_t *s, uint8_t action, uint32_t at);
void sensor_next_step(sensor_t *s, uint32_t at);
void sensor_send_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now);
void sensor_send_report_msg(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now);
void sensor_queue_report(sensor_t *s, uint8_t msg, uint32_t now);
bool sensor_on_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now);

// Secured link (sensor_seclink.c)
void sensor_sl_hello(sensor_t *s, uint32_t now);
void sensor_sl_failed(sensor_t *s, uint32_t now);
void sensor_sl_expedite_event(sensor_t *s, uint32_t now);
bool sensor_sl_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now);

// OTA state machine (sensor_ota.c)
void sensor_ota_request(sensor_t *s, uint32_t now);
void sensor_ota_send_done(sensor_t *s, uint32_t now);
void sensor_ota_finish(sensor_t *s, uint8_t status, uint32_t now);
void sensor_ota_ended(sensor_t *s, uint32_t now);
void sensor_ota_no_block(sensor_t *s, uint32_t now);
bool sensor_ota_offered(sensor_t *s, const uint8_t *pt, size_t n, bool sealed, uint32_t now);
bool sensor_ota_block(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now);

// PIR motion buckets & clear timer (sensor_pir.c)
void sensor_pir_tick(sensor_t *s, uint32_t now);
void sensor_pir_next_event(const sensor_t *s, uint32_t now, uint32_t *wait);

// OWS info / debug / generic downlink commands & cross-PAN migration (sensor_cmd.c)
void sensor_send_ows_info(sensor_t *s, uint32_t now);
void sensor_send_ows_debug(sensor_t *s, uint32_t now);
void sensor_send_ows_cmd_ack(sensor_t *s, uint32_t now);
void sensor_cmd_run_after_ack(sensor_t *s, uint32_t now);
bool sensor_handle_ows_cmd(sensor_t *s, const uint8_t *pt, size_t n, bool sealed, uint32_t now);
void sensor_net_mig_commit(sensor_t *s, uint32_t now);
void sensor_net_mig_rollback(sensor_t *s, uint32_t now);
