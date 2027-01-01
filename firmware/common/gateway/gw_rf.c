// Gateway air-side TX/RX: IEEE 802.15.4 frames, association, sensor report/extension dispatch, and roaming overhear.
#include "gw_internal.h"

#include <string.h>

#include "endian.h"
#include "host_proto.h"
#include "mac154.h"
#include "ota.h"
#include "seclink.h"
#include "timeutil.h"
#include "wyze_app.h"

#define SUPERFRAME        0x4FFF  // non-beacon PAN coordinator, association permit off
#define SUPERFRAME_PERMIT 0xCFFF  // ... permit on (pairing)

// When a beacon request is answered (#84). Stock gateways start their beacon 38-156 ms after the request starts, at
// random (FACTS.md §3); the request itself is ~30 ms on the air, so that is ~8-126 ms after it ends, when gw_rx sees
// it. A beacon is ~40-45 ms on the air, so the windows are a beacon apart: pairing answers first.
#define BEACON_PERMIT_MS      5u  // pairing: 5-20 ms after the request
#define BEACON_PERMIT_SPAN    16u
#define BEACON_NO_PERMIT_MS   75u  // not pairing: 75-125 ms
#define BEACON_NO_PERMIT_SPAN 51u

#define OWS_INFO_FLAG_SECURED (1u << 5)

// --- frames out ---

void gw_send_ack(gateway_t *gw, uint8_t seq, bool pending)
{
    uint8_t ack[3];
    gw->io.tx(gw->io.ctx, ack, mac_build_ack(ack, seq, pending), 0);
}

void gw_send_beacon(gateway_t *gw)
{
    // FC 0x8000: beacon, short source address; superframe spec, no GTS, no pending addresses
    uint8_t b[11] = {0x00, 0x80, gw->bsn++};
    ows_put_le16(b + 3, gw->pan);
    ows_put_le16(b + 5, gw->short_addr);
    ows_put_le16(b + 7, gw->permit ? SUPERFRAME_PERMIT : SUPERFRAME);
    gw->io.tx(gw->io.ctx, b, sizeof b, 0);
}

// A data frame answering a data request (the only kind the gateway sends); `more` sets MAC Frame Pending.
void gw_send_data_fp(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n, bool more)
{
    uint8_t ct[APP_MAX_PAYLOAD], f[9 + APP_MAX_PAYLOAD];
    size_t len = app_encrypt(pt, n, ct);
    size_t flen = mac_build_data(f, gw->dsn++, gw->pan, dst, gw->short_addr, ct, len, true);
    if (more) {
        f[0] |= 1u << 4;  // IEEE 802.15.4 Frame Pending: more downlink frames wait for this sensor
    }
    gw->io.tx(gw->io.ctx, f, flen, GW_POLL_REPLY_GAP_US);
}

void gw_send_data(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n)
{
    gw_send_data_fp(gw, dst, pt, n, false);
}

static uint16_t gw_announce_features(const gateway_t *gw)
{
    return (uint16_t)(A6_OURS_INFO | A6_OURS_CMD | (gw->flags & GW_FLAG_OTA ? A6_OURS_OTA : 0u) |
                      (gw->have_net_key ? A6_OURS_SECURE : 0u));
}

// Whether the gateway has ANY downlink frame ready for a joined sensor: generic pending queue,
// staged OTA offer ready for this sensor, or queued 0x25 B0_REQ_INFO. Suppressed while src is mid-OTA transfer.
static bool has_downlink_ex(gateway_t *gw, uint16_t src, const gw_pending_t *skip, bool skip_sent_session)
{
    if (gw_joining(gw, src) || gw_ota_in_transfer(gw, src)) {
        return false;
    }
    if (gw_ota_can_offer_now(gw, src) || gw_has_info_req(gw, src)) {
        return true;
    }
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        const gw_pending_t *p = &gw->pending[i];
        if (!p->used || p->dst != src || p == skip) {
            continue;
        }
        uint32_t ttl = p->kind == PEND_DOWNLINK ? GW_DOWNLINK_MS : GW_PENDING_MS;
        if (gw->now_ms - p->queued_ms >= ttl) {
            continue;
        }
        if (skip_sent_session && p->sends && gw_pending_is_session(p)) {
            continue;
        }
        return true;
    }
    return false;
}

