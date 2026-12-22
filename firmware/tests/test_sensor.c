// Native tests of sensor.c:
//  1. the captured join of v2 contact sensor 77BD514D (2026-10-22 18:21:41), from the sensor's side: given the
//     dongle's frames, the sensor sends the captured frames, byte for byte (A5's XXTEA response aside)
//  2. every sensor type joining our gateway (gateway.c) over a virtual air, then reporting
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/sensor/sensor_internal.h"
#include "gateway.h"
#include "host_proto.h"
#include "mac154.h"
#include "ota.h"
#include "seclink.h"
#include "sensor.h"
#include "sensor_profile.h"
#include "shtc3.h"
#include "wyze_app.h"

static int failures, checks;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        checks++;                                                                    \
        if (!(cond)) {                                                               \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                            \
    } while (0)

typedef struct {
    char name[32];
    uint8_t b[128];
    size_t n;
} vector_t;

static vector_t vectors[32];
static int n_vectors;

static size_t unhex(const char *h, uint8_t *out)
{
    size_t n = 0;
    for (; h[0] && h[1] && h[0] != '\n'; h += 2) {
        unsigned v;
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
    }
    return n;
}

static const vector_t *vec(const char *name)
{
    for (int i = 0; i < n_vectors; i++) {
        if (!strcmp(vectors[i].name, name)) {
            return &vectors[i];
        }
    }
    fprintf(stderr, "no vector %s\n", name);
    exit(2);
}

// --- what a sensor (or the gateway) sent ---

typedef struct {
    uint8_t b[64];
    size_t n;
    int from;  // virtual air: 1 gateway, 2 sensor
} frame_t;

static frame_t sent[64];
static size_t n_sent;

static void on_tx(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
    (void)ctx, (void)gap_us;
    memcpy(sent[n_sent % 64].b, frame, len);
    sent[n_sent++ % 64].n = len;
}

static int joined_result = -1;

static void on_joined(void *ctx, bool ok)
{
    (void)ctx;
    joined_result = ok;
}

// the last frame sent equals a captured frame (without its FCS)
static int last_is(const char *name)
{
    const vector_t *v = vec(name);
    const frame_t *f = &sent[(n_sent - 1) % 64];
    return n_sent && f->n == v->n - 4 && !memcmp(f->b, v->b, f->n);
}

static int last_is_hex(const char *hex)
{
    uint8_t want[64];
    const frame_t *f = &sent[(n_sent - 1) % 64];
    return n_sent && unhex(hex, want) == f->n && !memcmp(f->b, want, f->n);
}

static void rx_vector(sensor_t *s, const char *name, uint32_t t)
{
    const vector_t *v = vec(name);
    sensor_rx(s, v->b, v->n - 4, t);
}

static void rx_hex(sensor_t *s, const char *hex, uint32_t t)
{
    uint8_t f[64];
    sensor_rx(s, f, unhex(hex, f), t);
}

// Runs time forward to t in 10 ms steps; returns the number of frames sent meanwhile.
static size_t run(sensor_t *s, uint32_t *now, uint32_t t)
{
    size_t before = n_sent;
    for (; *now < t; *now += 10) {
        sensor_tick(s, *now);
    }
    return n_sent - before;
}

static void decrypt_last(uint8_t *pt, size_t *n)
{
    mac_frame_t m;
    const frame_t *f = &sent[(n_sent - 1) % 64];
    mac_parse(f->b, f->n, &m);
    aes128_ecb_decrypt(app_key, m.payload, pt, m.payload_len);
    *n = m.payload_len;
}

static void ack_last_tx(sensor_t *s, uint32_t now)
{
    uint8_t ack[3] = {0x02, 0x00, sent[(n_sent - 1) % 64].b[2]};
    sensor_rx(s, ack, 3, now);
}

#define MAC8(s) {(s)[0], (s)[1], (s)[2], (s)[3], (s)[4], (s)[5], (s)[6], (s)[7]}

