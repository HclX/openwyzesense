// Sensor-side secured link handshake, backoff, and authenticated downlink dispatch (seclink.h).
#include "sensor_internal.h"

#include <string.h>

#include "ota.h"
#include "seclink.h"
#include "timeutil.h"

// No answer to a hello or a sealed report -> keep the reports, try again after these: after a 500 ms battery-recovery
// rest the first time (gateway restarted and lost our session), then backing off monotonically and capping steady-state
// retries at 15..30 min so sensors recover within <=30 min after a host outage instead of sleeping 8 h (security.md 4.6.1).
// After about 12 h of that the cap is 2 h: a gateway that is gone for days must not empty the cell (#204). Not while a
// leak sensor is wet: its alarm goes on being tried.
static const uint32_t SL_BACKOFF_MS[] = {500, 60000, 300000, 900000};
#define SL_BACKOFF_STEPS      (sizeof SL_BACKOFF_MS / sizeof SL_BACKOFF_MS[0])
#define SL_BACKOFF_MIN_CAP_MS 900000u   // 15 min floor even if heartbeat_sec is set smaller for testing
#define SL_BACKOFF_MAX_CAP_MS 1800000u  // 30 min ceiling even when default heartbeat is 8 h
#define SL_BACKOFF_LONG_FAILS 28u       // the ceiling after this many hellos without an answer:
#define SL_BACKOFF_LONG_MS    7200000u  // 2 h
#define SL_EVENT_COOLDOWN_MS  60000u    // real physical edge alarms may retry once 60 s have elapsed

static uint32_t sl_backoff_wait(const sensor_t *s, uint8_t fails)
{
    if (fails < SL_BACKOFF_STEPS) {
        return SL_BACKOFF_MS[fails];
    }
    uint32_t hb = sensor_heartbeat_ms(s);
    uint32_t cap = fails < SL_BACKOFF_LONG_FAILS || s->leak[0] ? SL_BACKOFF_MAX_CAP_MS : SL_BACKOFF_LONG_MS;
    if (hb < SL_BACKOFF_MIN_CAP_MS) {
        return SL_BACKOFF_MIN_CAP_MS;
    }
    return hb < cap ? hb : cap;
}

bool sensor_is_secured(const sensor_t *s)
{
    return s->sl.have_key && s->gw_ours && (s->gw_features & A6_OURS_SECURE);
}

// SL_HELLO: a fresh nonce, proof of the key; the gateway's SL_SESSION comes on the polls after its ACK.
void sensor_sl_hello(sensor_t *s, uint32_t now)
{
    uint8_t pt[SL_HELLO_LEN] = {APP_OURS, SL_HELLO};
    platform_random(s->sl.snonce, SL_NONCE);
    memcpy(pt + 2, s->cfg.mac, 8);
    memcpy(pt + 10, s->sl.snonce, SL_NONCE);
    sl_hello_tag(s->sl.key, s->cfg.mac, s->sl.snonce, pt + 18);
    s->sl.session = false;
    s->sl.hello_sent = true;
    s->sl.polls = 0;
    s->step = ACT_HELLO;
    sensor_send_message(s, pt, sizeof pt, now);
}

// No answer (to a hello, or to a sealed report): keep the reports, drop session, try again after the backoff.
void sensor_sl_failed(sensor_t *s, uint32_t now)
{
    if (s->net_mig.pending) {
        sensor_net_mig_rollback(s, now);
        return;
    }
    uint32_t wait = sl_backoff_wait(s, s->sl.fails);
    if (s->sl.fails < 255) {
        s->sl.fails++;
    }
    s->sl.session = false;
    s->sl.hello_sent = false;
    s->sl.event_expedited = false;
    s->sl.retry_at = now + wait;
    s->polls_left = 0;
    sensor_schedule(s, s->n_queued ? ACT_REPORT : ACT_NONE, s->sl.retry_at);
}

// Real physical edge reports (leak/contact/motion/climate, excluding periodic APP_STATUS heartbeats) may wake a long
// SL_HELLO backoff early once at least SL_EVENT_COOLDOWN_MS (60 s) has elapsed since the last failed handshake.
void sensor_sl_expedite_event(sensor_t *s, uint32_t now)
{
    if (!sensor_is_secured(s) || s->sl.session || s->sl.hello_sent || !s->sl.fails || s->sl.event_expedited ||
        !time_before(now, s->sl.retry_at)) {
        return;
    }
    uint32_t wait = sl_backoff_wait(s, (uint8_t)(s->sl.fails - 1u));
    s->sl.event_expedited = true;
    if (wait <= SL_EVENT_COOLDOWN_MS) {
        return;
    }
    uint32_t rem = s->sl.retry_at - now;
    uint32_t elapsed = rem < wait ? (wait - rem) : wait;
    s->sl.retry_at = elapsed >= SL_EVENT_COOLDOWN_MS ? now : (now + (SL_EVENT_COOLDOWN_MS - elapsed));
}