bool gw_has_downlink(gateway_t *gw, uint16_t src)
{
    return has_downlink_ex(gw, src, NULL, false);
}

static void send_pending(gateway_t *gw, gw_pending_t *p, uint8_t req_seq, int8_t req_rssi)
{
    uint8_t pt[APP_MAX_PAYLOAD], f[32];
    uint8_t kind = p->kind;
    uint64_t dst = p->dst;
    uint16_t short_addr = p->short_addr;
    uint8_t len = p->len;
    uint8_t mac[8], data[sizeof p->data];
    memcpy(mac, p->mac, sizeof mac);
    memcpy(data, p->data, sizeof data);
    // The pairing goes step by step: a sensor that polls again did not get the frame (another's report was on the air),
    // so it stays until gw_join_step() or GW_JOIN_SENDS. Sent only once, one collision ended the pairing (#217).
    // Likewise, keep SL_SESSION until a valid SL_FRAME proves receipt or GW_HELLO_SENDS (#237).
    bool join = kind == PEND_ASSOC_RESP || kind == PEND_JOIN_TOKEN || kind == PEND_JOIN_DONE;
    bool sess = gw_pending_is_session(p);
    bool resync = kind == PEND_OURS && len >= 2 && data[0] == APP_OURS && data[1] == SL_RESYNC;
    if (join || sess) {
        p->sends++;
    }
    uint8_t send_idx = p->sends;
    p->used = join ? p->sends < GW_JOIN_SENDS : (sess && p->sends < GW_HELLO_SENDS);
    bool more = kind != PEND_ASSOC_RESP && has_downlink_ex(gw, (uint16_t)dst, p, false);
    switch (kind) {
        case PEND_ASSOC_RESP:
            // FC 0xCC63: command, ack request, PAN-ID compression, extended -> extended
            f[0] = 0x63;
            f[1] = 0xCC;
            f[2] = gw->dsn++;
            ows_put_le16(f + 3, gw->pan);
            memcpy(f + 5, mac, 8);  // the sensor's extended address = its MAC
            ows_put_le64(f + 13, gw->ext);
            f[21] = MAC_CMD_ASSOC_RESP;
            ows_put_le16(f + 22, short_addr);
            f[24] = 0;  // status: success
            gw->io.tx(gw->io.ctx, f, 25, GW_POLL_REPLY_GAP_US);
            break;
        case PEND_JOIN_TOKEN:
            gw_send_data(gw, (uint16_t)dst, pt, app_build_join_token(pt, data));
            break;
        case PEND_JOIN_DONE: {
            size_t n = app_build_join_done(pt, data, gw->clock_ms);
            if (gw->flags & GW_FLAG_ANNOUNCE) {
                n = app_mark_ours(pt, n, gw_announce_features(gw));
            }
            gw_send_data(gw, (uint16_t)dst, pt, n);
            break;
        }
        case PEND_KEYPAD_REPLY:
        case PEND_OURS:
            gw_send_data_fp(gw, (uint16_t)dst, data, len, more);
            break;
        case PEND_DOWNLINK:
            gw_send_app_fp(gw, (uint16_t)dst, data, len, more);
            break;
        default:
            break;
    }
    // Emit diagnostic events strictly AFTER the RF reply is on its way (#238).
    if (sess) {
        if (gw->diag.sl_session_tx < UINT16_MAX) {
            gw->diag.sl_session_tx++;
        }
        gw_session_t *x = gw_session_of(gw, (uint16_t)dst);
        if (x) {
            x->await_confirm = true;
            x->sess_sends = send_idx;
            x->sess_seq = req_seq;
            x->sess_rssi = req_rssi;
            x->last_ms = gw->now_ms;
        }
        gw_sensor_t *s = gw_diag_sensor_by_short(gw, (uint16_t)dst);
        uint8_t extra = (uint8_t)((send_idx & 0x7Fu) | (more ? 0x80u : 0u));
        gw_diag_emit(gw, GW_DIAG_SL_SESSION, GW_DIAG_SESS_TX, (uint16_t)dst, s, req_seq, req_rssi, extra);
    } else if (resync) {
        if (gw->diag.sl_resync_tx < UINT16_MAX) {
            gw->diag.sl_resync_tx++;
        }
        gw_diag_emit(gw, GW_DIAG_SL_RESYNC, GW_DIAG_RESYNC_TX, (uint16_t)dst,
                     gw_diag_sensor_by_short(gw, (uint16_t)dst), req_seq, req_rssi, 0);
    }
}