static void test_captured_join(void)
{
    // times in ms from the capture (ground_truth/rf/2026-10-22_1821_*, 18:21:41.059 = 1059)
    static const sensor_io_t io = {on_tx, on_joined, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {SENSOR_CONTACT_V2, MAC8("77BD514D"), 0x21, {0x2c, 0x01, 0x00, 0xe3}, 0, 0, 0};
    sensor_t s;
    uint32_t now = 1000;
    uint8_t pt[48];
    size_t n;
    sensor_init(&s, &cfg, &io);
    s.seq = 0x1c;
    n_sent = 0;

    sensor_join(&s, 1059);
    CHECK(last_is_hex("03081cffffffff07"));  // beacon request
    {                                        // a PAN it must not join: ignored
        sensor_t t = s;
        t.cfg.never_pan = 0x845B;
        rx_vector(&t, "BEACON_PERMIT", 1102);
        CHECK(!t.got_beacon);
    }
    rx_vector(&s, "BEACON_PERMIT", 1102);        // the house dongle, pairing on
    rx_hex(&s, "0080f9fe6525d4ff4f0000", 1205);  // the second dongle: pairing off
    CHECK(run(&s, &now, 1950) == 1 && last_is("ASSOC_REQ"));
    rx_hex(&s, "02001d", now);                                   // its ACK
    CHECK(run(&s, &now, 3030) == 1 && last_is("DATA_REQ_EXT"));  // ~1.05 s later, from the extended address
    rx_hex(&s, "12001e", now);                                   // ACK, frame pending
    rx_vector(&s, "ASSOC_RESP", now + 30);
    CHECK(last_is_hex("02000d"));  // our ACK of it
    CHECK(s.state == SENSOR_HANDSHAKE && s.short_addr == 0x0002);
    CHECK(run(&s, &now, now + 150) == 1 && last_is_hex("63881f5b846633020004"));
    rx_hex(&s, "02001f", now);
    CHECK(run(&s, &now, now + 100) == 1 && last_is("A3_ANNOUNCE"));  // byte for byte, A3 encrypted
    rx_hex(&s, "020020", now);
    CHECK(run(&s, &now, now + 650) == 1 && last_is_hex("6388215b846633020004"));
    rx_hex(&s, "120021", now);
    rx_vector(&s, "A4_TOKEN", now + 40);
    CHECK(last_is_hex("02000e"));
    CHECK(run(&s, &now, now + 250) == 1);  // A5
    decrypt_last(pt, &n);
    CHECK(sent[(n_sent - 1) % 64].b[2] == 0x22 && pt[0] == APP_JOIN_RESPONSE && !memcmp(pt + 1, "77BD514D", 8));
    CHECK(pt[25] == 0x0E && pt[26] == 0x21);  // type, firmware (response: open key)
    rx_hex(&s, "020022", now);
    CHECK(run(&s, &now, now + 450) == 1 && last_is_hex("6388235b846633020004"));
    rx_hex(&s, "120023", now);
    s.temp_raw = 0x12, s.battery_raw = 0x29, s.state_byte = 1;  // the sensor's readings at the time
    rx_vector(&s, "A6_DONE", now + 40);
    CHECK(last_is_hex("02000f") && joined_result == 1 && s.clock_ms == 1792718501753ull);
    CHECK(run(&s, &now, now + 50) == 1);  // A2, the state, counter restarts
    decrypt_last(pt, &n);
    CHECK(!memcmp(pt,
                  "\xa2"
                  "77BD514D"
                  "\x0e\x12\x29\x00\x01\x01\x00\x01",
                  17));
    CHECK(sent[(n_sent - 1) % 64].b[2] == 0x24);
    rx_hex(&s, "020024", now);
    s.temp_raw = 0x15;
    CHECK(run(&s, &now, now + 200) == 1);  // A1 repeats the counter
    decrypt_last(pt, &n);
    CHECK(!memcmp(pt,
                  "\xa1"
                  "77BD514D"
                  "\x0e\x15\x29\x00\x01\x01\x00\x01",
                  17));
    rx_hex(&s, "020025", now);
    size_t polls = 0;  // v2 contact: polls ~10 times, 0.7 s apart
    for (uint32_t end = now + 8000; now < end; now += 10) {
        size_t before = n_sent;
        sensor_tick(&s, now);
        if (n_sent == before) {
            continue;
        }
        const frame_t *f = &sent[(n_sent - 1) % 64];
        uint8_t ack[3] = {0x02, 0x00, f->b[2]};  // the dongle ACKs each, nothing pending
        CHECK(f->n == 10 && f->b[9] == MAC_CMD_DATA_REQ);
        sensor_rx(&s, ack, 3, now);
        polls++;
    }
    CHECK(polls == 10);
}

// --- sensors joining our gateway over a virtual air ---

static gateway_t gw;
static sensor_t sn;
static frame_t air[64];
static size_t n_air, air_lost;
static uint8_t host_out[16][HOST_MAX_PACKET];
static size_t host_len[16], n_host, host_seen;  // host_seen: packets the pairing host has looked at

static void air_tx(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
    (void)gap_us;
    memcpy(air[n_air % 64].b, frame, len);
    air[n_air % 64].from = (int)(intptr_t)ctx;
    air[n_air++ % 64].n = len;
}

static void gw_host_out(void *ctx, const uint8_t *pkt, size_t len)
{
    (void)ctx;
    if (n_host == 16) {
        return;
    }
    memcpy(host_out[n_host], pkt, len);
    host_len[n_host++] = len;
}

// Delivers queued frames: sensor -> gateway and gateway -> sensor, until quiet; then plays the pairing host.
static void deliver(uint32_t now)
{
    size_t done = 0;
    gw_tick(&gw, now);  // its timers: a beacon goes out a few ms after the request (#84)
    while (done < n_air) {
        frame_t f = air[done++ % 64];
        if (f.from == 2) {
            gw_rx(&gw, f.b, f.n, -50);  // each end hears the other only,
        } else if (sensor_listening(&sn)) {
            sensor_rx(&sn, f.b, f.n, now);  // the sensor only while it listens
        } else {
            air_lost++;
        }
    }
    n_air = 0;
    for (size_t i = host_seen; i < n_host; i++) {
        host_pkt_t h;
        uint8_t p[HOST_MAX_PACKET], payload[32];
        if (!host_parse(host_out[i], host_len[i], &h)) {
            continue;
        }
        if (h.cmd >> 8 == HOST_ASYNC && h.cmd != HOST_ACK) {  // as a host does: else gw_tick sends it again
            gw_host(&gw, p, host_build_ack(p, h.cmd, false));
        }
        if (h.cmd == HOST_SCAN_RESULT) {
            memcpy(payload, h.payload + 1, 8);
            memcpy(payload + 8, "Ok5HPNQ4lf77u754", 16);
            gw_host(&gw, p, host_build(p, HOST_GET_R1, payload, 24, false));
        } else if (h.cmd == HOST_GET_R1 + 1) {
            memcpy(payload, h.payload + 1, 8);  // A5: a5, MAC, ...
            payload[8] = 0xFF, payload[9] = 0x04;
            gw_host(&gw, p, host_build(p, HOST_VERIFY_SENSOR, payload, 10, false));
        }
    }
    host_seen = n_host;
}

static int alarms[256];  // per message type: 0x5319 alarms the host got

static void count_alarms(void)
{
    for (size_t i = 0; i < n_host && i < 16; i++) {
        host_pkt_t h;
        if (!host_parse(host_out[i], host_len[i], &h)) {
            continue;
        }
        if (h.cmd == HOST_ALARM) {
            alarms[h.payload[8]]++;
        } else if (h.cmd == HOST_ALARM2 && h.len >= 1) {
            alarms[h.payload[0]]++;
        }
    }
    n_host = host_seen = 0;
}

static void test_join_our_gateway(uint8_t type)
{
    static const gw_io_t gio = {air_tx, gw_host_out, NULL, (void *)1, NULL};
    static const sensor_io_t sio = {air_tx, on_joined, NULL, NULL, (void *)2, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {type, MAC8("77FFFF01"), 0x10, {0, 0, 0, 0x5a}, 0, 0, 0};
    uint32_t now = 100;
    gw_init(&gw, 0x65FE, 0x0F0F, 0x00124B0000000001ull, (const uint8_t *)"7700AA55", &gio);
    gw.permit = true;
    gw.clock_ms = 1792718501753ull;
    sensor_init(&sn, &cfg, &sio);
    joined_result = -1;
    memset(alarms, 0, sizeof alarms);
    n_air = n_host = host_seen = air_lost = 0;

    sensor_join(&sn, now);
    for (; now < 20000 && joined_result < 0; now += 10) {
        sensor_tick(&sn, now);
        deliver(now);
    }
    CHECK(joined_result == 1 && sn.state == SENSOR_JOINED && sn.short_addr == 1 && sn.pan == 0x65FE);
    CHECK(gw.n_sensors == 1 && !memcmp(gw.sensors[0].mac, "77FFFF01", 8));
    count_alarms();
    uint8_t dsn_joined = gw.dsn;
    for (uint32_t end = now + 10000; now < end; now += 10) {  // the first reports, the polls after A1
        sensor_tick(&sn, now);
        deliver(now);
        count_alarms();
    }
    CHECK(alarms[APP_STATUS] == 1);
    CHECK(alarms[APP_EVENT] == (type == SENSOR_CONTACT_V2 || type == SENSOR_MOTION_V2));
    CHECK(alarms[APP_CLIMATE] == (type == SENSOR_CLIMATE_V2));
    CHECK(alarms[APP_ALARM2] == (type == SENSOR_LEAK_V2));
    // the gateway answers the poll after A1 with a B0, except for v2 contact / motion (FACTS.md §3)
    CHECK((uint8_t)(gw.dsn - dsn_joined) == (type == SENSOR_CONTACT_V2 || type == SENSOR_MOTION_V2 ? 0 : 1));
    CHECK(sn.clock_ms == gw.clock_ms && sn.polls_left == 0);

    // events, leak, and climate later: one alarm each, the counter advancing
    uint16_t c0 = sn.counter;
    if (type == SENSOR_CLIMATE_V2) {
        sensor_climate(&sn, 2146, 48, now);
    } else if (type == SENSOR_LEAK_V2) {
        sensor_leak(&sn, true, false, true, now);
    } else {
        sensor_event(&sn, true, now);
    }
    for (uint32_t end = now + 3000; now < end; now += 10) {
        sensor_tick(&sn, now);
        deliver(now);
        count_alarms();
    }
    CHECK(sn.counter == c0 + 1);
    // the sensor missed nothing the gateway sent, though its radio was off most of the time
    CHECK(air_lost == 0);
    CHECK(!sensor_listening(&sn) && sensor_next_event(&sn, now) == sn.next_heartbeat);
    uint8_t expect_msg = type == SENSOR_CLIMATE_V2 ? APP_CLIMATE : type == SENSOR_LEAK_V2 ? APP_ALARM2 : APP_EVENT;
    CHECK(alarms[expect_msg] == 1 + (type == SENSOR_CONTACT_V2 || type == SENSOR_MOTION_V2 ||
                                     type == SENSOR_CLIMATE_V2 || type == SENSOR_LEAK_V2));
}

static void test_heartbeat_and_climate(void)
{
    static const sensor_io_t io = {on_tx, on_joined, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {SENSOR_CLIMATE_V2, MAC8("77FFFF02"), 0x0F, {0}, 0, 0, 0};
    sensor_t s;
    uint8_t pt[48];
    size_t n;
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0x0F0F, 0x0001, 100, 1000);
    n_sent = 0;
    // climate: E8 only for a change of 0.5 degC or 3 % since the last E8 sent
    const struct {
        int16_t c;
        uint8_t h;
        int sends;
    } samples[] = {
        {2100, 50, 1}, {2149, 52, 0}, {2050, 48, 1}, {2010, 51, 1}, {2059, 49, 0}, {2060, 49, 1},
    };
    uint32_t now = 1000;
    for (size_t i = 0; i < sizeof samples / sizeof samples[0]; i++, now += 25860) {
        size_t before = n_sent;
        sensor_climate_sample(&s, samples[i].c, samples[i].h, now);
        sensor_tick(&s, now);
        CHECK((n_sent - before) == (size_t)samples[i].sends);
        if (n_sent > before) {
            uint8_t ack[3] = {0x02, 0x00, sent[(n_sent - 1) % 64].b[2]};
            sensor_rx(&s, ack, 3, now + 5);
        }
    }
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_CLIMATE && pt[14] == 20 && pt[15] == 60 && pt[16] == 49 && s.counter == 104);
    // the heartbeat: an A1 every 2 h for a climate sensor
    size_t before = n_sent;
    for (now = 1000; now < 1000 + 120u * 60 * 1000 + 100; now += 1000) {
        sensor_tick(&s, now);
    }
    CHECK(n_sent == before + 1);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_STATUS && s.counter == 104);
}

