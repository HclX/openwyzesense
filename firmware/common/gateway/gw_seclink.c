// Gateway-side secured link sessions, authenticated frame sealing/opening, and seclink/seq diagnostics (#238).
#include "gw_internal.h"

#include <string.h>

#include "endian.h"
#include "host_proto.h"
#include "seclink.h"
#include "timeutil.h"
#include "wyze_app.h"

static void sat_add_u16(uint16_t *dst, uint32_t add)
{
    uint32_t sum = (uint32_t)*dst + add;
    *dst = sum > UINT16_MAX ? UINT16_MAX : (uint16_t)sum;
}

static uint8_t sat_add_u8(uint8_t a, uint32_t add)
{
    uint32_t sum = (uint32_t)a + add;
    return sum > UINT8_MAX ? UINT8_MAX : (uint8_t)sum;
}

gw_sensor_t *gw_diag_sensor_by_short(gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == short_addr) {
            return &gw->sensors[i];
        }
    }
    return NULL;
}

void gw_diag_emit(gateway_t *gw, uint8_t kind, uint8_t reason, uint16_t src, const gw_sensor_t *s, uint8_t seq,
                  int8_t rssi, uint8_t extra)
{
    uint8_t buf[23], pkt[HOST_MAX_PACKET];
    if (!(gw->flags & GW_FLAG_DIAG)) {
        return;
    }
    if (gw->now_ms - gw->diag.rate_window_ms >= 1000u) {
        gw->diag.rate_window_ms = gw->now_ms;
        gw->diag.rate_count = 0;
    }
    if (gw->diag.rate_count >= GW_DIAG_MAX_PER_S) {
        sat_add_u16(&gw->diag.diag_dropped, 1);
        return;
    }
    gw->diag.rate_count++;
    memset(buf, 0, sizeof buf);
    buf[0] = OWS_SUB_SECLINK_DIAG;
    buf[1] = OWS_DIAG_OP_EVENT;
    buf[2] = kind;
    buf[3] = reason;
    ows_put_le16(buf + 4, src);
    buf[6] = seq;
    buf[7] = (uint8_t)rssi;
    if (s) {
        memcpy(buf + 8, s->mac, 8);
        ows_put_le16(buf + 16, s->mac_missing);
        ows_put_le16(buf + 18, s->mac_dups);
        ows_put_le16(buf + 20, s->sl_missing);
    }
    buf[22] = extra;
    size_t len = host_build(pkt, HOST_OWS_RSP, buf, sizeof buf, true);
    if (len) {
        gw->io.host(gw->io.ctx, pkt, len);
    }
}

bool gw_diag_note_mac_seq(gateway_t *gw, uint16_t src, uint8_t seq, int8_t rssi, uint8_t *out_kind, uint8_t *out_delta)
{
    (void)rssi;
    gw_sensor_t *s = gw_diag_sensor_by_short(gw, src);
    if (!s) {
        return false;
    }
    if (!s->has_mac_seq) {
        s->has_mac_seq = true;
        s->last_mac_seq = seq;
        return false;
    }
    uint8_t diff = (uint8_t)(seq - s->last_mac_seq);
    if (diff == 0) {
        sat_add_u16(&s->mac_dups, 1);
        return false;
    }
    s->last_mac_seq = seq;
    if (diff == 1) {
        return false;
    }
    if (diff >= 128u) {
        // Large backward jump / sensor reboot: reset baseline without inflating mac_missing.
        s->diag_mac_dirty = false;
        s->diag_sl_dirty = false;
        s->diag_gap_delta = 0;
        *out_kind = GW_DIAG_SEQ_RESET;
        *out_delta = diff;
        return true;
    }
    uint8_t missing = (uint8_t)(diff - 1u);
    sat_add_u16(&s->mac_missing, missing);
    s->diag_gap_delta = sat_add_u8(s->diag_gap_delta, missing);
    if (!s->diag_sent || gw->now_ms - s->diag_last_ms >= GW_DIAG_GAP_MS) {
        *out_kind = GW_DIAG_MAC_GAP;
        *out_delta = s->diag_gap_delta;
        s->diag_sent = true;
        s->diag_last_ms = gw->now_ms;
        s->diag_mac_dirty = false;
        s->diag_sl_dirty = false;
        s->diag_gap_delta = 0;
        return true;
    }
    s->diag_mac_dirty = true;
    return false;
}