// A message from src: it has what the step of the pairing before it was waiting for.
static void gw_join_step(gateway_t *gw, uint16_t src, const uint8_t *pt)
{
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        gw_pending_t *p = &gw->pending[i];
        if (!p->used) {
            continue;
        }
        if (pt[0] == APP_JOIN_ANNOUNCE ? p->kind == PEND_ASSOC_RESP && p->short_addr == src
                                       : p->dst == src && (p->kind == PEND_JOIN_TOKEN ||
                                                           (p->kind == PEND_JOIN_DONE && pt[0] != APP_JOIN_RESPONSE))) {
            p->used = false;
        }
    }
}

// --- association ---

static void associate(gateway_t *gw, uint64_t ext)
{
    uint8_t mac[8];
    if (!ext) {
        return;  // an all-zero address: a stock v1 contact that lost its MAC is never paired (#31)
    }
    gw_expire_joining(gw);
    ows_put_le64(mac, ext);
    int32_t s = gw_short_of(gw, mac);
    gw_forget_joining_mac(gw, mac);
    if (s <= 0 || s > 0xFFFD || (uint16_t)s == gw->short_addr) {
        s = -1;
    }
    // its old address, unless another sensor in the table has it too (a stock table can: known-issues.md §2):
    // then a new one, so no two sensors share an address
    for (size_t i = 0; s >= 0 && i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == s && memcmp(gw->sensors[i].mac, mac, 8) != 0) {
            s = -1;
        }
    }
    if (s < 0) {  // new sensor: next free address in 0x0001..0xFFFD (stock monotonic, wrapping collision-free)
        s = gw_alloc_short_addr(gw);
        if (s < 0) {
            return;
        }
    }
    gw_forget_joining_short(gw, (uint16_t)s);
    if (!gw_add_sensor(gw, mac, (uint16_t)s)) {
        return;
    }
    gw_sensor_t *ps = gw_sensor_by_mac(gw, mac);
    if (ps) {
        ps->has_mac_seq = false;
        ps->diag_sent = false;
        ps->diag_mac_dirty = false;
        ps->diag_sl_dirty = false;
        ps->diag_gap_delta = 0;
    }
    gw_ota_on_associate(gw, mac);
    gw_forget_type(gw, (uint16_t)s);  // a new join: no B0 for it until it reports again (as the stock dongle)
    gw_pending_t *p = gw_queue(gw, ext, PEND_ASSOC_RESP);
    if (!p) {
        return;
    }
    p->short_addr = (uint16_t)s;
    memcpy(p->mac, mac, 8);
}

// --- decrypted sensor messages ---