// The times, in ms, at which a report of type msg went out first (not its resends) in [*now, until), nobody answering
static int report_times(sensor_t *s, uint8_t msg, uint32_t *now, uint32_t until, uint32_t *at, int max)
{
    int n_at = 0;
    for (; *now < until; *now += 50) {
        size_t before = n_sent;
        uint8_t pt[48];
        size_t n;
        sensor_tick(s, *now);
        if (n_sent == before || s->tries != 1) {
            continue;
        }
        decrypt_last(pt, &n);
        if (pt[0] == msg && n_at < max) {
            at[n_at++] = *now;
        }
    }
    return n_at;
}

#define GIVE_UP_MS 6000  // 8 tries, 250 ms and up to 3 slots of 165 ms apart

// Nobody takes the report of a change (the gateway off, its host restarting): the state goes again after 1, 5 and
// 15 min, then with each heartbeat, until it is ACKed (#199)
static void test_state_until_taken(uint8_t type)
{
    static const sensor_io_t io = {on_tx, on_joined, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {type, MAC8("77FFFF03"), 0x0F, {0}, 0, 0, 0};
    uint8_t state = type == SENSOR_CLIMATE_V2 ? APP_CLIMATE : type == SENSOR_LEAK_V2 ? APP_ALARM2 : APP_EVENT;
    sensor_t s;
    uint32_t now = 1000, at[8] = {0};
    uint8_t pt[48];
    size_t n;
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0x0F0F, 0x0001, 100, now);
    n_sent = 0;
    if (type == SENSOR_CLIMATE_V2) {
        sensor_climate_sample(&s, 2100, 50, now);
    } else if (type == SENSOR_LEAK_V2) {
        sensor_leak(&s, true, false, true, now);
    } else {
        sensor_event(&s, 1, now);
    }
    uint32_t hb = sensor_heartbeat_ms(&s);
    int n_at = report_times(&s, state, &now, 25u * 60000 + 2 * hb, at, 8);
    CHECK(n_at == 6);
    CHECK(at[1] - at[0] >= 60000 && at[1] - at[0] < 60000 + GIVE_UP_MS);
    CHECK(at[2] - at[1] >= 300000 && at[2] - at[1] < 300000 + GIVE_UP_MS);
    CHECK(at[3] - at[2] >= 900000 && at[3] - at[2] < 900000 + GIVE_UP_MS);
    CHECK(at[4] - at[3] == hb && at[5] - at[4] == hb);

    // The gateway is back: the next one is taken, and has the state; then the A1, and plain heartbeats again
    now = at[5] + hb;
    size_t before = n_sent;
    sensor_tick(&s, now);
    CHECK(n_sent == before + 1 && s.unsynced != 0);
    decrypt_last(pt, &n);
    CHECK(pt[0] == state);
    CHECK(type == SENSOR_CLIMATE_V2 ? pt[14] == 21 && pt[16] == 50
          : type == SENSOR_LEAK_V2  ? pt[15] == 1
                                    : pt[14] == 1);
    ack_last_tx(&s, now + 5);
    CHECK(s.unsynced == 0);
    now += 1000;
    sensor_tick(&s, now);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_STATUS);
    ack_last_tx(&s, now + 5);
    CHECK(report_times(&s, state, &now, now + 2 * hb + 60000, at, 8) == 0);
}

// A change while an earlier one waits for its retry: the newer state goes, at once; a lost A1 alone changes nothing
static void test_newer_state_wins(void)
{
    static const sensor_io_t io = {on_tx, on_joined, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {SENSOR_CONTACT_V2, MAC8("77FFFF04"), 0x0F, {0}, 0, 0, 0};
    sensor_t s;
    uint32_t now = 1000, at[8] = {0};
    uint8_t pt[48];
    size_t n;
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0x0F0F, 0x0001, 100, now);
    sensor_status(&s, now);
    uint32_t hb = s.next_heartbeat;
    CHECK(report_times(&s, APP_STATUS, &now, now + 30000, at, 8) == 1);
    CHECK(s.unsynced == 0 && s.next_heartbeat == hb);

    sensor_event(&s, 1, now);
    CHECK(report_times(&s, APP_EVENT, &now, now + 30000, at, 8) == 1 && s.unsynced == 1);
    sensor_event(&s, 0, now);
    sensor_tick(&s, now);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[14] == 0);
    ack_last_tx(&s, now + 5);
    CHECK(s.unsynced == 0);
}

static int ota_offers_seen, ota_writes_seen;

static uint8_t fake_ota_offer(void *ctx, sensor_ota_offer_t *o)
{
    (void)ctx;
    ota_offers_seen++;
    o->slot = 0;
    return OTA_DONE_OK;
}

static uint8_t fake_ota_write(void *ctx, uint32_t off, const uint8_t *data, size_t len, uint32_t *next_off)
{
    (void)ctx;
    (void)off;
    (void)data;
    (void)len;
    (void)next_off;
    ota_writes_seen++;
    return OTA_DONE_OK;
}

static void send_enc_downlink(sensor_t *s, const uint8_t *pt, size_t pt_len, uint32_t now)
{
    uint8_t ct[APP_MAX_PAYLOAD], frame[128];
    size_t ct_len = app_encrypt(pt, pt_len, ct);
    size_t flen = mac_build_data(frame, 0x55, s->pan, s->short_addr, s->coord, ct, ct_len, true);
    sensor_rx(s, frame, flen, now);
}