static bool handle_sl_key(sensor_t *s, const uint8_t *key, bool reset_session, uint32_t now)
{
    memcpy(s->sl.key, key, 16);
    s->sl.have_key = true;
    if (reset_session) {
        s->sl.session = false;
    }
    s->sl.fails = 0;
    s->sl.event_expedited = false;
    s->sl.retry_at = now;
    if (s->io.save) {
        s->io.save(s->io.ctx);
    }
    s->polls_left = 0;
    sensor_schedule(s, ACT_HELLO, now + SENSOR_REPORT_GAP_MS);
    return true;
}

static bool handle_sl_frame(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t inner[APP_MAX_PAYLOAD];
    size_t len;
    uint32_t ctr;
    if (!s->sl.session || !sl_open(s->sl.sess, SL_DOWN, pt, n, inner, &len, &ctr) || ctr <= s->sl.rx_ctr || !len) {
        return false;
    }
    s->sl.rx_ctr = ctr;
    if (inner[0] == APP_TIME_SYNC) {
        return sensor_on_message(s, inner, len, now);
    }
    if (inner[0] == APP_OWS_CMD) {
        return sensor_handle_ows_cmd(s, inner, len, true, now);
    }
    if (len >= 2 && inner[0] == APP_OURS && inner[1] == APP_OTA_OFFER) {
        return sensor_ota_offered(s, inner + 1, len - 1, true, now);
    }
    if (len >= 2 && inner[0] == APP_OURS && inner[1] == APP_OTA_BLOCK) {
        return sensor_ota_block(s, inner + 1, len - 1, now);
    }
    if (len >= 18 && inner[0] == APP_OURS && inner[1] == SL_KEY) {
        // Authenticated key rotation inside AES-CCM SL_FRAME
        return handle_sl_key(s, inner + 2, true, now);
    }
    return false;
}

// Our messages (4F ..): the key at pairing, the gateway's half of a session, a resync, a sealed downlink frame.
bool sensor_sl_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t tag[SL_TAG];
    if (n < 2 || s->state != SENSOR_JOINED || !s->gw_ours) {
        return false;
    }
    if (pt[1] != SL_KEY && !(s->gw_features & A6_OURS_SECURE)) {
        return false;
    }
    switch (pt[1]) {
        case SL_KEY:  // after the A6 or remote one-way provisioning (4.1 F1: in clear, only while unsecured)
            if (n < 18 || s->sl.have_key) {
                return false;
            }
            s->gw_features |= A6_OURS_SECURE;
            return handle_sl_key(s, pt + 2, false, now);
        case SL_SESSION:
            if (n < SL_SESSION_LEN || !s->sl.have_key || !s->sl.hello_sent) {
                return false;
            }
            sl_session_tag(s->sl.key, s->sl.snonce, pt + 2, tag);
            if (!sl_equal(tag, pt + 2 + SL_NONCE, SL_TAG)) {
                return false;  // not our gateway (or not this hello)
            }
            sl_session_key(s->sl.key, s->sl.snonce, pt + 2, s->sl.sess);
            s->sl.session = true;
            s->sl.hello_sent = false;
            s->sl.tx_ctr = 0;
            s->sl.rx_ctr = 0;
            s->sl.fails = 0;
            s->sl.event_expedited = false;
            if (s->net_mig.pending) {
                sensor_net_mig_commit(s, now);
            }
            s->polls_left = 0;
            sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
            return true;
        case SL_RESYNC: {  // the gateway lost our session (it restarted, or had too many): a new one first
            if (!s->sl.have_key) {
                return false;
            }
            if (!s->sl.session) {
                return true;  // already waiting for a hello or backing off: never pull retry_at earlier
            }
            // At once, but once a minute at most: nothing proves who sent this (#207). retry_at: the last time.
            uint32_t since = now - s->sl.retry_at;
            s->sl.session = false;
            s->sl.event_expedited = false;
            s->sl.retry_at = since < SL_EVENT_COOLDOWN_MS ? s->sl.retry_at + SL_EVENT_COOLDOWN_MS : now;
            s->polls_left = 0;
            sensor_schedule(s, ACT_HELLO, s->sl.retry_at + SENSOR_REPORT_GAP_MS);
            return true;
        }
        case SL_FRAME:
            return handle_sl_frame(s, pt, n, now);
        default:
            return false;
    }
}
