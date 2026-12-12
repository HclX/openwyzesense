#include "sensor.h"

#include <string.h>

#include "boot_slot.h"
#include "mac154.h"
#include "ota.h"
#include "seclink.h"
#include "wyze_app.h"

// Timing, from the captured joins (ground_truth/rf/2026-10-22_18*, FACTS.md §3.1) and reports
#define SCAN_MS             850   // beacon request -> association request
#define POLL_EXT_MS         1050  // association request -> data request for the response
#define HANDSHAKE_MS        100   // association response -> data request, -> A3 (70 ms after)
#define A3_MS               70
#define POLL_MS             700  // between data requests while waiting
#define A5_MS               200  // A4 -> A5
#define REPORT_GAP_MS       130  // between back-to-back reports
#define ACK_TIMEOUT_MS      250  // resend after (hypothesis 4: identical copies 0.25 s apart)
#define MAX_TRIES           8
#define WAIT_FRAME_MS       500  // after an ACK with frame-pending
#define JOIN_POLLS          10
#define JOIN_TIMEOUT_MS     30000               // overall ceiling on SCANNING..HANDSHAKE so a join can never wedge
#define HEARTBEAT_V1_MS     (240u * 60 * 1000)  // A1 every 4 h: v1 motion (7 days of the house dongle's log)
#define HEARTBEAT_MS        (120u * 60 * 1000)  // every 2 h: leak, climate, v2 motion
#define PIR_BUCKET_MS       10000u              // stock motion_v1: twelve 10 s PIR pulse buckets
#define PIR_SUMMARY_MS      120000u             // stock motion_v1 v0.0.0.25: 0xAB summary every 120 s while active
#define PIR_CLEAR_MS        40000u              // stock motion_v1: 0xA2 (0) clear 40 s (0x28) after last PIR pulse
#define CLIMATE_DELTA_CENTI 50                  // E8 when temperature moves 0.5 degC ...
#define CLIMATE_DELTA_HUM   3                   // ... or humidity 3 % from the last E8 sent
// OTA (common/ota.h): after a block request is ACKed, poll for the block (the gateway fetches it from its host)
#define OTA_POLL_MS     60
#define OTA_POLLS       4
#define OTA_POLL_GAP_MS 150
#define OTA_MAX_ROUNDS  12  // block requests in a row without a block: give up
#define OTA_GAP_MS      10  // block received -> the next request

enum {
    ACT_NONE,
    ACT_ASSOC,
    ACT_POLL_EXT,
    ACT_PRE_A3,
    ACT_A3,
    ACT_POLL,
    ACT_A5,
    ACT_REPORT,
    ACT_RESCAN,
    ACT_OTA_REQ,
    ACT_OTA_DONE,
    ACT_OWS_INFO,
    ACT_OWS_DEBUG,
    ACT_HELLO,
    ACT_OWS_CMD_ACK
};

// The secured link: no answer to a hello or a sealed report -> keep the reports, try again after these: at once the
// first time (the gateway restarted and lost our session), then backing off, then with each heartbeat
// (docs/design/security.md 4.6.1)
static const uint32_t SL_BACKOFF_MS[] = {0, 60000, 300000, 900000};
#define SL_BACKOFF_STEPS (sizeof SL_BACKOFF_MS / sizeof SL_BACKOFF_MS[0])

static uint32_t heartbeat_ms(const sensor_t *s);

static bool is_v2_contact_or_motion(uint8_t type)
{
    return type == SENSOR_CONTACT_V2 || type == SENSOR_MOTION_V2;
}

static bool is_joining(const sensor_t *s)
{
    return s->state == SENSOR_SCANNING || s->state == SENSOR_ASSOCIATING || s->state == SENSOR_HANDSHAKE;
}

void sensor_init(sensor_t *s, const sensor_config_t *cfg, const sensor_io_t *io)
{
    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    s->io = *io;
    s->temp_raw = 0x14;     // 20 degC
    s->battery_raw = 0x60;  // 3.0 V
}

void sensor_leave(sensor_t *s)
{
    s->state = SENSOR_IDLE;
    s->pan = s->coord = s->short_addr = 0;
    s->awaiting_ack = s->awaiting_frame = false;
    s->step_armed = false;
    s->step = ACT_NONE;
    s->n_queued = 0;
    s->ota.active = false;
    s->check_in = false;
    s->join_tries = 0;
    s->gw_ours = false;
    s->gw_features = 0;
    s->info_pending = false;
    s->heartbeat_info_count = 0;
    s->stock_b0_streak = 0;
    memset(&s->sl, 0, sizeof s->sl);
    memset(&s->pir, 0, sizeof s->pir);
}

// Whether reports must go sealed: a gateway that secures the link, and our key from it
static bool sl_on(const sensor_t *s)
{
    return s->sl.have_key && s->gw_ours && (s->gw_features & A6_OURS_SECURE);
}

void sensor_restore(sensor_t *s, uint16_t pan, uint16_t coord, uint16_t short_addr, uint16_t counter, uint32_t now)
{
    s->pan = pan, s->coord = coord, s->short_addr = short_addr, s->counter = counter;
    s->state = SENSOR_JOINED;
    s->next_heartbeat = now + heartbeat_ms(s);
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void schedule(sensor_t *s, uint8_t action, uint32_t at)
{
    s->step = action;
    s->step_armed = action != ACT_NONE;
    s->step_at = at;
}

// Sends a frame. With ack: keeps it for resending until its ACK comes.
static uint32_t retry_jitter_ms(const sensor_t *s)
{
    uint32_t id = s->short_addr ? s->short_addr : s->cfg.mac[7];
    return (((id ^ (uint32_t)s->tries) & 0x01u) * 64u) + (((id >> 1) & 0x01u) * 16u);
}

static void send(sensor_t *s, const uint8_t *f, size_t len, bool ack, uint32_t now)
{
    if (len > sizeof s->out) {
        return;
    }
    s->io.tx(s->io.ctx, f, len, 0);
    if (!ack) {
        return;
    }
    memcpy(s->out, f, len);
    s->out_len = len;
    s->awaiting_ack = true;
    s->tries = 1;
    s->retry_at = now + ACK_TIMEOUT_MS + retry_jitter_ms(s);
}

static void send_ack(sensor_t *s, uint8_t seq)
{
    uint8_t ack[3];
    s->io.tx(s->io.ctx, ack, mac_build_ack(ack, seq, false), 0);
}

static void beacon_request(sensor_t *s, uint32_t now)
{
    // FC 0x0803: command, short destination 0xFFFF on PAN 0xFFFF, no source
    uint8_t f[] = {0x03, 0x08, s->seq++, 0xFF, 0xFF, 0xFF, 0xFF, MAC_CMD_BEACON_REQ};
    send(s, f, sizeof f, false, now);
}

static void association_request(sensor_t *s, uint32_t now)
{
    // FC 0xC823: command, ack request, short destination, extended source (the ASCII MAC) on PAN 0xFFFF
    uint8_t f[21] = {0x23, 0xC8, s->seq++};
    put_le16(f + 3, s->pan);
    put_le16(f + 5, s->coord);
    put_le16(f + 7, 0xFFFF);
    memcpy(f + 9, s->cfg.mac, 8);
    f[17] = MAC_CMD_ASSOC_REQ;
    f[18] = 0x80;  // capability: allocate address
    send(s, f, 19, true, now);
}

static void data_request(sensor_t *s, bool ext, uint32_t now)
{
    // FC 0x8863 (short source) / 0xC863 (extended source, before the association): command, ack request,
    // PAN-ID compression, short destination
    uint8_t f[20] = {0x63, ext ? 0xC8 : 0x88, s->seq++};
    size_t n = 7;
    put_le16(f + 3, s->pan);
    put_le16(f + 5, s->coord);
    if (ext) {
        memcpy(f + n, s->cfg.mac, 8), n += 8;
    } else {
        put_le16(f + n, s->short_addr), n += 2;
    }
    f[n++] = MAC_CMD_DATA_REQ;
    send(s, f, n, true, now);
}

static void send_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t ct[APP_MAX_PAYLOAD], f[9 + APP_MAX_PAYLOAD];
    size_t len = app_encrypt(pt, n, ct);
    send(s, f, mac_build_data(f, s->seq++, s->pan, s->coord, s->short_addr, ct, len, true), true, now);
}