static void test_truncated_payloads(void)
{
    static const sensor_io_t io = {on_tx,          on_joined, NULL, NULL, NULL, fake_ota_offer,
                                   fake_ota_write, NULL,      NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {SENSOR_CONTACT_V1, MAC8("77FFFF03"), 0x10, {0}, 0, 0, 0};
    sensor_t s;
    sensor_init(&s, &cfg, &io);

    // 1. Truncated 16-byte A4 (needs 17 bytes) during SENSOR_HANDSHAKE must be ignored.
    s.state = SENSOR_HANDSHAKE;
    s.pan = 0x65FE;
    s.coord = 0x0F0F;
    s.short_addr = 0x0007;
    memset(s.token, 0xAA, sizeof s.token);
    uint8_t bad_a4[16] = {APP_JOIN_TOKEN, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    send_enc_downlink(&s, bad_a4, sizeof bad_a4, 1000);
    CHECK(s.token[0] == 0xAA && s.radio_phase == SENSOR_RADIO_IDLE);

    // 2. Truncated 16-byte OTA offer (4F 10 ..., needs 26 bytes) must not invoke ota_offer callback.
    sensor_restore(&s, 0x65FE, 0x0F0F, 0x0007, 1, 1000);
    ota_offers_seen = ota_writes_seen = 0;
    uint8_t bad_c0[16] = {APP_OURS, APP_OTA_OFFER, 0x11, 0x22, 0x33, 0x44};
    send_enc_downlink(&s, bad_c0, sizeof bad_c0, 1100);
    CHECK(ota_offers_seen == 0 && !s.ota.active);

    // 3. Valid 26-byte offer starts OTA; a truncated 16-byte block claiming len=80 must not write out-of-bounds.
    uint8_t good_c0[26] = {APP_OURS, APP_OTA_OFFER};
    ota_put_be32(good_c0 + 2, 0x12345678u);
    ota_put_be32(good_c0 + 6, 2u);
    ota_put_be32(good_c0 + 10, 1024u);
    ota_put_be32(good_c0 + 14, 0xAABBCCDDu);
    send_enc_downlink(&s, good_c0, sizeof good_c0, 1200);
    CHECK(ota_offers_seen == 1 && s.ota.active && s.ota.offset == 0);

    uint8_t bad_c2[16] = {APP_OURS, APP_OTA_BLOCK, 0, 0, 0, 0, OTA_BLOCK, 0xDE, 0xAD};
    send_enc_downlink(&s, bad_c2, sizeof bad_c2, 1300);
    CHECK(ota_writes_seen == 0 && s.ota.offset == 0);

    // A block whose length fits inside the 16-byte decrypted payload (7 + 9 <= 16) succeeds cleanly.
    uint8_t ok_c2[16] = {APP_OURS, APP_OTA_BLOCK, 0, 0, 0, 0, 9, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    send_enc_downlink(&s, ok_c2, sizeof ok_c2, 1400);
    CHECK(ota_writes_seen == 1 && s.ota.offset == 9);
}

static void test_handshake_and_queue_edge_cases(void)
{
    static const sensor_io_t io = {on_tx,          on_joined, NULL, NULL, NULL, fake_ota_offer,
                                   fake_ota_write, NULL,      NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {SENSOR_CONTACT_V1, MAC8("77FFFF04"), 0x10, {0}, 0, 0, 0};
    sensor_t s;
    uint8_t pt[48];
    size_t n;
    sensor_init(&s, &cfg, &io);
    n_sent = 0;

    // 1. sensor_join() clears stale OTA & check_in state, and stale 0xB0 during SENSOR_HANDSHAKE is ignored.
    s.ota.active = true;
    s.ota.total = 4096;
    s.check_in = true;
    joined_result = -1;
    sensor_join(&s, 1000);
    CHECK(!s.ota.active && s.ota.total == 0 && !s.check_in && s.state == SENSOR_SCANNING);

    s.state = SENSOR_HANDSHAKE;
    s.pan = 0x65FE;
    s.coord = 0x0F0F;
    s.short_addr = 0x0009;
    s.polls_left = 5;
    s.clock_ms = 0x123456u;
    uint8_t stale_b0[9] = {APP_TIME_SYNC, 0, 0, 0x01, 0x90, 0, 0, 0, 1};
    send_enc_downlink(&s, stale_b0, sizeof stale_b0, 1500);
    CHECK(s.polls_left == 5 && s.clock_ms == 0x123456u);

    // 2. Missed 3-byte MAC ACK on DATA_REQ is disarmed when coordinator downlink (A4) arrives directly.
    s.radio_phase = SENSOR_RADIO_WAIT_ACK;
    s.out[0] = MAC_CMD;
    uint32_t acks_before = s.acks;
    uint8_t good_a4[17] = {APP_JOIN_TOKEN, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    send_enc_downlink(&s, good_a4, sizeof good_a4, 1600);
    CHECK(s.radio_phase == SENSOR_RADIO_DELAY && s.acks == acks_before + 1);

    // 3. Overall 30 s JOIN_TIMEOUT_MS expires a wedged handshake cleanly back to SENSOR_IDLE.
    uint32_t next_ev = sensor_next_event(&s, 30000);
    CHECK(next_ev <= 31000);
    sensor_tick(&s, 31000);
    CHECK(s.state == SENSOR_IDLE && joined_result == 0);

    // 4. Rapid open -> close preserves both polarities, and in-flight queued[0] is never evicted on overflow.
    sensor_restore(&s, 0x65FE, 0x0F0F, 0x0009, 10, 40000);
    n_sent = 0;
    sensor_event(&s, true, 40100);   // queued[0]: open (1)
    sensor_event(&s, false, 40105);  // queued[1]: close (0) before tick transmits queued[0]
    CHECK(s.n_queued == 2 && s.queued[0].data[0] == 1 && s.queued[1].data[0] == 0);

    sensor_tick(&s, 40110);  // transmits queued[0] (open = 1), radio_phase = SENSOR_RADIO_WAIT_ACK
    CHECK(s.radio_phase == SENSOR_RADIO_WAIT_ACK && s.step == 7);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[14] == 1);
    uint8_t first_seq = sent[(n_sent - 1) % 64].b[2];

    // Flood 4 more events while queued[0] is in-flight: queued[0] stays intact, oldest unsent queued[1..] drops.
    sensor_event(&s, true, 40112);
    sensor_event(&s, false, 40114);
    sensor_event(&s, true, 40116);
    sensor_event(&s, false, 40118);
    CHECK(s.n_queued == SENSOR_QUEUE_LEN && s.queued[0].data[0] == 1);
    CHECK(s.queued[1].data[0] == 0 && s.queued[2].data[0] == 1 && s.queued[3].data[0] == 0);

    // ACKing first_seq pops queued[0], and next report sends queued[1] (close = 0).
    uint8_t ack0[3] = {0x02, 0x00, first_seq};
    sensor_rx(&s, ack0, 3, 40120);
    CHECK(s.radio_phase != SENSOR_RADIO_WAIT_ACK && s.n_queued == 3 && s.queued[0].data[0] == 0);
    uint32_t now = 40120;
    CHECK(run(&s, &now, 40260) == 1);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[14] == 0);
}

static void test_motion_v1_pir(void)
{
    static const sensor_io_t io = {on_tx, on_joined, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    sensor_config_t cfg = {SENSOR_MOTION_V1, MAC8("777A9A46"), 0x19, {0}, 0, 0, 0};
    sensor_t s;
    uint8_t pt[48];
    size_t n;
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0x0F0F, 0x0002, 5, 1000);
    n_sent = 0;

    // 1. Single PIR pulse at t=1000 ms (pin goes low at 1100 ms): A2(1) immediately, clears A2(0) at +300 s (301000 ms).
    uint32_t now = 1000;
    sensor_pir(&s, true, now);
    sensor_tick(&s, now);
    CHECK(n_sent == 1 && s.pir.active && s.counter == 6);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[9] == SENSOR_MOTION_V1 && pt[14] == 1);
    ack_last_tx(&s, now + 5);
    sensor_pir(&s, false, now + 100);
#if OWS_MOTION_SUMMARY
    for (uint32_t ms = 121020; ms <= 241020; ms += 120000) {
        CHECK(run(&s, &now, ms) == 1 && s.pir.active);
        decrypt_last(pt, &n);
        CHECK(pt[0] == APP_MOTION_SUMMARY);
        ack_last_tx(&s, now);
    }
#endif
    CHECK(run(&s, &now, 300990) == 0 && s.pir.active);
    CHECK(sensor_next_event(&s, now) == 301000);
    CHECK(run(&s, &now, 301020) == 1 && !s.pir.active);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[14] == 0 && s.counter == 7);
    ack_last_tx(&s, now);
    CHECK(sensor_next_event(&s, now) == s.next_heartbeat);

    // 2. Saturating 300 pulses in bucket 0 + retriggering pulses at +35 s, +70 s, +105 s:
    //    optional 0xAB summary at +120 s (still active!), clears 300 s after +105 s pulse (+405 s).
    uint32_t t0 = 500000;
    now = t0;
    for (int i = 0; i < 300; i++) {
        sensor_pir(&s, true, t0 + (uint32_t)i);
        sensor_pir(&s, false, t0 + (uint32_t)i);
    }
    sensor_tick(&s, now);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[14] == 1);
    ack_last_tx(&s, now + 5);
    static const uint32_t retrigger_s[] = {35, 70, 105};
    for (size_t i = 0; i < sizeof retrigger_s / sizeof retrigger_s[0]; i++) {
        CHECK(run(&s, &now, t0 + retrigger_s[i] * 1000u) == 0 && s.pir.active);
        sensor_pir(&s, true, now);
        sensor_pir(&s, false, now + 50);
    }
#if OWS_MOTION_SUMMARY
    CHECK(run(&s, &now, t0 + 120020) == 1 && s.pir.active);  // summary at +120 s, still active!
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_MOTION_SUMMARY && !memcmp(pt + 1, "777A9A46", 8) && pt[9] == SENSOR_MOTION_V1);
    CHECK(pt[10] == 255 && pt[10 + 3] == 1 && pt[10 + 7] == 1 && pt[10 + 10] == 1 && pt[22] == 0x01);
    ack_last_tx(&s, now);
    for (uint32_t ms = 240020; ms <= 360020; ms += 120000) {
        CHECK(run(&s, &now, t0 + ms) == 1 && s.pir.active);
        decrypt_last(pt, &n);
        CHECK(pt[0] == APP_MOTION_SUMMARY);
        ack_last_tx(&s, now);
    }
