// Core Wyze sensor state machine: lifecycle, IEEE 802.15.4 MAC framing/retries, join handshake,
// standard reports (A1/A2/E8/EA/AB), and radio-wait scheduling.
// Subsystems live in sensor_ota.c, sensor_seclink.c, sensor_pir.c, and sensor_cmd.c.
#include "sensor_internal.h"

#include <string.h>

#include "endian.h"
#include "mac154.h"
#include "ota.h"
#include "seclink.h"
#include "sensor_profile.h"
#include "timeutil.h"
#include "wyze_app.h"

// Timing, from the captured joins (ground_truth/rf/2026-10-22_18*, FACTS.md §3.1) and reports
#define SCAN_MS         850u   // beacon request -> association request
#define POLL_EXT_MS     1050u  // association request -> data request for the response
#define HANDSHAKE_MS    100u   // association response -> data request, -> A3 (70 ms after)
#define A3_MS           70u
#define POLL_MS         700u  // between data requests while waiting
#define A5_MS           200u  // A4 -> A5
#define ACK_TIMEOUT_MS  250u  // resend after (hypothesis 4: identical copies 0.25 s apart)
#define RETRY_SLOT_MS   165u  // twice a report's 81 ms on the air: one slot apart, two that overlapped are clear
#define MAX_TRIES       8u
#define MAX_DEBUG_TRIES 2u    // cap disposable 0xC5 bat_debug retries to avoid multi-second RX/TX drain
#define WAIT_FRAME_MS   500u  // after an ACK with frame-pending
#define JOIN_POLLS      10u
#define POLLS_MAX       16u     // polls in a row on frame-pending: a gateway that always sets it must not keep us awake
#define HELLO_POLLS     3u      // matches GW_HELLO_SENDS so weak links retry SL_SESSION before backing off (#237)
#define JOIN_TIMEOUT_MS 30000u  // overall ceiling on SCANNING..HANDSHAKE so a join can never wedge
#define HEARTBEAT_V1_MS (240u * 60 * 1000)  // A1 every 4 h: v1 motion (7 days of the house dongle's log)
#define HEARTBEAT_MS    (120u * 60 * 1000)  // every 2 h: leak, climate, v2 motion
#define CLIMATE_DELTA_CENTI 50              // E8 when temperature moves 0.5 degC ...
#define CLIMATE_DELTA_HUM   3               // ... or humidity 3 % from the last E8 sent

static bool is_joining(const sensor_t *s)
{
    return s->state == SENSOR_SCANNING || s->state == SENSOR_ASSOCIATING || s->state == SENSOR_HANDSHAKE;
}

static bool aux_ready(const sensor_t *s)
{
    return s->state == SENSOR_JOINED && s->radio_phase == SENSOR_RADIO_IDLE && !s->n_queued && !s->ota.active;
}

uint32_t sensor_heartbeat_ms(const sensor_t *s)
{
    if (s->cfg.heartbeat_ms) {
        return s->cfg.heartbeat_ms;
    }
    // v1 contact: not in the logs; assumed like v1 motion
    return (sensor_profile(s->cfg.type)->flags & SENSOR_PROF_V1_TIMING) ? HEARTBEAT_V1_MS : HEARTBEAT_MS;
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
    s->pan = 0;
    s->coord = 0;
    s->short_addr = 0;
    s->radio_phase = SENSOR_RADIO_IDLE;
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
    s->unsynced = 0;
    memset(&s->sl, 0, sizeof s->sl);
    memset(&s->pir, 0, sizeof s->pir);
}

void sensor_restore(sensor_t *s, uint16_t pan, uint16_t coord, uint16_t short_addr, uint16_t counter, uint32_t now)
{
    s->pan = pan;
    s->coord = coord;
    s->short_addr = short_addr;
    s->counter = counter;
    s->state = SENSOR_JOINED;
    s->next_heartbeat = now + sensor_heartbeat_ms(s);
}

void sensor_schedule(sensor_t *s, uint8_t action, uint32_t at)
{
    s->step = action;
    if (action != ACT_NONE) {
        s->radio_phase = SENSOR_RADIO_DELAY;
        s->radio_at = at;
    } else {
        s->radio_phase = SENSOR_RADIO_IDLE;
    }
}

// What comes after a report or an OTA step: reports first, then the update's next block request.
void sensor_next_step(sensor_t *s, uint32_t at)
{
    uint8_t next = ACT_NONE;
    if (s->n_queued) {
        next = ACT_REPORT;
    } else if (s->ota.active) {
        next = ACT_OTA_REQ;
    }
    sensor_schedule(s, next, at);
}