// A report: sealed in an SL_FRAME once the link is secured, else as the stock sensors send it
static void send_report_msg(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t f[APP_MAX_PAYLOAD];
    size_t len = s->sl.session ? sl_seal(s->sl.sess, SL_UP, ++s->sl.tx_ctr, pt, n, f) : 0;
    if (len) {
        send_message(s, f, len, now);
    } else {
        send_message(s, pt, n, now);
    }
}

// SL_HELLO: a fresh nonce, proof of the key; the gateway's SL_SESSION comes on the polls after its ACK
static void sl_hello(sensor_t *s, uint32_t now)
{
    uint8_t pt[SL_HELLO_LEN] = {APP_OURS, SL_HELLO};
    platform_random(s->sl.snonce, SL_NONCE);
    memcpy(pt + 2, s->cfg.mac, 8);
    memcpy(pt + 10, s->sl.snonce, SL_NONCE);
    sl_hello_tag(s->sl.key, s->cfg.mac, s->sl.snonce, pt + 18);
    s->sl.session = false;
    s->sl.hello_sent = true;
    s->step = ACT_HELLO;
    send_message(s, pt, sizeof pt, now);
}

static void net_mig_rollback(sensor_t *s, uint32_t now)
{
    s->pan = s->net_mig.old_pan;
    s->coord = s->net_mig.old_coord;
    s->short_addr = s->net_mig.old_short;
    s->net_mig.pending = false;
    s->sl.session = s->sl.hello_sent = false;
    s->sl.fails = 0;
    s->sl.retry_at = now + REPORT_GAP_MS;
    s->polls_left = 0;
    schedule(s, s->n_queued ? ACT_REPORT : ACT_NONE, now + REPORT_GAP_MS);
}

// No answer (to a hello, or to a sealed report): keep the reports, no session, try again after the backoff
static void sl_failed(sensor_t *s, uint32_t now)
{
    if (s->net_mig.pending) {
        net_mig_rollback(s, now);
        return;
    }
    uint32_t wait = s->sl.fails < SL_BACKOFF_STEPS ? SL_BACKOFF_MS[s->sl.fails] : heartbeat_ms(s);
    if (s->sl.fails < 255) {
        s->sl.fails++;
    }
    s->sl.session = s->sl.hello_sent = false;
    s->sl.retry_at = now + wait;
    s->polls_left = 0;
    schedule(s, s->n_queued ? ACT_REPORT : ACT_NONE, s->sl.retry_at);
}

// A1 / A2 / E8: type MAC sensor_type temp battery len(2) data counter(2);
// EA (leak): EA MAC sensor_type 0x09 temp battery low_bat 0x12 wet probe_wet probe_avail counter(2);
// AB: AB MAC type buckets(12) 0x01
static void send_report(sensor_t *s, const sensor_queued_t *q, uint32_t now)
{
    uint8_t pt[24], n = 0;
    if (q->msg == APP_MOTION_SUMMARY) {
        pt[n++] = APP_MOTION_SUMMARY;
        memcpy(pt + n, s->cfg.mac, 8);
        n += 8;
        pt[n++] = s->cfg.type;
        memcpy(pt + n, s->pir.summary, 12);
        n += 12;
        pt[n++] = 0x01;
        send_report_msg(s, pt, n, now);
        return;
    }
    if (q->msg == APP_ALARM2) {
        s->counter++;
        pt[n++] = APP_ALARM2;
        memcpy(pt + n, s->cfg.mac, 8), n += 8;
        pt[n++] = s->cfg.type;
        pt[n++] = 0x09;
        pt[n++] = s->temp_raw;
        pt[n++] = s->battery_raw;
        pt[n++] = s->low_battery ? 0x01 : 0x00;
        pt[n++] = ALARM2_SUBTYPE_LEAK;
        memcpy(pt + n, q->data, 3), n += 3;
        pt[n++] = (uint8_t)(s->counter >> 8), pt[n++] = (uint8_t)s->counter;
        send_report_msg(s, pt, n, now);
        return;
    }
    uint8_t len = q->msg == APP_CLIMATE ? 3 : 1;
    if (q->msg != APP_STATUS) {  // events advance the counter, A1 repeats it (FACTS.md §4.1); RAM only (#38)
        s->counter++;
    }
    pt[n++] = q->msg;
    memcpy(pt + n, s->cfg.mac, 8), n += 8;
    pt[n++] = s->cfg.type;
    pt[n++] = s->temp_raw;
    pt[n++] = s->battery_raw;
    pt[n++] = s->low_battery ? 0x01 : 0x00, pt[n++] = len;
    memcpy(pt + n, q->data, len), n += len;
    pt[n++] = (uint8_t)(s->counter >> 8), pt[n++] = (uint8_t)s->counter;
    send_report_msg(s, pt, n, now);
}

// What comes after a report or an OTA step: reports first, then the update's next block request
static void next_step(sensor_t *s, uint32_t at)
{
    schedule(s, s->n_queued ? ACT_REPORT : s->ota.active ? ACT_OTA_REQ : ACT_NONE, at);
}

static void ota_request(sensor_t *s, uint32_t now)
{
    uint8_t pt[15] = {APP_OURS, APP_OTA_REQUEST};
    memcpy(pt + 2, s->cfg.mac, 8);
    pt[10] = s->ota.offer.slot;
    ota_put_be32(pt + 11, s->ota.offset);
    send_report_msg(s, pt, sizeof pt, now);  // sealed with a session
}

