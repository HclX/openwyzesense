// OpenWyzeSense sensor extensions: APP_OWS_INFO (0xC4), APP_OWS_DEBUG (0xC5), generic downlink commands (0xC6/0xC7),
// and rollback-protected cross-PAN migration (OWS_CMD_SET_NETWORK).
#include "sensor_internal.h"

#include <string.h>

#include "endian.h"
#include "timeutil.h"

void sensor_request_ows_info(sensor_t *s, uint32_t delay_ms, uint32_t now)
{
    if (s->state != SENSOR_JOINED || !s->io.ows_info) {
        return;
    }
    uint32_t at = now + delay_ms;
    if (!s->info_pending || time_before(at, s->info_at)) {
        s->info_at = at;
    }
    s->info_pending = true;
}

void sensor_send_ows_info(sensor_t *s, uint32_t now)
{
    uint32_t board_id = 0;
    uint32_t version = 0;
    int8_t slot = -1;
    bool confirmed = false;
    bool ota_window = false;
    if (!s->io.ows_info || !s->io.ows_info(s->io.ctx, &board_id, &version, &slot, &confirmed, &ota_window)) {
        s->step = ACT_NONE;
        return;
    }
    uint8_t pt[22] = {0};
    uint8_t slot_enc = 0u;
    if (slot == 0) {
        slot_enc = 1u;
    } else if (slot == 1) {
        slot_enc = 2u;
    }
    pt[0] = APP_OWS_INFO;
    memcpy(pt + 1, s->cfg.mac, 8);
    pt[9] = 0x01;
    pt[10] = (uint8_t)(slot_enc | (confirmed ? (1u << 2) : 0u) | (s->gw_ours ? (1u << 3) : 0u) |
                       (ota_window ? (1u << 4) : 0u) | (sensor_is_secured(s) ? (1u << 5) : 0u));
    pt[11] = s->cfg.type;
    ows_put_be32(pt + 12, version);
    ows_put_be32(pt + 16, board_id);
    sensor_send_report_msg(s, pt, sizeof pt, now);
}

bool sensor_send_debug(sensor_t *s, const uint8_t *data, uint8_t len, uint32_t delay_ms, uint32_t now)
{
    if (s->state != SENSOR_JOINED || len > sizeof s->debug_data || (len && !data)) {
        return false;
    }
    if (len) {
        memcpy(s->debug_data, data, len);
    }
    s->debug_len = len;
    s->debug_at = now + delay_ms;
    s->debug_pending = true;
    return true;
}

void sensor_send_ows_debug(sensor_t *s, uint32_t now)
{
    uint8_t pt[28] = {0};
    pt[0] = APP_OWS_DEBUG;
    memcpy(pt + 1, s->cfg.mac, 8);
    pt[9] = s->debug_len;
    if (s->debug_len) {
        memcpy(pt + 10, s->debug_data, s->debug_len);
    }
    sensor_send_report_msg(s, pt, (size_t)(10 + s->debug_len), now);
}

void sensor_send_ows_cmd_ack(sensor_t *s, uint32_t now)
{
    uint8_t pt[32] = {0};
    pt[0] = APP_OWS_CMD_ACK;
    memcpy(pt + 1, s->cfg.mac, 8);
    pt[9] = s->cmd.last_seq;
    pt[10] = s->cmd.last_op;
    pt[11] = s->cmd.last_status;
    pt[12] = s->cmd.last_len;
    if (s->cmd.last_len) {
        memcpy(pt + 13, s->cmd.last_data, s->cmd.last_len);
    }
    sensor_send_report_msg(s, pt, (size_t)(13 + s->cmd.last_len), now);
}

static void net_mig_begin(sensor_t *s, uint32_t now)
{
    s->net_mig.armed = false;
    s->net_mig.old_pan = s->pan;
    s->net_mig.old_coord = s->coord;
    s->net_mig.old_short = s->short_addr;
    s->pan = s->net_mig.new_pan;
    s->coord = s->net_mig.new_coord;
    s->short_addr = s->net_mig.new_short;
    s->net_mig.pending = true;
    s->sl.session = false;
    s->sl.hello_sent = false;
    s->sl.fails = 0;
    s->sl.event_expedited = false;
    s->sl.retry_at = now;
    s->polls_left = 0;
    if (!s->n_queued) {
        sensor_queue_report(s, APP_STATUS, now);
    }
    sensor_schedule(s, ACT_REPORT, now + SENSOR_REPORT_GAP_MS);
}

void sensor_net_mig_commit(sensor_t *s, uint32_t now)
{
    s->net_mig.pending = false;
    if (s->io.save) {
        s->io.save(s->io.ctx);
    }
    if (s->gw_ours) {
        sensor_request_ows_info(s, 1500, now);
    }
}