void gw_diag_flush(gateway_t *gw, uint32_t now_ms)
{
    if (!(gw->flags & GW_FLAG_DIAG)) {
        return;
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        gw_sensor_t *s = &gw->sensors[i];
        if (!s->diag_mac_dirty && !s->diag_sl_dirty) {
            continue;
        }
        if (s->diag_sent && now_ms - s->diag_last_ms < GW_DIAG_GAP_MS) {
            continue;
        }
        uint8_t kind = s->diag_mac_dirty ? GW_DIAG_MAC_GAP : GW_DIAG_SL_GAP;
        uint8_t delta = s->diag_gap_delta;
        s->diag_sent = true;
        s->diag_last_ms = now_ms;
        s->diag_mac_dirty = false;
        s->diag_sl_dirty = false;
        s->diag_gap_delta = 0;
        gw_diag_emit(gw, kind, 0, s->short_addr, s, s->last_mac_seq, 0, delta);
    }
    for (size_t i = 0; i < GW_MAX_SESSIONS; i++) {
        gw_session_t *x = &gw->sessions[i];
        if (!x->used || !x->await_confirm || x->sess_sends < GW_HELLO_SENDS) {
            continue;
        }
        if (now_ms - x->last_ms < GW_SESSION_CONFIRM_MS) {
            continue;
        }
        x->await_confirm = false;
        sat_add_u16(&gw->diag.sl_session_exhausted, 1);
        gw_sensor_t *s = gw_diag_sensor_by_short(gw, x->short_addr);
        gw_diag_emit(gw, GW_DIAG_SL_SESSION, GW_DIAG_SESS_EXHAUSTED, x->short_addr, s, x->sess_seq, x->sess_rssi,
                     x->sess_sends);
    }
}

void gw_diag_command(gateway_t *gw, const uint8_t *sub, size_t sub_len)
{
    uint8_t out[OWS_MAX_PAYLOAD];
    uint8_t op = sub_len ? sub[0] : OWS_DIAG_OP_STATS;
    if (op == OWS_DIAG_OP_STATS) {
        out[0] = OWS_DIAG_OP_STATS;
        ows_put_le16(out + 1, gw->diag.sl_hello_rx);
        ows_put_le16(out + 3, gw->diag.sl_hello_ok);
        ows_put_le16(out + 5, gw->diag.sl_hello_bad_tag);
        ows_put_le16(out + 7, gw->diag.sl_hello_unpaired);
        ows_put_le16(out + 9, gw->diag.sl_hello_no_key);
        ows_put_le16(out + 11, gw->diag.sl_hello_queue_full);
        ows_put_le16(out + 13, gw->diag.sl_session_tx);
        ows_put_le16(out + 15, gw->diag.sl_session_exhausted);
        ows_put_le16(out + 17, gw->diag.sl_resync_tx);
        ows_put_le16(out + 19, gw->diag.sl_frame_no_session);
        ows_put_le16(out + 21, gw->diag.sl_frame_bad_open);
        ows_put_le16(out + 23, gw->diag.diag_dropped);
        out[25] = (uint8_t)gw->n_sensors;
        gw_ows_send(gw, OWS_SUB_SECLINK_DIAG, out, 26);
        return;
    }
    if (op == OWS_DIAG_OP_SENSORS) {
        uint8_t start = sub_len >= 2 ? sub[1] : 0;
        uint8_t count = 0;
        out[0] = OWS_DIAG_OP_SENSORS;
        out[1] = (uint8_t)gw->n_sensors;
        out[2] = start;
        for (size_t i = start; i < gw->n_sensors && count < 3u; i++) {
            const gw_sensor_t *s = &gw->sensors[i];
            uint8_t *p = out + 4 + (size_t)count * 16u;
            memcpy(p, s->mac, 8);
            p[8] = s->last_mac_seq;
            p[9] = (uint8_t)((s->has_mac_seq ? 1u : 0u) | ((s->diag_mac_dirty || s->diag_sl_dirty) ? 2u : 0u) |
                             (s->secure ? 4u : 0u));
            ows_put_le16(p + 10, s->mac_missing);
            ows_put_le16(p + 12, s->mac_dups);
            ows_put_le16(p + 14, s->sl_missing);
            count++;
        }
        out[3] = count;
        gw_ows_send(gw, OWS_SUB_SECLINK_DIAG, out, 4 + (size_t)count * 16u);
    }
}

gw_session_t *gw_session_of(gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < GW_MAX_SESSIONS; i++) {
        if (gw->sessions[i].used && gw->sessions[i].short_addr == short_addr) {
            return &gw->sessions[i];
        }
    }
    return NULL;
}

void gw_drop_session(gateway_t *gw, uint16_t short_addr)
{
    gw_session_t *x = gw_session_of(gw, short_addr);
    if (x) {
        memset(x, 0, sizeof *x);
    }
}