static void ota_send_done(sensor_t *s, uint32_t now)
{
    uint8_t pt[17] = {APP_OURS, APP_OTA_DONE};
    memcpy(pt + 2, s->cfg.mac, 8);
    pt[10] = s->ota.status;
    ota_put_be32(pt + 11, s->ota.offer.version);
    size_t len = 15;
    if (s->ota.detail) {
        pt[15] = (uint8_t)(s->ota.detail >> 8);
        pt[16] = (uint8_t)s->ota.detail;
        len = 17;
    }
    send_report_msg(s, pt, len, now);
}

// The update ends (status in s->ota.status): tell the gateway (C3), then the app (ota_end, on C3's ACK or failure)
static void ota_finish(sensor_t *s, uint8_t status, uint32_t now)
{
    s->ota.active = false;
    s->ota.status = status;
    s->polls_left = 0;
    schedule(s, ACT_OTA_DONE, now + OTA_GAP_MS);
}

static void ota_ended(sensor_t *s, uint32_t now)
{
    if (s->io.ota_end) {
        s->io.ota_end(s->io.ctx, s->ota.status);
    }
    next_step(s, now + REPORT_GAP_MS);
}

// No block came for a request: ask again, or give up
static void ota_no_block(sensor_t *s, uint32_t now)
{
    if (++s->ota.rounds >= OTA_MAX_ROUNDS) {
        ota_finish(s, OTA_DONE_GAVE_UP, now);
    } else {
        next_step(s, now + OTA_POLL_GAP_MS);
    }
}

// pt: the message after APP_OURS (its sub-ID first); sealed: it came in an SL_FRAME
static bool ota_offered(sensor_t *s, const uint8_t *pt, size_t n, bool sealed, uint32_t now)
{
    if (n < 1 + OTA_OFFER_LEN || !s->io.ota_offer || s->state != SENSOR_JOINED) {
        return false;
    }
    if (s->ota.active) {
        return false;  // the same offer again (the gateway repeats it until we answer)
    }
    sensor_ota_offer_t o = {ota_be32(pt + 1),
                            ota_be32(pt + 5),
                            {ota_be32(pt + 9), ota_be32(pt + 17)},
                            {ota_be32(pt + 13), ota_be32(pt + 21)},
                            0,
                            sealed,
                            0};
    s->ota.detail = 0;
    uint8_t st = s->io.ota_offer(s->io.ctx, &o);
    if (st == OTA_DONE_OK && (o.slot > 1 || !o.size[o.slot] || o.size[o.slot] > SLOT_SIZE - SLOT_IMAGE_OFFSET)) {
        st = OTA_DONE_REFUSED;
    }
    s->ota.offer = o;
    s->polls_left = 0;
    if (st != OTA_DONE_OK) {
        ota_finish(s, st, now);
        return true;
    }
    s->ota.active = true;
    s->ota.total = SLOT_IMAGE_OFFSET + o.size[o.slot];
    s->ota.offset = o.start_offset <= s->ota.total ? o.start_offset : 0;
    s->ota.rounds = 0;
    if (s->ota.offset >= s->ota.total) {
        ota_finish(s, s->io.ota_check(s->io.ctx, &s->ota.offer), now);
    } else {
        next_step(s, now + REPORT_GAP_MS);
    }
    return true;
}

static bool ota_block(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    if (n < 6) {
        return false;
    }
    uint32_t off = ota_be32(pt + 1);
    uint8_t len = pt[5];
    if (!s->ota.active || off != s->ota.offset || !len || len > OTA_BLOCK || 6u + len > n || len > s->ota.total - off) {
        return false;
    }
    uint32_t next_off = off + len;
    uint8_t st = s->io.ota_write(s->io.ctx, off, pt + 6, len, &next_off);
    if (st != OTA_DONE_OK) {
        ota_finish(s, st, now);
        return true;
    }
    s->ota.offset = next_off;
    s->ota.rounds = 0;
    s->polls_left = 0;
    if (s->ota.offset >= s->ota.total) {
        ota_finish(s, s->io.ota_check(s->io.ctx, &s->ota.offer), now);
    } else {
        next_step(s, now + OTA_GAP_MS);
    }
    return true;
}

static void queue_report(sensor_t *s, uint8_t msg, uint32_t now)
{
    if (s->n_queued == SENSOR_QUEUE_LEN) {
        size_t drop = (s->step == ACT_REPORT && s->awaiting_ack) ? 1 : 0;
        memmove(s->queued + drop, s->queued + drop + 1, (SENSOR_QUEUE_LEN - 1 - drop) * sizeof s->queued[0]);
        s->n_queued--;
    }
    sensor_queued_t *q = &s->queued[s->n_queued++];
    q->msg = msg;
    if (msg == APP_CLIMATE) {
        memcpy(q->data, s->climate, 3);
    } else if (msg == APP_ALARM2) {
        memcpy(q->data, s->leak, 3);
    } else {
        q->data[0] = s->state_byte;
        q->data[1] = q->data[2] = 0;
    }
    if (s->state == SENSOR_JOINED && !s->step_armed && !s->awaiting_ack) {
        schedule(s, ACT_REPORT, now);
    }
}

static void start_scan(sensor_t *s, uint32_t now)
{
    s->state = SENSOR_SCANNING;
    s->got_beacon = false;
    s->awaiting_ack = s->awaiting_frame = false;
    s->polls_left = 0;
    s->n_queued = 0;
    beacon_request(s, now);
    schedule(s, ACT_ASSOC, now + SCAN_MS);
}

void sensor_join(sensor_t *s, uint32_t now)
{
    // the counter restarts at a join for the v2 contact (3 captured joins) and v1 motion (1); climate continues
    // it (2); others: not captured (FACTS.md §4)
    if (s->cfg.type == SENSOR_CONTACT_V2 || s->cfg.type == SENSOR_MOTION_V1) {
        s->counter = 0;
    }
    memset(&s->ota, 0, sizeof s->ota);
    memset(&s->pir, 0, sizeof s->pir);
    memset(&s->sl, 0, sizeof s->sl);  // a new pairing: a new key comes with it
    memset(&s->net_mig, 0, sizeof s->net_mig);
    s->check_in = false;
    s->join_tries = 0;
    s->join_deadline = now + JOIN_TIMEOUT_MS;
    start_scan(s, now);
}

static uint32_t pir_clear_ms(const sensor_t *s)
{
    return s->pir.clear_ms ? s->pir.clear_ms : PIR_CLEAR_MS;
}

static void pir_rotate_buckets(sensor_t *s, uint32_t now)
{
    while ((int32_t)(now - s->pir.bucket_at) >= 0) {
        s->pir.buckets[s->pir.idx] = s->pir.pulses;
        s->pir.pulses = 0;
        s->pir.idx = (uint8_t)((s->pir.idx + 1u) % 12u);
        s->pir.bucket_at += PIR_BUCKET_MS;
    }
}