void sensor_net_mig_rollback(sensor_t *s, uint32_t now)
{
    s->pan = s->net_mig.old_pan;
    s->coord = s->net_mig.old_coord;
    s->short_addr = s->net_mig.old_short;
    s->net_mig.pending = false;
    s->sl.session = false;
    s->sl.hello_sent = false;
    s->sl.fails = 0;
    s->sl.event_expedited = false;
    s->sl.retry_at = now + SENSOR_REPORT_GAP_MS;
    s->polls_left = 0;
    sensor_schedule(s, s->n_queued ? ACT_REPORT : ACT_NONE, now + SENSOR_REPORT_GAP_MS);
}

void sensor_cmd_run_after_ack(sensor_t *s, uint32_t now)
{
    if (!s->cmd.after_ack) {
        return;
    }
    s->cmd.after_ack = false;
    if (s->net_mig.armed) {
        net_mig_begin(s, now);
        return;
    }
    if (s->io.ows_cmd_after_ack) {
        s->io.ows_cmd_after_ack(s->io.ctx, s->cmd.last_op);
    }
}

static uint8_t handle_set_network(sensor_t *s, const uint8_t *arg, uint8_t len, bool *after_ack)
{
    if (len != 6) {
        return OWS_CMD_BAD_ARG;
    }
    uint16_t new_pan = ows_get_be16(arg);
    uint16_t new_coord = ows_get_be16(arg + 2);
    uint16_t new_short = ows_get_be16(arg + 4);
    if (new_pan == 0x0000u || new_pan == 0xFFFFu || new_coord == 0x0000u || new_coord == 0xFFFFu ||
        new_short == 0x0000u || new_short == 0xFFFFu || new_short == new_coord) {
        return OWS_CMD_BAD_ARG;
    }
    if (s->net_mig.pending || s->net_mig.armed) {
        return OWS_CMD_REFUSED;
    }
    if (new_pan == s->pan && new_coord == s->coord && new_short == s->short_addr) {
        return OWS_CMD_OK;
    }
    s->net_mig.new_pan = new_pan;
    s->net_mig.new_coord = new_coord;
    s->net_mig.new_short = new_short;
    s->net_mig.armed = true;
    *after_ack = true;
    return OWS_CMD_OK;
}

// Wireless retry dedup window: long enough for retries, short enough that a restarted host reusing seq runs again (#118).
#define OWS_CMD_DEDUP_MS 60000u

bool sensor_handle_ows_cmd(sensor_t *s, const uint8_t *pt, size_t n, bool sealed, uint32_t now)
{
    if (n < 5 || s->state != SENSOR_JOINED || s->ota.active) {
        return false;
    }
    uint8_t seq = pt[1];
    uint8_t op = pt[2];
    uint8_t flags = pt[3];
    uint8_t len = pt[4];
    if (len > OWS_CMD_MAX_DATA || (size_t)(5 + len) > n) {
        return false;
    }
    // Wireless retry dedup: do not re-execute the same (seq, op) twice within OWS_CMD_DEDUP_MS; resend its cached result.
    bool dup = s->cmd.has_last && s->cmd.last_seq == seq && s->cmd.last_op == op &&
               (uint32_t)(now - s->cmd.last_ms) < OWS_CMD_DEDUP_MS;
    if (!dup) {
        uint8_t out[OWS_CMD_ACK_MAX_DATA] = {0};
        uint8_t out_len = 0;
        bool after_ack = false;
        uint8_t st = OWS_CMD_UNSUPPORTED;
        if (op == OWS_CMD_PING) {
            out_len = len > OWS_CMD_ACK_MAX_DATA ? OWS_CMD_ACK_MAX_DATA : len;
            if (out_len) {
                memcpy(out, pt + 5, out_len);
            }
            st = OWS_CMD_OK;
        } else if (op == OWS_CMD_REQ_INFO) {
            if (len != 0) {
                st = OWS_CMD_BAD_ARG;
            } else {
                sensor_request_ows_info(s, 250, now);
                st = OWS_CMD_OK;
            }
        } else if (op == OWS_CMD_SET_NETWORK) {
            st = handle_set_network(s, pt + 5, len, &after_ack);
        } else if (s->io.ows_cmd) {
            st = s->io.ows_cmd(s->io.ctx, op, pt + 5, len, sealed, out, &out_len, &after_ack);
            if (out_len > OWS_CMD_ACK_MAX_DATA) {
                out_len = OWS_CMD_ACK_MAX_DATA;
            }
        }
        s->cmd.has_last = true;
        s->cmd.last_seq = seq;
        s->cmd.last_op = op;
        s->cmd.last_status = st;
        s->cmd.last_len = out_len;
        s->cmd.after_ack = after_ack;
        s->cmd.last_ms = now;
        if (out_len) {
            memcpy(s->cmd.last_data, out, out_len);
        }
    }
    s->polls_left = 0;
    if (flags & OWS_CMD_FLAG_NO_ACK) {
        if (s->cmd.after_ack) {
            sensor_cmd_run_after_ack(s, now);
            return true;
        }
        sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
    } else {
        sensor_schedule(s, ACT_OWS_CMD_ACK, now + SENSOR_OTA_GAP_MS);
    }
    return true;
}