#else
    CHECK(run(&s, &now, t0 + 120020) == 0 && s.pir.active);  // OWS_MOTION_SUMMARY=OFF: silent at +120 s
#endif
    CHECK(run(&s, &now, t0 + 404990) == 0 && s.pir.active);
    CHECK(run(&s, &now, t0 + 405020) == 1 && !s.pir.active);  // clears 300 s after +105 s pulse
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_EVENT && pt[14] == 0);
    ack_last_tx(&s, now);

    // 3. An OWS gateway's B0[9]=0x28 (legacy stock default) must NOT override OWS PIR_CLEAR_MS;
    //    a stock gateway's B0[9] (e.g. 60 s) still overrides it.
    uint8_t ow_b0_pt[16];
    size_t ow_n = app_mark_ours(ow_b0_pt, app_build_time_sync(ow_b0_pt, 0x1000ull), A6_OURS_OTA);
    uint8_t ct[16], f[32];
    aes128_ecb_encrypt(app_key, ow_b0_pt, ct, ow_n);
    size_t flen = mac_build_data(f, 0x42, 0x65FE, 0x0002, 0x0F0F, ct, ow_n, false);
    sensor_rx(&s, f, flen, now);
    CHECK(s.pir.clear_ms == 0u);
    uint8_t b0_pt[16] = {APP_TIME_SYNC, 0, 0, 0, 0, 0, 0, 0x10, 0x00, 60};
    aes128_ecb_encrypt(app_key, b0_pt, ct, 16);
    flen = mac_build_data(f, 0x42, 0x65FE, 0x0002, 0x0F0F, ct, 16, false);
    sensor_rx(&s, f, flen, now);
    CHECK(s.pir.clear_ms == 60000u);
    uint32_t t1 = 1000000;
    now = t1;
    sensor_pir(&s, true, now);
    sensor_tick(&s, now);
    ack_last_tx(&s, now + 5);
    sensor_pir(&s, false, now + 100);
    CHECK(run(&s, &now, t1 + 59990) == 0 && s.pir.active);
    CHECK(run(&s, &now, t1 + 60020) == 1 && !s.pir.active);
    ack_last_tx(&s, now);
}

// Stock leak_v2 (0x03) 0xEA payload layout (verified from leak_v2_77C685AE 0x0B5F0), 0xA1 probe_available,
// gateway HOST_ALARM2 (0x5355) forwarding, and GW_FLAG_DEDUP on 0xEA retries.
static void test_leak_v2(void)
{
    static const sensor_io_t io = {.tx = on_tx, .joined = on_joined};
    sensor_config_t cfg = {SENSOR_LEAK_V2, MAC8("77C685AE"), 0x06, {0}, 0, 0, 0};
    sensor_t s;
    uint8_t pt[48];
    size_t n;
    uint32_t now = 1000;

    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x845B, 0x0002, 0x0005, 0x0123, now);
    s.temp_raw = 0x16;
    s.battery_raw = 0x5E;
    s.low_battery = true;
    n_sent = 0;

    // 1. Main wet + probe wet + probe plugged in -> exact 20-byte 0xEA plaintext (padded to 32 B AES).
    sensor_leak(&s, true, true, true, now);
    sensor_tick(&s, now);
    CHECK(n_sent == 1);
    decrypt_last(pt, &n);
    CHECK(n == 32);
    CHECK(pt[0] == APP_ALARM2 && !memcmp(pt + 1, "77C685AE", 8) && pt[9] == SENSOR_LEAK_V2 && pt[10] == 0x09);
    CHECK(pt[11] == 0x16 && pt[12] == 0x5E && pt[13] == 0x01 && pt[14] == ALARM2_SUBTYPE_LEAK);
    CHECK(pt[15] == 1 && pt[16] == 1 && pt[17] == 1 && pt[18] == 0x01 && pt[19] == 0x24);
    CHECK(s.counter == 0x0124 && s.state_byte == 1);
    uint8_t saved_frame[64];
    size_t saved_len = sent[0].n;
    memcpy(saved_frame, sent[0].b, saved_len);
    ack_last_tx(&s, now + 5);

    // 2. Unplugged probe forces probe_wet = 0 even if passed true, and updates A1 state_byte to 0.
    now += 200;
    s.low_battery = false;
    sensor_leak(&s, false, true, false, now);
    sensor_tick(&s, now);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_ALARM2 && pt[13] == 0x00 && pt[15] == 0 && pt[16] == 0 && pt[17] == 0);
    CHECK(pt[18] == 0x01 && pt[19] == 0x25 && s.state_byte == 0);
    ack_last_tx(&s, now + 5);

    // 3. Heartbeat A1 repeats counter and carries probe_available (0) in byte 14.
    now += 200;
    sensor_status(&s, now);
    sensor_tick(&s, now);
    decrypt_last(pt, &n);
    CHECK(pt[0] == APP_STATUS && pt[9] == SENSOR_LEAK_V2 && pt[14] == 0);
    CHECK(pt[15] == 0x01 && pt[16] == 0x25 && s.counter == 0x0125);
    ack_last_tx(&s, now + 5);

    // 4. Gateway forwards 0xEA as 21-byte HOST_ALARM2 (0x5355) and deduplicates retries under GW_FLAG_DEDUP.
    static const gw_io_t gio = {air_tx, gw_host_out, NULL, (void *)1, NULL};
    gw_init(&gw, 0x845B, 0x0002, 0x00124B0000000001ull, (const uint8_t *)"7700AA55", &gio);
    gw.flags |= GW_FLAG_DEDUP;
    gw.n_sensors = 1;
    memcpy(gw.sensors[0].mac, "77C685AE", 8);
    gw.sensors[0].short_addr = 0x0005;
    n_host = host_seen = 0;
    gw_rx(&gw, saved_frame, saved_len, -62);
    gw_rx(&gw, saved_frame, saved_len, -62);  // duplicate retry: must be suppressed by GW_FLAG_DEDUP
    CHECK(n_host == 1);
    host_pkt_t hp;
    CHECK(host_parse(host_out[0], host_len[0], &hp) && hp.cmd == HOST_ALARM2 && hp.len == 21);
    CHECK(hp.payload[0] == APP_ALARM2 && hp.payload[9] == SENSOR_LEAK_V2 && hp.payload[14] == ALARM2_SUBTYPE_LEAK);
    CHECK(hp.payload[15] == 1 && hp.payload[16] == 1 && hp.payload[17] == 1 && hp.payload[20] == 62);
}