static void pir_tick(sensor_t *s, uint32_t now)
{
    if (!s->pir.active || s->state != SENSOR_JOINED) {
        return;
    }
    pir_rotate_buckets(s, now);
    if ((int32_t)(now - s->pir.summary_at) >= 0) {
        memcpy(s->pir.summary, s->pir.buckets, 12);
        memset(s->pir.buckets, 0, sizeof s->pir.buckets);
        s->pir.summary_at += PIR_SUMMARY_MS;
        queue_report(s, APP_MOTION_SUMMARY, now);
    }
    if ((int32_t)(now - s->pir.clear_at) >= 0) {
        if (s->pir.pin_high) {
            s->pir.clear_at = now + pir_clear_ms(s);
        } else {
            s->pir.active = false;
            s->state_byte = 0;
            queue_report(s, APP_EVENT, now);
        }
    }
}

void sensor_event(sensor_t *s, bool active, uint32_t now)
{
    s->state_byte = active;
    queue_report(s, APP_EVENT, now);
}

void sensor_leak(sensor_t *s, bool wet, bool probe_wet, bool probe_available, uint32_t now)
{
    s->leak[0] = wet ? 1u : 0u;
    s->leak[1] = (probe_available && probe_wet) ? 1u : 0u;
    s->leak[2] = probe_available ? 1u : 0u;
    s->state_byte = s->leak[2];
    queue_report(s, APP_ALARM2, now);
}

void sensor_pir(sensor_t *s, bool active, uint32_t now)
{
    s->pir.pin_high = active;
    if (s->state != SENSOR_JOINED || !active) {
        return;
    }
    if (!s->pir.active) {
        s->pir.active = true;
        s->pir.idx = 0;
        s->pir.pulses = 1;
        memset(s->pir.buckets, 0, sizeof s->pir.buckets);
        s->pir.bucket_at = now + PIR_BUCKET_MS;
        s->pir.summary_at = now + PIR_SUMMARY_MS;
        s->pir.clear_at = now + pir_clear_ms(s);
        s->state_byte = 1;
        queue_report(s, APP_EVENT, now);
        return;
    }
    pir_rotate_buckets(s, now);
    if (s->pir.pulses < 255u) {
        s->pir.pulses++;
    }
    s->pir.clear_at = now + pir_clear_ms(s);
}

static uint32_t heartbeat_ms(const sensor_t *s)
{
    if (s->cfg.heartbeat_ms) {
        return s->cfg.heartbeat_ms;
    }
    // v1 contact: not in the logs; assumed like v1 motion
    return s->cfg.type == SENSOR_MOTION_V1 || s->cfg.type == SENSOR_CONTACT_V1 ? HEARTBEAT_V1_MS : HEARTBEAT_MS;
}

void sensor_set_heartbeat_ms(sensor_t *s, uint32_t ms, uint32_t now)
{
    s->cfg.heartbeat_ms = ms;
    if (s->state == SENSOR_JOINED) {
        s->next_heartbeat = now + heartbeat_ms(s);
    }
}

void sensor_climate_sample(sensor_t *s, int16_t centi_c, uint8_t humidity, uint32_t now)
{
    int d_t = centi_c - s->sent_centi_c, d_h = humidity - s->sent_humidity;
    if (s->sent_climate && d_t > -CLIMATE_DELTA_CENTI && d_t < CLIMATE_DELTA_CENTI && d_h > -CLIMATE_DELTA_HUM &&
        d_h < CLIMATE_DELTA_HUM) {
        return;
    }
    sensor_climate(s, centi_c, humidity, now);
}

void sensor_climate(sensor_t *s, int16_t centi_c, uint8_t humidity, uint32_t now)
{
    s->sent_centi_c = centi_c;
    s->sent_humidity = humidity;
    s->sent_climate = true;
    s->climate[0] = (uint8_t)(int8_t)(centi_c / 100);
    s->climate[1] = (uint8_t)(int8_t)(centi_c % 100);
    s->climate[2] = humidity;
    queue_report(s, APP_CLIMATE, now);
}

void sensor_status(sensor_t *s, uint32_t now)
{
    queue_report(s, APP_STATUS, now);
}

void sensor_check_in(sensor_t *s, uint32_t now)
{
    if (s->state != SENSOR_JOINED) {
        return;
    }
    s->check_in = true;
    queue_report(s, APP_STATUS, now);
}

void sensor_request_ows_info(sensor_t *s, uint32_t delay_ms, uint32_t now)
{
    if (s->state != SENSOR_JOINED || !s->io.ows_info) {
        return;
    }
    uint32_t at = now + delay_ms;
    if (!s->info_pending || (int32_t)(at - s->info_at) < 0) {
        s->info_at = at;
    }
    s->info_pending = true;
}

static void send_ows_info(sensor_t *s, uint32_t now)
{
    uint32_t board_id = 0, version = 0;
    int8_t slot = -1;
    bool confirmed = false, ota_window = false;
    if (!s->io.ows_info || !s->io.ows_info(s->io.ctx, &board_id, &version, &slot, &confirmed, &ota_window)) {
        s->step = ACT_NONE;
        return;
    }
    uint8_t pt[22] = {0};
    uint8_t slot_enc = slot == 0 ? 1u : slot == 1 ? 2u : 0u;
    pt[0] = APP_OWS_INFO;
    memcpy(pt + 1, s->cfg.mac, 8);
    pt[9] = 0x01;
    pt[10] = (uint8_t)(slot_enc | (confirmed ? (1u << 2) : 0u) | (s->gw_ours ? (1u << 3) : 0u) |
                       (ota_window ? (1u << 4) : 0u) | (sl_on(s) ? (1u << 5) : 0u));
    pt[11] = s->cfg.type;
    ota_put_be32(pt + 12, version);
    ota_put_be32(pt + 16, board_id);
    send_report_msg(s, pt, sizeof pt, now);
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

static void send_ows_debug(sensor_t *s, uint32_t now)
{
    uint8_t pt[28] = {0};
    pt[0] = APP_OWS_DEBUG;
    memcpy(pt + 1, s->cfg.mac, 8);
    pt[9] = s->debug_len;
    if (s->debug_len) {
        memcpy(pt + 10, s->debug_data, s->debug_len);
    }
    send_report_msg(s, pt, (size_t)(10 + s->debug_len), now);
}

static void send_ows_cmd_ack(sensor_t *s, uint32_t now)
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
    send_report_msg(s, pt, (size_t)(13 + s->cmd.last_len), now);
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
    s->sl.retry_at = now;
    s->polls_left = 0;
    if (!s->n_queued) {
        queue_report(s, APP_STATUS, now);
    }
    schedule(s, ACT_REPORT, now + REPORT_GAP_MS);
}

static void net_mig_commit(sensor_t *s, uint32_t now)
{
    s->net_mig.pending = false;
    if (s->io.save) {
        s->io.save(s->io.ctx);
    }
    if (s->gw_ours) {
        sensor_request_ows_info(s, 1500, now);
    }
}

static void cmd_run_after_ack(sensor_t *s, uint32_t now)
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