static void handle_report(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi, bool authed)
{
    if (n < 16 || !gw_heard(gw, src, pt + 1, authed)) {
        return;
    }
    // byte 13 is the data length; byte 12 is the low-battery flag (FACTS.md), not a length high byte
    size_t need = pt[0] == APP_MOTION_SUMMARY ? 23u : 16u + (size_t)pt[13];
    if (need > n) {
        return;
    }
    if (pt[0] == APP_STATUS) {
        gw_ota_on_status(gw, src);
    }
    if (pt[0] != APP_MOTION_SUMMARY) {
        gw_set_type(gw, src, pt + 1, pt[9]);
    }
    if ((gw->flags & GW_FLAG_DEDUP) && gw_seen_lately(gw, src, pt, n)) {
        return;
    }
    uint8_t payload[HOST_MAX_PACKET];
    size_t len = host_alarm_payload(payload, pt, n, gw->clock_ms, (uint8_t)-rssi);
    if (len) {
        gw_host_send(gw, HOST_ALARM, payload, len);
    }
}

static void handle_alarm2(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi, bool authed)
{
    // 0xEA: keypad/leak event -> 0x5355, matching stock dongle's 0xEA path (0x04166, FACTS §4.0).
    // Plaintext: [EA][MAC(8)][type][len][constant][battery][reserved][subtype][data...][constant][sequence]
    if (n < 11 || !gw_heard(gw, src, pt + 1, authed)) {
        return;
    }
    size_t copy = (size_t)pt[10] + 11u;
    if (copy > 30 || copy > n) {
        return;
    }
    gw_set_type(gw, src, pt + 1, pt[9]);
    if ((gw->flags & GW_FLAG_DEDUP) && gw_seen_lately(gw, src, pt, copy)) {
        return;
    }
    uint8_t out[32];
    memcpy(out, pt, copy);
    out[copy] = (uint8_t)-rssi;
    gw_host_send(gw, HOST_ALARM2, out, copy + 1u);
}

static void handle_history_log(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi, bool authed)
{
    // AD: stock v1 50-entry offline missed-event record -> synthetic A2 HOST_ALARM
    if (n < 22 || pt[18] != APP_EVENT || !gw_heard(gw, src, pt + 1, authed)) {
        return;
    }
    gw_set_type(gw, src, pt + 1, pt[9]);
    if ((gw->flags & GW_FLAG_DEDUP) && gw_seen_lately(gw, src, pt, 22)) {
        return;
    }
    uint64_t ts = ows_get_be64(pt + 10);
    if (ts < 1000000000000ull || (gw->clock_ms != 0 && ts > gw->clock_ms)) {
        ts = gw->clock_ms;  // sensor clock was unsynced (or ahead of gateway): rebase onto gateway clock
    }
    if (gw->history_seen && ts == gw->last_history_ms) {
        gw->history_tie++;
        ts += gw->history_tie;
    } else {
        gw->history_seen = true;
        gw->history_tie = 0;
        gw->last_history_ms = ts;
    }
    uint8_t ev[17] = {APP_EVENT};
    memcpy(ev + 1, pt + 1, 8);
    ev[9] = pt[9];
    ev[13] = 1;
    ev[14] = pt[19];
    ev[15] = pt[20];
    ev[16] = pt[21];
    uint8_t payload[HOST_MAX_PACKET];
    size_t len = host_alarm_payload(payload, ev, sizeof ev, ts, (uint8_t)-rssi);
    if (len) {
        gw_host_send(gw, HOST_ALARM, payload, len);
    }
}

static void handle_join_announce(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n)
{
    static const uint8_t zero[8];
    // Only while pairing, as stock (FACTS.md 0x5320: gated by permitJoinActive)
    if (n < 11 || !gw->permit || !memcmp(pt + 1, zero, 8)) {
        return;  // zero MAC: stock v1 contact that lost its MAC (#31)
    }
    gw_expire_joining(gw);
    gw_set_type(gw, src, pt + 1, pt[9]);
    gw_ota_on_join_announce(gw, pt + 1);
    size_t slot = GW_MAX_JOINING;
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && (gw->joining[i].short_addr == src || !memcmp(gw->joining[i].mac, pt + 1, 8))) {
            slot = i;
            break;
        }
    }
    for (size_t i = 0; slot == GW_MAX_JOINING && i < GW_MAX_JOINING; i++) {
        if (!gw->joining[i].used) {
            slot = i;
        }
    }
    if (slot == GW_MAX_JOINING) {  // all 4 active within 30 s: evict oldest so pairing never wedges
        slot = 0;
        for (size_t i = 1; i < GW_MAX_JOINING; i++) {
            if (time_before(gw->joining[i].at_ms, gw->joining[slot].at_ms)) {
                slot = i;
            }
        }
    }
    gw->joining[slot].used = true;
    gw->joining[slot].short_addr = src;
    memcpy(gw->joining[slot].mac, pt + 1, 8);
    gw->joining[slot].at_ms = gw->now_ms;
    gw_host_send(gw, HOST_SCAN_RESULT, pt, 11);
}