// How much later than ACK_TIMEOUT_MS a resend goes: 0-3 slots, in another order for every sensor and
// frame. Two sensors whose frames met once would else meet at every resend, and both reports be lost (#216).
static uint32_t retry_jitter_ms(const sensor_t *s)
{
    uint32_t h = (ows_get_be32(s->cfg.mac + 4) ^ ((uint32_t)s->out[2] << 16)) * 0x9E3779B1u;  // out[2]: frame number
    h = (h ^ (h >> 15)) * 0x85EBCA6Bu;
    return ((h >> (30u - 2u * s->tries)) & 3u) * RETRY_SLOT_MS;
}

// Sends a frame. With ack: keeps it for resending until its ACK comes.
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
    s->out_len = (uint8_t)len;
    s->radio_phase = SENSOR_RADIO_WAIT_ACK;
    s->tries = 1;
    s->radio_at = now + ACK_TIMEOUT_MS + retry_jitter_ms(s);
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
    ows_put_le16(f + 3, s->pan);
    ows_put_le16(f + 5, s->coord);
    ows_put_le16(f + 7, 0xFFFF);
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
    ows_put_le16(f + 3, s->pan);
    ows_put_le16(f + 5, s->coord);
    if (ext) {
        memcpy(f + n, s->cfg.mac, 8);
        n += 8;
    } else {
        ows_put_le16(f + n, s->short_addr);
        n += 2;
    }
    f[n++] = MAC_CMD_DATA_REQ;
    send(s, f, n, true, now);
}

void sensor_send_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t ct[APP_MAX_PAYLOAD], f[9 + APP_MAX_PAYLOAD];
    size_t len = app_encrypt(pt, n, ct);
    send(s, f, mac_build_data(f, s->seq++, s->pan, s->coord, s->short_addr, ct, len, true), true, now);
}

// A report: sealed in an SL_FRAME once the link is secured, else as the stock sensors send it.
void sensor_send_report_msg(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t f[APP_MAX_PAYLOAD];
    size_t len = s->sl.session ? sl_seal(s->sl.sess, SL_UP, ++s->sl.tx_ctr, pt, n, f) : 0;
    if (len) {
        sensor_send_message(s, f, len, now);
    } else {
        sensor_send_message(s, pt, n, now);
    }
}

// A1 / A2 / E8: type MAC sensor_type temp battery len(2) data counter(2);
// EA (leak): EA MAC sensor_type 0x09 temp battery low_bat 0x12 wet probe_wet probe_avail counter(2);
// AB: AB MAC type buckets(12) 0x01
static void send_report(sensor_t *s, const sensor_queued_t *q, uint32_t now)
{
    s->sl.polls = 0;
    uint8_t pt[24], n = 0;
#if OWS_MOTION_SUMMARY
    if (q->msg == APP_MOTION_SUMMARY) {
        pt[n++] = APP_MOTION_SUMMARY;
        memcpy(pt + n, s->cfg.mac, 8);
        n += 8;
        pt[n++] = s->cfg.type;
        memcpy(pt + n, s->pir.summary, 12);
        n += 12;
        pt[n++] = 0x01;
        sensor_send_report_msg(s, pt, n, now);
        return;
    }
#endif
    if (q->msg == APP_ALARM2) {
        s->counter++;
        pt[n++] = APP_ALARM2;
        memcpy(pt + n, s->cfg.mac, 8);
        n += 8;
        pt[n++] = s->cfg.type;
        pt[n++] = 0x09;
        pt[n++] = s->temp_raw;
        pt[n++] = s->battery_raw;
        pt[n++] = s->low_battery ? 0x01 : 0x00;
        pt[n++] = ALARM2_SUBTYPE_LEAK;
        memcpy(pt + n, q->data, 3);
        n += 3;
        ows_put_be16(pt + n, s->counter);
        n += 2;
        sensor_send_report_msg(s, pt, n, now);
        return;
    }
    uint8_t len = q->msg == APP_CLIMATE ? 3 : 1;
    if (q->msg != APP_STATUS) {  // events advance the counter, A1 repeats it (FACTS.md §4.1); RAM only (#38)
        s->counter++;
    }
    pt[n++] = q->msg;
    memcpy(pt + n, s->cfg.mac, 8);
    n += 8;
    pt[n++] = s->cfg.type;
    pt[n++] = s->temp_raw;
    pt[n++] = s->battery_raw;
    pt[n++] = s->low_battery ? 0x01 : 0x00;
    pt[n++] = len;
    memcpy(pt + n, q->data, len);
    n += len;
    ows_put_be16(pt + n, s->counter);
    n += 2;
    sensor_send_report_msg(s, pt, n, now);
}

