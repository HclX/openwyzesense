// Gateway-side secured link sessions and authenticated frame sealing/opening (seclink.h).
#include "gw_internal.h"

#include <string.h>

#include "seclink.h"
#include "timeutil.h"
#include "wyze_app.h"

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
void gw_queue_ours(gateway_t *gw, uint16_t dst, const uint8_t *msg, size_t n)
{
    gw_pending_t *p = n <= sizeof p->data ? gw_queue(gw, dst, PEND_OURS) : NULL;
    if (p) {
        memcpy(p->data, msg, n);
        p->len = (uint8_t)n;
    }
}

// SL_HELLO: the sensor proves it has its key; a new session, and our half of it (SL_SESSION) on its next poll.
void gw_secure_hello(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n)
{
    uint8_t ks[16], tag[SL_TAG], reply[SL_SESSION_LEN] = {APP_OURS, SL_SESSION};
    gw_sensor_t *ps = n >= SL_HELLO_LEN && gw->have_net_key ? gw_paired(gw, src, pt + 2) : NULL;
    if (!ps) {
        return;
    }
    sl_sensor_key(gw->net_key, pt + 2, ks);
    sl_hello_tag(ks, pt + 2, pt + 10, tag);
    if (!sl_equal(tag, pt + 18, SL_TAG)) {
        return;  // not the key we gave it (another network key, or forged)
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
    gw_queue_ours(gw, src, reply, sizeof reply);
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
void gw_secure_frame(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n, int8_t rssi)
{
    static const uint8_t resync[2] = {APP_OURS, SL_RESYNC};
    uint8_t inner[APP_MAX_PAYLOAD];
    size_t len;
    uint32_t ctr;
    gw_session_t *x = gw_session_of(gw, src);
    if (!x) {
        if (gw->have_net_key) {
            bool has_ours = false;
            for (size_t i = 0; i < GW_MAX_PENDING; i++) {
                if (gw->pending[i].used && gw->pending[i].dst == src && gw->pending[i].kind == PEND_OURS) {
                    has_ours = true;
                    break;
                }
            }
            if (!has_ours) {
                gw_queue_ours(gw, src, resync, sizeof resync);
            }
        }
        return;
    }
    if (!sl_open(x->key, SL_UP, pt, n, inner, &len, &ctr) || ctr <= x->rx_ctr || !len ||
        (inner[0] == APP_OURS && (len < 2 || inner[1] <= SL_RESYNC))) {
        return;  // forged, another session's, a replay, or the link's own messages nested (only OTA ones are carried)
    }
    x->rx_ctr = ctr;
    x->last_ms = gw->now_ms;
    gw_handle_message(gw, src, inner, len, rssi, true);
}