static void test_shtc3_codec(void)
{
    // Sensirion SHTC3 datasheet Section 5.10 CRC-8 test vector: CRC({0xBE, 0xEF}) == 0x92
    static const uint8_t vec[2] = {0xBE, 0xEF};
    CHECK(shtc3_crc8(vec, 2) == 0x92);

    // Room temp: raw_rh = 0x8000 (50%), raw_t = 0x628F ((25231*17500+32768)>>16 - 4500 = 2237 -> 22.37 C)
    uint8_t raw[6] = {0x80, 0x00, 0, 0x62, 0x8F, 0};
    raw[2] = shtc3_crc8(raw, 2);
    raw[5] = shtc3_crc8(raw + 3, 2);
    int16_t cc = 0;
    uint8_t hum = 0;
    CHECK(shtc3_decode_rh_first(raw, &cc, &hum) && cc == 2237 && hum == 50);

    // Sub-zero temperature: raw_t = 0x3333 -> -10.00 C (-1000 centi-degC)
    uint8_t neg[6] = {0xCC, 0xCD, 0, 0x33, 0x33, 0};
    neg[2] = shtc3_crc8(neg, 2);
    neg[5] = shtc3_crc8(neg + 3, 2);
    CHECK(shtc3_decode_rh_first(neg, &cc, &hum) && cc == -1000 && hum == 80);

    // Bad RH CRC or bad T CRC must be rejected.
    raw[2] ^= 1u;
    CHECK(!shtc3_decode_rh_first(raw, &cc, &hum));
    raw[2] ^= 1u;
    raw[5] ^= 0x80u;
    CHECK(!shtc3_decode_rh_first(raw, &cc, &hum));
}

// Failsafe (#159): radio_phase bounds every RX wait with radio_at, and sensor_abort_rx() drops any listening state.
static void test_awaiting_frame_failsafe(void)
{
    sensor_t s;
    sensor_config_t cfg = {SENSOR_LEAK_V2, MAC8("77TEST01"), 0, {0}, 0, 0, 0};
    sensor_io_t io = {0};
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x1234, 0x1111, 0x2222, 1, 1000);

    // Case 1: SENSOR_RADIO_DELAY never keeps RX on.
    s.radio_phase = SENSOR_RADIO_DELAY;
    s.radio_at = 62000;
    CHECK(!sensor_listening(&s));

    // Case 2: SENSOR_RADIO_WAIT_FRAME listens until radio_at, wakes at radio_at, and clears RX on tick.
    s.radio_phase = SENSOR_RADIO_WAIT_FRAME;
    s.step = 0;
    s.radio_at = 2500;
    CHECK(sensor_listening(&s));
    CHECK(sensor_next_event(&s, 2000) == 2500);
    sensor_tick(&s, 2500);
    CHECK(s.radio_phase == SENSOR_RADIO_IDLE);
    CHECK(!sensor_listening(&s));

    // Case 3: sensor_abort_rx() immediately drops any wedged listening state (ACK wait, frame wait, or scan).
    s.radio_phase = SENSOR_RADIO_WAIT_ACK;
    s.radio_at = 999999;
    CHECK(sensor_listening(&s));
    sensor_abort_rx(&s, 3000);
    CHECK(!sensor_listening(&s) && s.radio_phase == SENSOR_RADIO_IDLE);

    s.state = SENSOR_SCANNING;
    CHECK(sensor_listening(&s));
    sensor_abort_rx(&s, 3100);
    CHECK(!sensor_listening(&s) && s.state == SENSOR_IDLE);
}

// Battery reliability: overdue info_pending / debug_pending must not force sensor_next_event() == now (100% CPU spin)
// while sensor_tick() cannot dispatch them (active OTA, ACK wait, pending step, or queued report).
static void test_aux_pending_no_busy_spin(void)
{
    static const sensor_io_t io = {.tx = on_tx};
    sensor_config_t cfg = {SENSOR_CONTACT_V1, MAC8("77SPIN01"), 0, {0}, 0, 0, 0};
    sensor_t s;
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x1234, 0x1111, 0x2222, 1, 1000);

    s.info_pending = true;
    s.info_at = 2000;
    s.debug_pending = true;
    s.debug_at = 2000;

    // 1. Active OTA with next step at 2150: must sleep until 2150, not spin at 2050.
    s.ota.active = true;
    s.radio_phase = SENSOR_RADIO_DELAY;
    s.radio_at = 2150;
    CHECK(sensor_next_event(&s, 2050) == 2150);
    s.ota.active = false;
    s.radio_phase = SENSOR_RADIO_IDLE;

    // 2. Awaiting ACK with retry at 2300: must sleep until 2300, not spin at 2050.
    s.radio_phase = SENSOR_RADIO_WAIT_ACK;
    s.radio_at = 2300;
    CHECK(sensor_next_event(&s, 2050) == 2300);
    s.radio_phase = SENSOR_RADIO_IDLE;

    // 3. Queued report waiting for step at 2180: must sleep until 2180, not spin at 2050.
    s.n_queued = 1;
    s.radio_phase = SENSOR_RADIO_DELAY;
    s.radio_at = 2180;
    CHECK(sensor_next_event(&s, 2050) == 2180);
    s.n_queued = 0;
    s.radio_phase = SENSOR_RADIO_IDLE;

    // 4. Once idle, sensor_next_event() wakes immediately at 2050 and sensor_tick() dispatches debug_pending.
    s.info_pending = false;
    CHECK(sensor_next_event(&s, 2050) == 2050);
    n_sent = 0;
    sensor_tick(&s, 2050);
    CHECK(!s.debug_pending && n_sent == 1);
}

static void test_next_event_overdue_deadline(void)
{
    sensor_t s;
    sensor_config_t cfg = {.type = SENSOR_CONTACT_V1, .fw_version = 0x10};
    memcpy(cfg.mac, "77A1B2C3", 8);
    sensor_io_t io = {.tx = on_tx};
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, 1000);

    // Overdue deadlines (>= 2 ms in the past) must return `now`, never wrap past `now + 0x7FFFFFFF`.
    s.radio_phase = SENSOR_RADIO_DELAY;
    s.radio_at = 2010;
    CHECK(sensor_next_event(&s, 2011) == 2011);
    CHECK(sensor_next_event(&s, 2012) == 2012);
    CHECK(sensor_next_event(&s, 2500) == 2500);
    // Wraparound across 0xFFFFFFFF -> 0
    s.radio_at = 0xFFFFFFFCu;
    CHECK(sensor_next_event(&s, 0x00000004u) == 0x00000004u);
}

static void test_check_in_clears_sl_backoff(void)
{
    sensor_t s;
    sensor_config_t cfg = {.type = SENSOR_CONTACT_V1, .fw_version = 0x10};
    memcpy(cfg.mac, "77A1B2C3", 8);
    sensor_io_t io = {.tx = on_tx};
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, 1000);
    s.gw_ours = true;
    s.gw_features = A6_OURS_SECURE;
    s.sl.have_key = true;
    memset(s.sl.key, 0x5A, sizeof s.sl.key);

    // Simulate a secured sensor stuck in long SL_HELLO backoff with a queued report waiting for ACT_REPORT.
    sensor_status(&s, 1000);
    s.sl.session = false;
    s.sl.fails = 5;
    s.sl.retry_at = 1000u + 14400000u;
    s.radio_phase = SENSOR_RADIO_DELAY;
    s.radio_at = s.sl.retry_at;
    CHECK(sensor_next_event(&s, 2000) == s.sl.retry_at);

    // Short-press check-in must reset backoff and reschedule ACT_REPORT immediately so SL_HELLO transmits now.
    n_sent = 0;
    sensor_check_in(&s, 2000);
    CHECK(s.sl.fails == 0);
    CHECK(s.sl.retry_at == 2000);
    CHECK(sensor_next_event(&s, 2000) == 2000);
    sensor_tick(&s, 2000);
    CHECK(s.sl.hello_sent && n_sent == 1);
}