static void handle_ows_info(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi, bool authed)
{
    if (n < 22 || !gw_heard(gw, src, pt + 1, authed)) {
        return;
    }
    uint8_t out[31];
    ows_put_be64(out, gw->clock_ms);
    memcpy(out + 8, pt, 22);
    if (authed) {
        out[8 + 10] |= (uint8_t)OWS_INFO_FLAG_SECURED;  // mark secured even for pre-bit5 v0.2.15..v0.2.17 sensors
    }
    out[30] = (uint8_t)rssi;
    gw_ows_send(gw, OWS_SUB_SENSOR_INFO, out, sizeof out);
}

static void handle_ows_debug(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi, bool authed)
{
    if (n < 10 || !gw_heard(gw, src, pt + 1, authed)) {
        return;
    }
    uint8_t plen = pt[9];
    if (plen > 18 || n < (size_t)(10 + plen)) {
        return;
    }
    uint8_t out[36];
    ows_put_be64(out, gw->clock_ms);
    memcpy(out + 8, pt + 1, 8);  // mac
    out[16] = plen;
    if (plen) {
        memcpy(out + 17, pt + 10, plen);
    }
    out[17 + plen] = (uint8_t)rssi;
    gw_ows_send(gw, OWS_SUB_SENSOR_DEBUG, out, (size_t)(18 + plen));
}

static void handle_ows_cmd_ack(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi, bool authed)
{
    if (n < 13 || !gw_heard(gw, src, pt + 1, authed)) {
        return;
    }
    uint8_t plen = pt[12];
    if (plen > OWS_CMD_ACK_MAX_DATA || n < (size_t)(13 + plen)) {
        return;
    }
    uint8_t out[8 + 12 + OWS_CMD_ACK_MAX_DATA + 1];
    ows_put_be64(out, gw->clock_ms);
    memcpy(out + 8, pt + 1, (size_t)(12 + plen));
    out[20 + plen] = (uint8_t)rssi;
    gw_ows_send(gw, OWS_SUB_SENSOR_CMD_RSP, out, (size_t)(21 + plen));
}