void sensor_queue_report(sensor_t *s, uint8_t msg, uint32_t now)
{
    size_t first = (s->step == ACT_REPORT && s->radio_phase == SENSOR_RADIO_WAIT_ACK) ? 1 : 0;  // 0 is on the air
    size_t drop = s->n_queued == SENSOR_QUEUE_LEN ? first : SENSOR_QUEUE_LEN;
    if (msg == APP_STATUS || msg == APP_MOTION_SUMMARY) {
        // only the latest is of use: those of a long outage must not push an event out (a leak's state is in no A1)
        for (size_t i = first; i < s->n_queued; i++) {
            if (s->queued[i].msg == msg) {
                drop = i;
            }
        }
    }
    if (drop < s->n_queued) {
        memmove(s->queued + drop, s->queued + drop + 1, (s->n_queued - 1 - drop) * sizeof s->queued[0]);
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
        q->data[1] = 0;
        q->data[2] = 0;
    }
    if (msg != APP_STATUS && sensor_profile(s->cfg.type)->sl_cooldown_m > 0) {
        sensor_sl_expedite_event(s, now);
    }
    if (s->state == SENSOR_JOINED) {
        uint32_t report_at =
            (sensor_is_secured(s) && !s->sl.session && time_before(now, s->sl.retry_at)) ? s->sl.retry_at : now;
        if (s->radio_phase == SENSOR_RADIO_IDLE ||
            (s->radio_phase == SENSOR_RADIO_DELAY &&
             (s->step == ACT_NONE || (s->step == ACT_REPORT && time_before(report_at, s->radio_at))))) {
            sensor_schedule(s, ACT_REPORT, report_at);
        }
    }
}

// The report that carries the state: the one the type sends when it changes.
static uint8_t state_report(const sensor_t *s)
{
    return s->cfg.type == SENSOR_CLIMATE_V2 ? APP_CLIMATE : s->cfg.type == SENSOR_LEAK_V2 ? APP_ALARM2 : APP_EVENT;
}

// Nobody took a report: if it had the state, it goes again in 1, 5 and 15 min, then with each heartbeat (in place
// of its A1, so that a long outage costs no more than before).
static void report_lost(sensor_t *s, uint8_t msg, uint32_t now)
{
    static const uint8_t RETRY_MIN[] = {1, 5, 15};
    if (msg != state_report(s)) {
        return;
    }
    if (s->unsynced < sizeof RETRY_MIN) {
        uint32_t at = now + RETRY_MIN[s->unsynced] * 60000u;
        if (time_before(at, s->next_heartbeat)) {
            s->next_heartbeat = at;
        }
    }
    if (s->unsynced < UINT8_MAX) {
        s->unsynced++;
    }
}

static void start_scan(sensor_t *s, uint32_t now)
{
    s->state = SENSOR_SCANNING;
    s->got_beacon = false;
    s->radio_phase = SENSOR_RADIO_IDLE;
    s->polls_left = 0;
    s->n_queued = 0;
    beacon_request(s, now);
    sensor_schedule(s, ACT_ASSOC, now + SCAN_MS);
}