static bool handle_ows_cmd(sensor_t *s, const uint8_t *pt, size_t n, bool sealed, uint32_t now)
{
    if (n < 5 || s->state != SENSOR_JOINED || s->ota.active) {
        return false;
    }
    uint8_t seq = pt[1], op = pt[2], flags = pt[3], len = pt[4];
    if (len > OWS_CMD_MAX_DATA || (size_t)(5 + len) > n) {
        return false;
    }
    // Wireless retry dedup: do not re-execute the same (seq, op) twice; resend its cached result.
    if (!s->cmd.has_last || s->cmd.last_seq != seq || s->cmd.last_op != op) {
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
            if (len != 6) {
                st = OWS_CMD_BAD_ARG;
            } else {
                uint16_t new_pan = (uint16_t)((uint16_t)pt[5] << 8 | pt[6]);
                uint16_t new_coord = (uint16_t)((uint16_t)pt[7] << 8 | pt[8]);
                uint16_t new_short = (uint16_t)((uint16_t)pt[9] << 8 | pt[10]);
                if (new_pan == 0x0000u || new_pan == 0xFFFFu || new_coord == 0x0000u || new_coord == 0xFFFFu ||
                    new_short == 0x0000u || new_short == 0xFFFFu || new_short == new_coord) {
                    st = OWS_CMD_BAD_ARG;
                } else if (s->net_mig.pending || s->net_mig.armed) {
                    st = OWS_CMD_REFUSED;
                } else if (new_pan == s->pan && new_coord == s->coord && new_short == s->short_addr) {
                    st = OWS_CMD_OK;
                } else {
                    s->net_mig.new_pan = new_pan;
                    s->net_mig.new_coord = new_coord;
                    s->net_mig.new_short = new_short;
                    s->net_mig.armed = true;
                    after_ack = true;
                    st = OWS_CMD_OK;
                }
            }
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
        if (out_len) {
            memcpy(s->cmd.last_data, out, out_len);
        }
    }
    s->polls_left = 0;
    if (flags & OWS_CMD_FLAG_NO_ACK) {
        if (s->cmd.after_ack) {
            cmd_run_after_ack(s, now);
            return true;
        }
        next_step(s, now + REPORT_GAP_MS);
    } else {
        schedule(s, ACT_OWS_CMD_ACK, now + OTA_GAP_MS);
    }
    return true;
}

bool sensor_poll(sensor_t *s, uint32_t now)
{
    if (s->state != SENSOR_JOINED || s->step_armed || s->awaiting_ack || s->awaiting_frame || s->n_queued ||
        s->ota.active) {
        return false;
    }
    s->polls_left = 1;
    schedule(s, ACT_POLL, now);
    return true;
}

static void join_done(sensor_t *s, bool ok, uint32_t now)
{
    s->state = ok ? SENSOR_JOINED : SENSOR_IDLE;
    s->awaiting_ack = s->awaiting_frame = false;
    s->join_tries = 0;
    s->next_heartbeat = now + heartbeat_ms(s);
    schedule(s, ACT_NONE, 0);
    if (ok && s->io.save) {
        s->io.save(s->io.ctx);
    }
    if (s->io.joined) {
        s->io.joined(s->io.ctx, ok);
    }
    if (!ok) {
        return;
    }
    // first reports, as the stock sensors send them: v2 contact/motion A2 then A1; leak EA then A1; climate A1 then E8
    if (s->cfg.type == SENSOR_CLIMATE_V2) {
        queue_report(s, APP_STATUS, now);
        queue_report(s, APP_CLIMATE, now);
        if (s->climate[0] || s->climate[1] || s->climate[2]) {
            s->sent_climate = true;
        }
    } else {
        if (s->cfg.type == SENSOR_LEAK_V2) {
            queue_report(s, APP_ALARM2, now);
        } else if (is_v2_contact_or_motion(s->cfg.type)) {
            queue_report(s, APP_EVENT, now);
        }
        queue_report(s, APP_STATUS, now);
    }
    if (s->gw_ours) {
        sensor_request_ows_info(s, 1500, now);
    }
}

// --- receiving ---

static void on_ack(sensor_t *s, const mac_frame_t *m, uint32_t now)
{
    uint8_t sent_type = s->out[0] & 7, sent_cmd = 0;
    if (!s->awaiting_ack || m->seq != s->out[2]) {
        return;
    }
    s->awaiting_ack = false;
    s->acks++;
    if (s->net_mig.pending && !sl_on(s)) {
        net_mig_commit(s, now);
    }
    if (sent_type == MAC_CMD) {
        sent_cmd = s->out[s->out_len - (s->out[0] == 0x23 ? 2 : 1)];
    }
    if (sent_cmd == MAC_CMD_ASSOC_REQ) {
        schedule(s, ACT_POLL_EXT, now + POLL_EXT_MS);
    } else if (sent_cmd == MAC_CMD_DATA_REQ) {
        if (m->pending) {
            s->awaiting_frame = true;
            s->frame_deadline = now + WAIT_FRAME_MS;
            schedule(s, s->step, now + WAIT_FRAME_MS);  // the frame comes; poll again if it does not
        } else if (s->state == SENSOR_HANDSHAKE && s->step == ACT_PRE_A3) {
            schedule(s, ACT_A3, now + A3_MS);
        } else if (s->polls_left) {
            schedule(s, s->state == SENSOR_ASSOCIATING ? ACT_POLL_EXT : ACT_POLL,
                     now + (s->ota.active ? OTA_POLL_GAP_MS : POLL_MS));
        } else if (s->sl.hello_sent) {
            sl_failed(s, now);
        } else if (s->ota.active) {
            ota_no_block(s, now);
        } else if (s->state == SENSOR_JOINED) {
            next_step(s, now + REPORT_GAP_MS);
        }
    } else if (sent_type == MAC_DATA) {
        uint8_t msg = s->step == ACT_REPORT && s->n_queued ? s->queued[0].msg : 0;
        if (s->state == SENSOR_HANDSHAKE) {  // A3 or A5: poll for the answer
            s->polls_left = JOIN_POLLS;
            schedule(s, ACT_POLL, now + (s->step == ACT_A5 ? 430 : 600));
        } else if (s->step == ACT_OTA_REQ) {  // a block request: poll for the block
            s->polls_left = OTA_POLLS;
            schedule(s, ACT_POLL, now + OTA_POLL_MS);
        } else if (s->step == ACT_OTA_DONE) {
            ota_ended(s, now);
        } else if (s->step == ACT_HELLO) {  // the hello: poll for the gateway's half
            s->polls_left = JOIN_POLLS;
            schedule(s, ACT_POLL, now + OTA_POLL_MS);
        } else if (s->step == ACT_OWS_CMD_ACK) {
            if (s->cmd.after_ack) {
                cmd_run_after_ack(s, now);
                return;
            }
            if (m->pending && !s->n_queued && !s->ota.active) {
                s->polls_left = 1;
                schedule(s, ACT_POLL, now + OTA_POLL_MS);
            } else {
                next_step(s, now + REPORT_GAP_MS);
            }
        } else if (s->step == ACT_OWS_INFO || s->step == ACT_OWS_DEBUG) {
            if (m->pending && !s->n_queued && !s->ota.active) {
                s->polls_left = 1;
                schedule(s, ACT_POLL, now + OTA_POLL_MS);
            } else {
                next_step(s, now + REPORT_GAP_MS);
            }
        } else if (msg) {
            memmove(s->queued, s->queued + 1, (size_t)(--s->n_queued) * sizeof s->queued[0]);
            if (msg == APP_STATUS) {  // after A1: poll for the time / for commands
                s->next_heartbeat = now + heartbeat_ms(s);
                bool v2 = is_v2_contact_or_motion(s->cfg.type) || s->check_in;
                s->check_in = false;
                s->polls_left = v2 ? JOIN_POLLS : 1;
                schedule(s, ACT_POLL, now + (v2 ? 560 : 800));
            } else if (m->pending && !s->n_queued && !s->ota.active) {
                // Gateway set Frame Pending on the MAC ACK (staged OTA offer or 0x25 info request):
                // poll immediately instead of waiting for the next A1 heartbeat.
                s->polls_left = 1;
                schedule(s, ACT_POLL, now + OTA_POLL_MS);
            } else {
                next_step(s, now + REPORT_GAP_MS);
            }
        }
    }
}