static void test_sl_backoff_cap_and_event_expedite(void)
{
    sensor_t s;
    sensor_config_t cfg = {.type = SENSOR_LEAK_V2, .fw_version = 0x10};
    memcpy(cfg.mac, "77A1B2C3", 8);
    sensor_io_t io = {.tx = on_tx};
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, 1000);
    s.gw_ours = true;
    s.gw_features = A6_OURS_SECURE;
    s.sl.have_key = true;
    memset(s.sl.key, 0x5A, sizeof s.sl.key);

    // 1. Default 8 h heartbeat must still cap steady-state SL_HELLO backoff at 30 min (1,800,000 ms), not 8 h.
    uint32_t t = 10000u;
    const uint32_t expected_waits[] = {500u, 60000u, 300000u, 900000u, 1800000u, 1800000u};
    for (size_t i = 0; i < sizeof expected_waits / sizeof expected_waits[0]; i++) {
        sensor_sl_failed(&s, t);
        CHECK(s.sl.retry_at == t + expected_waits[i]);
        t = s.sl.retry_at;
    }

    // After about 12 h without an answer: every 2 h (#204), but every 30 min while a leak sensor is wet.
    sensor_t gone = s;
    for (size_t i = 0; i < 40; i++) {
        uint32_t t0 = t;
        sensor_sl_failed(&gone, t);
        t = gone.sl.retry_at;
        CHECK(t - t0 == (i < 22 ? 1800000u : 7200000u));
    }
    gone.leak[0] = 1;
    sensor_sl_failed(&gone, t);
    CHECK(gone.sl.retry_at == t + 1800000u);
    t = s.sl.retry_at;

    // 2. Physical leak/contact edges within <60 s of a failure pull retry_at to t_fail + 60 s (and repeated chatter is
    //    idempotent, never bypassing the 60 s cooldown).
    uint32_t t_fail = t;
    sensor_sl_failed(&s, t_fail);
    CHECK(s.sl.retry_at == t_fail + 1800000u);
    n_sent = 0;
    for (uint32_t chatter = 0; chatter < 10; chatter++) {
        sensor_leak(&s, (chatter & 1u) == 0, false, false, t_fail + 10000u + chatter * 2000u);
    }
    CHECK(s.sl.retry_at == t_fail + 60000u);
    CHECK(sensor_next_event(&s, t_fail + 30000u) == t_fail + 60000u);
    sensor_tick(&s, t_fail + 30000u);
    CHECK(n_sent == 0);
    sensor_tick(&s, t_fail + 60000u);
    CHECK(s.sl.hello_sent && n_sent == 1);

    // 3. Physical leak alarm >=60 s after the last failure wakes backoff immediately (0 ms delay).
    t_fail += 65000u;
    sensor_sl_failed(&s, t_fail);
    CHECK(s.sl.retry_at == t_fail + 1800000u);
    uint32_t t_alarm = t_fail + 120000u;  // 2 min after last failed handshake
    n_sent = 0;
    sensor_leak(&s, true, false, false, t_alarm);
    CHECK(s.sl.retry_at == t_alarm);
    CHECK(sensor_next_event(&s, t_alarm) == t_alarm);
    sensor_tick(&s, t_alarm);
    CHECK(s.sl.hello_sent && n_sent == 1);
}

// A secured sensor keeps its reports while the gateway is gone. A heartbeat waits only once, so the heartbeats of a long
// outage do not push the event out: a leak's state is in no heartbeat (#220).
static void test_queue_keeps_the_event(void)
{
    sensor_t s;
    sensor_config_t cfg = {.type = SENSOR_LEAK_V2, .fw_version = 0x10};
    memcpy(cfg.mac, "77A1B2C3", 8);
    sensor_io_t io = {.tx = on_tx};
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, 1000);
    s.gw_ours = true;
    s.gw_features = A6_OURS_SECURE;
    s.sl.have_key = true;

    uint32_t now = 10000u;
    sensor_leak(&s, true, false, false, now);
    while (now < 24u * 3600000u) {  // nobody answers for a day
        now = sensor_next_event(&s, now);
        sensor_tick(&s, now);
    }
    CHECK(!s.sl.session && s.n_queued == 2);
    CHECK(s.queued[0].msg == APP_ALARM2 && s.queued[0].data[0] == 1);
    CHECK(s.queued[1].msg == APP_STATUS);

    // more events than there is room for: the newest stay, in order
    for (int i = 0; i < 6; i++) {
        sensor_leak(&s, i % 2 == 0, false, false, now);
    }
    sensor_queue_report(&s, APP_STATUS, now);
    CHECK(s.n_queued == SENSOR_QUEUE_LEN && s.queued[SENSOR_QUEUE_LEN - 1].msg == APP_STATUS);
    CHECK(s.queued[SENSOR_QUEUE_LEN - 2].msg == APP_ALARM2 && s.queued[SENSOR_QUEUE_LEN - 2].data[0] == 0);
    CHECK(s.queued[SENSOR_QUEUE_LEN - 3].msg == APP_ALARM2 && s.queued[SENSOR_QUEUE_LEN - 3].data[0] == 1);

    // a heartbeat that is on the air stays until its ACK; the next one waits behind it
    s.sl.session = true;
    s.n_queued = 1;
    s.queued[0].msg = APP_STATUS;
    s.step = ACT_REPORT;
    s.radio_phase = SENSOR_RADIO_WAIT_ACK;
    sensor_queue_report(&s, APP_STATUS, now);
    sensor_queue_report(&s, APP_STATUS, now);
    CHECK(s.n_queued == 2);
}

// A gateway for one sensor: ACKs each frame it sent, always with frame-pending, then sends pt (n bytes; 0: nothing)
static void answer_pending(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    uint8_t ack[3], ct[64], f[80];
    sensor_rx(s, ack, mac_build_ack(ack, s->out[2], true), now);
    if (n) {
        size_t len = mac_build_data(f, 0x33, s->pan, s->short_addr, s->coord, ct, app_encrypt(pt, n, ct), false);
        f[0] |= 0x10;  // frame-pending
        sensor_rx(s, f, len, now);
    }
}

// Runs a sensor for ms with answer_pending(); returns the frames it sent
static size_t run_pending(sensor_t *s, const uint8_t *pt, size_t n, uint32_t *now, uint32_t ms)
{
    size_t before = n_sent;
    for (uint32_t end = *now + ms; *now < end; *now += 10) {
        size_t sent0 = n_sent;
        sensor_tick(s, *now);
        if (n_sent != sent0 && s->radio_phase == SENSOR_RADIO_WAIT_ACK) {
            answer_pending(s, pt, n, *now + 5);
        }
    }
    return n_sent - before;
}

// A gateway that always says it has more: the sensor stops asking after 16 polls, until its next report (#206)
static void test_pending_without_end(void)
{
    uint8_t b0[16];
    size_t b0_len = app_mark_ours(b0, app_build_time_sync(b0, 0x1000ull), 0);
    for (int with_frame = 0; with_frame < 2; with_frame++) {
        sensor_t s;
        sensor_config_t cfg = {.type = SENSOR_CONTACT_V1, .fw_version = 0x10};
        memcpy(cfg.mac, "77A1B2C3", 8);
        sensor_io_t io = {.tx = on_tx};
        sensor_init(&s, &cfg, &io);
        sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, 1000);
        s.gw_ours = true;
        uint32_t now = 10000;
        for (int i = 0; i < 2; i++) {  // the second report may poll as often again
            sensor_event(&s, i == 0, now);
            size_t sent_n = run_pending(&s, b0, with_frame ? b0_len : 0, &now, 60000);
            CHECK(sent_n == (with_frame ? 1u + 16u : 2u));  // no frame after all: not asked again
            CHECK(s.radio_phase == SENSOR_RADIO_IDLE && !sensor_listening(&s) && !s.n_queued);
        }
    }
}