void gw_handle_message(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, uint8_t seq, int8_t rssi, bool authed)
{
    uint8_t payload[HOST_MAX_PACKET];
    switch (pt[0]) {
        case APP_OURS:
            if (n >= 2 && pt[1] == SL_HELLO) {
                gw_secure_hello(gw, src, pt, n, seq, rssi);
            } else if (n >= 2 && pt[1] == SL_FRAME && !authed) {
                gw_secure_frame(gw, src, pt, n, seq, rssi);
            } else if (n >= 15 && (pt[1] == APP_OTA_REQUEST || pt[1] == APP_OTA_DONE) &&
                       gw_heard(gw, src, pt + 2, authed)) {
                const uint8_t *m = pt + 1;  // message after APP_OURS: sub-ID, MAC, ...
                uint8_t mac[8];
                if (m[0] == APP_OTA_REQUEST) {
                    gw_ota_request(gw, src, m);
                } else if (gw_ota_target_for(gw, src, mac)) {
                    size_t plen = n >= 17 ? 15u : 13u;  // MAC, status, version [, detail_be16]
                    memcpy(payload, m + 1, plen);
                    gw_ows_send(gw, OWS_SUB_OTA_DONE, payload, plen);
                    gw_ota_finish_target(gw, src, mac, m[9]);
                }
            }
            break;
        case APP_STATUS:
        case APP_EVENT:
        case APP_CLIMATE:
        case APP_MOTION_SUMMARY:
            handle_report(gw, src, pt, n, rssi, authed);
            break;
        case APP_ALARM2:
            handle_alarm2(gw, src, pt, n, rssi, authed);
            break;
        case APP_HISTORY_LOG:
            handle_history_log(gw, src, pt, n, rssi, authed);
            break;
        case APP_DECOMM_ACK:
            break;
        case APP_JOIN_ANNOUNCE:
            handle_join_announce(gw, src, pt, n);
            break;
        case APP_JOIN_RESPONSE:  // A5 -> reply to Get Sensor R1: A5 plaintext bytes 0-26 (FACTS.md §9)
            if (n >= 27) {
                gw_host_send(gw, HOST_GET_R1 + 1, pt, 27);
            }
            break;
        case 0xC1:  // legacy unsecured OTA request (v0.2.11 sensors migrating to seclink)
            if (n >= 14 && gw_heard(gw, src, pt + 1, authed)) {
                gw_ota_request(gw, src, pt);
            }
            break;
        case 0xC3: {  // legacy unsecured OTA done
            uint8_t mac[8];
            if (n >= 14 && gw_heard(gw, src, pt + 1, authed) && gw_ota_target_for(gw, src, mac)) {
                memcpy(payload, pt + 1, 13);
                gw_ows_send(gw, OWS_SUB_OTA_DONE, payload, 13);
                gw_ota_finish_target(gw, src, mac, pt[9]);
            }
            break;
        }
        case APP_OWS_INFO:
            handle_ows_info(gw, src, pt, n, rssi, authed);
            break;
        case APP_OWS_DEBUG:
            handle_ows_debug(gw, src, pt, n, rssi, authed);
            break;
        case APP_OWS_CMD_ACK:
            handle_ows_cmd_ack(gw, src, pt, n, rssi, authed);
            break;
        default:
            break;
    }
}

// GW_FLAG_ROAM: a report from a sensor another gateway owns, heard but not ACKed, for the host to compare signal
// strengths and fill in what the owner missed. Best effort: sent once, not kept for resending.
static void overheard(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi)
{
    static const uint8_t zero[8];
    uint8_t buf[OWS_MAX_PAYLOAD], pkt[HOST_MAX_PACKET];
    size_t len;
    if (n >= 2 && pt[0] == APP_OURS && (pt[1] == SL_FRAME || pt[1] == SL_HELLO)) {
        if (pt[1] == SL_FRAME) {
            if (n < SL_FRAME_HDR) {
                return;
            }
            len = SL_OVERHEAD + (size_t)pt[2];
        } else {
            len = SL_HELLO_LEN;
        }
        if (len > n || 4 + len > sizeof buf || ((gw->flags & GW_FLAG_DEDUP) && gw_seen_lately(gw, src, pt, len))) {
            return;
        }
        buf[0] = OWS_SUB_OVERHEARD_SEALED;
        ows_put_le16(buf + 1, src);
        buf[3] = (uint8_t)-rssi;
        memcpy(buf + 4, pt, len);
        len = host_build(pkt, HOST_OWS_RSP, buf, 4 + len, true);
        if (len) {
            gw->io.host(gw->io.ctx, pkt, len);
        }
        return;
    }
    if (pt[0] != APP_STATUS && pt[0] != APP_EVENT && pt[0] != APP_CLIMATE && pt[0] != APP_MOTION_SUMMARY) {
        return;
    }
    if (n < 9 || !memcmp(pt + 1, zero, 8)) {
        return;  // a zero MAC names no sensor (#31)
    }
    if ((gw->flags & GW_FLAG_DEDUP) && gw_seen_lately(gw, src, pt, n)) {
        return;
    }
    if (n < 14 || 9 + (pt[0] == APP_MOTION_SUMMARY ? 23u : 16u + (size_t)pt[13]) > sizeof buf - 3) {
        return;
    }
    len = host_alarm_payload(buf + 3, pt, n, gw->clock_ms, (uint8_t)-rssi);
    if (!len) {
        return;
    }
    buf[0] = OWS_SUB_OVERHEARD;
    ows_put_le16(buf + 1, src);
    len = host_build(pkt, HOST_OWS_RSP, buf, 3 + len, true);
    if (len) {
        gw->io.host(gw->io.ctx, pkt, len);
    }
}