// A session for short_addr: its old one, a free one, or the least recently used (that sensor will be asked again).
static gw_session_t *new_session(gateway_t *gw, uint16_t short_addr)
{
    gw_session_t *x = gw_session_of(gw, short_addr);
    for (size_t i = 0; i < GW_MAX_SESSIONS && !x; i++) {
        if (!gw->sessions[i].used) {
            x = &gw->sessions[i];
        }
    }
    if (!x) {
        x = &gw->sessions[0];
        for (size_t i = 1; i < GW_MAX_SESSIONS; i++) {
            if (time_before(gw->sessions[i].last_ms, x->last_ms)) {
                x = &gw->sessions[i];
            }
        }
    }
    memset(x, 0, sizeof *x);
    x->used = true;
    x->short_addr = short_addr;
    x->last_ms = gw->now_ms;
    return x;
}

// One of our messages (4F ..) for dst's next poll.
bool gw_queue_ours(gateway_t *gw, uint16_t dst, const uint8_t *msg, size_t n)
{
    gw_pending_t *p = n <= sizeof p->data ? gw_queue(gw, dst, PEND_OURS) : NULL;
    if (p) {
        memcpy(p->data, msg, n);
        p->len = (uint8_t)n;
        return true;
    }
    return false;
}

bool gw_pending_is_session(const gw_pending_t *p)
{
    return p->used && p->kind == PEND_OURS && p->len >= 2 && p->data[0] == APP_OURS && p->data[1] == SL_SESSION;
}

void gw_clear_session_pending(gateway_t *gw, uint16_t dst)
{
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        if (gw_pending_is_session(&gw->pending[i]) && gw->pending[i].dst == dst) {
            gw->pending[i].used = false;
        }
    }
}

// SL_HELLO: the sensor proves it has its key; a new session, and our half of it (SL_SESSION) on its next poll.
void gw_secure_hello(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, uint8_t seq, int8_t rssi)
{
    uint8_t ks[16], tag[SL_TAG], reply[SL_SESSION_LEN] = {APP_OURS, SL_SESSION};
    sat_add_u16(&gw->diag.sl_hello_rx, 1);
    if (!gw->have_net_key) {
        sat_add_u16(&gw->diag.sl_hello_no_key, 1);
        gw_diag_emit(gw, GW_DIAG_SL_HELLO, GW_DIAG_HELLO_NO_KEY, src, gw_diag_sensor_by_short(gw, src), seq, rssi, 0);
        return;
    }
    gw_sensor_t *ps = n >= SL_HELLO_LEN ? gw_paired(gw, src, pt + 2) : NULL;
    if (!ps) {
        sat_add_u16(&gw->diag.sl_hello_unpaired, 1);
        gw_diag_emit(gw, GW_DIAG_SL_HELLO, GW_DIAG_HELLO_UNPAIRED, src, gw_diag_sensor_by_short(gw, src), seq, rssi, 0);
        return;
    }
    sl_sensor_key(gw->net_key, pt + 2, ks);
    sl_hello_tag(ks, pt + 2, pt + 10, tag);
    if (!sl_equal(tag, pt + 18, SL_TAG)) {
        sat_add_u16(&gw->diag.sl_hello_bad_tag, 1);
        gw_diag_emit(gw, GW_DIAG_SL_HELLO, GW_DIAG_HELLO_BAD_TAG, src, ps, seq, rssi, 0);
        return;  // not the key we gave it (another network key, or forged)
    }
    gw_session_t *old = gw_session_of(gw, src);
    if (old && old->await_confirm && old->sess_sends >= GW_HELLO_SENDS) {
        old->await_confirm = false;
        sat_add_u16(&gw->diag.sl_session_exhausted, 1);
        gw_diag_emit(gw, GW_DIAG_SL_SESSION, GW_DIAG_SESS_EXHAUSTED, src, ps, old->sess_seq, old->sess_rssi,
                     old->sess_sends);
    }
    gw_session_t *x = new_session(gw, src);
    platform_random(reply + 2, SL_NONCE);
    sl_session_key(ks, pt + 10, reply + 2, x->key);
    sl_session_tag(ks, pt + 10, reply + 2, reply + 2 + SL_NONCE);
    if (!ps->secure) {  // saved once: a secured sensor says hello after each of its starts
        ps->secure = true;
        gw_nv_save_sensor(gw, ps);
        ps->info_req = true;  // prompt an immediate 0xC4 (secured=1) check-in
    }
    if (!gw_queue_ours(gw, src, reply, sizeof reply)) {
        sat_add_u16(&gw->diag.sl_hello_queue_full, 1);
        gw_diag_emit(gw, GW_DIAG_SL_HELLO, GW_DIAG_HELLO_QUEUE_FULL, src, ps, seq, rssi, 0);
        return;
    }
    sat_add_u16(&gw->diag.sl_hello_ok, 1);
    gw_diag_emit(gw, GW_DIAG_SL_HELLO, GW_DIAG_HELLO_OK, src, ps, seq, rssi, 0);
}