static bool on_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now);

// Our messages (4F ..): the key at pairing, the gateway's half of a session, a resync, a sealed downlink frame
static bool sl_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t tag[SL_TAG], inner[APP_MAX_PAYLOAD];
    size_t len;
    uint32_t ctr;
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
            memcpy(s->sl.key, pt + 2, 16);
            s->sl.have_key = true;
            s->sl.fails = 0;
            s->sl.retry_at = now;
            if (s->io.save) {
                s->io.save(s->io.ctx);
            }
            s->polls_left = 0;
            schedule(s, ACT_HELLO, now + REPORT_GAP_MS);
            return true;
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
            s->sl.tx_ctr = s->sl.rx_ctr = 0;
            s->sl.fails = 0;
            if (s->net_mig.pending) {
                net_mig_commit(s, now);
            }
            s->polls_left = 0;
            next_step(s, now + REPORT_GAP_MS);
            return true;
        case SL_RESYNC:  // the gateway lost our session (it restarted, or had too many): a new one first
            if (!s->sl.have_key) {
                return false;
            }
            s->sl.session = false;
            s->sl.retry_at = now;
            s->polls_left = 0;
            schedule(s, ACT_HELLO, now + REPORT_GAP_MS);
            return true;
        case SL_FRAME:  // a time sync, or an update's offer and blocks
            if (!s->sl.session || !sl_open(s->sl.sess, SL_DOWN, pt, n, inner, &len, &ctr) || ctr <= s->sl.rx_ctr ||
                !len) {
                return false;
            }
            s->sl.rx_ctr = ctr;
            if (inner[0] == APP_TIME_SYNC) {
                return on_message(s, inner, len, now);
            }
            if (inner[0] == APP_OWS_CMD) {
                return handle_ows_cmd(s, inner, len, true, now);
            }
            if (len >= 2 && inner[0] == APP_OURS && inner[1] == APP_OTA_OFFER) {
                return ota_offered(s, inner + 1, len - 1, true, now);
            }
            if (len >= 2 && inner[0] == APP_OURS && inner[1] == APP_OTA_BLOCK) {
                return ota_block(s, inner + 1, len - 1, now);
            }
            if (len >= 18 && inner[0] == APP_OURS && inner[1] == SL_KEY) {
                // Authenticated key rotation inside AES-CCM SL_FRAME (future-proofs key rotation without new sensor FW)
                memcpy(s->sl.key, inner + 2, 16);
                s->sl.have_key = true;
                s->sl.session = false;
                s->sl.fails = 0;
                s->sl.retry_at = now;
                if (s->io.save) {
                    s->io.save(s->io.ctx);
                }
                s->polls_left = 0;
                schedule(s, ACT_HELLO, now + REPORT_GAP_MS);
                return true;
            }
            return false;
        default:
            return false;
    }
}

static bool on_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    switch (pt[0]) {
        case APP_JOIN_TOKEN:  // A4 -> A5
            if (n < 17 || s->state != SENSOR_HANDSHAKE) {
                return false;
            }
            memcpy(s->token, pt + 1, 16);
            s->polls_left = 0;
            schedule(s, ACT_A5, now + A5_MS);
            return true;
        case APP_JOIN_DONE:  // A6: joined; the dongle clock in bytes 5-10
            if (n < 11 || s->state != SENSOR_HANDSHAKE) {
                return false;
            }
            s->clock_ms = 0;
            for (int i = 5; i < 11; i++) {
                s->clock_ms = s->clock_ms << 8 | pt[i];
            }
            s->gw_features = 0;
            s->gw_ours = app_is_ours(pt, n, &s->gw_features);
            if (s->awaiting_ack) {
                s->awaiting_ack = false;
                s->acks++;
            }
            join_done(s, true, now);
            return true;
        case APP_TIME_SYNC: {  // B0
            if (n < 9 || s->state != SENSOR_JOINED) {
                return false;
            }
            s->clock_ms = 0;
            for (int i = 3; i < 9; i++) {
                s->clock_ms = s->clock_ms << 8 | pt[i];
            }
            if (n >= 10 && pt[9]) {  // stock motion_v1 (0x406c): B0[9] is PIR clear timeout in seconds (0x28 = 40 s)
                s->pir.clear_ms = (uint32_t)pt[9] * 1000u;
            }
            uint16_t feats = 0;
            if (app_is_ours(pt, n, &feats)) {
                s->stock_b0_streak = 0;
                bool newly_ours = !s->gw_ours;
                s->gw_ours = true;
                s->gw_features = feats;
                if (newly_ours && s->io.save) {
                    s->io.save(s->io.ctx);
                }
                if (newly_ours || (feats & B0_REQ_INFO)) {
                    sensor_request_ows_info(s, 1500, now);
                }
            } else if (s->stock_b0_streak < 255) {
                s->stock_b0_streak++;
            }
            if (s->ota.active) {  // our gateway sends none during an update; a stock one: poll on
                s->awaiting_frame = false;
                return false;
            }
            if (s->sl.hello_sent) {  // gateway answered our SL_HELLO poll with plain B0 instead of SL_SESSION
                sl_failed(s, now);
                return true;
            }
            s->polls_left = 0;
            next_step(s, now + REPORT_GAP_MS);
            return true;
        }
        case APP_OURS:  // OTA unsealed (a gateway without the secured link), or ours
            if (n >= 2 && pt[1] == APP_OTA_OFFER) {
                return ota_offered(s, pt + 1, n - 1, false, now);
            }
            if (n >= 2 && pt[1] == APP_OTA_BLOCK && !s->sl.session) {
                return ota_block(s, pt + 1, n - 1, now);
            }
            return sl_message(s, pt, n, now);
        case 0xC0:  // legacy unsealed OTA offer (unsecured sensors only)
            return !sl_on(s) && ota_offered(s, pt, n, false, now);
        case 0xC2:  // legacy unsealed OTA block (unsecured sensors only)
            return !sl_on(s) && !s->sl.session && ota_block(s, pt, n, now);
        case APP_OWS_CMD:
            if (sl_on(s)) {
                return false;  // secured sensor rejects unsealed commands
            }
            return handle_ows_cmd(s, pt, n, false, now);
        default:
            return false;
    }
}