// A gateway that answers each sealed report with a resync: the first gets a new handshake at once, then one a minute
static void test_resync_without_end(void)
{
    sensor_t s;
    sensor_config_t cfg = {.type = SENSOR_CONTACT_V1, .fw_version = 0x10};
    memcpy(cfg.mac, "77A1B2C3", 8);
    sensor_io_t io = {.tx = on_tx};
    sensor_init(&s, &cfg, &io);
    // a long time after the last handshake: more than half the clock's range, where a signed difference is wrong
    uint32_t now = 0x90000000u;
    sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, now);
    s.gw_ours = true;
    s.gw_features = A6_OURS_SECURE;
    s.sl.have_key = s.sl.session = true;
    s.sl.retry_at = 1000;

    uint32_t t0 = now;
    size_t hellos = 0;
    uint32_t first = 0;
    sensor_event(&s, true, now);
    for (uint32_t end = now + 3600000; now < end; now += 10) {
        size_t sent0 = n_sent;
        sensor_tick(&s, now);
        if (n_sent == sent0 || s.radio_phase != SENSOR_RADIO_WAIT_ACK) {
            continue;
        }
        uint8_t pt[SL_SESSION_LEN] = {APP_OURS, SL_RESYNC};
        size_t n = 2;
        if (s.sl.hello_sent) {
            if (s.step == ACT_HELLO) {
                first = hellos++ ? first : now;
            }
            pt[1] = SL_SESSION;
            sl_session_tag(s.sl.key, s.sl.snonce, pt + 2, pt + 2 + SL_NONCE);
            n = SL_SESSION_LEN;
        }
        answer_pending(&s, pt, n, now + 5);
    }
    CHECK(hellos >= 1 && first - t0 < 2000);
    CHECK(hellos <= 62);

    // Forged SL_RESYNC while already waiting for a hello or in outage backoff must never pull retry_at earlier.
    uint32_t t = 100000u;
    uint8_t resync[2] = {APP_OURS, SL_RESYNC};
    s.sl.session = true;
    s.sl.retry_at = 0;
    answer_pending(&s, resync, sizeof resync, t);
    CHECK(!s.sl.session && s.sl.retry_at == t);
    s.sl.session = true;
    answer_pending(&s, resync, sizeof resync, t + 1000u);  // within 60 s cooldown -> deferred to t + 60 s
    CHECK(!s.sl.session && s.sl.retry_at == t + 60000u);
    uint32_t deadline = s.sl.retry_at;
    answer_pending(&s, resync, sizeof resync, t + 2000u);  // must NOT wrap and reset to t + 2 s
    CHECK(!s.sl.session && s.sl.retry_at == deadline);
    s.sl.retry_at = t + 7200000u;  // 2 h outage backoff
    answer_pending(&s, resync, sizeof resync, t + 3000u);
    CHECK(!s.sl.session && s.sl.retry_at == t + 7200000u);
}

static void test_sensor_profile_and_motion_backoff(void)
{
    CHECK(sensor_profile_find(0xFF) == NULL);
    CHECK(sensor_profile(0xFF)->type == SENSOR_CONTACT_V1);

    // Policy check across all 6 supported types.
    const uint8_t fast_types[] = {SENSOR_CONTACT_V1, SENSOR_CONTACT_V2, SENSOR_LEAK_V2};
    for (size_t i = 0; i < sizeof fast_types; i++) {
        const sensor_profile_t *p = sensor_profile_find(fast_types[i]);
        CHECK(p != NULL && p->sl_cooldown_m == 1);
    }
    const uint8_t slow_types[] = {SENSOR_MOTION_V1, SENSOR_MOTION_V2, SENSOR_CLIMATE_V2};
    for (size_t i = 0; i < sizeof slow_types; i++) {
        const sensor_profile_t *p = sensor_profile_find(slow_types[i]);
        CHECK(p != NULL && p->sl_cooldown_m == 0);
    }

    // Motion PIR edges during an offline 30-min backoff must NOT pull retry_at forward.
    sensor_t s;
    sensor_config_t cfg = {.type = SENSOR_MOTION_V1, .fw_version = 0x19};
    memcpy(cfg.mac, "778C2962", 8);
    sensor_io_t io = {.tx = on_tx};
    sensor_init(&s, &cfg, &io);
    sensor_restore(&s, 0x65FE, 0xD425, 0x0001, 1, 1000);
    s.gw_ours = true;
    s.gw_features = A6_OURS_SECURE;
    s.sl.have_key = true;
    memset(s.sl.key, 0x5A, sizeof s.sl.key);
    uint32_t t = 10000u;
    for (int i = 0; i < 6; i++) {
        sensor_sl_failed(&s, t);
        t = s.sl.retry_at;
    }
    uint32_t expected_retry = t;
    CHECK(expected_retry > 10000u + 1800000u);
    n_sent = 0;
    sensor_pir(&s, true, t - 1200000u);  // 10 min after failure, 20 min before retry_at
    CHECK(s.sl.retry_at == expected_retry);
    CHECK(!s.sl.event_expedited);
    sensor_tick(&s, t - 1200000u);
    CHECK(n_sent == 0);
    sensor_tick(&s, expected_retry);
    CHECK(s.sl.hello_sent && n_sent == 1);
}

int main(int argc, char **argv)
{
    char line[512], hex[400];
    FILE *f;
    if (argc != 2) {
        fprintf(stderr, "usage: %s frames.txt\n", argv[0]);
        return 2;
    }
    f = fopen(argv[1], "r");
    if (!f) {
        perror(argv[1]);
        return 2;
    }
    while (fgets(line, sizeof line, f)) {
        vector_t *v = &vectors[n_vectors];
        if (line[0] == '#' || sscanf(line, "%31s %399s", v->name, hex) != 2) {
            continue;
        }
        v->n = unhex(hex, v->b);
        n_vectors++;
    }
    fclose(f);

    test_captured_join();
    test_heartbeat_and_climate();
    test_state_until_taken(SENSOR_CONTACT_V2);
    test_state_until_taken(SENSOR_MOTION_V2);
    test_state_until_taken(SENSOR_LEAK_V2);
    test_state_until_taken(SENSOR_CLIMATE_V2);
    test_newer_state_wins();
    test_truncated_payloads();
    test_handshake_and_queue_edge_cases();
    test_motion_v1_pir();
    test_leak_v2();
    test_shtc3_codec();
    test_awaiting_frame_failsafe();
    test_aux_pending_no_busy_spin();
    test_next_event_overdue_deadline();
    test_check_in_clears_sl_backoff();
    test_sl_backoff_cap_and_event_expedite();
    test_queue_keeps_the_event();
    test_pending_without_end();
    test_resync_without_end();
    test_sensor_profile_and_motion_backoff();
    const uint8_t types[] = {SENSOR_CONTACT_V1, SENSOR_MOTION_V1,  SENSOR_LEAK_V2,
                             SENSOR_CLIMATE_V2, SENSOR_CONTACT_V2, SENSOR_MOTION_V2};
    for (size_t i = 0; i < sizeof types; i++) {
        int before = failures;
        test_join_our_gateway(types[i]);
        if (failures != before) {
            fprintf(stderr, "  (sensor type 0x%02x)\n", types[i]);
        }
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