// What a data request is answered with, sealed for a sensor with a session.
void gw_send_app_fp(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n, bool frame_pending)
{
    uint8_t f[APP_MAX_PAYLOAD];
    gw_session_t *x = gw_session_of(gw, dst);
    size_t len = x ? sl_seal(x->key, SL_DOWN, ++x->tx_ctr, pt, n, f) : 0;
    if (len) {
        gw_send_data_fp(gw, dst, f, len, frame_pending);
    } else {
        gw_send_data_fp(gw, dst, pt, n, frame_pending);
    }
}

void gw_send_app(gateway_t *gw, uint16_t dst, const uint8_t *pt, size_t n)
{
    gw_send_app_fp(gw, dst, pt, n, false);
}

// A secured sensor's reports come only inside SL_FRAMEs (authed): the stock format from it is a forgery.
bool gw_heard(gateway_t *gw, uint16_t src, const uint8_t mac[8], bool authed)
{
    gw_sensor_t *ps = gw_paired(gw, src, mac);
    return ps && (authed || !ps->secure);
}

// SL_FRAME: opened with src's session; a sensor without one is asked for a new one (SL_RESYNC).
void gw_secure_frame(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, uint8_t seq, int8_t rssi)
{
    static const uint8_t resync[2] = {APP_OURS, SL_RESYNC};
    uint8_t inner[APP_MAX_PAYLOAD];
    size_t len;
    uint32_t ctr;
    gw_sensor_t *s = gw_diag_sensor_by_short(gw, src);
    gw_session_t *x = gw_session_of(gw, src);
    if (!x) {
        sat_add_u16(&gw->diag.sl_frame_no_session, 1);
        gw_diag_emit(gw, GW_DIAG_SL_FRAME_ERR, GW_DIAG_FRAME_NO_SESSION, src, s, seq, rssi, 0);
        if (gw->have_net_key) {
            bool has_ours = false;
            for (size_t i = 0; i < GW_MAX_PENDING; i++) {
                if (gw->pending[i].used && gw->pending[i].dst == src && gw->pending[i].kind == PEND_OURS) {
                    has_ours = true;
                    break;
                }
            }
            if (!has_ours && gw_queue_ours(gw, src, resync, sizeof resync)) {
                gw_diag_emit(gw, GW_DIAG_SL_RESYNC, GW_DIAG_RESYNC_QUEUED, src, s, seq, rssi, 0);
            }
        }
        return;
    }
    if (!sl_open(x->key, SL_UP, pt, n, inner, &len, &ctr) || !len ||
        (inner[0] == APP_OURS && (len < 2 || inner[1] <= SL_RESYNC))) {
        sat_add_u16(&gw->diag.sl_frame_bad_open, 1);
        gw_diag_emit(gw, GW_DIAG_SL_FRAME_ERR, GW_DIAG_FRAME_BAD_OPEN, src, s, seq, rssi, 0);
        return;  // forged, another session's, or the link's own messages nested (only OTA ones are carried)
    }
    if (ctr <= x->rx_ctr) {
        gw_diag_emit(gw, GW_DIAG_SL_FRAME_ERR, GW_DIAG_FRAME_REPLAY, src, s, seq, rssi, 0);
        return;  // duplicate / replay (typically a resend after a lost ACK)
    }
    if (s && x->rx_ctr > 0 && ctr > x->rx_ctr + 1u) {
        uint32_t missing = ctr - x->rx_ctr - 1u;
        sat_add_u16(&s->sl_missing, missing);
        s->diag_gap_delta = sat_add_u8(s->diag_gap_delta, missing);
        if (!s->diag_sent || gw->now_ms - s->diag_last_ms >= GW_DIAG_GAP_MS) {
            uint8_t delta = s->diag_gap_delta;
            s->diag_sent = true;
            s->diag_last_ms = gw->now_ms;
            s->diag_mac_dirty = false;
            s->diag_sl_dirty = false;
            s->diag_gap_delta = 0;
            gw_diag_emit(gw, GW_DIAG_SL_GAP, 0, src, s, seq, rssi, delta);
        } else {
            s->diag_sl_dirty = true;
        }
    }
    x->rx_ctr = ctr;
    x->last_ms = gw->now_ms;
    bool had_sess_pend = false;
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        if (gw_pending_is_session(&gw->pending[i]) && gw->pending[i].dst == src) {
            gw->pending[i].used = false;
            had_sess_pend = true;
        }
    }
    if (had_sess_pend || x->await_confirm) {
        x->await_confirm = false;
        x->sess_sends = 0;
        gw_diag_emit(gw, GW_DIAG_SL_SESSION, GW_DIAG_SESS_CLEARED, src, s, seq, rssi, 0);
    }
    gw_handle_message(gw, src, inner, len, seq, rssi, true);
}