void sensor_rx(sensor_t *s, const uint8_t *frame, size_t len, uint32_t now)
{
    mac_frame_t m;
    if (!mac_parse(frame, len, &m)) {
        return;
    }
    if (m.type == MAC_ACK) {
        on_ack(s, &m, now);
        return;
    }
    if (m.type == MAC_BEACON && s->state == SENSOR_SCANNING && !s->got_beacon && m.payload_len >= 2) {
        uint16_t sf = (uint16_t)(m.payload[0] | m.payload[1] << 8);
        bool allowed =
            (!s->cfg.only_pan || m.src_pan == s->cfg.only_pan) && (!s->cfg.never_pan || m.src_pan != s->cfg.never_pan);
        if ((sf & 0x8000) && allowed) {  // association permit: the gateway is pairing
            s->got_beacon = true;
            s->pan = m.src_pan;
            s->coord = (uint16_t)m.src;
        }
        return;
    }
    if (m.dst_pan != s->pan || !m.dst_mode) {
        return;
    }
    if (m.dst_mode == MAC_ADDR_EXT) {  // association response, to our extended address
        uint64_t ext = 0;
        for (int i = 7; i >= 0; i--) {
            ext = ext << 8 | s->cfg.mac[i];
        }
        if (m.dst != ext || s->state != SENSOR_ASSOCIATING) {
            return;
        }
        s->awaiting_frame = false;
        if (m.ack_req) {
            send_ack(s, m.seq);
        }
        if (m.cmd == MAC_CMD_ASSOC_RESP && m.payload_len >= 4 && m.payload[3] == 0) {
            if (s->awaiting_ack) {
                s->awaiting_ack = false;
                s->acks++;
            }
            s->short_addr = (uint16_t)(m.payload[1] | m.payload[2] << 8);
            s->state = SENSOR_HANDSHAKE;
            s->polls_left = 0;
            memset(s->token, 0, sizeof s->token);
            schedule(s, ACT_PRE_A3, now + HANDSHAKE_MS);
        }
        return;
    }
    if (m.dst != s->short_addr || s->state < SENSOR_HANDSHAKE) {
        return;
    }
    s->awaiting_frame = false;
    if (m.ack_req) {
        send_ack(s, m.seq);
    }
    if (m.type == MAC_DATA && m.payload_len && m.payload_len % 16 == 0 && m.payload_len <= APP_MAX_PAYLOAD) {
        uint8_t pt[APP_MAX_PAYLOAD];
        aes128_ecb_decrypt(app_key, m.payload, pt, m.payload_len);
        if (on_message(s, pt, m.payload_len, now) && s->awaiting_ack && (!m.src_mode || m.src == s->coord) &&
            ((s->out[0] & 7) == MAC_CMD || s->state != SENSOR_JOINED)) {
            s->awaiting_ack = false;
            s->acks++;
        }
        // If the gateway marked more downlink frames pending on this MAC_DATA (FP=1),
        // poll again right away so multiple queued commands drain in one wakeup.
        if (m.pending && s->state == SENSOR_JOINED && !s->ota.active && !s->n_queued &&
            (!s->step_armed || s->step == ACT_POLL)) {
            s->polls_left = 1;
            schedule(s, ACT_POLL, now + OTA_POLL_MS);
        }
    }
}

// --- time ---

static void act(sensor_t *s, uint32_t now)
{
    uint8_t action = s->step;
    uint8_t pt[32];
    s->step_armed = false;      // keeps the action for on_ack
    s->awaiting_frame = false;  // an announced frame that did not come: poll again, or give up
    switch (action) {
        case ACT_ASSOC:
            if (!s->got_beacon) {  // nobody pairing: try again a few times
                if (++s->join_tries >= 3) {
                    s->join_tries = 0;
                    join_done(s, false, now);
                } else {
                    start_scan(s, now);
                }
                return;
            }
            s->join_tries = 0;
            s->state = SENSOR_ASSOCIATING;
            s->polls_left = JOIN_POLLS;
            association_request(s, now);
            break;
        case ACT_POLL_EXT:
            if (!s->polls_left) {
                join_done(s, false, now);
                return;
            }
            s->polls_left--;
            data_request(s, true, now);
            break;
        case ACT_PRE_A3:
            data_request(s, false, now);
            break;
        case ACT_A3:  // A3: MAC, type, firmware, 4 bytes (open), 0
            pt[0] = APP_JOIN_ANNOUNCE;
            memcpy(pt + 1, s->cfg.mac, 8);
            pt[9] = s->cfg.type;
            pt[10] = s->cfg.fw_version;
            memcpy(pt + 11, s->cfg.a3_extra, 4);
            pt[15] = 0;
            send_message(s, pt, 16, now);
            break;
        case ACT_POLL:
            if (!s->polls_left) {
                if (s->state == SENSOR_HANDSHAKE) {
                    join_done(s, false, now);
                } else if (s->sl.hello_sent) {  // no SL_SESSION came
                    sl_failed(s, now);
                } else if (s->ota.active) {
                    ota_no_block(s, now);
                } else {
                    next_step(s, now);
                }
                return;
            }
            s->polls_left--;
            data_request(s, false, now);
            break;
        case ACT_A5:  // A5: MAC, response(16), type, firmware
            pt[0] = APP_JOIN_RESPONSE;
            memcpy(pt + 1, s->cfg.mac, 8);
            if (s->io.join_response) {
                s->io.join_response(s->io.ctx, s->token, pt + 9);
            } else {
                memcpy(pt + 9, s->token, 16);
            }
            pt[25] = s->cfg.type;
            pt[26] = s->cfg.fw_version;
            send_message(s, pt, 27, now);
            break;
        case ACT_REPORT:
            if (!s->n_queued) {
                s->step = ACT_NONE;
            } else if (sl_on(s) && !s->sl.session) {  // a secured link without a session (a start, a resync)
                if ((int32_t)(now - s->sl.retry_at) < 0) {
                    schedule(s, ACT_REPORT, s->sl.retry_at);  // still backing off: the reports wait
                } else {
                    sl_hello(s, now);
                }
            } else {
                send_report(s, &s->queued[0], now);
            }
            break;
        case ACT_HELLO:
            if (sl_on(s)) {
                sl_hello(s, now);
            } else {
                next_step(s, now);
            }
            break;
        case ACT_OTA_REQ:
            if (s->ota.active) {
                ota_request(s, now);
            } else {
                s->step = ACT_NONE;
            }
            break;
        case ACT_OTA_DONE:
            ota_send_done(s, now);
            break;
        case ACT_OWS_INFO:
            send_ows_info(s, now);
            break;
        case ACT_OWS_DEBUG:
            send_ows_debug(s, now);
            break;
        case ACT_OWS_CMD_ACK:
            send_ows_cmd_ack(s, now);
            break;
        default:
            break;
    }
}