static void handle_data_req(gateway_t *gw, const mac_frame_t *m, bool ours, int8_t rssi)
{
    bool short_src = m->src_mode == MAC_ADDR_SHORT;
    // Mid-OTA block transfers take precedence over queued PEND_DOWNLINK commands so a command queued while
    // transferring never interrupts block delivery or gets silently dropped by the busy sensor.
    bool ota_active = short_src && gw_ota_in_transfer(gw, (uint16_t)m->src);
    if (ota_active && ours && gw_ota_poll(gw, (uint16_t)m->src, m->seq)) {
        return;
    }
    gw_pending_t *p = ota_active ? NULL : gw_next_pending(gw, m->src);
    if (!ours && !p) {  // a sensor still associating polls with its extended address: ours if we queued for it
        return;
    }
    if (!p && !ota_active && short_src && gw_ota_poll(gw, (uint16_t)m->src, m->seq)) {
        return;
    }
    // A sensor we have reports from gets B0 time sync, unless it is a v2 contact/motion (FACTS.md §3) or still joining;
    // an explicit 0x25 info request always permits B0 so OWS v2 sensors can answer B0_REQ_INFO.
    int type = short_src ? gw_type_of(gw, (uint16_t)m->src) : -1;
    bool info_req = short_src && gw_has_info_req(gw, (uint16_t)m->src);
    // When provisioning SL_KEY to an unsecured sensor, send B0 (carrying A6_OURS_SECURE + FP=1) first so
    // v0.2.15..v0.2.17 sensors latch A6_OURS_SECURE before polling SL_KEY 30 ms later in the same wakeup.
    bool sl_key_pending =
        p && p->kind == PEND_DOWNLINK && p->len >= 2 && p->data[0] == APP_OURS && p->data[1] == SL_KEY;
    bool time_sync = (!p || (sl_key_pending && info_req)) &&
                     ((type >= 0 && type != SENSOR_CONTACT_V2 && type != SENSOR_MOTION_V2) || info_req) &&
                     !gw_joining(gw, (uint16_t)m->src) && !(short_src && gw_ota_target_for(gw, (uint16_t)m->src, NULL));
    if (time_sync && sl_key_pending) {
        p = NULL;
    }
    gw_send_ack(gw, m->seq, p || time_sync);
    if (p) {
        send_pending(gw, p, m->seq, rssi);
    } else if (time_sync) {
        uint8_t pt[APP_MAX_PAYLOAD];
        size_t n = app_build_time_sync(pt, gw->clock_ms);
        if (gw->flags & GW_FLAG_ANNOUNCE) {
            uint16_t feats = gw_announce_features(gw);
            if (gw_consume_info_req(gw, (uint16_t)m->src)) {
                feats |= B0_REQ_INFO;
            }
            n = app_mark_ours(pt, n, feats);
        }
        gw_send_app_fp(gw, (uint16_t)m->src, pt, n, gw_has_downlink(gw, (uint16_t)m->src));
    }
}

