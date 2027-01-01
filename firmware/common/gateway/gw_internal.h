// Internal helpers shared across the modular gateway files (common/gateway/).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gateway.h"

// The frame that answers a data request starts 33.5 ms (29-38) after the start of the ACK that announced it
// (stock dongle, 34 exchanges in ground_truth/rf): the ACK lasts ~26.7 ms, leaving the sensor ~7 ms to turn round.
#define GW_POLL_REPLY_GAP_US 33500u

// The stock dongle asks the host for the time 0.3 s after its Finish Auth, then every 692 s (house dongle median).
#define GW_TIME_REQ_FIRST_MS 300u
#define GW_TIME_REQ_EVERY_MS 692000u

enum {
    PEND_ASSOC_RESP,
    PEND_JOIN_TOKEN,
    PEND_JOIN_DONE,
    PEND_KEYPAD_REPLY,
    PEND_OURS,
    PEND_DOWNLINK,
};

enum { NV_NETWORK = 1, NV_COUNT = 4, NV_SENSOR = 5 };
enum { NV_SENSOR_SECURE = 0x01 };  // sensor record byte 18 (ours, #28): proved its secured-link key

// Core host transport & RNG (gateway.c)
uint32_t gw_next_random(gateway_t *gw);
#define UNACKED_SLOTS (GW_MAX_UNACKED + GW_MAX_KEPT)

static inline uint16_t gw_unacked_cmd(const gateway_t *gw, size_t i)
{
    const uint8_t *p = gw->unacked[i].pkt;
    return (uint16_t)((uint16_t)p[2] << 8 | p[4]);
}

// Alarms the host has not ACKed yet
uint8_t gw_alarms_waiting(const gateway_t *gw);

void gw_host_send(gateway_t *gw, uint16_t cmd, const uint8_t *payload, size_t n);
void gw_ows_send(gateway_t *gw, uint8_t sub_id, const uint8_t *payload, size_t n);
void gw_pump_sensor_list(gateway_t *gw);

// Sensor table, NV persistence, joining, pending queue & dedup (gw_table.c)
bool gw_nv_save_count(gateway_t *gw);
bool gw_nv_save_sensor(gateway_t *gw, const gw_sensor_t *s);
uint16_t gw_free_sub(const gateway_t *gw);
gw_sensor_t *gw_sensor_by_mac(gateway_t *gw, const uint8_t mac[8]);
void gw_sort_sensors(gateway_t *gw);
void gw_remove_sensor(gateway_t *gw, const uint8_t mac[8]);
int gw_type_of(const gateway_t *gw, uint16_t short_addr);
void gw_set_type(gateway_t *gw, uint16_t short_addr, const uint8_t *mac, uint8_t type);
void gw_forget_type(gateway_t *gw, uint16_t short_addr);
bool gw_has_info_req(const gateway_t *gw, uint16_t src);
bool gw_consume_info_req(gateway_t *gw, uint16_t src);
bool gw_joining(const gateway_t *gw, uint16_t short_addr);
void gw_forget_joining_mac(gateway_t *gw, const uint8_t mac[8]);
void gw_forget_joining_short(gateway_t *gw, uint16_t short_addr);
void gw_expire_joining(gateway_t *gw);
bool gw_owns(const gateway_t *gw, uint16_t short_addr);
int32_t gw_short_of(const gateway_t *gw, const uint8_t mac[8]);
int32_t gw_alloc_short_addr(const gateway_t *gw);
gw_sensor_t *gw_paired(gateway_t *gw, uint16_t src, const uint8_t mac[8]);
gw_pending_t *gw_queue(gateway_t *gw, uint64_t dst, uint8_t kind);
gw_pending_t *gw_next_pending(gateway_t *gw, uint64_t dst);
bool gw_seen_lately(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n);

// Secured link sessions & authenticated framing (gw_seclink.c)
gw_session_t *gw_session_of(gateway_t *gw, uint16_t short_addr);
void gw_drop_session(gateway_t *gw, uint16_t short_addr);
bool gw_queue_ours(gateway_t *gw, uint16_t dst, const uint8_t *msg, size_t n);
bool gw_pending_is_session(const gw_pending_t *p);
void gw_clear_session_pending(gateway_t *gw, uint16_t dst);
void gw_secure_hello(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, uint8_t seq, int8_t rssi);
void gw_secure_frame(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, uint8_t seq, int8_t rssi);
void gw_send_app_fp(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n, bool frame_pending);
void gw_send_app(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n);
bool gw_heard(gateway_t *gw, uint16_t src, const uint8_t mac[8], bool authed);
void gw_diag_emit(gateway_t *gw, uint8_t kind, uint8_t reason, uint16_t src, const gw_sensor_t *s, uint8_t seq,
                  int8_t rssi, uint8_t extra);
gw_sensor_t *gw_diag_sensor_by_short(gateway_t *gw, uint16_t short_addr);
bool gw_diag_note_mac_seq(gateway_t *gw, uint16_t src, uint8_t seq, int8_t rssi, uint8_t *out_kind, uint8_t *out_delta);
void gw_diag_flush(gateway_t *gw, uint32_t now_ms);
void gw_diag_command(gateway_t *gw, const uint8_t *sub, size_t sub_len);

// OTA wave & block staging (gw_ota.c)
void gw_ota_clear_active(gateway_t *gw);
void gw_ota_reset(gateway_t *gw);
bool gw_ota_target_for(const gateway_t *gw, uint16_t src, uint8_t mac_out[8]);
bool gw_ota_in_transfer(const gateway_t *gw, uint16_t src);
bool gw_ota_can_offer_now(const gateway_t *gw, uint16_t src);
void gw_ota_finish_target(gateway_t *gw, uint16_t src, const uint8_t mac[8], uint8_t status);
void gw_ota_on_associate(gateway_t *gw, const uint8_t mac[8]);
void gw_ota_on_join_announce(gateway_t *gw, const uint8_t mac[8]);
void gw_ota_on_status(gateway_t *gw, uint16_t src);
void gw_ota_request(gateway_t *gw, uint16_t src, const uint8_t *pt);
bool gw_ota_poll(gateway_t *gw, uint16_t src, uint8_t seq);
void gw_ota_offer_command(gateway_t *gw, const uint8_t *payload, size_t len);
void gw_ota_data_command(gateway_t *gw, const uint8_t *payload, size_t len);

// Air TX/RX (gw_rf.c)
void gw_send_ack(gateway_t *gw, uint8_t seq, bool pending);
void gw_send_beacon(gateway_t *gw);
void gw_send_data_fp(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n, bool more);
void gw_send_data(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n);
bool gw_has_downlink(gateway_t *gw, uint16_t src);
void gw_handle_message(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, uint8_t seq, int8_t rssi, bool authed);