static bool aux_ready(const sensor_t *s)
{
    return s->state == SENSOR_JOINED && !s->awaiting_ack && !s->awaiting_frame && !s->step_armed && !s->n_queued &&
           !s->ota.active;
}

bool sensor_listening(const sensor_t *s)
{
    return s->state == SENSOR_SCANNING || s->state == SENSOR_ASSOCIATING || s->state == SENSOR_HANDSHAKE ||
           s->awaiting_ack || (s->awaiting_frame && s->step_armed);
}

void sensor_abort_rx(sensor_t *s, uint32_t now)
{
    if (is_joining(s)) {
        join_done(s, false, now);
        return;
    }
    s->awaiting_ack = false;
    s->awaiting_frame = false;
    s->polls_left = 0;
    if (s->sl.hello_sent) {
        sl_failed(s, now);
    } else if (s->ota.active) {
        ota_finish(s, OTA_DONE_GAVE_UP, now);
    } else if (s->state == SENSOR_JOINED) {
        next_step(s, now + REPORT_GAP_MS);
    }
}

uint32_t sensor_next_event(const sensor_t *s, uint32_t now)
{
    uint32_t next = now + 0x7FFFFFFFu;
    if (is_joining(s) && (int32_t)(s->join_deadline - next) < 0) {
        next = s->join_deadline;
    }
    if (s->awaiting_ack && (int32_t)(s->retry_at - next) < 0) {
        next = s->retry_at;
    }
    if (s->awaiting_frame) {
        uint32_t at = s->step_armed ? s->frame_deadline : now;
        if ((int32_t)(at - next) < 0) {
            next = at;
        }
    }
    if (s->step_armed && (int32_t)(s->step_at - next) < 0) {
        next = s->step_at;
    }
    if (s->state == SENSOR_JOINED && (int32_t)(s->next_heartbeat - next) < 0) {
        next = s->next_heartbeat;
    }
    if (aux_ready(s) && s->info_pending) {
        uint32_t at = s->info_at;
        if (sl_on(s) && !s->sl.session && (int32_t)(s->sl.retry_at - at) > 0) {
            at = s->sl.retry_at;
        }
        if ((int32_t)(at - next) < 0) {
            next = at;
        }
    }
    if (aux_ready(s) && s->debug_pending) {
        uint32_t at = s->debug_at;
        if (sl_on(s) && !s->sl.session && (int32_t)(s->sl.retry_at - at) > 0) {
            at = s->sl.retry_at;
        }
        if ((int32_t)(at - next) < 0) {
            next = at;
        }
    }
    if (s->state == SENSOR_JOINED && s->pir.active) {
        if ((int32_t)(s->pir.bucket_at - next) < 0) {
            next = s->pir.bucket_at;
        }
        if ((int32_t)(s->pir.summary_at - next) < 0) {
            next = s->pir.summary_at;
        }
        if ((int32_t)(s->pir.clear_at - next) < 0) {
            next = s->pir.clear_at;
        }
    }
    return (int32_t)(next - now) < 0 ? now : next;
}

void sensor_tick(sensor_t *s, uint32_t now)
{
    if (is_joining(s) && (int32_t)(now - s->join_deadline) >= 0) {
        join_done(s, false, now);
        return;
    }
    pir_tick(s, now);
    if (s->state == SENSOR_JOINED && (int32_t)(now - s->next_heartbeat) >= 0) {
        s->next_heartbeat = now + heartbeat_ms(s);
        queue_report(s, APP_STATUS, now);
        uint8_t period = (s->cfg.type == SENSOR_MOTION_V1 || s->cfg.type == SENSOR_CONTACT_V1) ? 6 : 12;
        if (s->gw_ours && !s->low_battery && s->stock_b0_streak < 3 && ++s->heartbeat_info_count >= period) {
            s->heartbeat_info_count = 0;
            sensor_request_ows_info(s, 1500, now);
        }
    }
    if (s->awaiting_ack) {
        if ((int32_t)(now - s->retry_at) < 0) {
            return;
        }
        if (s->tries < MAX_TRIES) {  // resend, same sequence number
            s->io.tx(s->io.ctx, s->out, s->out_len, 0);
            s->tries++;
            s->retry_at = now + ACK_TIMEOUT_MS + retry_jitter_ms(s);
            return;
        }
        s->awaiting_ack = false;  // gave up on this frame
        if (s->state != SENSOR_JOINED) {
            join_done(s, false, now);
            return;
        }
        if (s->net_mig.pending) {
            net_mig_rollback(s, now);
            return;
        }
        if (s->step == ACT_OTA_DONE) {
            ota_ended(s, now);
            return;
        }
        if (s->step == ACT_OWS_CMD_ACK) {
            if (s->cmd.after_ack) {
                cmd_run_after_ack(s, now);
                return;
            }
            next_step(s, now + REPORT_GAP_MS);
            return;
        }
        if (s->step == ACT_OTA_REQ || (s->ota.active && s->step == ACT_POLL)) {
            ota_no_block(s, now);
            return;
        }
        if (s->step == ACT_HELLO ||
            ((s->step == ACT_REPORT || s->step == ACT_OWS_INFO || s->step == ACT_OWS_DEBUG) && s->sl.session)) {
            // nobody took the hello or the sealed report (a gateway without its key, or gone): keep the reports
            if (s->step == ACT_REPORT && s->n_queued && s->queued[0].msg != APP_MOTION_SUMMARY &&
                s->queued[0].msg != APP_STATUS) {
                s->counter--;  // send_report advanced it for this event; it goes again with the same number
            }
            sl_failed(s, now);
            return;
        }
        if (s->step == ACT_REPORT && s->n_queued) {
            memmove(s->queued, s->queued + 1, (size_t)(--s->n_queued) * sizeof s->queued[0]);
        }
        next_step(s, now + REPORT_GAP_MS);
        return;
    }
    if (s->awaiting_frame && (!s->step_armed || (int32_t)(now - s->frame_deadline) >= 0)) {
        s->awaiting_frame = false;
    }
    if (aux_ready(s) && s->info_pending && (int32_t)(now - s->info_at) >= 0) {
        if (sl_on(s) && !s->sl.session) {
            if ((int32_t)(now - s->sl.retry_at) >= 0) {
                sl_hello(s, now);
            }
        } else {
            s->info_pending = false;
            schedule(s, ACT_OWS_INFO, now);
        }
    }
    if (aux_ready(s) && s->debug_pending && (int32_t)(now - s->debug_at) >= 0) {
        if (sl_on(s) && !s->sl.session) {
            if ((int32_t)(now - s->sl.retry_at) >= 0) {
                sl_hello(s, now);
            }
        } else {
            s->debug_pending = false;
            schedule(s, ACT_OWS_DEBUG, now);
        }
    }
    if (s->step_armed && (int32_t)(now - s->step_at) >= 0) {
        act(s, now);
    }
}