void gw_rx(gateway_t *gw, const uint8_t *frame, size_t len, int8_t rssi)
{
    mac_frame_t m;
    if (!mac_parse(frame, len, &m)) {
        return;
    }
    if (m.type == MAC_CMD && m.cmd == MAC_CMD_BEACON_REQ) {
        if (!gw->beacon_due) {  // answered by gw_tick, after a random delay (BEACON_*)
            gw->rng ^= ((uint32_t)(uint8_t)rssi << 24) ^ gw->now_ms;  // two gateways' sequences drift apart
            uint32_t r = gw_next_random(gw);
            gw->beacon_at_ms = gw->now_ms + (gw->permit ? BEACON_PERMIT_MS + r % BEACON_PERMIT_SPAN
                                                        : BEACON_NO_PERMIT_MS + r % BEACON_NO_PERMIT_SPAN);
            gw->beacon_due = true;
        }
        return;
    }
    if (!m.dst_mode || m.dst_pan != gw->pan || m.dst != gw->short_addr) {
        return;
    }
    // GW_FLAG_ROAM: frames from a sensor that is not ours are another gateway's to ACK and answer
    bool roam = (gw->flags & GW_FLAG_ROAM) != 0;
    bool ours = !roam || (m.src_mode == MAC_ADDR_SHORT && gw_owns(gw, (uint16_t)m.src));

    if (m.type == MAC_CMD && m.cmd == MAC_CMD_ASSOC_REQ) {
        if (roam && !gw->permit) {
            return;
        }
        gw_send_ack(gw, m.seq, false);
        if (gw->permit && m.src_mode == MAC_ADDR_EXT) {
            associate(gw, m.src);
        }
    } else if (m.type == MAC_CMD && m.cmd == MAC_CMD_DATA_REQ) {
        uint8_t diag_kind = 0, diag_delta = 0;
        bool emit_seq = ours && m.src_mode == MAC_ADDR_SHORT &&
                        gw_diag_note_mac_seq(gw, (uint16_t)m.src, m.seq, rssi, &diag_kind, &diag_delta);
        handle_data_req(gw, &m, ours, rssi);
        if (emit_seq) {
            gw_diag_emit(gw, diag_kind, 0, (uint16_t)m.src, gw_diag_sensor_by_short(gw, (uint16_t)m.src), m.seq, rssi,
                         diag_delta);
        }
    } else if (m.type == MAC_DATA && m.ack_req) {
        uint8_t pt[APP_MAX_PAYLOAD];
        if (m.src_mode != MAC_ADDR_SHORT || !m.payload_len || m.payload_len > sizeof pt || m.payload_len % 16) {
            if (ours) {
                gw_send_ack(gw, m.seq, false);
            }
            return;
        }
        uint8_t diag_kind = 0, diag_delta = 0;
        bool emit_seq = ours && gw_diag_note_mac_seq(gw, (uint16_t)m.src, m.seq, rssi, &diag_kind, &diag_delta);
        aes128_ecb_decrypt(app_key, m.payload, pt, m.payload_len);
        // A secured frame we cannot open (no net_key yet, or no session): no ACK so the sensor retries with SL_HELLO.
        bool unkeyed =
            pt[0] == APP_OURS && pt[1] == SL_FRAME && (!gw->have_net_key || !gw_session_of(gw, (uint16_t)m.src));
        if (ours) {
            gw_join_step(gw, (uint16_t)m.src, pt);
        }
        if (ours && !unkeyed) {
            bool is_sl_frame = pt[0] == APP_OURS && pt[1] == SL_FRAME;
            gw_send_ack(gw, m.seq, has_downlink_ex(gw, (uint16_t)m.src, NULL, is_sl_frame));
        }
        if (ours) {
            gw_handle_message(gw, (uint16_t)m.src, pt, m.payload_len, m.seq, rssi, false);
        } else {
            overheard(gw, (uint16_t)m.src, pt, m.payload_len, rssi);
        }
        if (emit_seq) {
            gw_diag_emit(gw, diag_kind, 0, (uint16_t)m.src, gw_diag_sensor_by_short(gw, (uint16_t)m.src), m.seq, rssi,
                         diag_delta);
        }
    }
}