void sensor_join(sensor_t *s, uint32_t now)
{
    // the counter restarts at a join for the v2 contact (3 captured joins) and v1 motion (1); climate continues
    // it (2); others: not captured (FACTS.md §4)
    if (sensor_profile(s->cfg.type)->flags & SENSOR_PROF_RESET_CTR) {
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

void sensor_event(sensor_t *s, bool active, uint32_t now)
{
    s->state_byte = active;
    sensor_queue_report(s, APP_EVENT, now);
}

void sensor_leak(sensor_t *s, bool wet, bool probe_wet, bool probe_available, uint32_t now)
{
    s->leak[0] = wet ? 1u : 0u;
    s->leak[1] = (probe_available && probe_wet) ? 1u : 0u;
    s->leak[2] = probe_available ? 1u : 0u;
    s->state_byte = s->leak[2];
    sensor_queue_report(s, APP_ALARM2, now);
}

void sensor_set_heartbeat_ms(sensor_t *s, uint32_t ms, uint32_t now)
{
    s->cfg.heartbeat_ms = ms;
    if (s->state == SENSOR_JOINED) {
        s->next_heartbeat = now + sensor_heartbeat_ms(s);
    }
}

void sensor_climate_sample(sensor_t *s, int16_t centi_c, uint8_t humidity, uint32_t now)
{
    int d_t = centi_c - s->sent_centi_c;
    int d_h = humidity - s->sent_humidity;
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
    sensor_queue_report(s, APP_CLIMATE, now);
}

void sensor_status(sensor_t *s, uint32_t now)
{
    sensor_queue_report(s, APP_STATUS, now);
}

void sensor_check_in(sensor_t *s, uint32_t now)
{
    if (s->state != SENSOR_JOINED) {
        return;
    }
    s->check_in = true;
    if (sensor_is_secured(s) && !s->sl.session) {
        // Manual short-press check-in must bypass any pending SL_HELLO backoff so the user can reconnect at once.
        s->sl.fails = 0;
        s->sl.event_expedited = false;
        s->sl.retry_at = now;
        if (s->radio_phase == SENSOR_RADIO_DELAY && s->step == ACT_REPORT) {
            sensor_schedule(s, ACT_REPORT, now);
        }
    }
    sensor_queue_report(s, APP_STATUS, now);
}

bool sensor_poll(sensor_t *s, uint32_t now)
{
    if (!aux_ready(s)) {
        return false;
    }
    s->polls_left = 1;
    s->sl.polls = 0;  // the app's own poll (OTA window): not one that frame-pending started
    sensor_schedule(s, ACT_POLL, now);
    return true;
}

static void join_done(sensor_t *s, bool ok, uint32_t now)
{
    s->state = ok ? SENSOR_JOINED : SENSOR_IDLE;
    s->join_tries = 0;
    s->next_heartbeat = now + sensor_heartbeat_ms(s);
    sensor_schedule(s, ACT_NONE, 0);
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
    const sensor_profile_t *prof = sensor_profile(s->cfg.type);
    if (prof->kind == SENSOR_KIND_CLIMATE) {
        sensor_queue_report(s, APP_STATUS, now);
        sensor_queue_report(s, APP_CLIMATE, now);
        if (s->climate[0] || s->climate[1] || s->climate[2]) {
            s->sent_climate = true;
        }
    } else {
        if (prof->kind == SENSOR_KIND_LEAK) {
            sensor_queue_report(s, APP_ALARM2, now);
        } else if (prof->flags & SENSOR_PROF_JOIN_REPORT) {
            sensor_queue_report(s, APP_EVENT, now);
        }
        sensor_queue_report(s, APP_STATUS, now);
    }
    if (s->gw_ours) {
        sensor_request_ows_info(s, 1500, now);
    }
}

// --- receiving ---

static void on_ack_data_req(sensor_t *s, const mac_frame_t *m, uint32_t now)
{
    if (m->pending) {
        // Keep s->step so act() polls again if the announced frame never arrives.
        s->radio_phase = SENSOR_RADIO_WAIT_FRAME;
        s->radio_at = now + WAIT_FRAME_MS;
    } else if (s->state == SENSOR_HANDSHAKE && s->step == ACT_PRE_A3) {
        sensor_schedule(s, ACT_A3, now + A3_MS);
    } else if (s->polls_left) {
        if (s->sl.hello_sent && !s->ota.active) {
            // Gateway queues SL_SESSION synchronously before answering DATA_REQ: FP=0 means it has none
            // (no net_key, bad tag, or unpaired), so avoid burning extra DATA_REQ polls during outages.
            sensor_sl_failed(s, now);
            return;
        }
        uint8_t next_poll = s->state == SENSOR_ASSOCIATING ? ACT_POLL_EXT : ACT_POLL;
        uint32_t gap = s->ota.active ? SENSOR_OTA_POLL_GAP_MS : POLL_MS;
        sensor_schedule(s, next_poll, now + gap);
    } else if (s->sl.hello_sent) {
        sensor_sl_failed(s, now);
    } else if (s->ota.active) {
        sensor_ota_no_block(s, now);
    } else if (s->state == SENSOR_JOINED) {
        sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
    }
}

static void on_ack_data(sensor_t *s, const mac_frame_t *m, uint32_t now)
{
    uint8_t msg = s->step == ACT_REPORT && s->n_queued ? s->queued[0].msg : 0;
    if (s->state == SENSOR_HANDSHAKE) {  // A3 or A5: poll for the answer
        s->polls_left = JOIN_POLLS;
        sensor_schedule(s, ACT_POLL, now + (s->step == ACT_A5 ? 430u : 600u));
    } else if (s->step == ACT_OTA_REQ) {  // a block request: poll for the block
        s->polls_left = SENSOR_OTA_POLLS;
        sensor_schedule(s, ACT_POLL, now + SENSOR_OTA_POLL_MS);
    } else if (s->step == ACT_OTA_DONE) {
        sensor_ota_ended(s, now);
    } else if (s->step == ACT_HELLO) {  // the hello: poll for the gateway's half
        s->polls_left = HELLO_POLLS;
        sensor_schedule(s, ACT_POLL, now + SENSOR_OTA_POLL_MS);
    } else if (s->step == ACT_OWS_CMD_ACK) {
        if (s->cmd.after_ack) {
            sensor_cmd_run_after_ack(s, now);
            return;
        }
        if (m->pending && !s->n_queued && !s->ota.active) {
            s->polls_left = 1;
            sensor_schedule(s, ACT_POLL, now + SENSOR_OTA_POLL_MS);
        } else {
            sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
        }
    } else if (s->step == ACT_OWS_INFO || s->step == ACT_OWS_DEBUG) {
        if (m->pending && !s->n_queued && !s->ota.active) {
            s->polls_left = 1;
            sensor_schedule(s, ACT_POLL, now + SENSOR_OTA_POLL_MS);
        } else {
            sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
        }
    } else if (msg) {
        memmove(s->queued, s->queued + 1, (size_t)(--s->n_queued) * sizeof s->queued[0]);
        if (s->unsynced && msg == state_report(s)) {  // the host has it now: the A1 it went in place of
            s->unsynced = 0;
            sensor_queue_report(s, APP_STATUS, now);
        }
        if (msg == APP_STATUS) {  // after A1: poll for the time / for commands
            s->next_heartbeat = now + sensor_heartbeat_ms(s);
            // the stock v2 sensors poll on for a B0; our gateway sends them none, and says so when it has something
            bool many = s->check_in || ((sensor_profile(s->cfg.type)->flags & SENSOR_PROF_JOIN_REPORT) && !s->gw_ours);
            s->check_in = false;
            s->polls_left = many ? JOIN_POLLS : 1;
            sensor_schedule(s, ACT_POLL, now + (many ? 560u : 800u));
        } else if (m->pending && !s->n_queued && !s->ota.active) {
            // Gateway set Frame Pending on the MAC ACK (staged OTA offer or 0x25 info request):
            // poll immediately instead of waiting for the next A1 heartbeat.
            s->polls_left = 1;
            sensor_schedule(s, ACT_POLL, now + SENSOR_OTA_POLL_MS);
        } else {
            sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
        }
    }
}

static void on_ack(sensor_t *s, const mac_frame_t *m, uint32_t now)
{
    if (s->radio_phase != SENSOR_RADIO_WAIT_ACK || m->seq != s->out[2]) {
        return;
    }
    uint8_t sent_type = s->out[0] & 7;
    uint8_t sent_cmd = 0;
    s->radio_phase = SENSOR_RADIO_IDLE;
    s->acks++;
    s->dbg_miss = 0;
    if (s->net_mig.pending && !sensor_is_secured(s)) {
        sensor_net_mig_commit(s, now);
    }
    if (sent_type == MAC_CMD) {
        sent_cmd = s->out[s->out_len - (s->out[0] == 0x23 ? 2 : 1)];
    }
    if (sent_cmd == MAC_CMD_ASSOC_REQ) {
        sensor_schedule(s, ACT_POLL_EXT, now + POLL_EXT_MS);
    } else if (sent_cmd == MAC_CMD_DATA_REQ) {
        on_ack_data_req(s, m, now);
    } else if (sent_type == MAC_DATA) {
        on_ack_data(s, m, now);
    }
}

bool sensor_on_message(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    switch (pt[0]) {
        case APP_JOIN_TOKEN:  // A4 -> A5
            if (n < 17 || s->state != SENSOR_HANDSHAKE) {
                return false;
            }
            memcpy(s->token, pt + 1, 16);
            s->polls_left = 0;
            sensor_schedule(s, ACT_A5, now + A5_MS);
            return true;
        case APP_JOIN_DONE:  // A6: joined; the dongle clock in bytes 5-10
            if (n < 11 || s->state != SENSOR_HANDSHAKE) {
                return false;
            }
            s->clock_ms = ows_get_be48(pt + 5);
            s->gw_features = 0;
            s->gw_ours = app_is_ours(pt, n, &s->gw_features);
            if (s->radio_phase == SENSOR_RADIO_WAIT_ACK) {
                s->radio_phase = SENSOR_RADIO_IDLE;
                s->acks++;
            }
            join_done(s, true, now);
            return true;
        case APP_TIME_SYNC: {  // B0
            if (n < 9 || s->state != SENSOR_JOINED) {
                return false;
            }
            s->clock_ms = ows_get_be48(pt + 3);
            uint16_t feats = 0;
            bool ours = app_is_ours(pt, n, &feats);
            // OWS gateways keep B0[9]=0x28 for legacy stock sensors; only stock gateways override OWS PIR_CLEAR_MS.
            if (!ours && n >= 10 && pt[9]) {
                s->pir.clear_ms = (uint32_t)pt[9] * 1000u;
            }
            if (ours) {
                s->stock_b0_streak = 0;
                bool newly_ours = !s->gw_ours;
                s->gw_ours = true;
                // Never let an unauthenticated 0xB0 (e.g. from an unkeyed gateway with GW_FLAG_ANNOUNCE) strip
                // A6_OURS_SECURE from a sensor that already holds NV_SENSOR_KEY.
                // B0_REQ_INFO asks for one frame now, it is no feature to remember (#209).
                s->gw_features = (uint16_t)(feats & ~B0_REQ_INFO) | (s->sl.have_key ? A6_OURS_SECURE : 0u);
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
                return false;
            }
            if (s->sl.hello_sent) {  // gateway answered our SL_HELLO poll with plain B0 instead of SL_SESSION
                sensor_sl_failed(s, now);
                return true;
            }
            s->polls_left = 0;
            sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
            return true;
        }
        case APP_OURS:  // OTA unsealed (a gateway without the secured link), or ours
            if (n >= 2 && pt[1] == APP_OTA_OFFER) {
                return sensor_ota_offered(s, pt + 1, n - 1, false, now);
            }
            if (n >= 2 && pt[1] == APP_OTA_BLOCK && !s->sl.session) {
                return sensor_ota_block(s, pt + 1, n - 1, now);
            }
            return sensor_sl_message(s, pt, n, now);
        case 0xC0:  // legacy unsealed OTA offer (unsecured sensors only)
            return !sensor_is_secured(s) && sensor_ota_offered(s, pt, n, false, now);
        case 0xC2:  // legacy unsealed OTA block (unsecured sensors only)
            return !sensor_is_secured(s) && !s->sl.session && sensor_ota_block(s, pt, n, now);
        case APP_OWS_CMD:
            if (sensor_is_secured(s)) {
                return false;  // secured sensor rejects unsealed commands
            }
            return sensor_handle_ows_cmd(s, pt, n, false, now);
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
        uint16_t sf = ows_get_le16(m.payload);
        bool allowed =
            (!s->cfg.only_pan || m.src_pan == s->cfg.only_pan) && (!s->cfg.never_pan || m.src_pan != s->cfg.never_pan);
        if ((sf & 0x8000u) && allowed) {  // association permit: the gateway is pairing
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
        if (m.dst != ows_get_le64(s->cfg.mac) || s->state != SENSOR_ASSOCIATING) {
            return;
        }
        if (s->radio_phase == SENSOR_RADIO_WAIT_FRAME) {
            s->radio_phase = SENSOR_RADIO_DELAY;
        }
        if (m.ack_req) {
            send_ack(s, m.seq);
        }
        if (m.cmd == MAC_CMD_ASSOC_RESP && m.payload_len >= 4 && m.payload[3] == 0) {
            if (s->radio_phase == SENSOR_RADIO_WAIT_ACK) {
                s->radio_phase = SENSOR_RADIO_IDLE;
                s->acks++;
            }
            s->short_addr = ows_get_le16(m.payload + 1);
            s->state = SENSOR_HANDSHAKE;
            s->polls_left = 0;
            memset(s->token, 0, sizeof s->token);
            sensor_schedule(s, ACT_PRE_A3, now + HANDSHAKE_MS);
        }
        return;
    }
    if (m.dst != s->short_addr || s->state < SENSOR_HANDSHAKE) {
        return;
    }
    bool was_wait_ack = s->radio_phase == SENSOR_RADIO_WAIT_ACK;
    uint8_t saved_step = s->step;
    uint32_t saved_radio_at = s->radio_at;
    uint32_t acks_before = s->acks;
    sensor_state_t state_before = s->state;
    if (s->radio_phase == SENSOR_RADIO_WAIT_FRAME) {
        s->radio_phase = SENSOR_RADIO_DELAY;  // announced frame arrived: RX off; keep retry step if ignored
    }
    if (m.ack_req) {
        send_ack(s, m.seq);
    }
    if (m.type == MAC_DATA && m.payload_len && m.payload_len % 16 == 0 && m.payload_len <= APP_MAX_PAYLOAD) {
        uint8_t pt[APP_MAX_PAYLOAD];
        aes128_ecb_decrypt(app_key, m.payload, pt, m.payload_len);
        bool handled = sensor_on_message(s, pt, m.payload_len, now);
        if (handled && was_wait_ack) {
            bool implicit_ack =
                (!m.src_mode || m.src == s->coord) && ((s->out[0] & 7) == MAC_CMD || state_before != SENSOR_JOINED);
            if (implicit_ack) {
                if (s->acks == acks_before) {
                    s->acks++;
                }
                if (s->radio_phase == SENSOR_RADIO_WAIT_ACK) {
                    s->radio_phase = SENSOR_RADIO_IDLE;
                }
            } else {
                s->step = saved_step;
                s->radio_phase = SENSOR_RADIO_WAIT_ACK;
                s->radio_at = saved_radio_at;
            }
        }
        // If the gateway marked more downlink frames pending on this MAC_DATA (FP=1),
        // poll again right away so multiple queued commands drain in one wakeup.
        if (m.pending && s->state == SENSOR_JOINED && !s->ota.active && !s->n_queued &&
            (s->radio_phase == SENSOR_RADIO_IDLE || (s->radio_phase == SENSOR_RADIO_DELAY && s->step == ACT_POLL))) {
            s->polls_left = 1;
            sensor_schedule(s, ACT_POLL, now + SENSOR_OTA_POLL_MS);
        }
    }
}

// --- time ---

static void act(sensor_t *s, uint32_t now)
{
    uint8_t action = s->step;
    uint8_t pt[32];
    s->radio_phase = SENSOR_RADIO_IDLE;  // keeps s->step for on_ack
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
            sensor_send_message(s, pt, 16, now);
            break;
        case ACT_POLL:
            if (s->state == SENSOR_JOINED && !s->ota.active && ++s->sl.polls > POLLS_MAX) {
                s->polls_left = 0;
            }
            if (!s->polls_left) {
                if (s->state == SENSOR_HANDSHAKE) {
                    join_done(s, false, now);
                } else if (s->sl.hello_sent) {  // no SL_SESSION came
                    sensor_sl_failed(s, now);
                } else if (s->ota.active) {
                    sensor_ota_no_block(s, now);
                } else {
                    sensor_next_step(s, now);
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
            sensor_send_message(s, pt, 27, now);
            break;
        case ACT_REPORT:
            if (!s->n_queued) {
                s->step = ACT_NONE;
            } else if (sensor_is_secured(s) && !s->sl.session) {  // secured link without a session (start, resync)
                if (time_before(now, s->sl.retry_at)) {
                    sensor_schedule(s, ACT_REPORT, s->sl.retry_at);  // still backing off: the reports wait
                } else {
                    sensor_sl_hello(s, now);
                }
            } else {
                send_report(s, &s->queued[0], now);
            }
            break;
        case ACT_HELLO:
            if (sensor_is_secured(s)) {
                sensor_sl_hello(s, now);
            } else {
                sensor_next_step(s, now);
            }
            break;
        case ACT_OTA_REQ:
            if (s->ota.active) {
                sensor_ota_request(s, now);
            } else {
                s->step = ACT_NONE;
            }
            break;
        case ACT_OTA_DONE:
            sensor_ota_send_done(s, now);
            break;
        case ACT_OWS_INFO:
            sensor_send_ows_info(s, now);
            break;
        case ACT_OWS_DEBUG:
            sensor_send_ows_debug(s, now);
            break;
        case ACT_OWS_CMD_ACK:
            sensor_send_ows_cmd_ack(s, now);
            break;
        default:
            break;
    }
}

static void on_ack_timeout(sensor_t *s, uint32_t now)
{
    uint8_t max_tries = s->step == ACT_OWS_DEBUG ? MAX_DEBUG_TRIES : MAX_TRIES;
    if (s->tries < max_tries) {  // resend, same sequence number
        s->io.tx(s->io.ctx, s->out, s->out_len, 0);
        s->tries++;
        s->radio_at = now + ACK_TIMEOUT_MS + retry_jitter_ms(s);
        return;
    }
    s->radio_phase = SENSOR_RADIO_IDLE;  // gave up on this frame
    if (s->state != SENSOR_JOINED) {
        join_done(s, false, now);
        return;
    }
    if (s->net_mig.pending) {
        sensor_net_mig_rollback(s, now);
        return;
    }
    if (s->step == ACT_OTA_DONE) {
        sensor_ota_ended(s, now);
        return;
    }
    if (s->step == ACT_OWS_CMD_ACK) {
        if (s->cmd.after_ack) {
            sensor_cmd_run_after_ack(s, now);
            return;
        }
        sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
        return;
    }
    if (s->step == ACT_OTA_REQ || (s->ota.active && s->step == ACT_POLL)) {
        sensor_ota_no_block(s, now);
        return;
    }
    if (s->step == ACT_HELLO || (s->sl.session && (s->step == ACT_REPORT || s->step == ACT_OWS_INFO ||
                                                   (s->step == ACT_OWS_DEBUG && ++s->dbg_miss >= 3u)))) {
        s->dbg_miss = 0;
        // nobody took the hello or the sealed report (a gateway without its key, or gone): keep the reports
        if (s->step == ACT_REPORT && s->n_queued &&
#if OWS_MOTION_SUMMARY
            s->queued[0].msg != APP_MOTION_SUMMARY &&
#endif
            s->queued[0].msg != APP_STATUS) {
            s->counter--;  // send_report advanced it for this event; it goes again with the same number
        }
        sensor_sl_failed(s, now);
        return;
    }
    if (s->step == ACT_REPORT && s->n_queued) {
        report_lost(s, s->queued[0].msg, now);
        memmove(s->queued, s->queued + 1, (size_t)(--s->n_queued) * sizeof s->queued[0]);
    }
    sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
}

bool sensor_listening(const sensor_t *s)
{
    return is_joining(s) || s->radio_phase == SENSOR_RADIO_WAIT_ACK || s->radio_phase == SENSOR_RADIO_WAIT_FRAME;
}

void sensor_abort_rx(sensor_t *s, uint32_t now)
{
    if (is_joining(s)) {
        join_done(s, false, now);
        return;
    }
    s->radio_phase = SENSOR_RADIO_IDLE;
    s->polls_left = 0;
    if (s->sl.hello_sent) {
        sensor_sl_failed(s, now);
    } else if (s->ota.active) {
        sensor_ota_finish(s, OTA_DONE_GAVE_UP, now);
    } else if (s->state == SENSOR_JOINED) {
        sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
    }
}

static uint32_t aux_deadline(const sensor_t *s, uint32_t target)
{
    if (sensor_is_secured(s) && !s->sl.session && time_before(target, s->sl.retry_at)) {
        return s->sl.retry_at;
    }
    return target;
}

uint32_t sensor_next_event(const sensor_t *s, uint32_t now)
{
    uint32_t wait = 0x7FFFFFFFu;
    if (is_joining(s)) {
        time_min_wait(&wait, now, s->join_deadline);
    }
    if (s->radio_phase != SENSOR_RADIO_IDLE) {
        time_min_wait(&wait, now, s->radio_at);
    }
    if (s->state == SENSOR_JOINED) {
        time_min_wait(&wait, now, s->next_heartbeat);
    }
    if (aux_ready(s) && s->info_pending) {
        time_min_wait(&wait, now, aux_deadline(s, s->info_at));
    }
    if (aux_ready(s) && s->debug_pending) {
        time_min_wait(&wait, now, aux_deadline(s, s->debug_at));
    }
    sensor_pir_next_event(s, now, &wait);
    return now + wait;
}

static void dispatch_aux(sensor_t *s, bool *pending, uint32_t target, uint8_t action, uint32_t now)
{
    if (!aux_ready(s) || !*pending || !time_reached(now, target)) {
        return;
    }
    if (sensor_is_secured(s) && !s->sl.session) {
        if (time_reached(now, s->sl.retry_at)) {
            sensor_sl_hello(s, now);
        }
        return;
    }
    *pending = false;
    sensor_schedule(s, action, now);
}

void sensor_tick(sensor_t *s, uint32_t now)
{
    if (is_joining(s) && time_reached(now, s->join_deadline)) {
        join_done(s, false, now);
        return;
    }
    sensor_pir_tick(s, now);
    if (s->state == SENSOR_JOINED && time_reached(now, s->next_heartbeat)) {
        s->next_heartbeat = now + sensor_heartbeat_ms(s);
        if (s->cfg.type == SENSOR_CLIMATE_V2 && !s->sent_climate) {
            s->unsynced = 0;  // nothing measured yet: the first sample goes anyway
        }
        sensor_queue_report(s, s->unsynced ? state_report(s) : APP_STATUS, now);
        uint8_t period = (sensor_profile(s->cfg.type)->flags & SENSOR_PROF_V1_TIMING) ? 6 : 12;
        if (s->gw_ours && !s->low_battery && s->stock_b0_streak < 3 && ++s->heartbeat_info_count >= period) {
            s->heartbeat_info_count = 0;
            sensor_request_ows_info(s, 1500, now);
        }
    }
    if (s->radio_phase == SENSOR_RADIO_WAIT_ACK) {
        if (time_reached(now, s->radio_at)) {
            on_ack_timeout(s, now);
        }
        return;
    }
    dispatch_aux(s, &s->info_pending, s->info_at, ACT_OWS_INFO, now);
    dispatch_aux(s, &s->debug_pending, s->debug_at, ACT_OWS_DEBUG, now);
    if ((s->radio_phase == SENSOR_RADIO_DELAY || s->radio_phase == SENSOR_RADIO_WAIT_FRAME) &&
        time_reached(now, s->radio_at)) {
        act(s, now);
    }
}
