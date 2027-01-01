// The apps themselves (apps/), unchanged, on the host board (boards/host/): a gateway, a sensor and a sniffer
// sharing one simulated air, the test playing wyzesense2mqtt on the gateway's console and typing the sensor's
// console commands.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "build_info.h"
#include "boot_slot.h"
#include "ccfg_check.h"
#include "chip.h"
#include "gateway.h"
#include "gateway_app.h"
#include "host_board.h"
#include "host_proto.h"
#include "mac154.h"
#include "ota.h"
#include "sensor_app.h"
#include "slot_hash.h"
#include "sniffer_app.h"
#include "seclink.h"
#include "wyze_app.h"
#include "../common/sensor/sensor_internal.h"

static int failures, checks;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        checks++;                                                                    \
        if (!(cond)) {                                                               \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                            \
    } while (0)

static gateway_app_t gw_app;
static sensor_app_t sensor_app;
static sniffer_app_t sniffer_app;
static host_dev_t *gw, *sn, *sniff;

// --- the host side of the gateway: what wyzesense2mqtt does ---

typedef struct {
    uint16_t cmd;
    uint8_t p[HOST_MAX_PACKET];
    size_t n;
    uint64_t at_us;
} pkt_t;

static pkt_t got[4096];
static size_t n_got;
static host_rx_t host_rx;
static const uint64_t unix_ms0 = 1792800000000ull;

static void host_write(uint16_t cmd, const void *payload, size_t n)
{
    uint8_t b[HOST_MAX_PACKET];
    host_console_send(gw, b, host_build(b, cmd, payload, n, false));
}

// The host's side of an OTA update (common/ota.h): the slot image it serves, an offer made when a candidate shows
static struct {
    const uint8_t *img[2];  // the slot-A and slot-B builds of the update
    size_t len[2];
    int corrupt_at;          // >= 0: serve this byte flipped
    int corrupt_reloc_page;  // >= 1: flip bit 0 of this page's 128 B relocation bitmap
    const uint8_t *delta_stream;
    size_t delta_len;
    uint16_t delta_last_crc14;
    unsigned needs;        // 0x53F1 0x11 packets seen in total
    unsigned reloc_needs;  // 0x53F1 0x11 packets seen at OTA_RELOC_BASE
    unsigned delta_needs;  // 0x53F1 0x11 packets seen at OTA_DELTA_BASE
} host_ota;

static const slot_header_t *header_of(const uint8_t *img)
{
    return (const slot_header_t *)(const void *)img;
}

// 0x53F4: MAC, board ID, version, size and CRC of the slot-A build, of the slot-B build
static void ota_offer_payload(uint8_t out[8 + OTA_OFFER_LEN], const uint8_t mac[8])
{
    memcpy(out, mac, 8);
    ota_put_be32(out + 8, header_of(host_ota.img[0])->board_id);
    ota_put_be32(out + 12, header_of(host_ota.img[0])->version);
    for (int s = 0; s < 2; s++) {
        ota_put_be32(out + 16 + 8 * s, header_of(host_ota.img[s])->size);
        ota_put_be32(out + 20 + 8 * s, header_of(host_ota.img[s])->crc);
    }
}

static void host_write(uint16_t cmd, const void *payload, size_t n);

// OWS_SUB_OTA_NEED (0x53F1 0x11): the bytes asked for, of the build asked for, in 0x53F0 0x12 pieces of OTA_HOST_CHUNK
static void serve_need(const host_pkt_t *p)
{
    const uint8_t *q = p->payload + 1;
    uint8_t slot = q[8], len = q[13], d[5 + OTA_HOST_CHUNK];
    uint32_t off = ota_be32(q + 9);
    host_ota.needs++;
    if (ota_is_delta_offset(off)) {
        host_ota.delta_needs++;
        host_ota.delta_last_crc14 = (uint16_t)((off >> 16) & OTA_DELTA_CRC_MASK);
        uint32_t stream_off = off & 0xFFFFu;
        if (slot > 1 || stream_off + len > OTA_DELTA_MAX_LEN) {
            return;
        }
        d[0] = OWS_SUB_OTA_DATA;
        for (uint32_t done = 0; done < len;) {
            uint32_t n = len - done < OTA_HOST_CHUNK ? len - done : OTA_HOST_CHUNK;
            ota_put_be32(d + 1, (off & 0xFFFF0000u) | (stream_off + done));
            for (uint32_t i = 0; i < n; i++) {
                size_t idx = (size_t)stream_off + done + i;
                d[5 + i] = (host_ota.delta_stream && idx < host_ota.delta_len) ? host_ota.delta_stream[idx]
                                                                               : (uint8_t)OTA_DELTA_MODE_END;
            }
            host_write(HOST_OWS_CMD, d, 5 + n);
            done += n;
        }
        return;
    }
    if (off >= OTA_RELOC_BASE) {
        host_ota.reloc_needs++;
        if (slot > 1 || !host_ota.img[0] || !host_ota.img[1]) {
            return;
        }
        uint32_t rel = off - OTA_RELOC_BASE;
        uint32_t page = rel / OTA_RELOC_BMAP_LEN;
        uint32_t k = rel % OTA_RELOC_BMAP_LEN;
        uint32_t page_off = page * OTA_PAGE_BYTES;
        if (page < 1 || page_off >= host_ota.len[0] || page_off >= host_ota.len[1] || k + len > OTA_RELOC_BMAP_LEN) {
            return;
        }
        uint8_t bmap[OTA_RELOC_BMAP_LEN];
        memset(bmap, 0, sizeof bmap);
        uint32_t lim_a =
            host_ota.len[0] - page_off < OTA_PAGE_BYTES ? (uint32_t)(host_ota.len[0] - page_off) : OTA_PAGE_BYTES;
        uint32_t lim_b =
            host_ota.len[1] - page_off < OTA_PAGE_BYTES ? (uint32_t)(host_ota.len[1] - page_off) : OTA_PAGE_BYTES;
        uint32_t words = (lim_a < lim_b ? lim_a : lim_b) / 4u;
        uint32_t delta = SLOT_B_BASE - SLOT_A_BASE;
        for (uint32_t w = 0; w < words; w++) {
            uint32_t wa, wb;
            memcpy(&wa, host_ota.img[0] + page_off + w * 4u, 4);
            memcpy(&wb, host_ota.img[1] + page_off + w * 4u, 4);
            if (wb == wa + delta) {
                bmap[w >> 3] |= (uint8_t)(1u << (w & 7u));
            }
        }
        if (host_ota.corrupt_reloc_page == (int)page) {
            bmap[0] ^= 0x01u;
        }
        d[0] = OWS_SUB_OTA_DATA;
        for (uint32_t done = 0; done < len;) {
            uint32_t n = len - done < OTA_HOST_CHUNK ? len - done : OTA_HOST_CHUNK;
            ota_put_be32(d + 1, off + done);
            memcpy(d + 5, bmap + k + done, n);
            host_write(HOST_OWS_CMD, d, 5 + n);
            done += n;
        }
        return;
    }
    if (slot > 1 || !host_ota.img[slot] || off + len > host_ota.len[slot]) {
        return;
    }
    const uint8_t *img = host_ota.img[slot];
    d[0] = OWS_SUB_OTA_DATA;
    for (uint32_t done = 0; done < len;) {
        uint32_t n = len - done < OTA_HOST_CHUNK ? len - done : OTA_HOST_CHUNK;
        ota_put_be32(d + 1, off + done);
        memcpy(d + 5, img + off + done, n);
        if (host_ota.corrupt_at >= (int)(off + done) && host_ota.corrupt_at < (int)(off + done + n)) {
            d[5 + host_ota.corrupt_at - (off + done)] ^= 0x10;
        }
        host_write(HOST_OWS_CMD, d, 5 + n);
        done += n;
    }
}

// Reads the gateway's console: ACKs what needs it, answers time requests and OTA needs, keeps the rest
static void pump_host(void)
{
    uint8_t b[4096], a[16];
    size_t n;
    host_pkt_t p;
    while ((n = host_console_take(gw, b, sizeof b))) {
        for (size_t i = 0; i < n; i++) {
            if (!host_rx_feed(&host_rx, b[i], &p)) {
                continue;
            }
            if (p.cmd >> 8 == HOST_ASYNC && p.cmd != HOST_ACK) {
                host_console_send(gw, a, host_build_ack(a, p.cmd, false));
            }
            if (p.cmd == HOST_TIME_SYNC_REQ) {
                uint64_t t = unix_ms0 + host_now_us() / 1000;
                uint8_t ts[8];
                for (int k = 0; k < 8; k++) {
                    ts[k] = (uint8_t)(t >> (56 - 8 * k));
                }
                host_write(HOST_TIME_SYNC, ts, 8);
            }
            if (p.cmd == HOST_OWS_RSP && p.len == 15 && p.payload[0] == OWS_SUB_OTA_NEED) {
                serve_need(&p);
            }
            if (n_got < sizeof got / sizeof got[0]) {
                pkt_t *g = &got[n_got++];
                g->cmd = p.cmd;
                g->n = p.len;
                memcpy(g->p, p.payload, p.len);
                g->at_us = host_now_us();
            }
        }
    }
}

typedef struct {
    uint16_t cmd;
    uint8_t sub;  // non-zero: also require got[i].p[0] == sub
    size_t from;
    const pkt_t *found;
} want_t;

static bool host_has(void *arg)
{
    want_t *w = arg;
    pump_host();
    for (size_t i = w->from; i < n_got; i++) {
        if (got[i].cmd == w->cmd && (!w->sub || (got[i].n >= 1 && got[i].p[0] == w->sub))) {
            return (w->found = &got[i]) != NULL;
        }
    }
    return false;
}

// Waits up to ms for a packet cmd from the gateway (one arriving from now on)
static const pkt_t *wait_host(uint16_t cmd, uint32_t ms)
{
    want_t w = {cmd, 0, n_got, NULL};
    pump_host();
    w.from = n_got;
    return host_run_until(host_has, &w, ms) ? w.found : NULL;
}

static const pkt_t *wait_ows(uint8_t sub, uint32_t ms)
{
    want_t w = {HOST_OWS_RSP, sub, n_got, NULL};
    pump_host();
    w.from = n_got;
    return host_run_until(host_has, &w, ms) ? w.found : NULL;
}

static const pkt_t *call(uint16_t cmd, const void *payload, size_t n)
{
    want_t w = {cmd == HOST_GET_SENSOR_LIST ? HOST_SENSOR_LIST_ITEM : (uint16_t)(cmd + 1), 0, 0, NULL};
    pump_host();
    w.from = n_got;
    host_write(cmd, payload, n);
    return host_run_until(host_has, &w, 2000) ? w.found : NULL;
}

static const pkt_t *ows_call(uint8_t sub, const void *payload, size_t n)
{
    uint8_t buf[OWS_MAX_PAYLOAD];
    want_t w = {HOST_OWS_RSP, sub, 0, NULL};
    buf[0] = sub;
    if (n) {
        memcpy(buf + 1, payload, n);
    }
    pump_host();
    w.from = n_got;
    host_write(HOST_OWS_CMD, buf, 1 + n);
    return host_run_until(host_has, &w, 2000) ? w.found : NULL;
}

static void handshake(void)
{
    const pkt_t *r;
    r = call(HOST_INQUIRY, NULL, 0);
    CHECK(r && r->n == 1 && r->p[0] == 1);
    r = call(HOST_GET_ENR, "0000000000000000", 16);
    CHECK(r && r->n == 16);
    r = call(HOST_GET_MAC, NULL, 0);
    CHECK(r && r->n == 8 && !memcmp(r->p, "77", 2));
    r = call(HOST_GET_VERSION, NULL, 0);
    CHECK(r && r->n == 26 && !memcmp(r->p, "0.0.0.47 V1.8 Gateway GW3U", 26));
    r = call(HOST_FINISH_AUTH, "\xff", 1);
    CHECK(r && r->n == 0);
    CHECK(wait_host(HOST_TIME_SYNC_REQ, 1000) != NULL);  // the dongle asks for the time right away
    r = ows_call(OWS_SUB_FLAGS, NULL, 0);                // our feature flags (R3): announce + diag on by default
    CHECK(r && r->n == 9 && r->p[0] == OWS_SUB_FLAGS && !memcmp(r->p + 1, "\0\0\0\x28", 4) &&
          r->p[8] == GW_FLAGS_SUPPORTED);
}

static int sensor_count(void)
{
    const pkt_t *r = call(HOST_GET_SENSOR_COUNT, NULL, 0);
    return r && r->n == 1 ? r->p[0] : -1;
}

// --- the sensor's console ---

static char sn_text[1 << 16];
static size_t sn_len;

static void pump_sensor(void)
{
    sn_len += host_console_take(sn, (uint8_t *)sn_text + sn_len, sizeof sn_text - 1 - sn_len);
    sn_text[sn_len] = 0;
}

typedef struct {
    const char *text;
    size_t from;
} line_t;

static bool sensor_said(void *arg)
{
    line_t *l = arg;
    pump_sensor();
    pump_host();
    return strstr(sn_text + l->from, l->text) != NULL;
}

static bool say(const char *cmd, const char *expect, uint32_t ms)
{
    line_t l = {expect, 0};
    pump_sensor();
    l.from = sn_len;
    host_console_send(sn, cmd, strlen(cmd));
    host_console_send(sn, "\n", 1);
    return host_run_until(sensor_said, &l, ms);
}

// Lets time pass with both consoles read all along, as a host and a terminal would
static bool keep_reading(void *arg)
{
    (void)arg;
    pump_host();
    pump_sensor();
    return false;
}

static void run(uint32_t ms)
{
    host_run_until(keep_reading, NULL, ms);
}

static void trace(void)
{
    if (!getenv("OWS_TRACE")) {
        return;
    }
    fprintf(stderr, "--- sensor console:\n%s\n--- air:\n", sn_text);
    for (size_t i = 0; i < host_n_air && i < HOST_AIR_LOG; i++) {
        fprintf(stderr, "%10.3f-%10.3f %d ", host_air[i].start_us / 1e3, host_air[i].end_us / 1e3, host_air[i].from);
        for (int k = 0; k < host_air[i].len; k++) {
            fprintf(stderr, "%02x", host_air[i].frame[k]);
        }
        fprintf(stderr, "\n");
    }
    for (size_t i = 0; i < n_got; i++) {
        fprintf(stderr, "host %10.3f %04x ", got[i].at_us / 1e3, got[i].cmd);
        for (size_t k = 0; k < got[i].n; k++) {
            fprintf(stderr, "%02x", got[i].p[k]);
        }
        fprintf(stderr, "\n");
    }
}

// --- tests ---

static void boot_world(void)
{
    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sniff = host_add("sniffer", &sniffer_app, HOST_APP(sniffer));
    host_boot(gw);
    host_boot(sn);
    host_boot(sniff);
    host_run(100);
    CHECK(gw->led[0] && !gw->led[1] && sn->led[0] && !sn->led[1]);
}

// The next alarm (0x5319) of type from the sensor, within ms
static const pkt_t *alarm_from(const uint8_t mac[8], uint8_t type, uint32_t ms)
{
    uint64_t until = host_now_us() + ms * 1000ull;
    while (host_now_us() < until) {
        const pkt_t *a = wait_host(HOST_ALARM, (uint32_t)((until - host_now_us()) / 1000) + 1);
        if (!a) {
            return NULL;
        }
        if (a->n > 22 && a->p[8] == type && !memcmp(a->p + 9, mac, 8)) {
            return a;
        }
    }
    return NULL;
}

// The next alarm2 (0x5355, e.g. leak 0xEA) from the sensor, within ms
static const pkt_t *alarm2_from(const uint8_t mac[8], uint32_t ms)
{
    uint64_t until = host_now_us() + ms * 1000ull;
    while (host_now_us() < until) {
        const pkt_t *a = wait_host(HOST_ALARM2, (uint32_t)((until - host_now_us()) / 1000) + 1);
        if (!a) {
            return NULL;
        }
        if (a->n >= 21 && a->p[0] == APP_ALARM2 && !memcmp(a->p + 1, mac, 8)) {
            return a;
        }
    }
    return NULL;
}

// Pairing, as wyzesense2mqtt does it; the sensor starts joining by its console ("join") or its button held 3.04 s
static void pair_as(bool by_button, uint8_t type)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    uint8_t token[24];
    const pkt_t *r;

    pump_sensor();
    size_t console_from = sn_len;  // "joined" from this pairing, not an earlier one
    r = call(HOST_SET_SCAN, "\x01", 1);
    CHECK(r && r->n == 0);
    if (by_button) {
        line_t l = {"button long", sn_len};
        host_input(sn, INPUT_BUTTON, true);
        CHECK(host_run_until(sensor_said, &l, 3300));  // pairing starts at 3.04 s, the button still down
        host_input(sn, INPUT_BUTTON, false);
    } else {
        CHECK(say("join", "ok", 100));
    }
    r = wait_host(HOST_SCAN_RESULT, 10000);
    CHECK(r && r->n == 11 && r->p[0] == APP_JOIN_ANNOUNCE && !memcmp(r->p + 1, mac, 8) && r->p[9] == type);
    memcpy(token, mac, 8);
    for (int i = 0; i < 16; i++) {
        token[8 + i] = (uint8_t)(0x40 + i);
    }
    r = call(HOST_GET_R1, token, sizeof token);
    CHECK(r && r->n == 27 && r->p[0] == APP_JOIN_RESPONSE && !memcmp(r->p + 9, token + 8, 16));
    r = call(HOST_SET_SCAN, "\x00", 1);
    CHECK(r && r->n == 0);
    uint8_t verify[10];
    memcpy(verify, mac, 8);
    verify[8] = 0xff, verify[9] = 0x04;
    r = call(HOST_VERIFY_SENSOR, verify, sizeof verify);
    CHECK(r && r->n == 0);
    line_t joined = {"joined ", console_from};
    CHECK(host_run_until(sensor_said, &joined, 10000));
    CHECK(sensor_count() == 1);
}

static void pair(bool by_button)
{
    pair_as(by_button, SENSOR_CONTACT_V2);
}

static void test_pairing_and_events(void)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    const pkt_t *r;

    boot_world();
    handshake();
    CHECK(sensor_count() == 0);
    pair(false);
    // its first reports, as a stock v2 contact sends them: its state (A2), then A1
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 14] == 0);
    CHECK(alarm_from(mac, APP_STATUS, 5000) != NULL);
    run(10000);

    // an event reaches the host, once
    size_t from = n_got;
    CHECK(say("event 1", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 14] == 1);
    run(5000);
    int alarms = 0;
    for (size_t i = from; i < n_got; i++) {
        alarms += got[i].cmd == HOST_ALARM && got[i].p[8] == APP_EVENT;
    }
    CHECK(alarms == 1);
    // the alarm carries the host's clock (from the time sync after the handshake)
    uint64_t t = 0;
    for (int k = 0; k < 8; k++) {
        t = t << 8 | r->p[k];
    }
    CHECK(t >= unix_ms0 && t <= unix_ms0 + host_now_us() / 1000);

    // between events the sensor's receiver is off
    uint64_t on0 = host_rx_on_us(sn);
    run(600000);
    CHECK(host_rx_on_us(sn) == on0);

    // the sniffer heard every frame (none collided)
    trace();
    uint8_t b[1 << 16];
    size_t n = host_console_take(sniff, b, sizeof b - 1), lines = 0;
    b[n] = 0;
    for (char *p = (char *)b; (p = strstr(p, "\nRX -")); p += 5) {
        lines++;  // not the "RX on" banner
    }
    if (lines != host_n_air) {
        fprintf(stderr, "sniffer: %zu lines, %zu frames on the air\n", lines, host_n_air);
    }
    CHECK(lines == host_n_air && host_n_air > 6);
}

static void test_reset_keeps_the_pairing(void)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    uint16_t short_addr = sensor_app.sensor.short_addr;

    // an event writes no flash: the counter is RAM only (#38); the join is written when it joins
    uint8_t page[HOST_PAGE_SIZE];
    memcpy(page, sn->page, sizeof page);
    CHECK(say("event 1", "ok", 100));
    CHECK(alarm_from(mac, APP_EVENT, 5000) != NULL);
    CHECK(!memcmp(page, sn->page, sizeof page));

    host_boot(gw);  // both lose their RAM, not their NV page
    host_boot(sn);
    host_rx_init(&host_rx);
    run(100);
    handshake();
    CHECK(sensor_count() == 1);
    const pkt_t *r = call(HOST_GET_SENSOR_LIST, "\x01", 1);
    CHECK(r && r->n >= 8 && !memcmp(r->p, mac, 8));
    CHECK(sensor_app.sensor.state == SENSOR_JOINED && sensor_app.sensor.short_addr == short_addr);
    CHECK(say("event 0", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 14] == 0);
    CHECK(r && r->p[8 + 15] == 0 && r->p[8 + 16] == 1);  // the counter started over: the first event is 1
}

static void test_heartbeat(void)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    run(15000);  // past the reports of the start before
    uint64_t on0 = host_rx_on_us(sn), t0 = host_now_us();
    // a v2 contact sensor's heartbeat (A1) comes every 120 min
    const pkt_t *r = alarm_from(mac, APP_STATUS, 121 * 60000);
    CHECK(r && r->at_us - t0 > 110 * 60000000ull);
    run(1000);
    // its receiver was on only around its own frames: well under 0.1 % of the time
    CHECK((host_rx_on_us(sn) - on0) * 1000 < host_now_us() - t0);
    CHECK(gw->nv_bad_writes == 0 && sn->nv_bad_writes == 0);
}

// Alarms (0x5319) of type from mac since got index from
static int alarms_since(size_t from, const uint8_t mac[8], uint8_t type)
{
    int k = 0;
    for (size_t i = from; i < n_got; i++) {
        k += got[i].cmd == HOST_ALARM && got[i].n > 22 && got[i].p[8] == type && !memcmp(got[i].p + 9, mac, 8);
    }
    return k;
}

static int event_alarms(size_t from, int state)
{
    int n = 0;
    pump_host();
    for (size_t i = from; i < n_got; i++) {
        n += got[i].cmd == HOST_ALARM && got[i].n > 22 && got[i].p[8] == APP_EVENT && got[i].p[8 + 14] == state;
    }
    return n;
}

// The board's inputs, debounced: the button pairs, the switch reports once per settled change, glitches nothing
static void test_inputs(void)
{
    boot_world();
    handshake();
    pair(true);
    run(15000);  // past the first reports
    CHECK(!sensor_listening(&sensor_app.sensor));

    // a reed switch that bounces for 20 ms as it opens: one report, open
    size_t from = n_got;
    for (int i = 0; i < 5; i++) {
        host_input(sn, INPUT_EVENT, i % 2 == 0);
        run(4);
    }
    host_input(sn, INPUT_EVENT, true);
    run(5000);
    CHECK(event_alarms(from, 1) == 1 && event_alarms(from, 0) == 0);
    CHECK(strstr(sn_text, "input event 1") != NULL);

    // closing again: one report, closed
    from = n_got;
    host_input(sn, INPUT_EVENT, false);
    run(5000);
    CHECK(event_alarms(from, 0) == 1 && event_alarms(from, 1) == 0);

    // a 10 ms glitch: nothing, and the sensor slept through it with its receiver off
    from = n_got;
    uint64_t on0 = host_rx_on_us(sn);
    unsigned tx0 = sn->tx_frames;
    host_input(sn, INPUT_EVENT, true);
    run(10);
    host_input(sn, INPUT_EVENT, false);
    run(5000);
    CHECK(event_alarms(from, 0) + event_alarms(from, 1) == 0);
    CHECK(sn->tx_frames == tx0 && host_rx_on_us(sn) == on0);
}

// The door opened while the sensor had no power, or was in a reset: the host hears it after the start (#200)
static void test_change_while_off(void)
{
    boot_world();
    handshake();
    pair(true);
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    run(15000);
    size_t from = n_got;
    host_input(sn, INPUT_EVENT, true);
    host_boot(sn);
    run(15000);
    CHECK(event_alarms(from, 1) == 1 && event_alarms(from, 0) == 0);
    CHECK(alarms_since(from, mac, APP_STATUS) == 1 && sensor_app.sensor.unsynced == 0);

    // the gateway hears nothing at the start: the state goes when it does
    host_input(sn, INPUT_EVENT, false);
    gw->miss_frames = 1000;
    host_boot(sn);
    run(15000);
    CHECK(sensor_app.sensor.unsynced == 2);  // 1: the start; 2: one report given up
    gw->miss_frames = 0;
    from = n_got;
    run(6u * 60000);
    CHECK(event_alarms(from, 0) == 1 && event_alarms(from, 1) == 0 && sensor_app.sensor.unsynced == 0);

    // a brownout: silent for 5 min (the cell recovers), then the state
    host_input(sn, INPUT_EVENT, true);
    sn->battery = true;
    sn->battery_mv = 2400;
    sn->reset_source = CHIP_RESET_VDDS;
    host_boot(sn);
    from = n_got;
    unsigned tx0 = sn->tx_frames;
    run(4u * 60000);
    CHECK(sn->tx_frames == tx0);
    run(2u * 60000);
    CHECK(event_alarms(from, 1) == 1 && sensor_app.sensor.unsynced == 0);

    // a sensor that never joined says nothing
    boot_world();
    tx0 = sn->tx_frames;
    run(10000);
    CHECK(sn->tx_frames == tx0 && !sensor_app.sensor.unsynced);
}

// The sensor misses the gateway's ACK and sends its report again: the host gets it twice, as from a stock dongle,
// unless the host turned on GW_FLAG_DEDUP
static void test_retried_report(void)
{
    static const uint8_t dedup[4] = {0, 0, 0, GW_FLAG_DEDUP};
    boot_world();
    handshake();
    pair(false);
    run(15000);
    for (int on = 0; on < 2; on++) {
        if (on) {
            const pkt_t *r = ows_call(OWS_SUB_FLAGS, dedup, 4);
            CHECK(r && r->n == 9 && r->p[4] == GW_FLAG_DEDUP);
        }
        size_t from = n_got;
        unsigned tx0 = sn->tx_frames;
        sn->miss_frames = 1;  // the ACK of its report
        CHECK(say(on ? "event 0" : "event 1", "ok", 100));
        run(5000);
        CHECK(sn->tx_frames - tx0 >= 2);  // it did send the report again
        CHECK(event_alarms(from, !on) == (on ? 1 : 2));
    }
}

// --- CCFG restore (HOST_OWS_CCFG) ---

static void test_ccfg_is_safe(void)
{
    uint8_t c[CCFG_SIZE];
    const char *why;
    CHECK(ccfg_is_safe(host_safe_ccfg, &why) && why == NULL);
    // each thing that would lock a chip out
    static const struct {
        unsigned off;
        uint8_t v;
    } bad[] = {
        {0x33, 0x00},  // BL_CONFIG: ROM bootloader off
        {0x30, 0x00},  // BL_CONFIG: backdoor off
        {0x31, 0x40},  // BL_CONFIG: backdoor pin 64
        {0x3E, 0x00},  // TAP_DAP_0: CPU debug port off
        {0x35, 0xFE},  // ERASE_CONF: chip erase disabled
        {0x34, 0xFE},  // ERASE_CONF: bank erase disabled
        {0x44, 0x01},  // IMAGE_VALID: not 0
        {0x48, 0x7F},  // CCFG_PROT_31_0: sector 7 write-protected
        {0x57, 0xFE},  // CCFG_PROT_127_96
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(c, host_safe_ccfg, CCFG_SIZE);
        c[bad[i].off] = bad[i].v;
        CHECK(!ccfg_is_safe(c, &why) && why != NULL);
    }
    // a restore keeps the device's identity (a sensor's MAC in IEEE_MAC_1 + IEEE_BLE_0)
    uint8_t cur[CCFG_SIZE], out[CCFG_SIZE];
    memcpy(cur, host_safe_ccfg, CCFG_SIZE);
    memcpy(cur + 0x24, "777A9A46", 8);
    cur[0x30] = 0x00;
    ccfg_merge(host_safe_ccfg, cur, out);
    CHECK(!memcmp(out + 0x24, "777A9A46", 8) && out[0x30] == 0xC5 && ccfg_is_safe(out, NULL));
}

// OWS_SUB_CCFG on the gateway: step, magic, address and nonce, payload as gateway.h; returns the 0x53F1 0x03 reply
static const pkt_t *ccfg_call(uint8_t step, const char *magic, uint64_t ieee, const uint8_t *nonce)
{
    uint8_t p[29];
    memcpy(p, magic, 16);
    p[16] = step;
    for (int i = 0; i < 8; i++) {
        p[17 + i] = (uint8_t)(ieee >> (56 - 8 * i));
    }
    if (nonce) {
        memcpy(p + 25, nonce, 4);
    }
    return ows_call(OWS_SUB_CCFG, p, nonce ? 29 : 25);
}

static void test_ccfg_restore(void)
{
    const pkt_t *r;
    uint8_t nonce[4], bad_nonce[4];
    host_reset();
    host_rx_init(&host_rx);
    n_got = 0;
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    for (int i = 0; i < HOST_CCFG_OFF; i++) {
        gw->ccfg_page[i] = (uint8_t)(i * 7);  // stock code before the CCFG
    }
    host_boot(gw);
    run(100);
    uint64_t me = gw->ieee;
    uint8_t *cur = gw->ccfg_page + HOST_CCFG_OFF;

    r = ccfg_call(1, GW_CCFG_MAGIC, me, NULL);  // right already: not armed
    CHECK(r && r->n == 3 && r->p[1] == 1 && r->p[2] == GW_CCFG_ALREADY_RIGHT);
    // the chip's CCFG goes wrong (backdoor off); its MAC field holds a sensor's MAC
    cur[0x30] = 0x00;
    memcpy(cur + 0x24, "777A9A46", 8);
    r = ccfg_call(1, "OWS-CCFG-RESTORX", me, NULL);  // wrong magic
    CHECK(r && r->p[2] == GW_CCFG_REFUSED);
    r = ccfg_call(1, GW_CCFG_MAGIC, me ^ 1, NULL);  // another chip's address
    CHECK(r && r->p[2] == GW_CCFG_REFUSED);
    r = ccfg_call(2, GW_CCFG_MAGIC, me, (const uint8_t *)"\0\0\0\0");  // confirm before any arm
    CHECK(r && r->p[2] == GW_CCFG_REFUSED && gw->ccfg_rewrites == 0);
    r = ccfg_call(1, GW_CCFG_MAGIC, me, NULL);  // arm
    CHECK(r && r->n == 7 && r->p[1] == 1 && r->p[2] == GW_CCFG_OK);
    memcpy(nonce, r->p + 3, 4);
    memcpy(bad_nonce, nonce, 4);
    bad_nonce[3] ^= 1;
    r = ccfg_call(2, GW_CCFG_MAGIC, me, bad_nonce);  // wrong nonce: refused, and disarmed
    CHECK(r && r->p[2] == GW_CCFG_REFUSED);
    r = ccfg_call(2, GW_CCFG_MAGIC, me, nonce);
    CHECK(r && r->p[2] == GW_CCFG_REFUSED && gw->ccfg_rewrites == 0);
    r = ccfg_call(1, GW_CCFG_MAGIC, me, NULL);  // arm, then too late
    memcpy(nonce, r->p + 3, 4);
    run(GW_CCFG_ARM_MS + 100);
    r = ccfg_call(2, GW_CCFG_MAGIC, me, nonce);
    CHECK(r && r->p[2] == GW_CCFG_REFUSED && gw->ccfg_rewrites == 0);
    r = ccfg_call(1, GW_CCFG_MAGIC, me, NULL);  // arm, confirm: rewritten
    memcpy(nonce, r->p + 3, 4);
    r = ccfg_call(2, GW_CCFG_MAGIC, me, nonce);
    CHECK(r && r->n == 3 && r->p[1] == 2 && r->p[2] == GW_CCFG_OK && gw->ccfg_rewrites == 1);
    CHECK(cur[0x30] == 0xC5 && ccfg_is_safe(cur, NULL));
    CHECK(!memcmp(cur + 0x24, "777A9A46", 8));  // the device's identity kept
    int page_kept = 1;
    for (int i = 0; i < HOST_CCFG_OFF; i++) {
        page_kept &= gw->ccfg_page[i] == (uint8_t)(i * 7);
    }
    CHECK(page_kept);
    r = ccfg_call(2, GW_CCFG_MAGIC, me, nonce);  // the nonce is good for one confirm
    CHECK(r && r->p[2] == GW_CCFG_REFUSED && gw->ccfg_rewrites == 1);
    // a firmware whose own CCFG would lock the chip out never writes it
    cur[0x30] = 0x00;
    gw->ccfg_builtin[0x3E] = 0x00;  // its debug port off
    r = ccfg_call(1, GW_CCFG_MAGIC, me, NULL);
    CHECK(r && r->p[2] == GW_CCFG_NOT_SAFE && gw->ccfg_rewrites == 1);
    gw->ccfg_builtin[0x3E] = 0xC5;
    gw->ccfg_fail = true;  // a write that does not verify
    r = ccfg_call(1, GW_CCFG_MAGIC, me, NULL);
    memcpy(nonce, r->p + 3, 4);
    r = ccfg_call(2, GW_CCFG_MAGIC, me, nonce);
    CHECK(r && r->p[2] == GW_CCFG_FAILED);
}

// The same sensor leaves and pairs again as another type, on the address it had (as test_hw_sensor.py does
// against a dongle): what the gateway knew about the old one (its type: B0 after each poll for a climate sensor)
// must not reach the new one mid-join. Failed on the dongle on 2026-10-23: a B0 instead of the A4.
static void test_pair_again_as_another_type(void)
{
    char cmd[16];
    boot_world();
    handshake();
    static const uint8_t types[] = {SENSOR_CLIMATE_V2, SENSOR_MOTION_V1, SENSOR_CONTACT_V2};
    for (size_t i = 0; i < sizeof types; i++) {
        CHECK(say("leave", "ok", 100));
        snprintf(cmd, sizeof cmd, "type %02X", types[i]);
        CHECK(say(cmd, "ok", 100));
        pair_as(false, types[i]);
        CHECK(sensor_app.sensor.state == SENSOR_JOINED);
        CHECK(say(types[i] == SENSOR_CLIMATE_V2 ? "climate 2146 48" : "event 1", "ok", 300));
        run(8000);  // the reports, and for a climate sensor its B0 polls
    }
}

// Any PAN is a network like any other (#70: the house-network ban is lifted): a gateway with 0x845B in its NV page
// answers the host and the air
static void test_gateway_on_any_pan(void)
{
    static const gw_io_t io = {NULL, NULL, NULL, NULL, NULL};
    gateway_t house;
    nvstore_t nv;
    const pkt_t *r;

    host_reset();
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    host_nv(gw, &nv);
    CHECK(nv_open(&nv));
    gw_init(&house, 0x845B, 0x3366, 0x00124B0000003366ull, (const uint8_t *)"778B5F63", &io);
    house.nv = &nv;
    CHECK(gw_save_network(&house));
    host_boot(gw);
    host_rx_init(&host_rx);
    n_got = 0;
    r = call(HOST_GET_VERSION, NULL, 0);
    CHECK(r && r->n == 26);
    CHECK(gw_app.radio_ok && gw_app.gw.pan == 0x845B && gw->led[BOARD_LED_OK] && !gw->led[BOARD_LED_ERROR]);
}

// A gateway whose radio does not start still answers the host (#70: never a silent dongle), shows the error LED,
// and brings the radio up once it starts
static void test_gateway_without_radio(void)
{
    const pkt_t *r;

    host_reset();
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    gw->radio_broken = true;
    host_boot(gw);
    host_rx_init(&host_rx);
    n_got = 0;
    r = call(HOST_GET_VERSION, NULL, 0);
    CHECK(r && r->n == 26);
    r = ows_call(OWS_SUB_FLAGS, NULL, 0);
    CHECK(r && r->p[0] == OWS_SUB_FLAGS);
    CHECK(!gw_app.radio_ok && !gw_app.in_sbl && gw->led[BOARD_LED_ERROR] && !gw->led[BOARD_LED_OK]);
    gw->radio_broken = false;
    host_run(1500);  // the next retry
    CHECK(gw_app.radio_ok && gw->led[BOARD_LED_OK] && !gw->led[BOARD_LED_ERROR]);
}

static void test_sensor_without_radio(void)
{
    host_reset();
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->radio_broken = true;
    sn_len = 0;
    host_boot(sn);
    host_run(100);
    pump_sensor();
    CHECK(strstr(sn_text, "radio init FAILED") != NULL);
    CHECK(sensor_app.halted && sn->led[BOARD_LED_ERROR]);
}

// --- OTA updates (docs/design/ota.md, common/ota.h) ---

#define IMG_MAX (SLOT_IMAGE_OFFSET + 13200)
static uint8_t img_old[IMG_MAX] __attribute__((aligned(8)));
static uint8_t img_new[2][IMG_MAX] __attribute__((aligned(8)));

static void stamp_page_hashes(uint8_t *img, uint32_t size)
{
    static uint8_t padded[SLOT_SIZE];
    uint32_t total = SLOT_IMAGE_OFFSET + size;
    memset(padded, 0xFF, sizeof padded);
    memcpy(padded, img, total);
    uint8_t count = slot_hash_page_count(size);
    padded[SLOT_HASH_MARKER_OFF] = SLOT_HASH_MAGIC_0;
    padded[SLOT_HASH_MARKER_OFF + 1] = SLOT_HASH_MAGIC_1;
    padded[SLOT_HASH_MARKER_OFF + 2] = SLOT_HASH_FORMAT;
    padded[SLOT_HASH_MARKER_OFF + 3] = count;
    for (uint8_t k = 0; k < count; k++) {
        slot_hash_page(k, padded, padded + SLOT_HASH_TABLE_OFF + (size_t)k * SLOT_HASH_ENTRY_LEN);
    }
    slot_hash_root(padded, padded + SLOT_HASH_ROOT_OFF);
    memcpy(img + SLOT_HASH_MARKER_OFF, padded + SLOT_HASH_MARKER_OFF,
           SLOT_HASH_ROOT_OFF + SLOT_HASH_ROOT_LEN - SLOT_HASH_MARKER_OFF);
}

// A slot image as tools/slot_image.py makes it: its header (for the host board and target slot), then valid ARM
// vector table + size bytes of "code"
static size_t make_image_ex(int slot, uint8_t *img, uint32_t version, uint32_t size, uint8_t seed, bool confirmed,
                            bool with_hashes)
{
    slot_header_t h;
    memset(img, 0xFF, SLOT_IMAGE_OFFSET);
    for (uint32_t i = 0; i < size; i++) {
        img[SLOT_IMAGE_OFFSET + i] = (uint8_t)(i * 7 + version + seed);
    }
    if (size >= 8) {
        uint32_t sp = 0x20005000u;
        uint32_t reset = (boot_slot_base(slot) + SLOT_IMAGE_OFFSET + (size > 16 ? 16u : 0u)) | 1u;
        memcpy(img + SLOT_IMAGE_OFFSET, &sp, 4);
        memcpy(img + SLOT_IMAGE_OFFSET + 4, &reset, 4);
    }
    memset(&h, 0xFF, sizeof h);
    h.magic = SLOT_MAGIC;
    h.board_id = boot_board_id(BOARD_NAME);
    h.version = version;
    h.size = size;
    h.crc = crc32_ieee(img + SLOT_IMAGE_OFFSET, size);
    h.slot = (uint32_t)slot;
    if (confirmed) {
        h.confirmed = 0;
    }
    memcpy(img, &h, sizeof h);
    if (with_hashes) {
        stamp_page_hashes(img, size);
    }
    return SLOT_IMAGE_OFFSET + size;
}

static size_t make_image(int slot, uint8_t *img, uint32_t version, uint32_t size, uint8_t seed, bool confirmed)
{
    return make_image_ex(slot, img, version, size, seed, confirmed, true);
}

// The update the host has: version v, its slot-A build 8800 bytes, its slot-B build 9000 (they differ, as builds
// linked for different addresses do)
static void host_has_update(uint32_t v)
{
    host_ota.len[0] = make_image(0, img_new[0], v, 8800, 0xA0, false);
    host_ota.len[1] = make_image(1, img_new[1], v, 9000, 0xB0, false);
    host_ota.img[0] = img_new[0];
    host_ota.img[1] = img_new[1];
}

static uint32_t running_version(void)
{
    return sn->slot < 0 ? 0 : header_of(sn->flash + boot_slot_base(sn->slot))->version;
}

static bool slot_holds(int slot, const uint8_t *img, size_t len)
{
    return !memcmp(sn->flash + boot_slot_base(slot) + SLOT_IMAGE_OFFSET, img + SLOT_IMAGE_OFFSET,
                   len - SLOT_IMAGE_OFFSET);
}

// The gateway, and a sensor that boots through the boot selector: version 10 in slot A (confirmed), slot B empty.
// The host has version 11 and offers it when the sensor's scan result shows.
static void boot_ota_world(uint32_t flags)
{
    uint8_t f[4] = {(uint8_t)(flags >> 24), (uint8_t)(flags >> 16), (uint8_t)(flags >> 8), (uint8_t)flags};
    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->slots = true;
    host_install_slot(sn, 0, img_old, make_image(0, img_old, 10, 8000, 0, true));
    memset(&host_ota, 0, sizeof host_ota);
    host_has_update(11);
    host_ota.corrupt_at = -1;
    host_boot(gw);
    host_boot(sn);
    host_run(100);
    CHECK(sn->booted && sn->slot == 0 && running_version() == 10);
    handshake();
    const pkt_t *r = ows_call(OWS_SUB_FLAGS, f, 4);
    CHECK(r && r->n == 9 && r->p[4] == (flags & GW_FLAGS_SUPPORTED));
}

static uint16_t last_ota_detail;

// The next OWS_SUB_OTA_DONE (0x53F1 0x13: the sensor's result, for the version offered) within ms: its status, -1 if none came
static int ota_result(uint32_t ms)
{
    const pkt_t *r = wait_ows(OWS_SUB_OTA_DONE, ms);
    pump_sensor();
    if (!r) {
        return -1;
    }
    CHECK((r->n == 14 || r->n == 16) && !memcmp(r->p + 1, sensor_app.sensor.cfg.mac, 8) &&
          ota_be32(r->p + 10) == header_of(host_ota.img[0])->version);
    last_ota_detail = r->n == 16 ? (uint16_t)(((uint16_t)r->p[14] << 8) | r->p[15]) : 0u;
    return r->p[9];
}

static size_t count_got(uint16_t cmd, size_t from)
{
    size_t n = 0;
    pump_host();
    for (size_t i = from; i < n_got; i++) {
        n += got[i].cmd == cmd;
    }
    return n;
}

static size_t count_ows(uint8_t sub, size_t from)
{
    size_t n = 0;
    pump_host();
    for (size_t i = from; i < n_got; i++) {
        n += got[i].cmd == HOST_OWS_RSP && got[i].n >= 1 && got[i].p[0] == sub;
    }
    return n;
}

// The host stages the update it has for the sensor (OWS_SUB_OTA_OFFER); the gateway's answer, -1 if none
static int stage_caps(uint8_t caps)
{
    uint8_t o[8 + OTA_OFFER_LEN + 1];
    ota_offer_payload(o, sensor_app.sensor.cfg.mac);
    o[8 + OTA_OFFER_LEN] = caps;
    const pkt_t *r = ows_call(OWS_SUB_OTA_OFFER, o, caps ? sizeof o : 8 + OTA_OFFER_LEN);
    return r && r->n == 2 ? r->p[1] : -1;
}

static int stage(void)
{
    return stage_caps(0);
}

// A short press of the sensor's button (0.3 s): its OTA window, and a check-in
static void short_press(void)
{
    line_t l = {"button short", sn_len};
    pump_sensor();
    l.from = sn_len;
    host_input(sn, INPUT_BUTTON, true);
    host_run_until(keep_reading, NULL, 300);
    host_input(sn, INPUT_BUTTON, false);
    CHECK(host_run_until(sensor_said, &l, 200));
}

// What the user does for an update: the host stages it, then a short press of the sensor's button
static void stage_and_press(void)
{
    CHECK(stage() == 0);
    short_press();
}

static const uint8_t net_key[16];  // the secured link's network key in these tests (defined with its tests below)

// The secured link (#28): an update for a secured sensor comes sealed from its own gateway, so it needs no button: the
// host stages it, and the sensor takes it at its next check-in (here an A1 from the console, as a heartbeat would)
static void test_secure_ota_without_button(void)
{
    boot_ota_world(GW_FLAG_OTA | GW_FLAG_ANNOUNCE);
    const pkt_t *r = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(r && r->n == 2 && r->p[1] == 1);
    pair(false);
    run(15000);
    CHECK(sensor_app.sensor.sl.session && (sensor_app.sensor.gw_features & A6_OURS_OTA));
    CHECK(stage() == 0);
    run(5000);
    CHECK(!strstr(sn_text, "ota offer"));  // nothing yet: the sensor has not polled
    CHECK(say("status", "", 100));         // its next check-in (no button)
    int res = ota_result(120000);
    if (res != OTA_DONE_OK) {
        fprintf(stderr, "secure ota: result %d\n--- sensor:\n%s\n", res, sn_text);
    }
    CHECK(res == OTA_DONE_OK);
    run(500);
    CHECK(!sensor_app.ota_window && strstr(sn_text, "ota offer 11, slot B, 9000 bytes: taken"));
    CHECK(sn->slot == 1 && running_version() == 11);
}

// With OTA on, a paired sensor, the update staged, a short press of its button: offered version 11, the sensor (in
// A) takes the slot-B build, writes slot B, says so, restarts into it; it reports as before and confirms itself
// after its first minute. It never paired again. Then version 12, staged after the press (found by the window's
// polls), into slot A.
static void test_ota_update(void)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    run(15000);
    size_t from = n_got;
    uint64_t t0 = host_now_us();
    stage_and_press();
    size_t done_at = n_got;
    CHECK(ota_result(120000) == OTA_DONE_OK);
    uint64_t took_ms = (host_now_us() - t0) / 1000;
    fprintf(stderr, "ota: %zu bytes in %llu ms from the button press, %u needs\n", host_ota.len[1],
            (unsigned long long)took_ms, host_ota.needs);
    CHECK(host_ota.needs == (host_ota.len[1] + OTA_BLOCK - 1) / OTA_BLOCK);
    CHECK(took_ms < 50000);
    CHECK(count_got(HOST_SCAN_RESULT, from) == 0);  // no pairing
    run(500);
    CHECK(strstr(sn_text, "ota offer 11, slot B, 9000 bytes: taken") && strstr(sn_text, "ota done, restarting"));
    CHECK(sn->resets == 1 && sn->booted && sn->slot == 1 && running_version() == 11);
    CHECK(slot_holds(1, img_new[1], host_ota.len[1]));
    CHECK(sn->flash_erases == 3);  // 9256 bytes: three pages of slot B, each once
    CHECK(strstr(sn_text, "slot B") != NULL);
    // still on its network: its A1 at start-up (the ACK it confirms on), then events as before
    CHECK(sensor_app.sensor.state == SENSOR_JOINED);
    run(5000);
    bool a1 = false;
    for (size_t i = done_at; i < n_got; i++) {
        a1 |= got[i].cmd == HOST_ALARM && got[i].n > 22 && got[i].p[8] == APP_STATUS &&
              got[i].at_us > t0 + took_ms * 1000;
    }
    CHECK(a1);
    CHECK(say("event 1", "ok", 100));
    CHECK(alarm_from(mac, APP_EVENT, 5000) != NULL);
    const slot_header_t *hb = header_of(sn->flash + SLOT_B_BASE);
    CHECK(hb->confirmed == 0xFFFFFFFF && hb->attempts[0] == 0 && hb->attempts[1] == 0xFFFFFFFF);
    run(61000);
    CHECK(hb->confirmed == 0 && strstr(sn_text, "image confirmed"));
    host_boot(sn);  // a later reset: B, for good
    run(100);
    CHECK(sn->slot == 1 && hb->attempts[1] == 0xFFFFFFFF);

    // version 12: now the slot-A build, over version 10; the press first, the update staged 4 s later
    host_has_update(12);
    host_ota.needs = 0;
    short_press();
    run(4000);
    CHECK(stage() == 0);
    CHECK(wait_ows(OWS_SUB_OTA_NEED, 11000) != NULL);  // the window's next poll (every 10 s) takes the offer
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(500);
    CHECK(strstr(sn_text, "ota offer 12, slot A, 8800 bytes: taken"));
    CHECK(host_ota.needs == (host_ota.len[0] + OTA_BLOCK - 1) / OTA_BLOCK);
    CHECK(sn->resets == 2 && sn->slot == 0 && running_version() == 12 && slot_holds(0, img_new[0], host_ota.len[0]));
    CHECK(header_of(sn->flash + SLOT_B_BASE)->version == 11 && header_of(sn->flash + SLOT_B_BASE)->confirmed == 0);
    CHECK(gw->nv_bad_writes == 0 && sn->nv_bad_writes == 0);
    trace();
}

// Frames lost on the way (blocks, ACKs): the update still completes, every byte right
static void test_ota_lossy(void)
{
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    stage_and_press();
    int st = -1, lost = 0;
    for (int i = 0; i < 200 && st < 0; i++) {                         // every 1.5 s the sensor misses a frame, and
        lost += !sn->miss_frames + (i % 3 == 1 && !gw->miss_frames);  // every 4.5 s the gateway too
        sn->miss_frames = 1;
        gw->miss_frames = i % 3 == 0;
        st = ota_result(1500);
    }
    CHECK(st == OTA_DONE_OK);
    CHECK(lost > 30);  // (a lost block comes again from the gateway's
    run(500);          // buffer, a lost request is sent again)
    CHECK(sn->slot == 1 && running_version() == 11 && slot_holds(1, img_new[1], host_ota.len[1]));
}

// The sensor resets half-way: version 10 keeps running from A, slot B is not taken; a new press starts over
static void test_ota_reset_midway(void)
{
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    stage_and_press();
    while (host_ota.needs < 40) {
        run(200);
    }
    host_boot(sn);
    run(10000);
    CHECK(sn->slot == 0 && running_version() == 10);
    CHECK(!strstr(sn_text, "ota done"));
    short_press();  // the window again: the same offer, from the start
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(500);
    CHECK(sn->slot == 1 && running_version() == 11 && slot_holds(1, img_new[1], host_ota.len[1]));
}

// A byte wrong in what the host serves: the CRC check fails, the sensor says so and stays on version 10
static void test_ota_bad_crc(void)
{
    boot_ota_world(GW_FLAG_OTA);
    host_ota.corrupt_at = SLOT_IMAGE_OFFSET + 5000;
    pair(false);
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_BAD_CRC);
    run(2000);
    CHECK(sn->resets == 0 && sn->slot == 0 && strstr(sn_text, "ota failed: bad CRC"));
    host_boot(sn);
    run(100);
    CHECK(sn->slot == 0 && running_version() == 10);  // the selector does not take the broken B

    // Wrong-slot image served for slot B (e.g. slot-A build duplicated): CRC holds, but boot_written_ok() rejects it
    boot_ota_world(GW_FLAG_OTA);
    host_ota.img[1] = img_new[0];
    host_ota.len[1] = host_ota.len[0];
    pair(false);
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_BAD_CRC);
    run(2000);
    CHECK(sn->resets == 0 && sn->slot == 0 && running_version() == 10);
}

// Battery too low when offered: deferred, nothing erased; low half-way: deferred before next page erase, version 10 stays
static void test_ota_battery(void)
{
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    sn->battery_mv = 1750;
    stage_and_press();
    CHECK(ota_result(30000) == OTA_DEFERRED_BATTERY);
    CHECK(last_ota_detail == 1750);
    CHECK(strstr(sn_text, "bytes: battery low") && sn->flash_erases == 0);

    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    stage_and_press();
    while (host_ota.needs < 30) {
        run(200);
    }
    uint32_t erases_before = sn->flash_erases;
    CHECK(erases_before == 1);  // only page 0 of slot B erased so far (30 * 80 = 2400 B < 4096 B)
    sn->battery_mv = 1750;
    CHECK(ota_result(30000) == OTA_DEFERRED_BATTERY);
    CHECK(last_ota_detail == 1750);
    run(2000);
    CHECK(sn->flash_erases == erases_before);  // subsequent 4 KB pages were never erased
    CHECK(slot_holds(0, img_old, SLOT_IMAGE_OFFSET + 8000));
    CHECK(sn->resets == 0 && sn->slot == 0 && strstr(sn_text, "ota deferred: battery low"));
}

// An update staged late in the window is found within 10 s too: the window's own polls do not use up the limit on
// those that frame-pending starts (#206)
static void test_ota_staged_late_in_the_window(void)
{
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    run(15000);
    short_press();
    run(280000);  // of 300 s
    CHECK(sensor_app.ota_window && host_ota.needs == 0);
    CHECK(stage() == 0);
    CHECK(wait_ows(OWS_SUB_OTA_NEED, 11000) != NULL);
    CHECK(ota_result(120000) == OTA_DONE_OK);
}

// Resumable OTA (#134): per-page AES-MMO hashes, hysteresis, reboot resume, corrupt page rewrite, legacy image, delta skip
static void test_ota_resumable(void)
{
    // 1. Battery defer after page 0 finishes -> hysteresis rejects at 2100 mV -> resumes at page 1 at 2200 mV
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    stage_and_press();
    while (host_ota.needs < 60) {  // 60 * 80 = 4800 B -> page 0 complete, page 1 started
        run(200);
    }
    sn->battery_mv = 1750;
    CHECK(ota_result(30000) == OTA_DEFERRED_BATTERY && last_ota_detail == 1750);
    run(500);
    // Hysteresis: 1900 mV >= OTA_MIN_MV (1800) but < OTA_MIN_MV + 150 (1950) -> still deferred!
    sn->battery_mv = 1900;
    stage_and_press();
    CHECK(ota_result(30000) == OTA_DEFERRED_BATTERY && last_ota_detail == 1900);
    run(500);
    // Recover above 1950 mV: resumes from page 1 (offset 4096), skipping page 0 (0 erases for page 0)
    sn->battery_mv = 2000;
    uint32_t erases_before = sn->flash_erases;
    int needs_before = host_ota.needs;
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(strstr(sn_text, "resume at 4096"));
    // Slot B image is 9256 B (3 pages: 0, 1, 2); resuming from page 1 only erases pages 1 and 2 (2 erases)
    CHECK(sn->flash_erases - erases_before == 2);
    CHECK(host_ota.needs - needs_before < 70);  // ~65 blocks for 5160 B instead of 116 for full 9256 B
    run(100);
    CHECK(sn->slot == 1 && running_version() == 11);

    // 2. Reboot mid-transfer (RAM lost) -> boots old v10 -> resumes from flash at page 1 and completes
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    stage_and_press();
    while (host_ota.needs < 60) {
        run(200);
    }
    host_boot(sn);  // hard reboot: RAM wiped, hysteresis cleared
    run(200);
    CHECK(sn->slot == 0 && running_version() == 10);
    // Corrupt a byte in page 1 (which is partially written anyway) and verify page 0 is still skipped
    sn->flash[SLOT_B_BASE + BOOT_PAGE + 5] ^= 0xFF;
    uint32_t erases_reboot = sn->flash_erases;
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(strstr(sn_text, "resume at 4096"));
    CHECK(sn->flash_erases - erases_reboot == 2);
    run(100);
    CHECK(sn->slot == 1 && running_version() == 11);

    // 3. Torn page 0 header (corrupt byte in root hash) -> immediate BAD_CRC, then clean fresh retry succeeds
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    host_ota.corrupt_at = SLOT_HASH_ROOT_OFF;  // corrupt root hash in block 2 (off=160..239)
    stage_and_press();
    CHECK(ota_result(30000) == OTA_DONE_BAD_CRC);
    CHECK(host_ota.needs <= 5);  // failed fast right after 256-byte header, didn't transfer all 9 KB
    host_ota.corrupt_at = -1;
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(100);
    CHECK(sn->slot == 1 && running_version() == 11);

    // 4. Legacy image without page-hash table (0xFF at 0x50) -> transfers cleanly from offset 0
    boot_ota_world(GW_FLAG_OTA);
    host_ota.len[0] = make_image_ex(0, img_new[0], 11, 8800, 0xA0, false, false);
    host_ota.len[1] = make_image_ex(1, img_new[1], 11, 9000, 0xB0, false, false);
    pair(false);
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(100);
    CHECK(sn->slot == 1 && running_version() == 11);

    // 5. Delta skip: pre-populate page 1 in slot B with identical content -> fresh transfer skips erasing page 1
    boot_ota_world(GW_FLAG_OTA);
    memcpy(sn->flash + SLOT_B_BASE + BOOT_PAGE, img_new[1] + BOOT_PAGE, BOOT_PAGE);
    pair(false);
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    // Only pages 0 and 2 were erased; page 1 was skipped untouched!
    CHECK(sn->flash_erases == 2);
    CHECK(host_ota.needs < 70);
    run(100);
    CHECK(sn->slot == 1 && running_version() == 11);
}

// Realistic dual-slot A/B image pair for #183 Item 2: identical Thumb-2 code + SRAM pointers across slots, with
// slot-relative flash pointers differing by exact +0x0000E000 (SLOT_B_BASE - SLOT_A_BASE).
static size_t make_reloc_image(int slot, uint8_t *img, uint32_t version, uint32_t size, uint8_t page0_edit,
                               uint8_t page2_edit, bool confirmed)
{
    slot_header_t h;
    uint32_t base = boot_slot_base(slot);
    memset(img, 0xFF, SLOT_IMAGE_OFFSET);
    for (uint32_t off = 0; off < size; off += 4) {
        uint32_t w_idx = off / 4u;
        uint32_t img_off = SLOT_IMAGE_OFFSET + off;
        uint32_t page = img_off / BOOT_PAGE;
        uint32_t val;
        if (w_idx == 0) {
            val = 0x20005000u;
        } else if (w_idx == 1) {
            val = (base + SLOT_IMAGE_OFFSET + 16u) | 1u;
        } else if (page == 0) {
            val = (w_idx % 19u == 5u) ? (base + 0x200u + (off % 0x3000u))
                                      : (0xE0000000u ^ (w_idx * 0x9E3779B9u) ^ ((uint32_t)page0_edit << 8));
        } else if (w_idx % 29u == 3u) {
            val = (base + 0x400u + ((w_idx * 8u) % 0xC000u)) | 1u;  // flash function pointer (+0xE000 in slot B)
        } else if (w_idx % 29u == 11u) {
            val = 0x20001000u + ((w_idx * 4u) % 0x3000u);  // SRAM pointer (identical in A & B)
        } else {
            val = 0xBF004800u ^ (w_idx * 0x85EBCA6Bu);
            if (page == 2u && page2_edit && (img_off % BOOT_PAGE) == 64u) {
                val ^= (uint32_t)page2_edit << 16;
            }
        }
        size_t rem = size - off < 4u ? size - off : 4u;
        memcpy(img + img_off, &val, rem);
    }
    memset(&h, 0xFF, sizeof h);
    h.magic = SLOT_MAGIC;
    h.board_id = boot_board_id(BOARD_NAME);
    h.version = version;
    h.size = size;
    h.crc = crc32_ieee(img + SLOT_IMAGE_OFFSET, size);
    h.slot = (uint32_t)slot;
    if (confirmed) {
        h.confirmed = 0;
    }
    memcpy(img, &h, sizeof h);
    stamp_page_hashes(img, size);
    return SLOT_IMAGE_OFFSET + size;
}

static void host_has_reloc_update(uint32_t v, uint32_t size, uint8_t page0_edit, uint8_t page2_edit)
{
    host_ota.len[0] = make_reloc_image(0, img_new[0], v, size, page0_edit, page2_edit, false);
    host_ota.len[1] = make_reloc_image(1, img_new[1], v, size, page0_edit, page2_edit, false);
    host_ota.img[0] = img_new[0];
    host_ota.img[1] = img_new[1];
    host_ota.needs = 0;
    host_ota.reloc_needs = 0;
    host_ota.delta_needs = 0;
    host_ota.delta_stream = NULL;
    host_ota.delta_len = 0;
    host_ota.corrupt_at = -1;
    host_ota.corrupt_reloc_page = 0;
}

// Ephemeral per-page cross-slot relocation (#183 Item 2): 128 B RAM bitmaps reconstruct unchanged A<->B pages locally
// without storing metadata in flash, verify AES-MMO in RAM before erasing, and fall back seamlessly on mismatch.
static void test_ota_cross_slot_reloc(void)
{
    static const uint8_t zero_bmap[OTA_RELOC_BMAP_LEN];

    // 1. Slot A (v10, 13000 B) -> empty Slot B (v11, 12600 B, shrinking tail page 3): Pages 1..3 reconstruct locally
    boot_ota_world(GW_FLAG_OTA | GW_FLAG_ANNOUNCE);
    host_install_slot(sn, 0, img_old, make_reloc_image(0, img_old, 10, 13000, 10, 0, true));
    memset(sn->flash + SLOT_B_BASE, 0xFF, SLOT_SIZE);
    host_boot(sn);
    run(100);
    CHECK(sn->slot == 0 && running_version() == 10);
    pair(false);
    run(12000);

    // Malformed 34-byte offer is refused; 33-byte offer with unknown high bit (0x80 | OTA_CAP_RELOC) masks & stages.
    host_has_reloc_update(11, 12600, 11, 0);
    uint8_t bad34[8 + OTA_OFFER_LEN + 2] = {0};
    ota_offer_payload(bad34, sensor_app.sensor.cfg.mac);
    const pkt_t *rb = ows_call(OWS_SUB_OTA_OFFER, bad34, sizeof bad34);
    CHECK(rb && rb->n == 2 && rb->p[1] == OTA_HOST_REFUSED);
    CHECK(stage_caps(OTA_CAP_RELOC | 0x80u) == 0);
    short_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    // Page 0 raw (52 blocks) + Pages 1..3 reloc bitmaps (3 x 2 = 6 blocks) = 58 needs instead of 161!
    CHECK(host_ota.reloc_needs == 6 && host_ota.needs == 58);
    CHECK(sn->flash_erases == 4);
    CHECK(memcmp(sensor_app.ota_reloc_bmap, zero_bmap, sizeof zero_bmap) == 0);  // ephemeral: zeroed after use
    run(500);
    CHECK(sn->slot == 1 && running_version() == 11 && slot_holds(1, img_new[1], host_ota.len[1]));
    run(61000);  // confirm v11 in slot B
    CHECK(header_of(sn->flash + SLOT_B_BASE)->confirmed == 0);

    // 2. Reverse Slot B (v11, 12600 B) -> Slot A (v12, 12920 B, Page 2 edited, Page 3 grown) over secured SL_FRAME:
    // Page 1 reconstructs (-0xE000), while Pages 2 & 3 miss Pass 0 in RAM (0 wasted erases!) and download raw.
    n_got = sn_len = 0;
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair(false);
    run(12000);
    CHECK(sensor_app.sensor.sl.session);
    memset(sn->flash + SLOT_A_BASE, 0xFF, SLOT_SIZE);  // ensure target Slot A has no stale v10 pages
    uint32_t erases_v12 = sn->flash_erases;
    host_has_reloc_update(12, 12920, 12, 0x42);
    CHECK(stage_caps(OTA_CAP_RELOC) == 0);
    CHECK(say("status", "", 100));  // buttonless secured check-in takes 27 B sealed APP_OTA_OFFER
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(host_ota.reloc_needs == 6);
    CHECK(host_ota.needs < 130);                // saved ~50 raw blocks on Page 1
    CHECK(sn->flash_erases - erases_v12 == 4);  // Pages 0..3 erased once each; failed Pass 0 on 2 & 3 never erased!
    run(500);
    CHECK(sn->slot == 0 && running_version() == 12 && slot_holds(0, img_new[0], host_ota.len[0]));
    run(61000);  // confirm v12 in Slot A before starting v13 (#19: unconfirmed images refuse OTA offers)
    CHECK(header_of(sn->flash + SLOT_A_BASE)->confirmed == 0);

    // 3. Corrupt bitmap on Page 1 + battery deferral right after Page 0 -> resume at 0x80000080 ("resume at 4096")
    n_got = sn_len = 0;
    memset(sn->flash + SLOT_B_BASE, 0xFF, SLOT_SIZE);
    uint32_t erases_v13 = sn->flash_erases;
    host_has_reloc_update(13, 12920, 13, 0x42);  // Pages 1..3 identical to active v12
    CHECK(stage_caps(OTA_CAP_RELOC) == 0);
    CHECK(say("status", "", 100));
    while (host_ota.reloc_needs < 1) {  // wait until Page 0 finishes and Page 1 bitmap starts
        run(100);
    }
    sn->battery_mv = 1750;
    CHECK(ota_result(30000) == OTA_DEFERRED_BATTERY);
    CHECK(sn->flash_erases - erases_v13 == 1);  // only Page 0 erased so far
    run(500);
    // Recover battery and inject a corrupted Page 1 bitmap: resumes directly at Page 1 (0x80000080), rejects bad
    // Page 1 bitmap in RAM without double-erasing, downloads Page 1 raw, and reconstructs Pages 2 & 3 locally!
    sn->battery_mv = 3000;
    n_got = sn_len = 0;
    host_ota.needs = 0;
    host_ota.reloc_needs = 0;
    host_ota.corrupt_reloc_page = 1;
    CHECK(stage_caps(OTA_CAP_RELOC) == 0);
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(strstr(sn_text, "resume at 4096") != NULL);
    CHECK(host_ota.reloc_needs == 6 && host_ota.needs == 52 + 6);  // Page 0 skipped, Page 1 raw (52), Pages 2..3 local!
    CHECK(sn->flash_erases - erases_v13 == 4);                     // 1 earlier (Page 0) + 3 now (Pages 1..3) = 4 total
    run(500);
    CHECK(sn->slot == 1 && running_version() == 13 && slot_holds(1, img_new[1], host_ota.len[1]));
    run(61000);  // confirm v13 in Slot B before starting v14 (#19)
    CHECK(header_of(sn->flash + SLOT_B_BASE)->confirmed == 0);

    // 4. Legacy 32-byte V1 offer (caps = 0) never requests virtual 0x80000000+ relocation offsets
    n_got = sn_len = 0;
    memset(sn->flash + SLOT_A_BASE, 0xFF, SLOT_SIZE);
    host_has_reloc_update(14, 12920, 14, 0x42);
    CHECK(stage() == 0);  // 32 B V1 offer
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(host_ota.reloc_needs == 0 && host_ota.needs > 160);
    run(500);
    CHECK(sn->slot == 0 && running_version() == 14 && slot_holds(0, img_new[0], host_ota.len[0]));
}

static size_t pack_test_page_bmap(uint32_t page, uint8_t bmap_out[OTA_RELOC_BMAP_LEN], uint8_t sparse_out[144])
{
    memset(bmap_out, 0, OTA_RELOC_BMAP_LEN);
    uint32_t page_off = page * OTA_PAGE_BYTES;
    uint32_t lim_a =
        host_ota.len[0] - page_off < OTA_PAGE_BYTES ? (uint32_t)(host_ota.len[0] - page_off) : OTA_PAGE_BYTES;
    uint32_t lim_b =
        host_ota.len[1] - page_off < OTA_PAGE_BYTES ? (uint32_t)(host_ota.len[1] - page_off) : OTA_PAGE_BYTES;
    uint32_t words = (lim_a < lim_b ? lim_a : lim_b) / 4u;
    uint32_t delta = SLOT_B_BASE - SLOT_A_BASE;
    for (uint32_t w = 0; w < words; w++) {
        uint32_t wa, wb;
        memcpy(&wa, host_ota.img[0] + page_off + w * 4u, 4);
        memcpy(&wb, host_ota.img[1] + page_off + w * 4u, 4);
        if (wb == wa + delta) {
            bmap_out[w >> 3] |= (uint8_t)(1u << (w & 7u));
        }
    }
    memset(sparse_out, 0, 16);
    size_t k = 16;
    for (uint32_t i = 0; i < OTA_RELOC_BMAP_LEN; i++) {
        if (bmap_out[i]) {
            sparse_out[i >> 3] |= (uint8_t)(1u << (i & 7u));
            sparse_out[k++] = bmap_out[i];
        }
    }
    return k;
}

static size_t flush_test_lits(uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t out = 0;
    while (n) {
        size_t take = n > 128u ? 128u : n;
        dst[out++] = (uint8_t)(take - 1u);
        memcpy(dst + out, src, take);
        out += take;
        src += take;
        n -= take;
    }
    return out;
}

static size_t build_test_delta_stream(int target_slot, const uint8_t *active_img, size_t active_len,
                                      const uint8_t *modes, uint8_t *out)
{
    size_t total = host_ota.len[target_slot];
    uint32_t pages = (uint32_t)((total + OTA_PAGE_BYTES - 1u) / OTA_PAGE_BYTES);
    uint32_t span = (uint32_t)(SLOT_B_BASE - SLOT_A_BASE);
    uint32_t inv_delta = target_slot == 1 ? (0u - span) : span;
    size_t pos = 0;

    for (uint32_t p = 1; p < pages; p++) {
        uint8_t m = modes[p];
        out[pos++] = m;
        if (m == OTA_DELTA_MODE_RAW) {
            continue;
        }
        uint8_t bmap[OTA_RELOC_BMAP_LEN], sbmap[144];
        size_t sb_len = pack_test_page_bmap(p, bmap, sbmap);
        memcpy(out + pos, sbmap, sb_len);
        pos += sb_len;
        if (m == OTA_DELTA_MODE_RELOC_SPARSE) {
            continue;
        }
        uint32_t page_base = p * OTA_PAGE_BYTES;
        uint32_t valid_len =
            total - page_base < OTA_PAGE_BYTES ? (uint32_t)(total - page_base) : (uint32_t)OTA_PAGE_BYTES;
        uint8_t pre[OTA_PAGE_BYTES];
        memcpy(pre, host_ota.img[target_slot] + page_base, valid_len);
        for (uint32_t w = 0; w < valid_len / 4u; w++) {
            if (bmap[w >> 3] & (1u << (w & 7u))) {
                uint32_t v;
                memcpy(&v, pre + w * 4u, 4);
                v += inv_delta;
                memcpy(pre + w * 4u, &v, 4);
            }
        }
        size_t lit_start = 0, cur = 0;
        while (cur + 4u <= valid_len && active_img && active_len >= SLOT_IMAGE_OFFSET + 4u) {
            size_t max_copy = valid_len - cur < 131u ? valid_len - cur : 131u;
            size_t best_src = 0, best_len = 0;
            for (size_t s = SLOT_IMAGE_OFFSET; s + 4u <= active_len; s++) {
                if (memcmp(active_img + s, pre + cur, 4) != 0) {
                    continue;
                }
                size_t cap = active_len - s < max_copy ? active_len - s : max_copy;
                size_t mlen = 4;
                while (mlen < cap && active_img[s + mlen] == pre[cur + mlen]) {
                    mlen++;
                }
                if (mlen > best_len) {
                    best_len = mlen;
                    best_src = s;
                    if (best_len == max_copy) {
                        break;
                    }
                }
            }
            size_t min_useful = (cur == lit_start) ? 4u : 5u;
            if (best_len >= min_useful) {
                pos += flush_test_lits(out + pos, pre + lit_start, cur - lit_start);
                out[pos++] = (uint8_t)(0x80u | (best_len - 4u));
                out[pos++] = (uint8_t)(best_src & 0xFFu);
                out[pos++] = (uint8_t)(best_src >> 8);
                cur += best_len;
                lit_start = cur;
            } else {
                cur++;
            }
        }
        pos += flush_test_lits(out + pos, pre + lit_start, valid_len - lit_start);
    }
    out[pos++] = OTA_DELTA_MODE_END;
    return pos;
}

// Unified two-level sparse relocation matrix + COPY_ACTIVE/LITERAL bindiff stream (#183 OTA_CAP_DELTA):
// verifies multi-page sparse matrix reconstruction, cross-slot pre-unrelocated bindiff patching, live-flash
// header mutation safety, and stateless skip-resume across mid-stream battery deferral.
static void test_ota_unified_delta(void)
{
    static uint8_t base_snap[SLOT_SIZE];
    static uint8_t delta_buf[16384];
    static const uint8_t zero_bmap[OTA_RELOC_BMAP_LEN];

    // 1. Pure sparse relocation matrix (Slot A v14 -> Slot B v15, 12920 B): Pages 1..3 all reconstruct in 2 blocks!
    boot_ota_world(GW_FLAG_OTA | GW_FLAG_ANNOUNCE);
    size_t v14_a_len = make_reloc_image(0, img_old, 14, 12920, 14, 0x42, true);
    host_install_slot(sn, 0, img_old, v14_a_len);
    memset(sn->flash + SLOT_B_BASE, 0xFF, SLOT_SIZE);
    host_boot(sn);
    run(100);
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair(false);
    run(12000);
    CHECK(sn->slot == 0 && running_version() == 14 && sensor_app.sensor.sl.session);

    uint32_t erases_v15 = sn->flash_erases;
    host_has_reloc_update(15, 12920, 15, 0x42);  // Pages 1..3 unchanged except +0xE000 pointers
    const uint8_t modes_sparse[4] = {0, OTA_DELTA_MODE_RELOC_SPARSE, OTA_DELTA_MODE_RELOC_SPARSE,
                                     OTA_DELTA_MODE_RELOC_SPARSE};
    host_ota.delta_len = build_test_delta_stream(1, NULL, 0, modes_sparse, delta_buf);
    host_ota.delta_stream = delta_buf;
    CHECK(host_ota.delta_len < 160);  // 3 pages of sparse relocation matrix fit in < 160 B (2 RF blocks!)
    CHECK(stage_caps(OTA_CAPS_SUPPORTED) == 0);
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(host_ota.delta_last_crc14 == (header_of(sn->flash + SLOT_A_BASE)->crc & OTA_DELTA_CRC_MASK));
    CHECK(host_ota.reloc_needs == 0 && host_ota.delta_needs == 2 && host_ota.needs == 52 + 2);
    CHECK(sn->flash_erases - erases_v15 == 4);
    CHECK(memcmp(sensor_app.ota_reloc_bmap, zero_bmap, sizeof zero_bmap) == 0);
    run(500);
    CHECK(sn->slot == 1 && running_version() == 15 && slot_holds(1, img_new[1], host_ota.len[1]));
    run(61000);  // confirm v15 in Slot B (`confirmed` word in live flash mutates from 0xFFFFFFFF -> 0x00000000)
    CHECK(header_of(sn->flash + SLOT_B_BASE)->confirmed == 0);

    // 2. Unified sparse + MODE_PATCH bindiff in reverse (Slot B v15 -> Slot A v16, grown to 13040 B, Page 2 edited):
    //    Pages 1..3 reconstruct with ZERO raw page downloads despite Page 2 edit, Page 3 growth, and confirmed==0!
    size_t v15_b_len = host_ota.len[1];
    memcpy(base_snap, img_new[1], v15_b_len);  // unmutated .img on disk (confirmed == 0xFFFFFFFF)
    n_got = sn_len = 0;
    memset(sn->flash + SLOT_A_BASE, 0xFF, SLOT_SIZE);
    uint32_t erases_v16 = sn->flash_erases;
    host_has_reloc_update(16, 13040, 16, 0x99);
    const uint8_t modes_patch[4] = {0, OTA_DELTA_MODE_RELOC_SPARSE, OTA_DELTA_MODE_PATCH, OTA_DELTA_MODE_PATCH};
    host_ota.delta_len = build_test_delta_stream(0, base_snap, v15_b_len, modes_patch, delta_buf);
    host_ota.delta_stream = delta_buf;
    CHECK(host_ota.delta_len < 480);  // all 3 pages (including edited Page 2 & grown Page 3) fit in <= 6 RF blocks!
    CHECK(stage_caps(OTA_CAPS_SUPPORTED) == 0);
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(host_ota.delta_last_crc14 == (header_of(sn->flash + SLOT_B_BASE)->crc & OTA_DELTA_CRC_MASK));
    CHECK(host_ota.reloc_needs == 0 && host_ota.needs == 52 + host_ota.delta_needs);
    CHECK(sn->flash_erases - erases_v16 == 4);
    run(500);
    CHECK(sn->slot == 0 && running_version() == 16 && slot_holds(0, img_new[0], host_ota.len[0]));
    run(61000);  // confirm v16 in Slot A before starting v17 (#19)
    CHECK(header_of(sn->flash + SLOT_A_BASE)->confirmed == 0);

    // 3. Mid-stream battery deferral + stateless skip-resume across MODE_PATCH + selective MODE_RAW fallback:
    //    Page 1 = PATCH, Page 2 = PATCH, Page 3 = RAW. Defer as soon as Page 1 completes in flash (before Page 2
    //    finishes); on resume, Page 0 is skipped, Page 1's MODE_PATCH opcodes fast-forward with 0 extra flash erases,
    //    Page 2 patches via bindiff, and ONLY Page 3 downloads raw!
    size_t v16_a_len = host_ota.len[0];
    memcpy(base_snap, img_new[0], v16_a_len);
    n_got = sn_len = 0;
    memset(sn->flash + SLOT_B_BASE, 0xFF, SLOT_SIZE);
    uint32_t erases_v17 = sn->flash_erases;
    host_has_reloc_update(17, 13040, 17, 0x55);
    const uint8_t modes_mixed[4] = {0, OTA_DELTA_MODE_PATCH, OTA_DELTA_MODE_PATCH, OTA_DELTA_MODE_RAW};
    size_t mixed_len = build_test_delta_stream(1, base_snap, v16_a_len, modes_mixed, delta_buf);
    host_ota.delta_len = mixed_len;
    host_ota.delta_stream = delta_buf;
    CHECK(stage_caps(OTA_CAPS_SUPPORTED) == 0);
    CHECK(say("status", "", 100));
    while (!slot_hash_page_matches(sn->flash + SLOT_B_BASE, 1)) {
        run(10);
    }
    uint32_t erases_at_defer = sn->flash_erases - erases_v17;
    sn->battery_mv = 1750;
    CHECK(ota_result(30000) == OTA_DEFERRED_BATTERY);
    CHECK(erases_at_defer == 2);  // exact Page 0 + Page 1 erased before deferral; Page 2 not yet touched!
    run(500);

    sn->battery_mv = 3000;
    n_got = sn_len = 0;
    host_ota.needs = 0;
    host_ota.delta_needs = 0;
    CHECK(stage_caps(OTA_CAPS_SUPPORTED) == 0);
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    // Resume skipped Page 0 completely, replayed delta stream + raw Page 3 only (13 blocks for 1008 B tail)!
    CHECK(host_ota.needs == host_ota.delta_needs + 13);
    CHECK(sn->flash_erases - erases_v17 == 4);  // exact 1 erase per page 0..3 across deferral + resume!
    run(500);
    CHECK(sn->slot == 1 && running_version() == 17 && slot_holds(1, img_new[1], host_ota.len[1]));
}

// One delta block can finish several pages (17 B each when little changes). The battery is read before each erase, not
// once per block: a cell that sinks below the limit with page 2 keeps page 3 as it is, and the update goes on
// when the cell has recovered (#205)
static void test_ota_battery_per_page(void)
{
    static uint8_t delta_buf[4096];
    boot_ota_world(GW_FLAG_OTA | GW_FLAG_ANNOUNCE);
    size_t old_len = make_reloc_image(0, img_old, 14, 12920, 14, 0x42, true);
    host_install_slot(sn, 0, img_old, old_len);
    memset(sn->flash + SLOT_B_BASE, 0xFF, SLOT_SIZE);
    host_boot(sn);
    run(100);
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair(false);
    run(12000);
    memset(sn->flash + SLOT_B_BASE + BOOT_PAGE, 0x5A, SLOT_SIZE - BOOT_PAGE);  // an older image: shows an erase

    uint32_t erases = sn->flash_erases;
    host_has_reloc_update(15, 12920, 15, 0x42);
    const uint8_t modes[4] = {0, OTA_DELTA_MODE_RELOC_SPARSE, OTA_DELTA_MODE_RELOC_SPARSE, OTA_DELTA_MODE_RELOC_SPARSE};
    host_ota.delta_len = build_test_delta_stream(1, NULL, 0, modes, delta_buf);
    host_ota.delta_stream = delta_buf;
    CHECK(host_ota.delta_len <= 2 * OTA_BLOCK);  // three pages in two blocks: at least two of them in one
    sn->battery_mv = 2000;
    sn->flash_drain_mv = 70;  // 1930 mV after page 0, 1860 after page 1, 1790 after page 2, in the block of page 3
    CHECK(stage_caps(OTA_CAPS_SUPPORTED) == 0);
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DEFERRED_BATTERY);
    CHECK(sn->flash_erases - erases == 3 && sn->battery_mv == 1790);
    CHECK(slot_hash_page_matches(sn->flash + SLOT_B_BASE, 2) && sn->flash[SLOT_B_BASE + 3 * BOOT_PAGE] == 0x5A);
    run(500);
    CHECK(sn->slot == 0 && running_version() == 14);

    sn->battery_mv = 3000;
    sn->flash_drain_mv = 0;
    n_got = sn_len = 0;
    CHECK(stage_caps(OTA_CAPS_SUPPORTED) == 0);
    CHECK(say("status", "", 100));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(sn->flash_erases - erases == 4);  // page 3 only: nothing is erased twice
    run(500);
    CHECK(sn->slot == 1 && running_version() == 15 && slot_holds(1, img_new[1], host_ota.len[1]));
}

// Refused: not newer than what runs. Accepted without a button press on a normal A1 check-in.
static void test_ota_refused(void)
{
    boot_ota_world(GW_FLAG_OTA);
    host_has_update(9);  // older than 10
    pair(false);
    stage_and_press();
    CHECK(ota_result(30000) == OTA_DONE_REFUSED);
    CHECK(strstr(sn_text, "ota offer 9, slot B, 9000 bytes: not newer") && sn->flash_erases == 0);

    // Buttonless OTA: a paired sensor with no button press takes a newer staged offer on its next A1 check-in.
    boot_ota_world(GW_FLAG_OTA);
    pair(true);
    run(15000);
    CHECK(!sensor_app.ota_window && stage() == 0);
    CHECK(say("status", "ok", 100));  // an A1, then its poll: the offer goes out and is accepted
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(1000);
    CHECK(sn->slot == 1 && running_version() == 11);
}

// R3: with GW_FLAG_OTA off, the gateway takes no offer and nothing changes on the air; a sensor that is no slot
// image refuses one
static void test_ota_off_and_not_a_slot_image(void)
{
    boot_ota_world(0);
    pair(false);
    CHECK(stage() == OTA_HOST_REFUSED);
    short_press();
    run(15000);
    CHECK(count_ows(OWS_SUB_OTA_NEED, 0) == 0 && count_ows(OWS_SUB_OTA_DONE, 0) == 0);

    boot_world();  // the sensor as an image at 0: no slots
    handshake();
    const pkt_t *r = ows_call(OWS_SUB_FLAGS, "\0\0\0\x04", 4);
    CHECK(r && r->p[4] == GW_FLAG_OTA);
    memset(&host_ota, 0, sizeof host_ota);
    host_has_update(11);
    host_ota.corrupt_at = -1;
    pair(false);
    stage_and_press();
    CHECK(ota_result(30000) == OTA_DONE_REFUSED);
    CHECK(strstr(sn_text, "bytes: not a slot image") && count_ows(OWS_SUB_OTA_NEED, 0) == 0);
}

// R3, GW_FLAG_ANNOUNCE: off, the A6 of a pairing is the stock one (its padding zero) and the sensor takes its gateway
// for stock; on, the A6 carries our mark and features, and the sensor knows its gateway is ours, across a reset
static bool last_a6(size_t from, uint8_t pt[16])
{
    bool found = false;
    for (size_t i = from; i < host_n_air && i < HOST_AIR_LOG; i++) {
        mac_frame_t m;
        if (host_air[i].from != 0 || !mac_parse(host_air[i].frame, host_air[i].len, &m) || m.type != MAC_DATA ||
            m.payload_len != 16) {
            continue;
        }
        uint8_t p[16];
        aes128_ecb_decrypt(app_key, m.payload, p, 16);
        if (p[0] == APP_JOIN_DONE) {
            memcpy(pt, p, 16), found = true;
        }
    }
    return found;
}

static void test_gateway_announces_itself(void)
{
    static const uint8_t zero[5];
    uint8_t a6[16];
    boot_world();
    handshake();
    size_t air0 = host_n_air;
    pair(false);
    CHECK(last_a6(air0, a6) &&
          !memcmp(a6 + 11, "OW\x01\x00\x0a", 5));  // on by default (#28), A6_OURS_INFO | A6_OURS_CMD
    CHECK(sensor_app.sensor.gw_ours && sensor_app.sensor.gw_features == (A6_OURS_INFO | A6_OURS_CMD));

    const pkt_t *r = ows_call(OWS_SUB_FLAGS, "\0\0\0\0", 4);  // the host turns it off: stock
    CHECK(r && r->p[4] == 0);
    air0 = host_n_air;
    pair(true);
    CHECK(last_a6(air0, a6) && !memcmp(a6 + 11, zero, 5));
    CHECK(!sensor_app.sensor.gw_ours);

    r = ows_call(OWS_SUB_FLAGS, "\0\0\0\x0c", 4);  // ANNOUNCE + OTA
    CHECK(r && r->p[4] == (GW_FLAG_ANNOUNCE | GW_FLAG_OTA));
    air0 = host_n_air;
    pair(true);  // paired again, by the button
    CHECK(last_a6(air0, a6) && !memcmp(a6 + 11, "OW\x01\x00\x0b", 5));
    CHECK(sensor_app.sensor.gw_ours && sensor_app.sensor.gw_features == (A6_OURS_OTA | A6_OURS_INFO | A6_OURS_CMD));
    CHECK(strstr(sn_text, "joined") && strstr(sn_text, ", gateway ours"));
    host_boot(sn);  // kept with the join
    run(100);
    CHECK(say("info", "gw ours 000B", 200));
    CHECK(say("leave", "ok", 200));
    CHECK(!sensor_app.sensor.gw_ours);
}

// --- the secured link (common/seclink.h, docs/design/security.md; prototype, #28) ---

static const uint8_t net_key[16] = {0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
                                    0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};

// The last data frame the sensor sent after air index from: its plaintext (ECB envelope opened) into pt; its MAC frame
// into raw (for replaying it)
static size_t last_from_sensor(size_t from, uint8_t pt[APP_MAX_PAYLOAD], uint8_t raw[128], size_t *raw_len)
{
    size_t n = 0;
    for (size_t i = from; i < host_n_air && i < HOST_AIR_LOG; i++) {
        mac_frame_t m;
        if (host_air[i].from != 1 || !mac_parse(host_air[i].frame, host_air[i].len, &m) || m.type != MAC_DATA ||
            !m.payload_len || m.payload_len % 16 || m.payload_len > APP_MAX_PAYLOAD) {
            continue;
        }
        aes128_ecb_decrypt(app_key, m.payload, pt, m.payload_len);
        n = m.payload_len;
        if (raw) {
            memcpy(raw, host_air[i].frame, host_air[i].len);
            *raw_len = host_air[i].len;
        }
    }
    return n;
}

// A frame on the air from an attacker's radio (a device in "another process")
static void inject(const uint8_t *frame, size_t len)
{
    host_air_t a = {HOST_REMOTE + 7, host_now_us() + 1000, host_now_us() + 1000 + 2000 * len, -50, (uint8_t)len, {0}};
    memcpy(a.frame, frame, len);
    host_air_receive(&a);
}

static void push_net_key(void)
{
    const pkt_t *r = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(r && r->n == 2 && r->p[1] == 1);
}

static void test_secure_link(void)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    uint8_t pt[APP_MAX_PAYLOAD], raw[128], f[128];
    size_t raw_len = 0;

    boot_world();
    handshake();
    const pkt_t *r = ows_call(OWS_SUB_NET_KEY, NULL, 0);  // no key until the host pushes one
    CHECK(r && r->n == 2 && r->p[1] == 0);
    push_net_key();
    size_t air0 = host_n_air;
    pair(false);
    uint8_t a6[16];
    CHECK(last_a6(air0, a6) &&
          !memcmp(a6 + 11, "OW\x01\x00\x1a", 5));  // ours, A6_OURS_INFO | A6_OURS_CMD | A6_OURS_SECURE
    run(10000);
    // the key came after the A6, the sensor said hello, and the session is up
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);
    uint8_t ks[16];
    sl_sensor_key(net_key, mac, ks);
    CHECK(!memcmp(sensor_app.sensor.sl.key, ks, 16));
    CHECK(gw_app.gw.n_sensors == 1 && gw_app.gw.sensors[0].secure);

    // an event: sealed on the air, an ordinary alarm at the host
    size_t from = n_got;
    air0 = host_n_air;
    CHECK(say("event 1", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 14] == 1);
    CHECK(last_from_sensor(air0, pt, raw, &raw_len) && pt[0] == APP_OURS && pt[1] == SL_FRAME);
    CHECK(memmem(pt, sizeof pt, mac, 8) == NULL);  // the MAC is not in clear any more (confidentiality)
    run(3000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 1);

    // a replay of that frame: dropped
    from = n_got;
    inject(raw, raw_len);
    run(1000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 0);

    // a forged stock-format A2 from its address and MAC: dropped (the sensor is secured)
    uint8_t forged[17] = {APP_EVENT};
    memcpy(forged + 1, mac, 8);
    forged[9] = SENSOR_CONTACT_V2, forged[10] = 0x14, forged[11] = 0x60, forged[13] = 1, forged[14] = 0;
    forged[16] = 0x40;
    uint8_t ct[32];
    size_t clen = app_encrypt(forged, sizeof forged, ct);
    inject(f,
           mac_build_data(f, 0x77, gw_app.gw.pan, gw_app.gw.short_addr, sensor_app.sensor.short_addr, ct, clen, true));
    run(1000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 0);
    // (control: the same frame does get through for a sensor that is not secured, so the drop above is the guard)
    gw_app.gw.sensors[0].secure = false;
    forged[16] = 0x41;  // not a retry of the one above
    clen = app_encrypt(forged, sizeof forged, ct);
    inject(f,
           mac_build_data(f, 0x78, gw_app.gw.pan, gw_app.gw.short_addr, sensor_app.sensor.short_addr, ct, clen, true));
    run(1000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 1);
    gw_app.gw.sensors[0].secure = true;

    // the sensor restarts: its key from flash, a new session at its next report
    host_boot(sn);
    run(2000);
    CHECK(sensor_app.sensor.sl.have_key && !sensor_app.sensor.sl.session);
    CHECK(say("event 0", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 10000);
    CHECK(r && r->p[8 + 14] == 0 && sensor_app.sensor.sl.session);
    run(15000);  // the A1 after it, and its polls

    // the gateway restarts and its host pushes the key again: the sensor's next report finds no session (no ACK),
    // it says hello at once, and the report goes again
    host_boot(gw);
    host_rx_init(&host_rx);
    run(500);
    handshake();
    push_net_key();
    // the mark came back from its NV record: before the sensor's next hello, a forged stock-format report is dropped
    CHECK(gw_app.gw.sensors[0].secure);
    from = n_got;
    forged[16] = 0x42;
    clen = app_encrypt(forged, sizeof forged, ct);
    inject(f,
           mac_build_data(f, 0x79, gw_app.gw.pan, gw_app.gw.short_addr, sensor_app.sensor.short_addr, ct, clen, true));
    run(1000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 0);
    from = n_got;
    CHECK(say("event 1", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 15000);
    CHECK(r && r->p[8 + 14] == 1);
    run(3000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 1);

    // the gateway restarts and nobody pushes the key: the report waits (no ACK, backing off), not lost; once the key
    // is there, the next try delivers it
    host_boot(gw);
    host_rx_init(&host_rx);
    run(500);
    handshake();
    from = n_got;
    CHECK(say("event 0", "ok", 100));
    run(20000);
    CHECK(alarms_since(from, mac, APP_EVENT) == 0 && sensor_app.sensor.n_queued >= 1);
    push_net_key();
    r = alarm_from(mac, APP_EVENT, 70000);  // the backoff's second step: 60 s
    CHECK(r && r->p[8 + 14] == 0);
    trace();
}

// OWS_SUB_BUILD_INFO (#76, TASK-10): paged <= 55 B query of the image's build info block (and legacy 0x53FA alias)
static void test_gateway_build_info(void)
{
    boot_world();
    uint8_t part0 = 0, part1 = 1;
    const pkt_t *r0 = ows_call(OWS_SUB_BUILD_INFO, &part0, 1);
    const pkt_t *r1 = ows_call(OWS_SUB_BUILD_INFO, &part1, 1);
    CHECK(r0 && r0->n == OWS_BUILD_INFO_P0_LEN && r0->n <= OWS_MAX_PAYLOAD);
    CHECK(r1 && r1->n == OWS_BUILD_INFO_P1_LEN && r1->n <= OWS_MAX_PAYLOAD);
    if (r0 && r0->n == OWS_BUILD_INFO_P0_LEN && r1 && r1->n == OWS_BUILD_INFO_P1_LEN) {
        build_info_t b;
        memset(&b, 0, sizeof b);
        memcpy(&b, r0->p + 1, 40);
        memcpy(b.app, r0->p + 41, 12);
        memcpy(b.board, r1->p + 9, 24);
        memcpy(b.version, r1->p + 33, 22);
        CHECK(!memcmp(r0->p + 9, r1->p + 1, 8));
        CHECK(b.magic == BUILD_INFO_MAGIC && b.format == BUILD_INFO_FORMAT && !strcmp(b.product, "host") &&
              !strcmp(b.app, "host") && !strcmp(b.board, BOARD_NAME) && !strcmp(b.version, "host"));
    }
    const pkt_t *legacy = call(HOST_OWS_BUILD_INFO_LEGACY, NULL, 0);
    CHECK(legacy && legacy->n == sizeof(build_info_t) && !memcmp(legacy->p, &build_info, sizeof(build_info_t)));
}

// A stray byte before a packet (a UART line settling, the ESP relay's start) does not cost the packet (#39): the
// gateway answers an Inquiry that follows noise, and one that follows a partial packet
static void test_gateway_skips_stray_bytes(void)
{
    static const uint8_t noise[][3] = {{0x00}, {0xff, 0x55}, {0xaa, 0x55, 0x43}};
    static const size_t n_noise[] = {1, 2, 3};
    boot_world();
    for (size_t i = 0; i < sizeof n_noise / sizeof n_noise[0]; i++) {
        uint8_t b[HOST_MAX_PACKET + 3];
        memcpy(b, noise[i], n_noise[i]);
        size_t n = n_noise[i] + host_build(b + n_noise[i], HOST_INQUIRY, NULL, 0, false);
        pump_host();
        want_t w = {HOST_INQUIRY + 1, 0, n_got, NULL};
        host_console_send(gw, b, n);
        CHECK(host_run_until(host_has, &w, 2000));
    }
}

// The console's "ota" (a bench, the console wired) does what a short press does: the window and a check-in
static void test_ota_from_the_console(void)
{
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    run(15000);
    CHECK(stage() == 0);
    CHECK(say("ota", "ok", 200));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(500);
    CHECK(sn->slot == 1 && running_version() == 11 && slot_holds(1, img_new[1], host_ota.len[1]));
}

// A battery board (board_battery) never leaves its LED on: a blink at start-up, on a button press, on joining
// The MAC a board keeps in its CCFG (board_mac): used when it is 8 hex digits; a zeroed one (the v1 contacts' zero-MAC
// failure) must not leak into the MAC, which then comes from the chip as on a board without one (issue #36)
static bool hex_mac(const uint8_t m[8])
{
    for (int i = 0; i < 8; i++) {
        if (!((m[i] >= '0' && m[i] <= '9') || (m[i] >= 'A' && m[i] <= 'F'))) {
            return false;
        }
    }
    return true;
}

static void test_board_mac(void)
{
    static const uint8_t good[8] = {'7', '7', '7', 'B', '4', '2', 'D', 'F'}, zero[8];
    host_reset();
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->has_mac = true;
    memcpy(sn->mac, good, 8);
    host_boot(sn);
    CHECK(!memcmp(sensor_app.sensor.cfg.mac, good, 8));
    host_reset();
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->has_mac = true;
    memcpy(sn->mac, zero, 8);
    host_boot(sn);
    CHECK(!memcmp(sensor_app.sensor.cfg.mac, "77FE", 4) && hex_mac(sensor_app.sensor.cfg.mac));
    host_reset();
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    gw->has_mac = true;
    memcpy(gw->mac, zero, 8);
    host_boot(gw);
    CHECK(!memcmp(gw_app.gw.mac, "77", 2) && hex_mac(gw_app.gw.mac));
}

// Whatever the NV page holds (a power cut left garbage, a stock page 29 that is all zeros...), both apps start and a
// sensor still pairs; the data may be lost, the boot never (the user's rule, #38)
static void test_any_nv_page_boots(void)
{
    static const char *const what[] = {"all zeros", "random", "a page header, then garbage", "a torn record"};
    unsigned seed = 11;
    for (int k = 0; k < 4; k++) {
        host_reset();
        n_got = sn_len = 0;
        host_rx_init(&host_rx);
        gw = host_add("gateway", &gw_app, HOST_APP(gateway));
        sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
        for (int d = 0; d < 2; d++) {
            uint8_t *pg = d ? sn->page : gw->page;
            for (size_t i = 0; i < HOST_PAGE_SIZE; i++) {
                seed = seed * 1103515245 + 12345;
                pg[i] = k == 0 ? 0 : k == 3 && i >= 64 ? 0xFF : (uint8_t)(seed >> 16);
            }
            if (k >= 2) {
                memcpy(pg, "OWNV\x01\xff\xff\xff", 8);
            }
            if (k == 3) {  // valid OWNV header, then a corrupt record followed by a header cut after 3 bytes
                memset(pg + 8, 0xFF, 56);
                memcpy(pg + 8, "\xa5\xff\x01\x00\x00\x00\x04\x00\xde\xad\xbe\xef\x11\x22\x33\x44\xa5\xff\x02", 19);
            }
        }
        host_boot(gw);
        host_boot(sn);
        run(500);
        handshake();
        int before = failures;
        pair(false);
        CHECK(sensor_app.sensor.state == SENSOR_JOINED);
        if (failures != before) {
            fprintf(stderr, "  with an NV page of %s\n", what[k]);
        }
    }
}

static void check_blinks(host_dev_t *d, uint32_t half_ms, int count)
{
    for (int i = 0; i < 2 * count; i++) {
        bool want = (i % 2 == 0);
        // A blocking radio_tx() (~20-90 ms) can delay a blink edge on the chip, so wait for the next phase transition.
        uint32_t waited = 0;
        while (d->led[0] != want && waited < half_ms + 150u) {
            run(10);
            waited += 10;
        }
        CHECK(d->led[0] == want);
        run(half_ms > 20u ? half_ms - 20u : half_ms);
    }
    uint32_t waited = 0;
    while (d->led[0] && waited < half_ms + 150u) {
        run(10);
        waited += 10;
    }
    CHECK(!d->led[0]);
}

static void test_battery_led(void)
{
    // 1. Normal boot on battery sensor: 1 x 100 ms blink; mains gateway keeps OK LED steadily on.
    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->battery = true;
    host_boot(gw);
    host_boot(sn);
    run(40);
    CHECK(gw->led[0]);
    check_blinks(sn, 100, 1);
    CHECK(gw->led[0]);

    // 2. Standardized 100 ms blink codes on cold boot:
    //    2500 mV (>= 1800 mV floor) -> 1 x 100 ms normal boot;
    //    1750 mV (< 1800 mV floor) -> 2 x 100 ms low-battery warning;
    //    missing CCFG MAC -> 5 x 100 ms hardware fault.
    sn->battery_mv = 2500;
    host_boot(sn);
    run(40);
    check_blinks(sn, 100, 1);
    sn->battery_mv = 1750;
    host_boot(sn);
    run(40);
    check_blinks(sn, 100, 2);
    sn->battery_mv = 3000;
    sn->has_mac = true;
    memset(sn->mac, 0xFF, 8);
    host_boot(sn);
    run(40);
    check_blinks(sn, 100, 5);
    sn->has_mac = false;
    host_boot(sn);
    run(350);
    CHECK(!sn->led[0]);

    // 3. Short press (40..1000 ms): does NOT blink while held, blinks 1 x 100 ms on release.
    host_input(sn, INPUT_BUTTON, true);
    run(200);
    CHECK(!sn->led[0]);
    host_input(sn, INPUT_BUTTON, false);
    run(60);  // past 40 ms release debounce
    check_blinks(sn, 100, 1);

    // 4. Mid press (1.5 s, between 1.0 s and 3.04 s): neither short press nor pairing, LED stays off.
    pump_sensor();
    size_t mid_from = sn_len;
    host_input(sn, INPUT_BUTTON, true);
    run(1500);
    CHECK(!sn->led[0] && sensor_app.sensor.state == SENSOR_IDLE);
    host_input(sn, INPUT_BUTTON, false);
    run(200);
    pump_sensor();
    CHECK(!sn->led[0] && sensor_app.sensor.state == SENSOR_IDLE);
    CHECK(!strstr(sn_text + mid_from, "button short") && !strstr(sn_text + mid_from, "button long"));

    // 5. While-held 3.04 s pairing trigger (3 x 100 ms) + 4 x 100 ms blink on join failure.
    host_input(sn, INPUT_BUTTON, true);
    run(2900);
    CHECK(!sn->led[0] && sensor_app.sensor.state == SENSOR_IDLE);
    run(200);  // t = 3100 ms from press, button STILL held down
    CHECK(sensor_app.sensor.state != SENSOR_IDLE);
    check_blinks(sn, 100, 3);
    host_input(sn, INPUT_BUTTON, false);
    line_t failed = {"join failed", mid_from};
    CHECK(host_run_until(sensor_said, &failed, 15000));
    run(30);
    check_blinks(sn, 100, 4);

    // 6. Gateway scan-mode LED (300 ms toggle while HOST_SET_SCAN = 1, steady ON when scan ends).
    handshake();
    CHECK(call(HOST_SET_SCAN, "\x01", 1) != NULL);
    run(100);
    CHECK(!gw->led[0]);
    run(300);
    CHECK(gw->led[0]);
    run(300);
    CHECK(!gw->led[0]);
    CHECK(call(HOST_SET_SCAN, "\x00", 1) != NULL);
    run(50);
    CHECK(gw->led[0]);

    // 7. Join 0xA6 success blinks 3 x 400 ms; normal reed events & heartbeats keep LED strictly OFF;
    //    gateway pulses LED briefly on valid RF frame RX.
    pair(true);
    CHECK(sn->led[0]);
    run(2100);
    CHECK(!sn->led[0]);
    run(15000);
    CHECK(!sn->led[0] && gw->led[0]);
    host_input(sn, INPUT_EVENT, true);
    bool sn_blinked = false, gw_dipped = false;
    for (int i = 0; i < 40; i++) {
        run(10);
        sn_blinked |= sn->led[0];
        gw_dipped |= !gw->led[0];
    }
    CHECK(!sn_blinked && gw_dipped);
    run(200);
    CHECK(gw->led[0]);
    run(600000);
    CHECK(!sn->led[0]);

    // 8. OTA blink patterns on battery sensor (standardized 100 ms): no extra LED drain on low-battery
    //    deferral, 3 x 100 ms on accept, and 3 x 100 ms on unconfirmed probation boot (healthy battery).
    boot_ota_world(GW_FLAG_OTA);
    sn->battery = true;
    host_boot(sn);
    run(350);
    pair(false);
    run(15000);
    sn->battery_mv = 1750;
    CHECK(stage() == 0);
    line_t refused = {"battery low", sn_len};
    short_press();
    CHECK(host_run_until(sensor_said, &refused, 5000));
    run(500);
    CHECK(!sn->led[0] && sensor_app.led_edges == 0);

    sn->battery_mv = 3000;
    CHECK(stage() == 0);
    line_t taken = {"taken", sn_len};
    short_press();
    CHECK(host_run_until(sensor_said, &taken, 5000));
    CHECK(sn->led[0]);  // 3 x 100 ms accept blink started
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(40);  // booted into unconfirmed slot B: 3 x 100 ms blink
    CHECK(sn->slot == 1 && !sensor_app.confirmed);
    check_blinks(sn, 100, 3);
}

static void test_sniffer_max_frame(void)
{
    host_reset();
    sniff = host_add("sniffer", &sniffer_app, HOST_APP(sniffer));
    host_boot(sniff);
    uint8_t discard[256];
    host_console_take(sniff, discard, sizeof discard);

    // Advance virtual time past 1000 s so 4 MHz rat_time is 10 digits (4,000,000,000),
    // and deliver a 127-byte (RADIO_MAX_FRAME) frame at -100 dBm.
    host_set_now_us(1000000000ull);
    host_air_t f = {0};
    f.from = HOST_REMOTE;
    f.start_us = 1000000000ull;
    f.end_us = 1000220000ull;
    f.rssi = -100;
    f.len = RADIO_MAX_FRAME;
    for (size_t i = 0; i < RADIO_MAX_FRAME; i++) {
        f.frame[i] = (uint8_t)(0xA0u + (i & 0x0Fu));
    }
    host_air_receive(&f);
    host_run(300);

    uint8_t out[512];
    size_t n = host_console_take(sniff, out, sizeof out - 1);
    out[n] = 0;
    CHECK(strstr((char *)out, "RX -100 4000000000 a0a1a2a3") == (char *)out);
    CHECK(n >= 19 + 2 * RADIO_MAX_FRAME + 2 && out[n - 2] == '\r' && out[n - 1] == '\n');
}

static void test_sensor_app_edge_cases(void)
{
    // 1. restore() sets fw_version / a3_extra via set_type(), and respects only_pan.
    boot_world();
    handshake();
    CHECK(say("type 07", "ok", 100));
    pair_as(false, SENSOR_CLIMATE_V2);
    run(5000);
    host_boot(sn);
    run(100);
    CHECK(sensor_app.sensor.state == SENSOR_JOINED);
    CHECK(sensor_app.sensor.cfg.type == SENSOR_CLIMATE_V2);
    CHECK(sensor_app.sensor.cfg.fw_version == 0x0F && sensor_app.sensor.cfg.a3_extra[0] == 0x66);

    // 2. watch <sec> while joined (heartbeat hours away) polls every 20 ms without sleeping through pin transitions.
    sn->dio_levels = 0;
    pump_sensor();
    size_t watch_from = sn_len;
    CHECK(say("watch 1", "ok", 100));
    CHECK(strstr(sn_text + watch_from, "dio 0000") != NULL);
    sn->dio_levels = 0x0010u;
    line_t dio_chg = {"dio 0010", watch_from};
    CHECK(host_run_until(sensor_said, &dio_chg, 100));
    line_t watch_done = {"watch done", watch_from};
    CHECK(host_run_until(sensor_said, &watch_done, 1100));

    // 3. Re-triggering join mid-handshake works cleanly without losing `was`, and 30 s timeout restores `was`.
    const pkt_t *r = call(HOST_SET_SCAN, "\x01", 1);
    CHECK(r && r->n == 0);
    CHECK(say("join", "ok", 100));
    CHECK(wait_host(HOST_SCAN_RESULT, 10000) != NULL);  // sensor associated & entered SENSOR_HANDSHAKE, host silent
    CHECK(sensor_app.sensor.state == SENSOR_HANDSHAKE && sensor_app.was.active);
    r = call(HOST_SET_SCAN, "\x00", 1);  // stop gateway pairing so restart times out cleanly
    CHECK(r && r->n == 0);
    pump_sensor();
    size_t rejoin_from = sn_len;
    CHECK(say("join", "ok", 100));  // restart join from SENSOR_HANDSHAKE
    CHECK(sensor_app.sensor.state == SENSOR_SCANNING && sensor_app.was.active);
    line_t restored = {"back on the network it had", rejoin_from};
    CHECK(host_run_until(sensor_said, &restored, 10000));
    CHECK(sensor_app.sensor.state == SENSOR_JOINED);

    // 4. Delayed ACK arriving after CONFIRM_MS confirms a probation slot image immediately in the same step.
    boot_ota_world(GW_FLAG_OTA);
    pair(false);
    stage_and_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    // Right as slot B boots, deafen the gateway so start-up A1 gets 0 ACKs during the first 60 s.
    gw->miss_frames = 100;
    run(65000);
    const slot_header_t *hb = header_of(sn->flash + SLOT_B_BASE);
    CHECK(hb->confirmed == 0xFFFFFFFF && sensor_app.sensor.acks == 0);
    gw->miss_frames = 0;
    pump_sensor();
    size_t conf_from = sn_len;
    CHECK(say("status", "ok", 100));
    line_t confirmed = {"image confirmed", conf_from};
    CHECK(host_run_until(sensor_said, &confirmed, 2000));
    CHECK(hb->confirmed == 0);
}

static void test_battery_console_awake(void)
{
    // 1. Untouched battery board sleeps after its 10 s power-up window; stray non-ASCII glitches do not extend it.
    host_reset();
    sn_len = 0;
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->battery = true;
    host_boot(sn);
    CHECK(host_console_awake(sn));
    host_run(5000);
    host_console_send(sn, "\x00\xff", 2);  // floating-pad break/framing glitches: ignored
    host_run(100);
    CHECK(host_console_awake(sn));
    host_run(5000);  // past 10 s total
    CHECK(!host_console_awake(sn));
    pump_sensor();
    size_t asleep_from = sn_len;
    CHECK(!say("info", "info ", 200));  // UART RX is off in standby
    CHECK(sn_len == asleep_from);

    // 2. Valid ASCII during the 10 s window extends console awake mode via a sliding 5-minute inactivity timer.
    host_boot(sn);
    host_run(5000);
    CHECK(say("info", "info ", 100));
    host_run(10000);  // 15 s since boot, 10 s since last command: still awake!
    CHECK(host_console_awake(sn));
    CHECK(say("info", "info ", 100));  // slides the 5-minute window forward
    host_run(295000);
    CHECK(host_console_awake(sn));
    host_run(6000);  // > 300 s since last command: asleep
    CHECK(!host_console_awake(sn));

    // 3. The "sleep" command prints "ok" and immediately ends the console awake window, even with CRLF ("\r\n").
    host_boot(sn);
    host_run(1000);
    CHECK(say("info", "info ", 100));
    CHECK(host_console_awake(sn));
    CHECK(say("sleep", "ok", 100));
    CHECK(!host_console_awake(sn));
    CHECK(!say("info", "info ", 200));
}

// Hardened software SBL entry (TASK-11): direct-UART gateway (0x53F0 0x05 "OSBL" and 0x4312) and sensor ("sbl")
// shut down radio RX and jump to ROM SBL, while gateway-dongle (usb_hid) and disabled CCFG BL_CONFIG refuse cleanly.
static void test_software_sbl_entry_apps(void)
{
    // 1. USB dongle (CH554): OWS_SUB_ENTER_SBL refused with 0xE0, 0x4312 answers 0x4313 without software SBL jump.
    host_reset();
    gw = host_add("dongle", &gw_app, HOST_APP(gateway));
    gw->usb_hid = true;
    host_boot(gw);
    n_got = 0;
    const pkt_t *r = ows_call(OWS_SUB_ENTER_SBL, "OSBL", 4);
    CHECK(r && r->n == 2 && r->p[0] == OWS_SUB_ENTER_SBL && r->p[1] == 0xE0 && !gw->in_sbl && gw->booted);
    const pkt_t *u = call(HOST_UPDATE_MODE, NULL, 0);
    CHECK(u && u->cmd == HOST_UPDATE_MODE + 1 && !gw->in_sbl && gw->booted);

    // 2. Direct-UART gateway with CCFG BOOTLOADER_ENABLE != 0xC5: refused with 0xE0.
    host_reset();
    gw = host_add("gw", &gw_app, HOST_APP(gateway));
    gw->ccfg_page[HOST_CCFG_OFF + 0x33] = 0x00;
    host_boot(gw);
    n_got = 0;
    r = ows_call(OWS_SUB_ENTER_SBL, "OSBL", 4);
    CHECK(r && r->n == 2 && r->p[1] == 0xE0 && !gw->in_sbl && gw->booted && gw->rx_on);

    // 3. Direct-UART gateway with CCFG enabled: OWS_SUB_ENTER_SBL replies 0x00, turns off radio RX, enters SBL.
    gw->ccfg_page[HOST_CCFG_OFF + 0x33] = 0xC5;
    host_boot(gw);
    n_got = 0;
    r = ows_call(OWS_SUB_ENTER_SBL, "OSBL", 4);
    CHECK(r && r->n == 2 && r->p[1] == 0x00 && gw->in_sbl && !gw->booted && !gw->rx_on && gw->sbl_entries == 1);

    // 4. Direct-UART gateway also enters SBL on 0x4312 after sending 0x4313.
    host_boot(gw);
    n_got = 0;
    u = call(HOST_UPDATE_MODE, NULL, 0);
    CHECK(u && u->cmd == HOST_UPDATE_MODE + 1 && gw->in_sbl && !gw->booted && !gw->rx_on && gw->sbl_entries == 2);

    // 5. Sensor console "sbl": refuses with "error" if CCFG disabled, replies "ok" and enters SBL when enabled.
    sn_len = 0;
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sn->ccfg_page[HOST_CCFG_OFF + 0x33] = 0x00;
    host_boot(sn);
    CHECK(say("sbl", "error", 100) && !sn->in_sbl && sn->booted);
    sn->ccfg_page[HOST_CCFG_OFF + 0x33] = 0xC5;
    host_boot(sn);
    CHECK(say("sbl", "ok", 100) && sn->in_sbl && !sn->booted && !sn->rx_on && sn->sbl_entries == 1);
}

static void test_zero_ladder_migration(void)
{
    // Pair sensor on gateway #1, export network + sensor via OWS_SUB_NETWORK + OWS_NV_GET_SENSOR, then wipe
    // gateway #1's flash page & change its chip IEEE (simulating replacing a USB dongle with a new IP gateway),
    // import via OWS_SUB_NV_IMPORT, reboot the gateway, and verify the untouched sensor's reed event arrives!
    boot_world();
    handshake();
    pair(false);
    run(15000);
    const uint8_t *mac = sensor_app.sensor.cfg.mac;

    const pkt_t *net = ows_call(OWS_SUB_NETWORK, NULL, 0);
    CHECK(net && net->n == 14 && net->p[1] == 0x00);
    if (!net) {
        return;
    }
    uint8_t saved_net[12];
    memcpy(saved_net, net->p + 2, 12);

    uint8_t get0[2] = {OWS_NV_GET_SENSOR, 0};
    const pkt_t *s0 = ows_call(OWS_SUB_NV_IMPORT, get0, sizeof get0);
    CHECK(s0 && s0->n == 18 && s0->p[1] == OWS_NV_GET_SENSOR && s0->p[2] == 0x00 && s0->p[3] == 1);
    if (!s0) {
        return;
    }
    uint8_t saved_sub[2] = {s0->p[5], s0->p[6]};
    uint8_t saved_short[2] = {s0->p[15], s0->p[16]};
    uint8_t saved_type = s0->p[17];

    // Replace the gateway with a blank unit on a different IEEE address: sensor events do not reach it yet.
    memset(gw->page, 0xFF, sizeof gw->page);
    gw->ieee = 0x00124B00CAFEBEEFull;
    host_boot(gw);
    handshake();
    CHECK(sensor_count() == 0);

    // Import network + sensor table over OWS_SUB_NV_IMPORT, then reboot gateway to prove Page 30 OWNV persistence.
    uint8_t clr[1] = {OWS_NV_CLEAR};
    const pkt_t *r = ows_call(OWS_SUB_NV_IMPORT, clr, sizeof clr);
    CHECK(r && r->n == 3 && r->p[2] == 0x00);
    uint8_t set_net[13];
    set_net[0] = OWS_NV_SET_NET;
    memcpy(set_net + 1, saved_net, 12);
    r = ows_call(OWS_SUB_NV_IMPORT, set_net, sizeof set_net);
    CHECK(r && r->n == 3 && r->p[2] == 0x00);
    uint8_t add[14];
    add[0] = OWS_NV_ADD_SENSOR;
    memcpy(add + 1, mac, 8);
    add[9] = saved_short[0];
    add[10] = saved_short[1];
    add[11] = saved_type;
    add[12] = saved_sub[0];
    add[13] = saved_sub[1];
    r = ows_call(OWS_SUB_NV_IMPORT, add, sizeof add);
    CHECK(r && r->n == 4 && r->p[2] == 0x00 && r->p[3] == 1);

    host_boot(gw);
    handshake();
    CHECK(sensor_count() == 1);
    host_input(sn, INPUT_EVENT, true);
    const pkt_t *a = alarm_from(mac, APP_EVENT, 5000);
    CHECK(a && a->p[8 + 14] == 1);
}

// TASK-13: sensor-motion-v1 PIR power (DIO11), RF-TX 2 s IRQ blanking, 5 min retriggerable clear + optional 0xAB + dual-slot OTA
static void pir_pulse(void)
{
    host_input(sn, INPUT_EVENT, true);
    run(80);
    host_input(sn, INPUT_EVENT, false);
}

static void test_motion_v1_pir_and_ota(void)
{
    boot_ota_world(GW_FLAG_OTA);
    sn->battery = true;
    host_boot(sn);
    run(350);                // past boot LED blink
    CHECK(sn->event_power);  // on while battery console window is awake
    CHECK(say("type 02", "ok", 100));
    pair_as(true, SENSOR_MOTION_V1);
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    CHECK(alarm_from(mac, APP_STATUS, 5000) != NULL);
    run(10000);  // settle post-join polls, RF-TX blanking, and LED blinks
    CHECK(!sn->led[0] && !sensor_listening(&sensor_app.sensor));
    CHECK(sn->event_power && sn->event_irq_enabled);

    // Initial PIR pulse at t=0 -> immediate 0xA2 (state=1), LED stays off, and RF TX blanks DIO9/10 IRQ for 2 s
    size_t from = n_got;
    pir_pulse();
    const pkt_t *a1 = alarm_from(mac, APP_EVENT, 2000);
    CHECK(a1 && a1->p[8 + 9] == SENSOR_MOTION_V1 && a1->p[8 + 14] == 1 && !sn->led[0]);
    CHECK(!sn->event_irq_enabled);
    // A spurious RF-coupled pulse during the 2 s blanking window is ignored (does not increment bucket 0)
    run(200);
    pir_pulse();
    run(2500);
    CHECK(sn->event_irq_enabled);
    uint64_t rx_on_before = host_rx_on_us(sn);

    // Pulses in bucket 1 (+12 s, +14 s), bucket 4 (+42 s), bucket 7 (+75 s), bucket 10 (+105 s):
    // no extra A2s, receiver stays asleep, and continuous retriggering keeps motion active past 120 s.
    run(9300);
    pir_pulse();
    run(2000);
    pir_pulse();
    run(28000);
    pir_pulse();
    run(33000);
    pir_pulse();
    run(30000);
    pir_pulse();
    run(7000);  // ~112 s since initial trigger: still quiet on the air
    CHECK(event_alarms(from, 1) == 1 && event_alarms(from, 0) == 0);
    CHECK(host_rx_on_us(sn) == rx_on_before);

#if OWS_MOTION_SUMMARY
    // At 120 s from initial trigger: gateway forwards 0xAB (23 B plaintext) with exact 12 buckets; still active!
    const pkt_t *ab = alarm_from(mac, APP_MOTION_SUMMARY, 10000);
    static const uint8_t want_buckets[12] = {1, 2, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0};
    CHECK(ab && ab->n == 8 + 23 + 1 && ab->p[8 + 9] == SENSOR_MOTION_V1 && ab->p[8 + 22] == 0x01);
    if (ab && ab->n == 32) {
        CHECK(!memcmp(ab->p + 8 + 10, want_buckets, 12));
    }
    CHECK(event_alarms(from, 0) == 0 && sensor_app.sensor.pir.active);
#else
    // OWS_MOTION_SUMMARY=OFF: no 0xAB summary at +120 s; motion stays active until +145 s clear.
    CHECK(!alarm_from(mac, APP_MOTION_SUMMARY, 10000));
    CHECK(event_alarms(from, 0) == 0 && sensor_app.sensor.pir.active);
#endif

    // At 300 s (5 min) after the last pulse (+105 s + 300 s = +405 s): 0xA2 (state=0) clears motion
    const pkt_t *a0 = alarm_from(mac, APP_EVENT, 300000);
    CHECK(a0 && a0->p[8 + 14] == 0 && !sensor_app.sensor.pir.active);

    // Dual-slot OTA updates sensor-motion-v1 into Slot B while preserving SENSOR_MOTION_V1 in NV and PIR power on
    CHECK(stage() == 0);
    short_press();
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(500);
    CHECK(sn->slot == 1 && running_version() == 11 && sensor_app.sensor.cfg.type == SENSOR_MOTION_V1);
    CHECK(sn->event_power);

    // Unjoined + sleeping battery sensor powers down the PIR front-end (DIO11 low) until button press
    CHECK(say("leave", "ok", 100));
    CHECK(say("sleep", "ok", 100));
    run(50);
    CHECK(!sn->event_power);
    host_input(sn, INPUT_BUTTON, true);
    run(80);
    CHECK(sn->event_power);
    host_input(sn, INPUT_BUTTON, false);
    run(80);
}

static size_t count_ota_ok(size_t from)
{
    size_t n = 0;
    pump_host();
    for (size_t i = from; i < n_got; i++) {
        if (got[i].cmd == HOST_OWS_RSP && got[i].n >= 10 && got[i].p[0] == OWS_SUB_OTA_DONE &&
            got[i].p[9] == OTA_DONE_OK) {
            n++;
        }
    }
    return n;
}

// Two sensors whose reports overlap on the air: the resends must drift apart, so that the host gets both
static void test_two_reports_at_once(void)
{
    static sensor_app_t sensor2_app;
    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor1", &sensor_app, HOST_APP(sensor));
    host_dev_t *sn2 = host_add("sensor2", &sensor2_app, HOST_APP(sensor));
    sn->has_mac = sn2->has_mac = true;
    memcpy(sn->mac, "77AAA001", 8);
    memcpy(sn2->mac, "77AAA002", 8);
    host_boot(gw);
    host_boot(sn);
    host_boot(sn2);
    host_run(100);
    handshake();
    pair(false);
    run(10000);
    CHECK(call(HOST_SET_SCAN, "\x01", 1) != NULL);
    host_console_send(sn2, (const uint8_t *)"join\r\n", 6);
    CHECK(wait_host(HOST_SCAN_RESULT, 15000) != NULL);
    CHECK(call(HOST_GET_R1, "77AAA0020123456789ABCDEF", 24) != NULL);
    CHECK(call(HOST_SET_SCAN, "\x00", 1) != NULL);
    CHECK(call(HOST_VERIFY_SENSOR, "77AAA002\xff\x04", 10) != NULL);
    run(15000);
    CHECK(sensor2_app.sensor.state == SENSOR_JOINED);

    // An ACK has only the frame's number: here both count alike, and each would take the other's ACK for its own
    sensor2_app.sensor.seq += 100;

    bool level = false;
    static const uint16_t short2[] = {2, 5};  // sensor 1 has 1; 5 has the same two low bits
    for (int k = 0; k < 2; k++) {
        gw_app.gw.sensors[1].short_addr = sensor2_app.sensor.short_addr = short2[k];
        int lost = 0, rounds = 0;
        for (int d = -75; d <= 75; d += 5, rounds++) {  // a report is 81 ms long
            size_t from = n_got;
            level = !level;
            host_input(d < 0 ? sn : sn2, INPUT_EVENT, level);
            run((uint32_t)(d < 0 ? -d : d));
            host_input(d < 0 ? sn2 : sn, INPUT_EVENT, level);
            run(8000);
            lost += !alarms_since(from, (const uint8_t *)"77AAA001", APP_EVENT) +
                    !alarms_since(from, (const uint8_t *)"77AAA002", APP_EVENT);
        }
        if (lost) {
            fprintf(stderr, "short addresses 1 and %u: %d of %d reports lost\n", short2[k], lost, 2 * rounds);
        }
        CHECK(lost <= 1);  // by chance all 8 sends of a pair may meet: about 3 reports in 10000
    }
}

// Multi-sensor batch & wildcard fleet OTA (TASK-16): two sensors on the same radio air short-pressed back-to-back
// update cleanly one after the other without block collisions or extra button presses.
static void test_ota_multi_sensor_and_wildcard(void)
{
    static sensor_app_t sensor2_app;
    host_dev_t *sn2;
    uint8_t o[8 + OTA_OFFER_LEN];

    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor1", &sensor_app, HOST_APP(sensor));
    sn2 = host_add("sensor2", &sensor2_app, HOST_APP(sensor));
    sn->slots = sn2->slots = true;
    sn->has_mac = sn2->has_mac = true;
    memcpy(sn->mac, "77AAA001", 8);
    memcpy(sn2->mac, "77AAA002", 8);
    size_t old_len = make_image(0, img_old, 10, 6000, 0, true);
    host_install_slot(sn, 0, img_old, old_len);
    host_install_slot(sn2, 0, img_old, old_len);

    memset(&host_ota, 0, sizeof host_ota);
    for (int s = 0; s < 2; s++) {
        host_ota.len[s] = make_image(s, img_new[s], 11, 6000, 0, false);
        host_ota.img[s] = img_new[s];
    }
    host_ota.corrupt_at = -1;

    host_boot(gw);
    host_boot(sn);
    host_boot(sn2);
    host_run(100);
    handshake();
    uint8_t fl[4] = {0, 0, 0, GW_FLAG_OTA};
    CHECK(ows_call(OWS_SUB_FLAGS, fl, 4) != NULL);

    // Pair sensor 1 ("77AAA001") and sensor 2 ("77AAA002")
    pair(false);
    run(10000);
    CHECK(call(HOST_SET_SCAN, "\x01", 1) != NULL);
    host_console_send(sn2, (const uint8_t *)"join\r\n", 6);
    const pkt_t *sr = wait_host(HOST_SCAN_RESULT, 15000);
    CHECK(sr && !memcmp(sr->p + 1, "77AAA002", 8));
    uint8_t tok[24];
    memcpy(tok, "77AAA0020123456789ABCDEF", 24);
    CHECK(call(HOST_GET_R1, tok, sizeof tok) != NULL);
    CHECK(call(HOST_SET_SCAN, "\x00", 1) != NULL);
    CHECK(call(HOST_VERIFY_SENSOR, "77AAA002\xff\x04", 10) != NULL);
    run(10000);
    CHECK(sensor2_app.sensor.state == SENSOR_JOINED && sensor_count() == 2);

    // 1. Batch-stage BOTH MACs, then walk over and short-press BOTH sensors 1 s apart!
    ota_offer_payload(o, (const uint8_t *)"77AAA001");
    const pkt_t *r1 = ows_call(OWS_SUB_OTA_OFFER, o, sizeof o);
    ota_offer_payload(o, (const uint8_t *)"77AAA002");
    const pkt_t *r2 = ows_call(OWS_SUB_OTA_OFFER, o, sizeof o);
    CHECK(r1 && r1->p[1] == 0 && r2 && r2->p[1] == 0);

    size_t done_from = n_got;
    short_press();
    run(1500);
    host_input(sn2, INPUT_BUTTON, true);
    run(300);
    host_input(sn2, INPUT_BUTTON, false);

    // Run virtual air: sensor 1 updates to v11 (Slot B), then sensor 2's open 5-min OTA window picks up C0 and updates!
    for (int step = 0; step < 240 && count_ota_ok(done_from) < 2; step++) {
        run(1000);
    }
    CHECK(count_ota_ok(done_from) == 2);
    run(5000);
    CHECK(sn->slot == 1 && header_of(sn->flash + SLOT_B_BASE)->version == 11);
    CHECK(sn2->slot == 1 && header_of(sn2->flash + SLOT_B_BASE)->version == 11);
    CHECK(!gw_app.gw.ota.staged);
    run(61000);  // confirm v11 on both sensors before starting v12 (#19)

    // 2. Wildcard "********" wave to v12 (Slot A): even if sn2 is still finishing post-reboot polls (refusing with
    // "no window" before its button is pressed), pressing sn2's button sends A1 check-in and updates both to v12!
    for (int s = 0; s < 2; s++) {
        host_ota.len[s] = make_image(s, img_new[s], 12, 6000, 0, false);
        host_ota.img[s] = img_new[s];
    }
    ota_offer_payload(o, (const uint8_t *)"********");
    const pkt_t *rw = ows_call(OWS_SUB_OTA_OFFER, o, sizeof o);
    CHECK(rw && rw->p[1] == 0);
    done_from = n_got;
    short_press();
    run(1500);
    host_input(sn2, INPUT_BUTTON, true);
    run(300);
    host_input(sn2, INPUT_BUTTON, false);
    for (int step = 0; step < 240 && count_ota_ok(done_from) < 2; step++) {
        run(1000);
    }
    CHECK(count_ota_ok(done_from) == 2);
    run(5000);
    CHECK(sn->slot == 0 && header_of(sn->flash + SLOT_A_BASE)->version == 12);
    CHECK(sn2->slot == 0 && header_of(sn2->flash + SLOT_A_BASE)->version == 12);
}

// TASK-19: Runtime DIY sensor-type & pin-profile configuration in OWNV (NV_CFG 0x21) across reboots and dual-slot OTA.
static void test_repurposed_diy_profile_and_ota(void)
{
    nvstore_t nv;
    uint16_t cfg_len = 0;

    boot_ota_world(GW_FLAG_OTA);
    sn->battery = true;
    // On wyze_contact_v1, DIO7 open/dry is high (un-inverted board logical level = true); shorted to GND is false.
    host_input(sn, INPUT_EVENT, true);
    host_boot(sn);
    run(350);

    // Apply built-in resistive water-leak profile: type 03, invert 1, pull up, debounce 100 ms.
    CHECK(say("profile leak", "ok", 100));
    CHECK(sn->event_invert && sn->event_pull == BOARD_PULL_UP && sensor_app.event_debounce_ms == 100);
    CHECK(sensor_app.sensor.cfg.type == SENSOR_LEAK_V2 && sensor_app.sensor.state_byte == 0);
    CHECK(say("cfg", "cfg type 03 invert 1 pull up debounce 100", 100));
    CHECK(say("info", "invert 1 pull up debounce 100", 100));
    host_nv(sn, &nv);
    CHECK(nv_open(&nv));
    const uint8_t *raw = nv_find(&nv, 0x21, 0, &cfg_len);
    CHECK(raw && cfg_len == 8 && raw[0] == SENSOR_LEAK_V2 && raw[1] == 1 && raw[2] == BOARD_PULL_UP && raw[4] == 100);

    // Pair with gateway: initial A1 status reports sensor_type 0x03 and state 0 (dry).
    pair_as(false, SENSOR_LEAK_V2);
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    const pkt_t *st = alarm_from(mac, APP_STATUS, 5000);
    CHECK(st && st->p[8 + 9] == SENSOR_LEAK_V2 && st->p[8 + 14] == 0);
    run(10000);

    // A 60 ms splash glitch (< 100 ms custom debounce, even though > 40 ms default) is ignored!
    size_t from = n_got;
    host_input(sn, INPUT_EVENT, false);
    run(60);
    host_input(sn, INPUT_EVENT, true);
    run(2000);
    CHECK(event_alarms(from, 1) == 0 && event_alarms(from, 0) == 0);

    // Sustained water across DIO7 and GND (>= 100 ms) sends 0xEA leak alarm (wet = 1); drying sends wet = 0.
    host_input(sn, INPUT_EVENT, false);
    const pkt_t *wet = alarm2_from(mac, 3000);
    CHECK(wet && wet->p[9] == SENSOR_LEAK_V2 && wet->p[14] == ALARM2_SUBTYPE_LEAK && wet->p[15] == 1 &&
          wet->p[16] == 0 && wet->p[17] == 0);
    host_input(sn, INPUT_EVENT, true);
    const pkt_t *dry = alarm2_from(mac, 3000);
    CHECK(dry && dry->p[9] == SENSOR_LEAK_V2 && dry->p[14] == ALARM2_SUBTYPE_LEAK && dry->p[15] == 0 &&
          dry->p[16] == 0 && dry->p[17] == 0);
    run(2000);

    // Reboot sensor: host_boot resets HAL pin state, proving sensor_app_init restores NV_CFG (0x21) before sampling.
    host_boot(sn);
    run(500);
    CHECK(sn->event_invert && sn->event_pull == BOARD_PULL_UP && sensor_app.event_debounce_ms == 100);
    CHECK(sensor_app.sensor.cfg.type == SENSOR_LEAK_V2 && sensor_app.sensor.state_byte == 0);

    // Dual-slot OTA from Slot A (v10) to Slot B (v11) preserves the custom DIY leak profile in Page 30 OWNV!
    CHECK(stage() == 0);
    // 60 ms button press still triggers short press (INPUT_BUTTON keeps 40 ms debounce despite 100 ms event debounce).
    host_input(sn, INPUT_BUTTON, true);
    run(60);
    host_input(sn, INPUT_BUTTON, false);
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(1000);
    CHECK(sn->slot == 1 && running_version() == 11);
    CHECK(sn->event_invert && sn->event_pull == BOARD_PULL_UP && sensor_app.event_debounce_ms == 100);
    CHECK(sensor_app.sensor.cfg.type == SENSOR_LEAK_V2);
    host_input(sn, INPUT_EVENT, false);
    const pkt_t *wet_after_ota = alarm2_from(mac, 5000);
    CHECK(wet_after_ota && wet_after_ota->p[9] == SENSOR_LEAK_V2 && wet_after_ota->p[14] == ALARM2_SUBTYPE_LEAK &&
          wet_after_ota->p[15] == 1);
    host_input(sn, INPUT_EVENT, true);
    run(3000);

    // Leaving and resetting profile to default deletes NV_CFG (0x21) cleanly; individual commands also validate args.
    CHECK(!say("profile contact", "ok", 100));  // refused while joined to a different sensor_type
    CHECK(say("leave", "ok", 100));
    CHECK(say("invert 0", "ok", 100) && !sn->event_invert);
    CHECK(say("pull none", "ok", 100) && sn->event_pull == BOARD_PULL_NONE);
    CHECK(say("debounce 250", "ok", 100) && sensor_app.event_debounce_ms == 250);
    CHECK(say("type contact", "ok", 100) && sensor_app.sensor.cfg.type == SENSOR_CONTACT_V1);
    CHECK(say("debounce 9999", "error", 100));
    CHECK(say("pull bogus", "error", 100));
    CHECK(say("invert 2", "error", 100));
    CHECK(say("profile default", "ok", 100));
    CHECK(!sn->event_invert && sn->event_pull == INPUT_PULL_DEFAULT && sensor_app.event_debounce_ms == 0);
    host_nv(sn, &nv);
    CHECK(nv_open(&nv) && nv_find(&nv, 0x21, 0, &cfg_len) == NULL);
}

// The battery under load (#75): a weak cell reads 3.0 V at rest and sags while a frame goes out. The reports carry
// the loaded reading (byte 11, 1/32 V; a report is built before its own frame, so it carries the frames' before it),
// the low-battery flag (byte 12) rises after 3 loaded readings below 2.625 V, and a fresh cell (>= 2.8 V loaded)
// clears it. Alarm payload: p[8 + 11] / p[8 + 12].
static void test_battery_under_load(void)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    const pkt_t *r;
    boot_world();
    handshake();
    sn->flash_sag_mv = 400;  // the battery under a flash write: the pairing saves the join
    pair(false);
    CHECK(alarm_from(mac, APP_EVENT, 5000) && alarm_from(mac, APP_STATUS, 5000));
    CHECK(say("bat", "flash 2600 min 2600", 100));
    sn->flash_sag_mv = 0;
    run(15000);

    CHECK(say("event 1", "ok", 100));  // a good cell: 3.0 V under load too
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 11] == 96 && r->p[8 + 12] == 0);
    run(15000);

    sn->tx_sag_mv = 500;  // a weak one: 2.5 V while sending, still 3.0 V at rest
    CHECK(say("event 0", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 11] == 96);  // built before its frame: the earlier reading
    run(15000);
    for (int i = 0; i < 2; i++) {  // a report is one frame here: 3 low frames take 3 reports
        CHECK(say(i % 2 ? "event 0" : "event 1", "ok", 100));
        r = alarm_from(mac, APP_EVENT, 5000);
        CHECK(r && r->p[8 + 11] == 80 && r->p[8 + 12] == 0);  // 2.5 V under load, not low yet
        run(15000);
    }
    CHECK(say("bat", "bat idle 3000 loaded 2500 low 1 last 2500", 100));
    CHECK(say("event 1", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 11] == 80 && r->p[8 + 12] == 1);  // after the third low frame: low
    run(15000);

    sn->tx_sag_mv = 100;  // a new cell: 2.9 V under load
    CHECK(say("event 0", "ok", 100));
    CHECK(alarm_from(mac, APP_EVENT, 5000) != NULL);
    run(15000);
    CHECK(say("event 1", "ok", 100));
    r = alarm_from(mac, APP_EVENT, 5000);
    CHECK(r && r->p[8 + 11] == 92 && r->p[8 + 12] == 0);  // 2.9 V, and the flag cleared
    sn->tx_sag_mv = 0;
}

// The highest warning level there is still lets a new cell clear the flag; an earlier version took 3200 mV (#208)
static void test_low_battery_clears(void)
{
    static const uint8_t cfg[8] = {0, 0, 0x80, 0x0C};  // low_bat_warn_mv 3200
    boot_world();
    handshake();
    pair(false);
    CHECK(nv_write(&sensor_app.nv, 0x21, 1, cfg, sizeof cfg));  // NV_CFG
    host_boot(sn);
    CHECK(sensor_app.low_bat_warn_mv == 2700);
    sn->tx_sag_mv = 400;  // 2.6 V
    run(15000);
    for (int i = 0; i < 4; i++) {
        CHECK(say(i % 2 ? "event 0" : "event 1", "ok", 100));
        run(5000);
    }
    CHECK(sensor_app.sensor.low_battery);
    sn->tx_sag_mv = 100;  // a new cell: 2.9 V
    run(30000);
    CHECK(say("event 1", "ok", 100));
    run(5000);
    CHECK(!sensor_app.sensor.low_battery);
}

static const pkt_t *find_ows_event(size_t from, uint8_t sub)
{
    for (size_t i = from; i < n_got; i++) {
        if (got[i].cmd == HOST_OWS_RSP && got[i].n >= 1 && got[i].p[0] == sub) {
            return &got[i];
        }
    }
    return NULL;
}

static void test_ows_sensor_info(void)
{
    boot_world();
    handshake();
    CHECK(say("type contact", "ok", 200));
    // 1. Flag off (R3): pairing and normal A1 emit no OWS_SUB_SENSOR_INFO
    const pkt_t *r0 = ows_call(OWS_SUB_FLAGS, "\0\0\0\0", 4);
    CHECK(r0 && r0->p[4] == 0);
    size_t pk0 = n_got;
    pair_as(false, SENSOR_CONTACT_V1);
    run(2500);
    CHECK(!sensor_app.sensor.gw_ours);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_INFO) == NULL);

    // 2. Turn ANNOUNCE on and request info via OWS_SUB_REQ_SENSOR_INFO (8-byte MAC): next A1 -> B0 latches gw_ours and
    // triggers 0xC4
    const pkt_t *rf = ows_call(OWS_SUB_FLAGS, "\0\0\0\x08", 4);  // GW_FLAG_ANNOUNCE
    CHECK(rf && rf->p[4] == GW_FLAG_ANNOUNCE);
    const pkt_t *rr_bad = ows_call(OWS_SUB_REQ_SENSOR_INFO, "UNKNOWN1", 8);
    CHECK(rr_bad && rr_bad->n >= 2 && rr_bad->p[1] == GW_CCFG_REFUSED);
    const pkt_t *rr = ows_call(OWS_SUB_REQ_SENSOR_INFO, sensor_app.sensor.cfg.mac, 8);
    CHECK(rr && rr->n >= 2 && rr->p[1] == 0);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(5000);
    CHECK(sensor_app.sensor.gw_ours);
    const pkt_t *info = find_ows_event(pk0, OWS_SUB_SENSOR_INFO);
    CHECK(info != NULL && info->n == 32);
    if (info && info->n == 32) {
        CHECK(info->p[9] == APP_OWS_INFO);
        CHECK(!memcmp(info->p + 10, sensor_app.sensor.cfg.mac, 8));
        CHECK(info->p[18] == 0x01);
        uint32_t brd =
            (uint32_t)info->p[25] << 24 | (uint32_t)info->p[26] << 16 | (uint32_t)info->p[27] << 8 | info->p[28];
        CHECK(brd != 0);
    }

    // 3. Short-press / console "ota" emits OWS_SUB_SENSOR_INFO with ota_window bit (1 << 4), secured bit (1 << 5) = 0
    pk0 = n_got;
    CHECK(say("ota", "ok", 200));
    run(9000);
    const pkt_t *info2 = find_ows_event(pk0, OWS_SUB_SENSOR_INFO);
    CHECK(info2 != NULL && info2->n == 32 && (info2->p[19] & (1u << 4)) && !(info2->p[19] & (1u << 5)));

    // 4. Pair with a network key loaded -> APP_OWS_INFO reports secured bit (1 << 5) = 1
    boot_ota_world(GW_FLAG_ANNOUNCE);
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair(false);
    run(15000);
    const pkt_t *rr2 = ows_call(OWS_SUB_REQ_SENSOR_INFO, sensor_app.sensor.cfg.mac, 8);
    CHECK(rr2 && rr2->n >= 2 && rr2->p[1] == 0);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(5000);
    const pkt_t *info3 = find_ows_event(pk0, OWS_SUB_SENSOR_INFO);
    CHECK(info3 != NULL && info3->n == 32 && (info3->p[19] & (1u << 5)));
}

static void test_ack_frame_pending(void)
{
    boot_ota_world(GW_FLAG_ANNOUNCE | GW_FLAG_OTA);
    // Default sensor_launchpad type is SENSOR_CONTACT_V2 (0x0E): tests both FP=1 on A2 and B0_REQ_INFO on v2!
    pair(false);
    run(10000);

    // 1. Plain A2 with nothing queued: gateway sets FP=0 -> sensor does NOT send an extra DATA_REQ poll
    uint32_t acks_before = sensor_app.sensor.acks;
    CHECK(say("event 1", "ok", 200));
    run(1500);
    CHECK(sensor_app.sensor.acks == acks_before + 1);

    // 2. Generic pending downlink + 0x25 queued together + single plain A2:
    //    MAC_ACK(FP=1) pulls the generic downlink, whose MAC_DATA(FP=1) immediately drains B0_REQ_INFO -> 0x24
    uint8_t dummy_cmd[16] = {0xB1, 1, 2, 3};
    CHECK(gw_queue_downlink(&gw_app.gw, sensor_app.sensor.short_addr, dummy_cmd, sizeof dummy_cmd));
    const pkt_t *rr = ows_call(OWS_SUB_REQ_SENSOR_INFO, sensor_app.sensor.cfg.mac, 8);
    CHECK(rr && rr->n >= 2 && rr->p[1] == 0);
    size_t pk0 = n_got;
    CHECK(say("event 0", "ok", 200));
    run(4000);
    bool any_pending = false;
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        any_pending |= gw_app.gw.pending[i].used;
    }
    CHECK(!any_pending);  // generic downlink was drained on the A2 wakeup
    const pkt_t *info = find_ows_event(pk0, OWS_SUB_SENSOR_INFO);
    CHECK(info != NULL && info->n == 32 && info->p[9] == APP_OWS_INFO);  // second downlink drained in same wakeup!

    // 3. Staged OTA offer + plain A2 (no A1, no button): gateway sets FP=1 -> sensor polls -> takes offer & finishes OTA!
    CHECK(stage() == 0);
    CHECK(say("event 1", "ok", 200));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(500);
    CHECK(strstr(sn_text, "ota offer 11, slot B, 9000 bytes: taken") != NULL);
    CHECK(sn->resets == 1 && sn->slot == 1 && running_version() == 11);
    CHECK(slot_holds(1, img_new[1], host_ota.len[1]));
}

static const pkt_t *queue_sensor_cmd(uint8_t seq, uint8_t op, uint8_t flags, const void *data, uint8_t len)
{
    uint8_t p[12 + OWS_CMD_MAX_DATA];
    memcpy(p, sensor_app.sensor.cfg.mac, 8);
    p[8] = seq;
    p[9] = op;
    p[10] = flags;
    p[11] = len;
    if (len) {
        memcpy(p + 12, data, len);
    }
    return ows_call(OWS_SUB_SENSOR_CMD, p, (size_t)(12 + len));
}

static const pkt_t *find_cmd_rsp(size_t from, uint8_t seq, uint8_t op)
{
    for (size_t i = from; i < n_got; i++) {
        if (got[i].cmd == HOST_OWS_RSP && got[i].n >= 22 && got[i].p[0] == OWS_SUB_SENSOR_CMD_RSP &&
            got[i].p[17] == seq && got[i].p[18] == op) {
            return &got[i];
        }
    }
    return NULL;
}

static void test_ows_sensor_cmd(void)
{
    boot_ota_world(GW_FLAG_ANNOUNCE | GW_FLAG_OTA);
    pair(false);
    run(10000);

    // 0. Unknown MAC must be refused and leave gw->pending[] untouched
    {
        uint8_t bad[12] = {'N', 'O', 'S', 'U', 'C', 'H', '0', '1', 99, OWS_CMD_PING, 0, 0};
        const pkt_t *rb = ows_call(OWS_SUB_SENSOR_CMD, bad, sizeof bad);
        CHECK(rb && rb->p[1] == GW_CCFG_REFUSED);
        bool any = false;
        for (size_t i = 0; i < GW_MAX_PENDING; i++) {
            any |= gw_app.gw.pending[i].used;
        }
        CHECK(!any);
    }

    // 1. Queue 4 commands FIFO (PING + IDENTIFY + REQ_INFO + unknown op) and drain ALL 4 on ONE plain A2!
    const char *msg = "hello";
    uint8_t sec = 2;
    const pkt_t *q1 = queue_sensor_cmd(1, OWS_CMD_PING, 0, msg, 5);
    const pkt_t *q2 = queue_sensor_cmd(2, OWS_CMD_IDENTIFY, 0, &sec, 1);
    const pkt_t *q3 = queue_sensor_cmd(3, OWS_CMD_REQ_INFO, 0, NULL, 0);
    const pkt_t *q4 = queue_sensor_cmd(4, 0xFE, 0, NULL, 0);
    CHECK(q1 && q1->p[1] == GW_CCFG_OK);
    CHECK(q2 && q2->p[1] == GW_CCFG_OK);
    CHECK(q3 && q3->p[1] == GW_CCFG_OK);
    CHECK(q4 && q4->p[1] == GW_CCFG_OK);

    size_t pk0 = n_got;
    CHECK(say("event 1", "ok", 200));
    run(6000);
    pump_sensor();

    const pkt_t *r1 = find_cmd_rsp(pk0, 1, OWS_CMD_PING);
    CHECK(r1 && r1->p[19] == OWS_CMD_OK && r1->p[20] == 5 && !memcmp(r1->p + 21, "hello", 5));
    const pkt_t *r2 = find_cmd_rsp(pk0, 2, OWS_CMD_IDENTIFY);
    CHECK(r2 && r2->p[19] == OWS_CMD_OK && r2->p[20] == 0 && strstr(sn_text, "cmd identify") != NULL);
    const pkt_t *r3 = find_cmd_rsp(pk0, 3, OWS_CMD_REQ_INFO);
    CHECK(r3 && r3->p[19] == OWS_CMD_OK);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_INFO) != NULL);
    const pkt_t *r4 = find_cmd_rsp(pk0, 4, 0xFE);
    CHECK(r4 && r4->p[19] == OWS_CMD_UNSUPPORTED);

    // 1b. OWS_CMD_FLAG_NO_ACK executes the command (REQ_INFO -> 0x24) while suppressing APP_OWS_CMD_ACK (0x29)
    const pkt_t *qnoack = queue_sensor_cmd(7, OWS_CMD_REQ_INFO, OWS_CMD_FLAG_NO_ACK, NULL, 0);
    CHECK(qnoack && qnoack->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("event 0", "ok", 200));
    run(3000);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_INFO) != NULL);
    CHECK(find_cmd_rsp(pk0, 7, OWS_CMD_REQ_INFO) == NULL);

    // 2. Cancel queued commands via OWS_CMD_CANCEL -> next A2 triggers zero extra polls & zero responses
    const pkt_t *q5 = queue_sensor_cmd(5, OWS_CMD_PING, 0, "no", 2);
    const pkt_t *qc = queue_sensor_cmd(0, OWS_CMD_CANCEL, 0, NULL, 0);
    CHECK(q5 && q5->p[1] == GW_CCFG_OK && qc && qc->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    uint32_t acks_before = sensor_app.sensor.acks;
    CHECK(say("event 0", "ok", 200));
    run(1500);
    CHECK(sensor_app.sensor.acks == acks_before + 1);
    CHECK(find_cmd_rsp(pk0, 5, OWS_CMD_PING) == NULL);

    // 3. REBOOT: host receives 0x29 (OK) BEFORE the sensor resets cleanly
    uint32_t resets_before = sn->resets;
    const pkt_t *qr = queue_sensor_cmd(6, OWS_CMD_REBOOT, 0, NULL, 0);
    CHECK(qr && qr->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("event 1", "ok", 200));
    run(3000);
    pump_sensor();
    const pkt_t *rr = find_cmd_rsp(pk0, 6, OWS_CMD_REBOOT);
    CHECK(rr && rr->p[19] == OWS_CMD_OK);
    CHECK(sn->resets == resets_before + 1 && sn->booted);

    // 4. Downlink occupancy cap: at most GW_MAX_PENDING - 4 downlinks can be queued (reserving 4 slots for joins)
    for (uint8_t i = 0; i < GW_MAX_PENDING - 4; i++) {
        const pkt_t *qf = queue_sensor_cmd((uint8_t)(20 + i), OWS_CMD_PING, 0, NULL, 0);
        CHECK(qf && qf->p[1] == GW_CCFG_OK);
    }
    const pkt_t *qover = queue_sensor_cmd(99, OWS_CMD_PING, 0, NULL, 0);
    CHECK(qover && qover->p[1] == GW_CCFG_REFUSED);
    const pkt_t *qclear = queue_sensor_cmd(0, OWS_CMD_CANCEL, 0, NULL, 0);
    CHECK(qclear && qclear->p[1] == GW_CCFG_OK);

    // 5. Command queued mid-OTA must not interrupt OTA block fetches and must survive to run after OTA completes!
    CHECK(stage() == 0);
    CHECK(say("event 1", "ok", 200));
    while (host_ota.needs < 5) {
        run(200);
    }
    const pkt_t *qmid = queue_sensor_cmd(42, OWS_CMD_PING, 0, "after", 5);
    CHECK(qmid && qmid->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(5000);
    CHECK(sn->slot == 1 && running_version() == 11);
    // Boot A1 (or next A2) after reboot picks up the queued PING cleanly
    if (!find_cmd_rsp(pk0, 42, OWS_CMD_PING)) {
        CHECK(say("event 0", "ok", 200));
        run(3000);
    }
    const pkt_t *rmid = find_cmd_rsp(pk0, 42, OWS_CMD_PING);
    CHECK(rmid && rmid->p[19] == OWS_CMD_OK && rmid->p[20] == 5 && !memcmp(rmid->p + 21, "after", 5));
}

static void test_ows_sensor_rollback(void)
{
    boot_ota_world(GW_FLAG_ANNOUNCE | GW_FLAG_OTA);
    pair(false);
    run(10000);
    CHECK(sn->slot == 0 && running_version() == 10);

    // 1. Inactive slot is empty (0xFF) -> OWS_CMD_ROLLBACK must be refused without reset
    uint32_t resets_before = sn->resets;
    size_t pk0 = n_got;
    const pkt_t *q1 = queue_sensor_cmd(1, OWS_CMD_ROLLBACK, 0, NULL, 0);
    CHECK(q1 && q1->p[1] == GW_CCFG_OK);
    CHECK(say("event 1", "ok", 200));
    run(2000);
    const pkt_t *r1 = find_cmd_rsp(pk0, 1, OWS_CMD_ROLLBACK);
    CHECK(r1 && r1->p[19] == OWS_CMD_REFUSED);
    CHECK(sn->resets == resets_before && sn->slot == 0);

    // 2. Non-empty payload -> OWS_CMD_BAD_ARG
    pk0 = n_got;
    uint8_t extra = 1;
    const pkt_t *q2 = queue_sensor_cmd(2, OWS_CMD_ROLLBACK, 0, &extra, 1);
    CHECK(q2 && q2->p[1] == GW_CCFG_OK);
    CHECK(say("event 0", "ok", 200));
    run(2000);
    const pkt_t *r2 = find_cmd_rsp(pk0, 2, OWS_CMD_ROLLBACK);
    CHECK(r2 && r2->p[19] == OWS_CMD_BAD_ARG);
    CHECK(sn->resets == resets_before);

    // 3. Upgrade Slot A (v10) -> Slot B (v11) via OTA so both slots hold valid confirmed images
    CHECK(stage() == 0);
    CHECK(say("event 1", "ok", 200));
    CHECK(ota_result(120000) == OTA_DONE_OK);
    run(5000);
    CHECK(sn->slot == 1 && running_version() == 11);

    // 4. Battery below eff_ota_min_mv (default 1800 mV) -> refused without touching flash or resetting
    resets_before = sn->resets;
    sn->battery_mv = 1700;
    pk0 = n_got;
    const pkt_t *q3 = queue_sensor_cmd(3, OWS_CMD_ROLLBACK, 0, NULL, 0);
    CHECK(q3 && q3->p[1] == GW_CCFG_OK);
    CHECK(say("event 0", "ok", 200));
    run(2000);
    const pkt_t *r3 = find_cmd_rsp(pk0, 3, OWS_CMD_ROLLBACK);
    CHECK(r3 && r3->p[19] == OWS_CMD_REFUSED);
    CHECK(sn->resets == resets_before && sn->slot == 1);
    sn->battery_mv = 3000;

    // 5. Valid rollback: Slot B (v11) -> Slot A (v10), replies OK + [slot=0, ver=10] before reset
    pk0 = n_got;
    const pkt_t *q4 = queue_sensor_cmd(4, OWS_CMD_ROLLBACK, 0, NULL, 0);
    CHECK(q4 && q4->p[1] == GW_CCFG_OK);
    CHECK(say("event 1", "ok", 200));
    run(3000);
    pump_sensor();
    const pkt_t *r4 = find_cmd_rsp(pk0, 4, OWS_CMD_ROLLBACK);
    CHECK(r4 && r4->p[19] == OWS_CMD_OK && r4->p[20] == 5);
    if (r4 && r4->p[20] == 5) {
        CHECK(r4->p[21] == 0 && ows_get_be32(r4->p + 22) == 10u);
    }
    CHECK(sn->resets == resets_before + 1 && sn->booted);
    CHECK(sn->slot == 0 && running_version() == 10);
    // Old running slot (Slot B) header magic must be cleared to 0
    uint32_t slot_b_base = boot_slot_base(1);
    CHECK(sn->flash[slot_b_base] == 0 && sn->flash[slot_b_base + 1] == 0 && sn->flash[slot_b_base + 2] == 0 &&
          sn->flash[slot_b_base + 3] == 0);

    // 6. Second rollback must be refused now that Slot B is invalidated
    resets_before = sn->resets;
    pk0 = n_got;
    const pkt_t *q5 = queue_sensor_cmd(5, OWS_CMD_ROLLBACK, 0, NULL, 0);
    CHECK(q5 && q5->p[1] == GW_CCFG_OK);
    CHECK(say("event 0", "ok", 200));
    run(2000);
    const pkt_t *r5 = find_cmd_rsp(pk0, 5, OWS_CMD_ROLLBACK);
    CHECK(r5 && r5->p[19] == OWS_CMD_REFUSED);
    CHECK(sn->resets == resets_before && sn->slot == 0 && running_version() == 10);
}

static void test_secure_downlink_cmd(void)
{
    uint8_t f[127], ct[48];
    boot_world();
    handshake();
    push_net_key();
    pair(false);
    run(10000);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);

    // 1. Queued OWS_CMD_PING goes sealed over SL_FRAME and returns sealed CMD_RSP
    size_t pk0 = n_got;
    const pkt_t *st = queue_sensor_cmd(7, OWS_CMD_PING, 0, "sec", 3);
    CHECK(st && st->p[1] == GW_CCFG_OK);
    CHECK(say("event 1", "ok", 100));
    run(4000);
    const pkt_t *rsp = find_cmd_rsp(pk0, 7, OWS_CMD_PING);
    CHECK(rsp && rsp->p[19] == OWS_CMD_OK && rsp->p[20] == 3 && !memcmp(rsp->p + 21, "sec", 3));

    // 2. Forged unsealed APP_OWS_CMD sent directly to a secured sensor must be rejected
    pk0 = n_got;
    uint8_t forged_c6[9] = {APP_OWS_CMD, 8, OWS_CMD_PING, 0, 4, 'e', 'v', 'i', 'l'};
    size_t clen = app_encrypt(forged_c6, sizeof forged_c6, ct);
    size_t flen =
        mac_build_data(f, 0x55, gw_app.gw.pan, sensor_app.sensor.short_addr, gw_app.gw.short_addr, ct, clen, false);
    sensor_rx(&sensor_app.sensor, f, flen, sensor_app.now_ms);
    run(2000);
    CHECK(find_cmd_rsp(pk0, 8, OWS_CMD_PING) == NULL);

    // 3. Gateway restarts without K_net: SL_HELLO fails and enters backoff (sl.fails > 0, no tight spin)
    host_boot(gw);
    host_rx_init(&host_rx);
    run(500);
    handshake();
    CHECK(say("event 0", "ok", 100));
    run(10000);
    CHECK(sensor_app.sensor.sl.fails >= 2);
}

// Wyze Sense Leak Sensor V2 (wyze_leak): 3-pin leak/probe/probe_present inputs, DIO11 floating-pin buffer gating,
// +12 dBm default TX power & txpower command, pulsed DIO7 duty-cycling (pulse <ms>), and HOST_ALARM2 (0x5355) flow.
static void test_leak_v2_app(void)
{
    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sniff = host_add("sniffer", &sniffer_app, HOST_APP(sniffer));

    sn->battery = true;
    sn->no_input[INPUT_PROBE_EVENT] = false;
    sn->no_input[INPUT_PROBE_PRESENT] = false;
    sn->default_tx_power = RADIO_TX_POWER_12DBM;
    host_boot(gw);
    host_boot(sn);
    host_boot(sniff);
    run(350);
    handshake();

    // 1. At boot with no external probe plugged in, DIO11 buffer is disabled and TX power defaults to +12 dBm.
    CHECK(!sn->probe_enabled);
    CHECK(sn->tx_power == RADIO_TX_POWER_12DBM);
    CHECK(say("txpower", "txpower 12 (default)", 100));
    CHECK(say("type leak", "ok", 100));
    CHECK(sensor_app.sensor.cfg.type == SENSOR_LEAK_V2 && sensor_app.sensor.cfg.fw_version == 0x06);

    // 2. Pair as leak sensor: emits initial 0xEA (dry, no probe) followed by 0xA1 (state_byte = 0).
    pair_as(false, SENSOR_LEAK_V2);
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    const pkt_t *init_ea = alarm2_from(mac, 5000);
    CHECK(init_ea && init_ea->p[9] == SENSOR_LEAK_V2 && init_ea->p[14] == ALARM2_SUBTYPE_LEAK);
    CHECK(init_ea && init_ea->p[15] == 0 && init_ea->p[16] == 0 && init_ea->p[17] == 0);
    const pkt_t *init_a1 = alarm_from(mac, APP_STATUS, 5000);
    CHECK(init_a1 && init_a1->p[8 + 9] == SENSOR_LEAK_V2 && init_a1->p[8 + 14] == 0);
    run(2000);

    // 3. Floating noise on INPUT_PROBE_EVENT while unplugged is ignored (DIO11 disabled, no 0xEA emitted).
    size_t before = n_got;
    host_input(sn, INPUT_PROBE_EVENT, true);
    run(500);
    host_input(sn, INPUT_PROBE_EVENT, false);
    run(500);
    size_t ea_count = 0;
    for (size_t i = before; i < n_got; i++) {
        if (got[i].cmd == HOST_ALARM2) {
            ea_count++;
        }
    }
    CHECK(ea_count == 0 && !sn->probe_enabled);

    // 4. Main leak wet -> 0xEA (wet=1, probe_wet=0, probe_avail=0).
    host_input(sn, INPUT_EVENT, true);
    const pkt_t *ea = alarm2_from(mac, 3000);
    CHECK(ea && ea->p[15] == 1 && ea->p[16] == 0 && ea->p[17] == 0);
    run(500);

    // 5. Plug in external probe -> enables DIO11 buffer & emits 0xEA (probe_avail=1).
    host_input(sn, INPUT_PROBE_PRESENT, true);
    ea = alarm2_from(mac, 3000);
    CHECK(sn->probe_enabled && ea && ea->p[15] == 1 && ea->p[16] == 0 && ea->p[17] == 1);
    run(500);

    // 6. External probe gets wet -> emits 0xEA (wet=1, probe_wet=1, probe_avail=1).
    host_input(sn, INPUT_PROBE_EVENT, true);
    ea = alarm2_from(mac, 3000);
    CHECK(ea && ea->p[15] == 1 && ea->p[16] == 1 && ea->p[17] == 1);
    run(500);

    // 7. Unplug external probe -> disables DIO11 buffer & clears probe_wet/probe_avail in 0xEA.
    host_input(sn, INPUT_PROBE_PRESENT, false);
    ea = alarm2_from(mac, 3000);
    CHECK(!sn->probe_enabled && ea && ea->p[15] == 1 && ea->p[16] == 0 && ea->p[17] == 0);
    run(500);

    // 8. Console leak command + txpower / pulse commands and NV persistence across reboot.
    CHECK(say("leak 1 1 1", "ok", 100));
    ea = alarm2_from(mac, 3000);
    CHECK(ea && ea->p[15] == 1 && ea->p[16] == 1 && ea->p[17] == 1);
    run(500);
    CHECK(say("txpower 10", "ok", 100) && sn->tx_power == RADIO_TX_POWER_10DBM);
    CHECK(say("txpower 14", "error", 100) && sn->tx_power == RADIO_TX_POWER_10DBM);
    CHECK(say("txpower 99", "error", 100));
    CHECK(say("pulse 100", "error", 100));
    CHECK(say("pulse 2000", "ok", 100) && sensor_app.event_pulse_ms == 2000);
    CHECK(say("cfg", "txpower 10 pulse 2000", 100));
    CHECK(say("info", "txpower 10 pulse 2000", 100));

    host_boot(sn);
    run(500);
    CHECK(sn->tx_power == RADIO_TX_POWER_10DBM && sensor_app.event_pulse_ms == 2000);
    CHECK(say("txpower default", "ok", 100) && sn->tx_power == RADIO_TX_POWER_12DBM);

    // 9. Pulsed DIO7 sleep: after console sleeps, DIO7 powers down & IRQs mask; a dry transition while DIO7 is off
    // is caught on the next 2 s wake pulse, debounced, reported via 0xEA, and then DIO7 returns to sleep.
    CHECK(say("sleep", "ok", 100));
    run(200);
    CHECK(!host_console_awake(sn) && !sn->event_power && !sn->event_irq_enabled);
    host_input(sn, INPUT_EVENT, false);  // water clears while DIO7 is off (no IRQ wakeup)
    ea = alarm2_from(mac, 4000);
    CHECK(ea && ea->p[15] == 0 && ea->p[16] == 0 && ea->p[17] == 0);
    run(500);
    CHECK(!sn->event_power && !sn->event_irq_enabled);

    // 10. Secured link: re-pair with K_net; sealed 0xEA is forwarded, forged unsealed 0xEA is dropped.
    host_boot(sn);
    run(500);
    CHECK(say("pulse 0", "ok", 100));
    push_net_key();
    pair_as(false, SENSOR_LEAK_V2);
    run(10000);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);
    CHECK(say("leak 1 0 0", "ok", 100));
    ea = alarm2_from(mac, 3000);
    CHECK(ea && ea->p[15] == 1 && ea->p[16] == 0 && ea->p[17] == 0);

    size_t pk0 = n_got;
    uint8_t forged[20] = {APP_ALARM2};
    memcpy(forged + 1, mac, 8);
    forged[9] = SENSOR_LEAK_V2;
    forged[10] = 0x09;
    forged[11] = 0x16;
    forged[12] = 0x5E;
    forged[13] = 0x00;
    forged[14] = ALARM2_SUBTYPE_LEAK;
    forged[15] = 0;  // forged "dry"
    forged[18] = 0x00;
    forged[19] = 0x99;
    uint8_t ct[32], f[127];
    size_t clen = app_encrypt(forged, sizeof forged, ct);
    size_t flen =
        mac_build_data(f, 0x77, gw_app.gw.pan, gw_app.gw.short_addr, sensor_app.sensor.short_addr, ct, clen, false);
    gw_rx(&gw_app.gw, f, flen, -40);
    run(500);
    bool forged_forwarded = false;
    for (size_t i = pk0; i < n_got; i++) {
        if (got[i].cmd == HOST_ALARM2 && got[i].n >= 16 && !memcmp(got[i].p + 1, mac, 8) && got[i].p[15] == 0) {
            forged_forwarded = true;
        }
    }
    CHECK(!forged_forwarded);
}

// Wyze Sense Climate Sensor V2 (wyze_climate): power-gated SHTC3 (DIO11), 27 s non-blocking sampling,
// 0.5 degC / 3 % threshold reporting (0xE8), +12 dBm default TX power, and live console "climate" read.
static void test_climate_v2_app(void)
{
    host_reset();
    n_got = sn_len = 0;
    host_rx_init(&host_rx);
    gw = host_add("gateway", &gw_app, HOST_APP(gateway));
    sn = host_add("sensor", &sensor_app, HOST_APP(sensor));
    sniff = host_add("sniffer", &sniffer_app, HOST_APP(sniffer));

    sn->battery = true;
    sn->no_input[INPUT_EVENT] = true;
    sn->has_climate = true;
    sn->climate_centi_c = 2235;
    sn->climate_humidity = 48;
    sn->default_tx_power = RADIO_TX_POWER_12DBM;
    host_boot(gw);
    host_boot(sn);
    host_boot(sniff);
    run(350);
    handshake();

    // 1. Default TX power is +12 dBm; switch to climate type, take boot SHTC3 reading, and verify DIO11 powered off.
    CHECK(sn->tx_power == RADIO_TX_POWER_12DBM);
    CHECK(say("type climate", "ok", 100));
    CHECK(sensor_app.sensor.cfg.type == SENSOR_CLIMATE_V2 && sensor_app.sensor.cfg.fw_version == 0x0F);
    run(100);
    CHECK(sn->climate_reads >= 1 && !sn->climate_powered);
    CHECK(say("climate", "climate 22.35 C 48%", 100));
    CHECK(!sn->climate_powered);

    // 2. Pair as climate sensor: sends A1 then initial E8 carrying the live 22.35 C / 48% SHTC3 reading.
    pair_as(false, SENSOR_CLIMATE_V2);
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    const pkt_t *st = alarm_from(mac, APP_STATUS, 5000);
    CHECK(st && st->p[8 + 9] == SENSOR_CLIMATE_V2);
    const pkt_t *init_e8 = alarm_from(mac, APP_CLIMATE, 5000);
    CHECK(init_e8 && init_e8->p[8 + 9] == SENSOR_CLIMATE_V2 && init_e8->p[8 + 14] == 22 && init_e8->p[8 + 15] == 35 &&
          init_e8->p[8 + 16] == 48);
    run(1000);

    // 3. Small drift (< 0.5 C and < 3% RH) after 27 s triggers an SHTC3 sample (and powers DIO11 back off) but no E8.
    unsigned reads_before = sn->climate_reads;
    size_t got_before = n_got;
    sn->climate_centi_c = 2270;
    sn->climate_humidity = 50;
    run(28000);
    CHECK(sn->climate_reads > reads_before && !sn->climate_powered);
    bool got_e8 = false;
    for (size_t i = got_before; i < n_got; i++) {
        if (got[i].cmd == HOST_ALARM && got[i].n > 22 && got[i].p[8] == APP_CLIMATE) {
            got_e8 = true;
        }
    }
    CHECK(!got_e8);

    // 4. Temperature move >= 0.5 C triggers E8 on the next 27 s sample.
    sn->climate_centi_c = 2300;
    const pkt_t *e8_t = alarm_from(mac, APP_CLIMATE, 29000);
    CHECK(e8_t && e8_t->p[8 + 14] == 23 && e8_t->p[8 + 15] == 0 && e8_t->p[8 + 16] == 50 && !sn->climate_powered);

    // 5. Humidity move >= 3% triggers E8 on the next 27 s sample.
    sn->climate_humidity = 54;
    const pkt_t *e8_h = alarm_from(mac, APP_CLIMATE, 29000);
    CHECK(e8_h && e8_h->p[8 + 14] == 23 && e8_h->p[8 + 15] == 0 && e8_h->p[8 + 16] == 54 && !sn->climate_powered);

    // 6. Simulated I2C/CRC failure powers DIO11 off cleanly and reports "climate error" on demand.
    sn->climate_fail = true;
    CHECK(say("climate", "climate error", 100));
    CHECK(!sn->climate_powered);
    sn->climate_fail = false;
}

static void test_ows_sensor_cfg(void)
{
    boot_ota_world(GW_FLAG_ANNOUNCE | GW_FLAG_OTA);
    pair(false);
    run(10000);

    // 1. CFG_LIST returns 1-byte compact TLV headers; pagination by start_id works.
    const pkt_t *ql = queue_sensor_cmd(10, OWS_CMD_CFG_LIST, 0, NULL, 0);
    CHECK(ql && ql->p[1] == GW_CCFG_OK);
    size_t pk0 = n_got;
    CHECK(say("event 1", "ok", 200));
    run(3000);
    const pkt_t *rl = find_cmd_rsp(pk0, 10, OWS_CMD_CFG_LIST);
    CHECK(rl && rl->p[19] == OWS_CMD_OK && rl->p[20] >= 9);
    CHECK(rl && rl->p[21] == OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TYPE));

    uint8_t start_id = OWS_CFG_HEARTBEAT_SEC;
    const pkt_t *ql2 = queue_sensor_cmd(11, OWS_CMD_CFG_LIST, 0, &start_id, 1);
    CHECK(ql2 && ql2->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("event 0", "ok", 200));
    run(3000);
    const pkt_t *rl2 = find_cmd_rsp(pk0, 11, OWS_CMD_CFG_LIST);
    CHECK(rl2 && rl2->p[19] == OWS_CMD_OK && rl2->p[20] == 3);
    CHECK(rl2 && rl2->p[21] == OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC));

    // 2. CFG_SET packs DIY Leak (external 1M pull-up -> pull=none) + power/heartbeat/bat_debug in ONE 0xC6 frame!
    const uint8_t set_buf[] = {
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TYPE),
        SENSOR_LEAK_V2,
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_INVERT),
        1,
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_PULL),
        BOARD_PULL_NONE,
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_DEBOUNCE_MS),
        0x00,
        0x64,  // 100 ms BE
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC),
        0x01,
        0x2C,  // 300 s BE
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_LOW_BAT_WARN_MV),
        0x08,
        0x34,  // 2100 mV BE
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_OTA_MIN_MV),
        0x0A,
        0x28,  // 2600 mV BE
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_BAT_DEBUG_SEC),
        0x00,
        0x3C,  // 60 s BE
    };
    const pkt_t *qs = queue_sensor_cmd(12, OWS_CMD_CFG_SET, 0, set_buf, (uint8_t)sizeof set_buf);
    CHECK(qs && qs->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("event 1", "ok", 200));
    run(4000);
    const pkt_t *rs = find_cmd_rsp(pk0, 12, OWS_CMD_CFG_SET);
    CHECK(rs && rs->p[19] == OWS_CMD_OK && rs->p[20] <= OWS_CMD_ACK_MAX_DATA);
    CHECK(sensor_app.cfg_type == SENSOR_LEAK_V2 && sensor_app.event_invert &&
          sensor_app.event_pull == BOARD_PULL_NONE && sensor_app.event_debounce_ms == 100);
    CHECK(sensor_app.heartbeat_sec == 300 && sensor_app.low_bat_warn_mv == 2100 && sensor_app.ota_min_mv == 2600 &&
          sensor_app.bat_debug_sec == 60);
    CHECK(sensor_app.sensor.cfg.heartbeat_ms == 300000u);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_INFO) != NULL);  // live sensor_type change emits 0xC4

    // 3. Reboot preserves both (NV_CFG, 0) and (NV_CFG, 1).
    host_boot(sn);
    run(1000);
    CHECK(sensor_app.cfg_type == SENSOR_LEAK_V2 && sensor_app.event_invert &&
          sensor_app.event_pull == BOARD_PULL_NONE && sensor_app.event_debounce_ms == 100);
    CHECK(sensor_app.heartbeat_sec == 300 && sensor_app.low_bat_warn_mv == 2100 && sensor_app.ota_min_mv == 2600 &&
          sensor_app.bat_debug_sec == 60);

    // 4. Clamping: heartbeat_sec=60000 -> 18000 (5 h < 6 h TTL), ota_min_mv=1500 -> MIN_OTA_MIN_MV (1700 mV floor).
    const uint8_t clamp_buf[] = {
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC), 0xEA, 0x60,  // 60000 s
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_OTA_MIN_MV),    0x05, 0xDC,  // 1500 mV
    };
    const pkt_t *qc = queue_sensor_cmd(13, OWS_CMD_CFG_SET, 0, clamp_buf, (uint8_t)sizeof clamp_buf);
    CHECK(qc && qc->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(4000);
    const pkt_t *rc = find_cmd_rsp(pk0, 13, OWS_CMD_CFG_SET);
    CHECK(rc && rc->p[19] == OWS_CMD_OK && rc->p[20] == 6);
    CHECK(sensor_app.heartbeat_sec == 18000 && sensor_app.ota_min_mv == 1700);
    // Verify BE echo in 0xC7: 18000 = 0x4650, 1700 = 0x06A4
    CHECK(rc && rc->p[21] == OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC) && rc->p[22] == 0x46 &&
          rc->p[23] == 0x50);
    CHECK(rc && rc->p[24] == OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_OTA_MIN_MV) && rc->p[25] == 0x06 && rc->p[26] == 0xA4);

    // 5. CFG_GET reads back effective BE values + returns size_code=0 for unknown ID 61.
    const uint8_t get_ids[] = {OWS_CFG_TYPE, OWS_CFG_PULL, OWS_CFG_HEARTBEAT_SEC, 61};
    const pkt_t *qg = queue_sensor_cmd(14, OWS_CMD_CFG_GET, 0, get_ids, (uint8_t)sizeof get_ids);
    CHECK(qg && qg->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(4000);
    const pkt_t *rg = find_cmd_rsp(pk0, 14, OWS_CMD_CFG_GET);
    CHECK(rg && rg->p[19] == OWS_CMD_OK && rg->p[20] == 8);
    CHECK(rg && rg->p[21] == OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TYPE) && rg->p[22] == SENSOR_LEAK_V2);
    CHECK(rg && rg->p[23] == OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_PULL) && rg->p[24] == BOARD_PULL_NONE);
    CHECK(rg && rg->p[25] == OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC) && rg->p[26] == 0x46 &&
          rg->p[27] == 0x50);
    CHECK(rg && rg->p[28] == OWS_TLV_HDR(OWS_TLV_SZ_0, 61));

    // 6. Low battery refuses CFG_SET that modifies flash (below current eff_ota_min_mv = 1700 mV).
    sn->battery_mv = 1650;
    const uint8_t lb_buf[] = {OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_INVERT), 0};
    const pkt_t *qlb = queue_sensor_cmd(15, OWS_CMD_CFG_SET, 0, lb_buf, (uint8_t)sizeof lb_buf);
    CHECK(qlb && qlb->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(4000);
    const pkt_t *rlb = find_cmd_rsp(pk0, 15, OWS_CMD_CFG_SET);
    CHECK(rlb && rlb->p[19] == OWS_CMD_REFUSED && sensor_app.event_invert);
    sn->battery_mv = 3000;

    // 7. Shortening heartbeat_sec live (from 18000 s -> 30 s on an event, without reboot) reschedules next_heartbeat.
    const uint8_t hb_buf[] = {OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC), 0x00, 0x1E};
    const pkt_t *qhb = queue_sensor_cmd(16, OWS_CMD_CFG_SET, 0, hb_buf, (uint8_t)sizeof hb_buf);
    CHECK(qhb && qhb->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("event 0", "ok", 200));
    run(4000);
    const pkt_t *rhb = find_cmd_rsp(pk0, 16, OWS_CMD_CFG_SET);
    CHECK(rhb && rhb->p[19] == OWS_CMD_OK && sensor_app.heartbeat_sec == 30);
    CHECK(alarm_from(sensor_app.sensor.cfg.mac, APP_STATUS, 32000) != NULL);

    // 8. OWS_CFG_BAT_DEBUG_SEC is suppressed when paired to a stock gateway (!gw_ours) and emits 0xC5 when gw_ours.
    run(2000);  // drain B0 poll from step 7's heartbeat before clearing gw_ours
    sensor_app.bat_debug_sec = 30;
    sensor_app.sensor.debug_pending = false;
    sensor_app.sensor.gw_ours = false;
    sensor_app.next_bat_debug_ms = sensor_app.now_ms + 100u;
    pk0 = n_got;
    run(2000);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_DEBUG) == NULL);
    sensor_app.sensor.gw_ours = true;
    sensor_app.next_bat_debug_ms = sensor_app.now_ms;
    pk0 = n_got;
    CHECK(say("info", "info", 200));
    run(2000);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_DEBUG) != NULL);

    // 9. OWS_CFG_RESET_ALL restores all fields to board defaults.
    const uint8_t rst_buf[] = {OWS_TLV_HDR(OWS_TLV_SZ_0, OWS_CFG_RESET_ALL)};
    const pkt_t *qr = queue_sensor_cmd(17, OWS_CMD_CFG_SET, 0, rst_buf, (uint8_t)sizeof rst_buf);
    CHECK(qr && qr->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(4000);
    const pkt_t *rr = find_cmd_rsp(pk0, 17, OWS_CMD_CFG_SET);
    CHECK(rr && rr->p[19] == OWS_CMD_OK);
    CHECK(sensor_app.cfg_type == 0 && !sensor_app.event_invert && sensor_app.event_pull == INPUT_PULL_DEFAULT &&
          sensor_app.heartbeat_sec == 0 && sensor_app.ota_min_mv == 0 && sensor_app.bat_debug_sec == 0);
}

static void test_remote_seclink_provision(void)
{
    boot_ota_world(GW_FLAG_ANNOUNCE);
    pair(false);
    run(10000);
    CHECK(!sensor_app.sensor.sl.have_key);

    // 1. Refused before gateway has K_net
    const pkt_t *r0 = ows_call(OWS_SUB_PROVISION_KEY, sensor_app.sensor.cfg.mac, 8);
    CHECK(r0 && r0->n >= 2 && r0->p[1] == GW_CCFG_REFUSED);

    // 2. Push K_net (sensor has NOT received A6_OURS_SECURE yet — simulates existing v2/v1 sensor before K_net)
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    CHECK(!sensor_app.sensor.sl.have_key);

    // 3. Host queues OWS_SUB_PROVISION_KEY -> gateway sends B0 (A6_OURS_SECURE + FP=1) then SL_KEY in one wakeup!
    const pkt_t *rp = ows_call(OWS_SUB_PROVISION_KEY, sensor_app.sensor.cfg.mac, 8);
    CHECK(rp && rp->n >= 2 && rp->p[1] == GW_CCFG_OK);
    // Idempotent second call succeeds and replaces the queued slot
    const pkt_t *rp_dup = ows_call(OWS_SUB_PROVISION_KEY, sensor_app.sensor.cfg.mac, 8);
    CHECK(rp_dup && rp_dup->n >= 2 && rp_dup->p[1] == GW_CCFG_OK);

    size_t pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(10000);
    CHECK(sensor_app.sensor.sl.have_key);
    CHECK(sensor_app.sensor.sl.session);

    // 4. Same wakeup delivered B0 (A6_OURS_SECURE + B0_REQ_INFO) -> SL_KEY -> SL_HELLO -> sealed 0xC4 (bit 5 = 1)!
    const pkt_t *info = find_ows_event(pk0, OWS_SUB_SENSOR_INFO);
    CHECK(info != NULL && info->n == 32 && (info->p[19] & (1u << 5)));

    // 5. Already-secured sensor refuses further OWS_SUB_PROVISION_KEY
    const pkt_t *rp2 = ows_call(OWS_SUB_PROVISION_KEY, sensor_app.sensor.cfg.mac, 8);
    CHECK(rp2 && rp2->n >= 2 && rp2->p[1] == GW_CCFG_REFUSED);
}

static void switch_gw_network(uint16_t pan, uint16_t coord, const uint8_t mac[8], uint16_t sensor_short, uint8_t type)
{
    const uint8_t clr = OWS_NV_CLEAR;
    const pkt_t *rc = ows_call(OWS_SUB_NV_IMPORT, &clr, 1);
    CHECK(rc && rc->n >= 3 && rc->p[2] == GW_CCFG_OK);
    uint8_t net[12] = {
        (uint8_t)pan,   (uint8_t)(pan >> 8),
        (uint8_t)coord, (uint8_t)(coord >> 8),
        0x11,           0x22,
        0x33,           0x44,
        0x55,           0x66,
        0x77,           0x88,
    };
    const pkt_t *rn = ows_call(OWS_SUB_NETWORK, net, sizeof net);
    CHECK(rn && rn->n >= 2 && rn->p[1] == GW_CCFG_OK);
    // Re-add sensor at its new short address on the new PAN
    uint8_t add[12] = {OWS_NV_ADD_SENSOR};
    memcpy(add + 1, mac, 8);
    add[9] = (uint8_t)sensor_short;
    add[10] = (uint8_t)(sensor_short >> 8);
    add[11] = type;
    const pkt_t *ra = ows_call(OWS_SUB_NV_IMPORT, add, sizeof add);
    CHECK(ra && ra->n >= 3 && ra->p[2] == GW_CCFG_OK);
}

static void test_remote_roaming_migration(void)
{
    // 1. Plaintext: bad args rejected, rollback on unreachable PAN, then successful migration + NV persistence
    boot_ota_world(GW_FLAG_ANNOUNCE);
    pair(false);
    run(10000);
    uint16_t orig_pan = sensor_app.sensor.pan;
    uint16_t orig_coord = sensor_app.sensor.coord;
    uint16_t orig_short = sensor_app.sensor.short_addr;

    // 1a. Bad argument checks (short payload, PAN=0, short==coord)
    const uint8_t bad_short[] = {0x12, 0x34};
    CHECK(queue_sensor_cmd(1, OWS_CMD_SET_NETWORK, 0, bad_short, sizeof bad_short)->p[1] == GW_CCFG_OK);
    size_t pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(4000);
    const pkt_t *r1 = find_cmd_rsp(pk0, 1, OWS_CMD_SET_NETWORK);
    CHECK(r1 && r1->p[19] == OWS_CMD_BAD_ARG);

    const uint8_t bad_eq[] = {0xBE, 0xEF, 0x12, 0x34, 0x12, 0x34};
    CHECK(queue_sensor_cmd(2, OWS_CMD_SET_NETWORK, 0, bad_eq, sizeof bad_eq)->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(4000);
    const pkt_t *r2 = find_cmd_rsp(pk0, 2, OWS_CMD_SET_NETWORK);
    CHECK(r2 && r2->p[19] == OWS_CMD_BAD_ARG);

    // 1b. Unreachable target PAN -> automatic rollback without touching NV
    const uint8_t unreach[] = {0x99, 0x99, 0x88, 0x88, 0x12, 0x34};
    CHECK(queue_sensor_cmd(3, OWS_CMD_SET_NETWORK, 0, unreach, sizeof unreach)->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(10000);
    const pkt_t *r3 = find_cmd_rsp(pk0, 3, OWS_CMD_SET_NETWORK);
    CHECK(r3 && r3->p[19] == OWS_CMD_OK);
    CHECK(!sensor_app.sensor.net_mig.pending);
    CHECK(sensor_app.sensor.pan == orig_pan && sensor_app.sensor.coord == orig_coord &&
          sensor_app.sensor.short_addr == orig_short);
    host_boot(sn);
    run(1000);
    CHECK(sensor_app.sensor.pan == orig_pan && sensor_app.sensor.coord == orig_coord &&
          sensor_app.sensor.short_addr == orig_short);

    // 1c. Reachable target PAN -> commits to NV and reports on new PAN
    const uint8_t mig_plain[] = {0xBE, 0xEF, 0xCA, 0xFE, 0x12, 0x34};
    CHECK(queue_sensor_cmd(4, OWS_CMD_SET_NETWORK, 0, mig_plain, sizeof mig_plain)->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    for (int i = 0; i < 400 && !sensor_app.sensor.net_mig.pending; i++) {
        run(10);
    }
    CHECK(sensor_app.sensor.net_mig.pending);
    CHECK(find_cmd_rsp(pk0, 4, OWS_CMD_SET_NETWORK) != NULL);
    // Switch gateway onto the target PAN with the sensor pre-registered at 0x1234
    switch_gw_network(0xBEEF, 0xCAFE, sensor_app.sensor.cfg.mac, 0x1234, sensor_app.sensor.cfg.type);
    pk0 = n_got;
    run(10000);
    CHECK(!sensor_app.sensor.net_mig.pending);
    CHECK(sensor_app.sensor.pan == 0xBEEF && sensor_app.sensor.coord == 0xCAFE &&
          sensor_app.sensor.short_addr == 0x1234);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_INFO) != NULL);
    // Reboot preserves migrated network in NV
    host_boot(sn);
    run(1000);
    CHECK(sensor_app.sensor.pan == 0xBEEF && sensor_app.sensor.coord == 0xCAFE &&
          sensor_app.sensor.short_addr == 0x1234);

    // 2. Secured sensor: migrates across PANs preserving SL_KEY, then rolls back if target PAN is unreachable
    boot_ota_world(GW_FLAG_ANNOUNCE);
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair(false);
    run(10000);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);

    const uint8_t mig_sec[] = {0xBE, 0xEF, 0xCA, 0xFE, 0x23, 0x45};
    CHECK(queue_sensor_cmd(5, OWS_CMD_SET_NETWORK, 0, mig_sec, sizeof mig_sec)->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    for (int i = 0; i < 400 && !sensor_app.sensor.net_mig.pending; i++) {
        run(10);
    }
    CHECK(sensor_app.sensor.net_mig.pending);
    CHECK(find_cmd_rsp(pk0, 5, OWS_CMD_SET_NETWORK) != NULL);
    switch_gw_network(0xBEEF, 0xCAFE, sensor_app.sensor.cfg.mac, 0x2345, sensor_app.sensor.cfg.type);
    pk0 = n_got;
    run(10000);
    CHECK(!sensor_app.sensor.net_mig.pending);
    CHECK(sensor_app.sensor.pan == 0xBEEF && sensor_app.sensor.coord == 0xCAFE &&
          sensor_app.sensor.short_addr == 0x2345);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_INFO) != NULL);
    host_boot(sn);
    run(1000);
    CHECK(sensor_app.sensor.pan == 0xBEEF && sensor_app.sensor.coord == 0xCAFE &&
          sensor_app.sensor.short_addr == 0x2345);
    CHECK(sensor_app.sensor.sl.have_key);

    // 2b. Secured rollback: target PAN unreachable -> returns to 0xBEEF and re-establishes SL_SESSION
    const uint8_t mig_fail[] = {0xD0, 0x0D, 0xF0, 0x0D, 0x34, 0x56};
    CHECK(queue_sensor_cmd(6, OWS_CMD_SET_NETWORK, 0, mig_fail, sizeof mig_fail)->p[1] == GW_CCFG_OK);
    pk0 = n_got;
    CHECK(say("status", "ok", 200));
    run(12000);
    CHECK(find_cmd_rsp(pk0, 6, OWS_CMD_SET_NETWORK) != NULL);
    CHECK(!sensor_app.sensor.net_mig.pending);
    CHECK(sensor_app.sensor.pan == 0xBEEF && sensor_app.sensor.coord == 0xCAFE &&
          sensor_app.sensor.short_addr == 0x2345);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);
}

// Regression (#155): secured frames > 48 bytes (e.g. 57-byte APP_OWS_DEBUG / APP_OWS_INFO / APP_OWS_CMD_ACK)
// must fit in sensor_t.out[] without overflowing into awaiting_frame or corrupting retries from s->out.
static void test_secure_large_frame_retry(void)
{
    boot_world();
    handshake();
    push_net_key();
    pair(false);
    run(10000);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);
    CHECK(sizeof sensor_app.sensor.out >= 9 + APP_MAX_PAYLOAD);

    // Drop the initial 57-byte secured APP_OWS_DEBUG (0xC5) transmission so the gateway only receives
    // the retry from sensor_t.out[]. With out[48], bytes 48..56 were overwritten by out_len/tries/retry_at
    // and awaiting_frame was clobbered on 32-bit targets.
    size_t pk0 = n_got;
    unsigned tx0 = sn->tx_frames;
    gw->miss_frames = 1;
    CHECK(say("debug", "ok", 100));
    run(5000);
    CHECK(sn->tx_frames - tx0 >= 2);
    CHECK(sensor_app.sensor.out_len == 57);
    CHECK(sensor_app.sensor.radio_phase == SENSOR_RADIO_IDLE);
    CHECK(!sensor_listening(&sensor_app.sensor));

    bool got_dbg = false;
    for (size_t i = pk0; i < n_got; i++) {
        if (got[i].cmd == HOST_OWS_RSP && got[i].n >= 20 && got[i].p[0] == OWS_SUB_SENSOR_DEBUG) {
            got_dbg = true;
            break;
        }
    }
    CHECK(got_dbg);
}

typedef struct {
    size_t seen_air;
    bool saw_hello;
    uint8_t fails_before_hello;
    int drop_session_left;
    int drop_ack_fp_left;
    int dropped_session;
    int dropped_ack_fp;
} sl_drop_ctx_t;

static bool drop_sl_session_cb(void *arg)
{
    sl_drop_ctx_t *c = arg;
    pump_host();
    if (!c->saw_hello && sensor_app.sensor.sl.hello_sent) {
        c->saw_hello = true;
        c->fails_before_hello = sensor_app.sensor.sl.fails;
    }
    while (c->seen_air < host_n_air) {
        const host_air_t *f = &host_air[c->seen_air % HOST_AIR_LOG];
        c->seen_air++;
        mac_frame_t m;
        if (f->from != 0 || !mac_parse(f->frame, f->len, &m)) {
            continue;
        }
        if (c->drop_ack_fp_left > 0 && m.type == MAC_ACK && m.pending && sensor_app.sensor.sl.hello_sent) {
            sn->miss_frames += 2;  // drop ACK(FP=1) and the SL_SESSION that follows in the same burst
            c->drop_ack_fp_left--;
            c->dropped_ack_fp++;
        } else if (c->drop_session_left > 0 && m.type == MAC_DATA && m.payload_len >= 16) {
            uint8_t pt[APP_MAX_PAYLOAD];
            aes128_ecb_decrypt(app_key, m.payload, pt, m.payload_len);
            if (pt[0] == APP_OURS && pt[1] == SL_SESSION) {
                sn->miss_frames++;
                c->drop_session_left--;
                c->dropped_session++;
            }
        }
    }
    return c->saw_hello && (sensor_app.sensor.sl.session || sensor_app.sensor.sl.fails > c->fails_before_hello);
}

// Regression (#237): losing SL_SESSION (or ACK(FP=1) on DATA_REQ) during SL_HELLO on a weak link must NOT abort
// the handshake into backoff after the first DATA_REQ.
static void test_sl_session_loss_recovery(void)
{
    for (int mode = 0; mode < 2; mode++) {
        boot_world();
        handshake();
        push_net_key();
        CHECK(say("type motion", "ok", 100));
        pair_as(false, SENSOR_MOTION_V1);
        run(10000);
        CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);

        // Restart gateway to drop RAM session, keeping NV pairing and re-pushing net_key.
        host_boot(gw);
        handshake();
        push_net_key();
        run(500);

        size_t pk0 = n_got;
        sl_drop_ctx_t ctx = {
            .seen_air = host_n_air,
            .drop_session_left = mode == 0 ? 1 : 0,
            .drop_ack_fp_left = mode == 1 ? 1 : 0,
        };
        CHECK(say("event 1", "ok", 100));
        CHECK(host_run_until(drop_sl_session_cb, &ctx, 10000));
        if (mode == 0) {
            CHECK(ctx.dropped_session == 1);
        } else {
            CHECK(ctx.dropped_ack_fp == 1);
        }
        CHECK(sensor_app.sensor.sl.session);
        CHECK(sensor_app.sensor.sl.fails == 0);
        run(2000);
        bool got_alarm = false;
        for (size_t i = pk0; i < n_got; i++) {
            if (got[i].cmd == HOST_ALARM) {
                got_alarm = true;
                break;
            }
        }
        CHECK(got_alarm);
    }
}

// Additional coverage for key rotation inside SL_FRAME, NO_ACK / dropped-ACK command paths,
// remote CFG_SET for txpower/pulse, and console bat fake.
static void test_coverage_gaps(void)
{
    boot_world();
    handshake();
    push_net_key();
    pair(false);
    run(10000);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);

    // 1. Console `bat fake <mv>` and `bat fake off`
    CHECK(say("bat fake 2400", "ok", 100));
    CHECK(sensor_app.fake_bat_mv == 2400);
    CHECK(say("bat", "fake", 100));
    CHECK(say("bat fake 100", "error", 100));
    CHECK(say("bat fake off", "ok", 100));
    CHECK(sensor_app.fake_bat_mv == 0);

    // 2. OWS_CMD_FLAG_NO_ACK: command executes without sending APP_OWS_CMD_ACK (0xC7)
    size_t pk0 = n_got;
    const pkt_t *st = queue_sensor_cmd(41, OWS_CMD_PING, OWS_CMD_FLAG_NO_ACK, "noack", 5);
    CHECK(st && st->p[1] == GW_CCFG_OK);
    CHECK(say("event 1", "ok", 100));
    run(4000);
    CHECK(find_cmd_rsp(pk0, 41, OWS_CMD_PING) == NULL);

    // 3. Remote CFG_SET for OWS_CFG_TX_POWER_DBM (1) and OWS_CFG_PULSE_MS (5)
    const uint8_t cfg_tlv[] = {
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TX_POWER_DBM), 12, OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_PULSE_MS), 0x00, 0x05,
    };
    pk0 = n_got;
    st = queue_sensor_cmd(42, OWS_CMD_CFG_SET, 0, cfg_tlv, sizeof cfg_tlv);
    CHECK(st && st->p[1] == GW_CCFG_OK);
    CHECK(say("event 0", "ok", 100));
    run(4000);
    const pkt_t *rsp = find_cmd_rsp(pk0, 42, OWS_CMD_CFG_SET);
    CHECK(rsp && rsp->p[19] == OWS_CMD_OK);
    CHECK(sensor_app.tx_power_dbm == 12);
    // Reset txpower back to default via CFG_SET sz=0
    const uint8_t cfg_rst[] = {OWS_TLV_HDR(OWS_TLV_SZ_0, OWS_CFG_TX_POWER_DBM)};
    pk0 = n_got;
    st = queue_sensor_cmd(43, OWS_CMD_CFG_SET, 0, cfg_rst, sizeof cfg_rst);
    CHECK(st && st->p[1] == GW_CCFG_OK);
    CHECK(say("event 1", "ok", 100));
    run(4000);
    CHECK(find_cmd_rsp(pk0, 43, OWS_CMD_CFG_SET) != NULL);
    CHECK(sensor_app.tx_power_dbm == 0);

    // 4. Authenticated SL_KEY rotation inside SL_FRAME: sensor rotates key, drops session, and schedules ACT_HELLO
    uint8_t new_key[16];
    for (int i = 0; i < 16; i++) {
        new_key[i] = (uint8_t)(0xA0 + i);
    }
    uint8_t inner[18] = {APP_OURS, SL_KEY};
    memcpy(inner + 2, new_key, 16);
    uint8_t sealed[APP_MAX_PAYLOAD], ct[APP_MAX_PAYLOAD], frame[9 + APP_MAX_PAYLOAD];
    size_t slen =
        sl_seal(sensor_app.sensor.sl.sess, SL_DOWN, sensor_app.sensor.sl.rx_ctr + 1, inner, sizeof inner, sealed);
    CHECK(slen > 0);
    size_t clen = app_encrypt(sealed, slen, ct);
    size_t flen = mac_build_data(frame, 0x77, sensor_app.sensor.pan, sensor_app.sensor.short_addr,
                                 sensor_app.sensor.coord, ct, clen, false);
    sensor_rx(&sensor_app.sensor, frame, flen, sensor_app.now_ms);
    CHECK(sensor_app.sensor.sl.have_key);
    CHECK(memcmp(sensor_app.sensor.sl.key, new_key, 16) == 0);
    CHECK(!sensor_app.sensor.sl.session);
}

// Safeguard (#159): on a battery board waking from a supply brownout (VDDS/VDD/VDDR), skip the boot
// LED blink and immediate boot TXs (0xC4 info at 2 s, bat_debug at 5 s) so a weak cell does not
// enter an endless red-LED brownout boot loop. Cold power-on (PWR_ON) keeps the low-battery blink.
static void test_brownout_boot_suppression(void)
{
    CHECK(!chip_reset_is_brownout(CHIP_RESET_PWR_ON));
    CHECK(!chip_reset_is_brownout(CHIP_RESET_PIN));
    CHECK(chip_reset_is_brownout(CHIP_RESET_VDDS));
    CHECK(chip_reset_is_brownout(CHIP_RESET_VDD));
    CHECK(chip_reset_is_brownout(CHIP_RESET_VDDR));
    CHECK(!chip_reset_is_brownout(CHIP_RESET_SYSRESET));

    boot_world();
    handshake();
    pair(false);
    run(4000);

    // Enable bat_debug (60 s) so we can verify its boot-time deferral on brownout.
    const uint8_t cfg_tlv[] = {OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_BAT_DEBUG_SEC), 0x00, 0x3C};
    const pkt_t *st = queue_sensor_cmd(50, OWS_CMD_CFG_SET, 0, cfg_tlv, sizeof cfg_tlv);
    CHECK(st && st->p[1] == GW_CCFG_OK);
    CHECK(say("event 1", "ok", 100));
    run(4000);
    CHECK(sensor_app.bat_debug_sec == 60);

    // 1. Cold power-on at 2400 mV (>= 1800 mV operating floor): single normal boot blink (NOT 5-flash),
    //    boot 0xC4 scheduled, bat_debug in 5 s.
    sn->battery = true;
    sn->battery_mv = 2400;
    sn->reset_source = CHIP_RESET_PWR_ON;
    host_boot(sn);
    CHECK(sensor_app.led_edges == 1);
    CHECK(sn->led[BOARD_LED_OK]);
    CHECK(sensor_app.sensor.info_pending);
    CHECK(sensor_app.next_bat_debug_ms == sensor_app.now_ms + 5000u);

    // 1b. Cold power-on below 1800 mV floor (dead cell inserted by user): brief 2 x 100 ms warning.
    sn->battery_mv = 1750;
    sn->reset_source = CHIP_RESET_PWR_ON;
    host_boot(sn);
    CHECK(sensor_app.led_edges == 3);
    CHECK(sensor_app.led_half_ms == 100);
    CHECK(sn->led[BOARD_LED_OK]);

    // 1c. Unattended SYSRESET (e.g. OTA reboot) below 1800 mV floor or low battery: stay dark (0 blinks).
    sn->reset_source = CHIP_RESET_SYSRESET;
    host_boot(sn);
    CHECK(sensor_app.led_edges == 0);
    CHECK(!sn->led[BOARD_LED_OK]);

    sn->battery_mv = 2400;
    // 2. Brownout reset (VDDS) with low battery + dirty NV tail:
    //    - closes 10 s console/UART window immediately (!host_console_awake),
    //    - performs ZERO flash erases/writes while still restoring joined network & NV_CFG,
    //    - skips LED blink and boot 0xC4, defers bat_debug by 60 s, and stays silent with RX off.
    sn->page[HOST_PAGE_SIZE - 1] = 0x55;  // simulate interrupted NV write tail before brownout
    sn->nv_dirty = false;
    sn->reset_source = CHIP_RESET_VDDS;
    host_boot(sn);
    CHECK(!host_console_awake(sn));
    CHECK(!sn->nv_dirty);
    CHECK(sensor_app.sensor.state == SENSOR_JOINED && sensor_app.bat_debug_sec == 60);
    CHECK(sensor_app.led_edges == 0);
    CHECK(!sn->led[BOARD_LED_OK]);
    CHECK(!sensor_app.sensor.info_pending);
    CHECK(sensor_app.next_bat_debug_ms == sensor_app.now_ms + 60000u);
    unsigned tx0 = sn->tx_frames;
    run(10000);
    CHECK(sn->tx_frames == tx0);
    CHECK(!sn->rx_on);
    CHECK(sn->max_zero_waits <= 2);
}

// An A1 goes out now, and blanks the PIR input
static void heartbeat_now(void)
{
    sensor_app.sensor.next_heartbeat = sensor_app.now_ms;
    sn->woken = true;
    for (int i = 0; i < 500 && !sensor_app.event_blanked; i++) {
        run(1);
    }
    CHECK(sensor_app.event_blanked);
}

// Motion that starts while the PIR input is blanked after an unrelated frame (here a heartbeat, #202)
static void test_motion_in_tx_blank(void)
{
    boot_world();
    sn->battery = true;
    host_boot(sn);
    handshake();
    CHECK(say("type motion", "ok", 100));
    pair_as(false, SENSOR_MOTION_V1);
    run(10000);
    CHECK(!sensor_app.event_blanked && !sensor_app.sensor.pir.active);

    // 1. The PIR rises 0.5 s after the heartbeat and stays high for 5 s
    size_t from = n_got;
    heartbeat_now();
    run(500);
    host_input(sn, INPUT_EVENT, true);
    run(5000);
    host_input(sn, INPUT_EVENT, false);
    run(1000);
    CHECK(event_alarms(from, 1) == 1 && sensor_app.sensor.pir.active);
    run(310000);  // clears as any motion does
    CHECK(event_alarms(from, 0) == 1 && !sensor_app.sensor.pir.active);

    // 2. The TX sets off the PIR, whose output holds for 2.3 s (an AM312): no motion, and no frame because of it
    run(10000);
    from = n_got;
    heartbeat_now();
    run(1000);  // its poll is the last TX, and starts the blank again
    uint32_t left = sensor_app.event_blank_until - sensor_app.now_ms;
    CHECK(sensor_app.event_blanked && left > 1500 && left < 2000);
    host_input(sn, INPUT_EVENT, true);
    run(2300);
    host_input(sn, INPUT_EVENT, false);
    run(10000);
    CHECK(event_alarms(from, 1) == 0 && !sensor_app.sensor.pir.active && !sensor_app.event_blanked);

    // 3. While motion is on, a pulse that starts in the blank and lasts puts off the clear, as one outside it does
    from = n_got;
    host_input(sn, INPUT_EVENT, true);
    run(500);
    host_input(sn, INPUT_EVENT, false);
    run(200000);
    CHECK(event_alarms(from, 1) == 1 && sensor_app.sensor.pir.active);
    heartbeat_now();
    run(500);
    host_input(sn, INPUT_EVENT, true);
    run(5000);
    host_input(sn, INPUT_EVENT, false);
    run(200000);
    CHECK(event_alarms(from, 0) == 0 && sensor_app.sensor.pir.active);
    run(110000);
    CHECK(event_alarms(from, 0) == 1 && !sensor_app.sensor.pir.active);
    CHECK(sn->max_zero_waits <= 2);
}

// Battery reliability regressions:
// 1. Short (< 2 s) PIR pulse during PIR_TX_BLANK_MS clears cleanly instead of sticking active forever.
// 2. Short-press OTA does not spin the CPU (wait == 0) while info_pending waits behind active OTA.
// 3. Failed re-pair preserves NV_SENSOR_KEY (sl.have_key) and secured reporting.
// 4. Battery RX ceiling (MAX_RX_ON_MS) force-recovers a synthetic wedged RX state.
// 5. Unsecured bat_debug backs off exponentially when the gateway is offline and recovers when ACKed.
static void test_battery_reliability(void)
{
    // 1. Short PIR pulse during 2 s TX blanking must clear after 300 s (no stuck-active loop).
    boot_world();
    sn->battery = true;
    host_boot(sn);
    handshake();
    CHECK(say("type motion", "ok", 100));
    pair_as(false, SENSOR_MOTION_V1);
    run(6000);  // let post-join A1/B0/0xC4 and their 2 s PIR_TX_BLANK_MS finish
    CHECK(sensor_app.sensor.cfg.type == SENSOR_MOTION_V1 && !sensor_app.sensor.pir.active && !sensor_app.event_blanked);

    size_t pk0 = n_got;
    host_input(sn, INPUT_EVENT, true);
    run(100);  // debounce (40 ms) + TX A2(1) -> triggers 2 s PIR_TX_BLANK_MS
    CHECK(sensor_app.sensor.pir.active && sensor_app.event_blanked);
    host_input(sn, INPUT_EVENT, false);  // PIR drops LOW while blanked (< 2 s pulse)
    run(2500);                           // blanking expires: must sync pin_high = false
    CHECK(!sensor_app.event_blanked && !sensor_app.sensor.pir.pin_high);
    CHECK(alarm_from(sensor_app.sensor.cfg.mac, APP_EVENT, 305000) != NULL);  // A2(0) clear after 300 s
    run(500);  // finish MAC ACK to A2(0) before sampling idle RX baseline
    CHECK(!sensor_app.sensor.pir.active && !sensor_app.sensor.pir.pin_high && !sn->rx_on);
    CHECK(event_alarms(pk0, 1) >= 1 && event_alarms(pk0, 0) >= 1);
    unsigned tx_after_clear = sn->tx_frames;
    uint64_t rx_after_clear = host_rx_on_us(sn);
    run(300000);  // 5 minutes idle: zero 0xAB summaries, zero RX drain
    CHECK(sn->tx_frames == tx_after_clear);
    CHECK(host_rx_on_us(sn) == rx_after_clear);
    CHECK(sn->max_zero_waits <= 2);

    // 2. Short-press OTA on a battery sensor must not busy-spin while info_pending waits behind active OTA.
    boot_ota_world(GW_FLAG_OTA | GW_FLAG_ANNOUNCE);
    sn->battery = true;
    host_boot(sn);
    pair(false);
    run(3000);
    sn->zero_waits = sn->max_zero_waits = 0;
    stage_and_press();  // opens OTA window + schedules info_pending at +2000 ms
    CHECK(ota_result(120000) == OTA_DONE_OK);
    CHECK(sn->max_zero_waits <= 2);

    // 3. Failed re-pair on a secured sensor must preserve NV_SENSOR_KEY and secured reporting.
    boot_ota_world(GW_FLAG_ANNOUNCE);
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair(false);
    run(5000);
    CHECK(sensor_app.sensor.sl.have_key && sensor_app.sensor.sl.session);
    uint8_t saved_key[16];
    memcpy(saved_key, sensor_app.sensor.sl.key, sizeof saved_key);
    // Start a re-pair while gateway permit is OFF -> fails after 3 scans and restores prior network + key.
    uint8_t page[HOST_PAGE_SIZE];
    memcpy(page, sn->page, sizeof page);
    CHECK(say("join", "ok", 100));
    run(5000);
    CHECK(sensor_app.sensor.state == SENSOR_JOINED);
    CHECK(sensor_app.sensor.sl.have_key && memcmp(sensor_app.sensor.sl.key, saved_key, sizeof saved_key) == 0);
    CHECK(sensor_app.sensor.gw_ours && (sensor_app.sensor.gw_features & A6_OURS_SECURE));
    uint16_t klen = 0;
    const uint8_t *nv_k = nv_find(&sensor_app.nv, 0x22, 0, &klen);
    CHECK(nv_k && klen == 16 && memcmp(nv_k, saved_key, 16) == 0);
    CHECK(!memcmp(page, sn->page, sizeof page));  // nothing changed: nothing written (#209)
    // Report still arrives sealed and accepted by the secured gateway after failed re-pair.
    CHECK(say("event 1", "ok", 100));
    CHECK(alarm_from(sensor_app.sensor.cfg.mac, APP_EVENT, 5000) != NULL);

    // 4. Hard battery RX ceiling (MAX_RX_ON_MS = 45 s) force-recovers a wedged RX state.
    sn->battery = true;
    host_boot(sn);
    run(500);
    sensor_app.sensor.radio_phase = SENSOR_RADIO_WAIT_ACK;
    sensor_app.sensor.radio_at = sensor_app.now_ms + 300000u;  // artificially stuck far in future
    sn->woken = true;
    run(1000);
    CHECK(sn->rx_on && sensor_app.rx_active);
    run(46000);
    CHECK(!sn->rx_on && !sensor_listening(&sensor_app.sensor) && !sensor_app.rx_active);

    // 5. Unsecured bat_debug backs off exponentially when gateway is offline and resets once ACKed.
    boot_ota_world(GW_FLAG_ANNOUNCE);
    sn->battery = true;
    host_boot(sn);
    pair(false);
    run(12000);  // finish all post-join v2 contact A1 polls and initial 0xC4 info
    CHECK(sensor_app.sensor.gw_ours && !sensor_app.sensor.info_pending && !sensor_listening(&sensor_app.sensor));
    sensor_app.bat_debug_sec = 30;
    sensor_app.next_bat_debug_ms = sensor_app.now_ms;
    sn->woken = true;
    run(2000);  // first 0xC5 succeeds while gateway is online
    CHECK(sensor_app.dbg_sent && sensor_app.dbg_no_ack_streak == 0);
    // Take gateway offline for 10 minutes: without backoff 20 bursts x 8 tries = 160 TX; with backoff 5 bursts (40 TX).
    gw->radio_broken = true;
    gw->radio_ready = false;
    gw->rx_on = false;
    unsigned tx_off0 = sn->tx_frames;
    run(600000);
    unsigned tx_offline = sn->tx_frames - tx_off0;
    CHECK(sensor_app.dbg_no_ack_streak >= 3);
    CHECK(tx_offline > 0 && tx_offline <= 48);
    // Bring gateway back: once an event report is ACKed, the next bat_debug resets streak to 0.
    gw->radio_broken = false;
    gw->radio_ready = true;
    gw->rx_on = true;
    gw->rx_since_us = host_now_us();
    host_input(sn, INPUT_EVENT, true);
    run(2000);
    sensor_app.next_bat_debug_ms = sensor_app.now_ms;
    sn->woken = true;
    run(2000);
    CHECK(sensor_app.dbg_no_ack_streak == 0);
}

// Reproduces the AA Leak 1 unkeyed-gateway outage scenario (host crash leaving USB gateway powered without K_net
// while a weak-battery secured sensor runs bat_debug_sec=30), plus transient boot-time radio_init failure recovery
// and sensor hardware watchdog + quiet CHIP_RESET_WARM boot.
static void test_unkeyed_outage_and_watchdog(void)
{
    // 1. Secured battery sensor (2156 mV idle, 2066 mV loaded) survives a 5-hour unkeyed gateway outage
    //    (even with GW_FLAG_ANNOUNCE sending unauthenticated 0xB0 without A6_OURS_SECURE):
    //    - A6_OURS_SECURE is never stripped by unauthenticated 0xB0,
    //    - bat_debug backs off to 1 h instead of resetting streak on unkeyed SL_HELLO/DATA_REQ MAC ACKs,
    //    - total RF transmissions over 5 hours stay tiny (<= 24 frames) with zero watchdog resets,
    //    - automatic session & bat_debug recovery succeeds once K_net returns.
    boot_ota_world(GW_FLAG_ANNOUNCE);
    sn->battery = true;
    sn->battery_mv = 2156;
    sn->tx_sag_mv = 90;
    host_boot(sn);
    CHECK(say("type leak", "ok", 100));
    const pkt_t *rk = ows_call(OWS_SUB_NET_KEY, net_key, sizeof net_key);
    CHECK(rk && rk->n == 2 && rk->p[1] == 1);
    pair_as(false, SENSOR_LEAK_V2);
    run(12000);
    CHECK(sensor_is_secured(&sensor_app.sensor) && sensor_app.sensor.sl.session);
    CHECK(sn->watchdog_ms == 120000u && sn->watchdog_feeds > 0);

    const uint8_t cfg_tlv[] = {
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_BAT_DEBUG_SEC),   0x00, 0x1E,
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_LOW_BAT_WARN_MV), 0x07, 0x6C,  // 1900 mV (2xAA profiler config)
    };
    const pkt_t *qc = queue_sensor_cmd(80, OWS_CMD_CFG_SET, 0, cfg_tlv, sizeof cfg_tlv);
    CHECK(qc && qc->p[1] == GW_CCFG_OK);
    host_input(sn, INPUT_EVENT, true);
    run(4000);
    host_input(sn, INPUT_EVENT, false);
    run(4000);
    CHECK(sensor_app.bat_debug_sec == 30);

    // Confirm first sealed 0xC5 bat_debug succeeds while K_net is present.
    size_t pk0 = n_got;
    sensor_app.next_bat_debug_ms = sensor_app.now_ms;
    sn->woken = true;
    run(2000);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_DEBUG) != NULL);
    CHECK(sensor_app.dbg_sent && sensor_app.dbg_no_ack_streak == 0);

    // Simulate host crash/reboot: gateway reboots on USB power WITHOUT K_net, with GW_FLAG_ANNOUNCE enabled
    // so DATA_REQ polls receive unauthenticated 0xB0 lacking A6_OURS_SECURE.
    host_boot(gw);
    host_rx_init(&host_rx);
    run(500);
    handshake();
    uint8_t fl[4] = {0, 0, 0, GW_FLAG_ANNOUNCE};
    CHECK(ows_call(OWS_SUB_FLAGS, fl, sizeof fl) != NULL);
    CHECK(!gw_app.gw.have_net_key);

    unsigned tx0 = sn->tx_frames;
    unsigned wdt0 = sn->watchdog_resets;
    run(5u * 3600u * 1000u);  // 5 hours without K_net
    unsigned tx_5h = sn->tx_frames - tx0;
    CHECK(sn->watchdog_resets == wdt0);
    CHECK(sensor_is_secured(&sensor_app.sensor));
    CHECK(!sensor_app.sensor.sl.session);
    CHECK(sensor_app.dbg_no_ack_streak == 5);
    CHECK(tx_5h > 0 && tx_5h <= 48);
    CHECK(!sn->rx_on && sn->max_zero_waits <= 2);

    // Even with heartbeat_sec overridden to 30 s, SL_BACKOFF ceiling stays >= 15 min (never drops back to 30 s).
    sensor_set_heartbeat_ms(&sensor_app.sensor, 30000u, sensor_app.now_ms);
    unsigned tx_hb0 = sn->tx_frames;
    run(600000);  // 10 more minutes without K_net
    CHECK(sn->tx_frames - tx_hb0 <= 6);
    sensor_set_heartbeat_ms(&sensor_app.sensor, 0, sensor_app.now_ms);

    // Host comes back and pushes K_net while sensor is mid-30-min backoff: a real physical leak alarm after >=60 s
    // cooldown immediately expedites SL_HELLO and delivers APP_ALARM2 without waiting 30 min (or 8 h).
    run(65000);
    push_net_key();
    host_input(sn, INPUT_EVENT, true);
    CHECK(alarm2_from(sensor_app.sensor.cfg.mac, 6000) != NULL);
    CHECK(sensor_app.sensor.sl.session);
    // Regression (#193 Bug 2): once SL session recovers and a sealed frame is ACKed, dbg_no_ack_streak resets
    // and next_bat_debug_ms pulls back to <= 1 normal period instead of staying stuck at the 1 h outage backoff.
    CHECK(sensor_app.dbg_no_ack_streak == 0);
    CHECK((uint32_t)(sensor_app.next_bat_debug_ms - sensor_app.now_ms) <= 30000u);
    host_input(sn, INPUT_EVENT, false);
    run(4000);
    pk0 = n_got;
    sensor_app.next_bat_debug_ms = sensor_app.now_ms;
    sn->woken = true;
    run(3000);
    CHECK(find_ows_event(pk0, OWS_SUB_SENSOR_DEBUG) != NULL);
    CHECK(sensor_app.dbg_no_ack_streak == 0);

    // Regression (#193 Bug 1): dropping an ACT_OWS_DEBUG (0xC5) telemetry packet (e.g. during concurrent OTA
    // airtime saturation) must NOT tear down a healthy secured-link session.
    uint32_t acks_before = sensor_app.sensor.acks;
    gw->radio_broken = true;
    gw->radio_ready = false;
    gw->rx_on = false;
    sensor_app.next_bat_debug_ms = sensor_app.now_ms;
    sn->woken = true;
    run(3000);
    gw->radio_broken = false;
    gw->radio_ready = true;
    gw->rx_on = true;
    gw->rx_since_us = host_now_us();
    CHECK(sensor_app.sensor.sl.session);
    CHECK(sensor_app.sensor.acks == acks_before);

    // 2. Transient radio_init() failure at boot on a battery sensor does NOT permanently halt the sensor:
    //    it drops into Standby with !halted and self-heals via lazy radio_init() once the battery rests.
    sn->radio_broken = true;
    sn->reset_source = CHIP_RESET_SYSRESET;
    host_boot(sn);
    CHECK(!sensor_app.halted && !sn->led[BOARD_LED_ERROR] && !host_console_awake(sn));
    sn->radio_broken = false;
    host_input(sn, INPUT_EVENT, true);
    CHECK(alarm2_from(sensor_app.sensor.cfg.mac, 6000) != NULL);
    host_input(sn, INPUT_EVENT, false);
    run(4000);

    // 3. Console `rf reopen` and `wdt test` -> hardware watchdog reset sets CHIP_RESET_WARM (7), performs a quiet
    //    boot on battery boards (console closed immediately, 0 LED blinks, no boot 0xC4, deferred bat_debug),
    //    preserves NV pairing & SL_KEY, and recovers SL_SESSION on the next report.
    sn->reset_source = CHIP_RESET_PWR_ON;
    host_boot(sn);
    CHECK(host_console_awake(sn));
    CHECK(say("rf reopen", "ok", 200));
    CHECK(say("wdt", "wdt rst 0", 200));
    unsigned wdt_before = sn->watchdog_resets;
    CHECK(say("wdt test", "wdt armed", 100));
    run(1000);  // 2 x 150 ms = 300 ms WDT timeout triggers CHIP_RESET_WARM reboot
    CHECK(sn->watchdog_resets == wdt_before + 1);
    CHECK(sn->reset_source == CHIP_RESET_WARM);
    CHECK(!host_console_awake(sn));
    CHECK(sensor_app.led_edges == 0 && !sn->led[BOARD_LED_OK]);
    CHECK(!sensor_app.sensor.info_pending);
    CHECK(sensor_app.next_bat_debug_ms == sensor_app.now_ms + 30000u);
    CHECK(sensor_is_secured(&sensor_app.sensor));
    unsigned tx_post_wdt = sn->tx_frames;
    run(10000);  // completely silent for 10 s after WDT warm boot
    CHECK(sn->tx_frames == tx_post_wdt && !sn->rx_on);
    host_input(sn, INPUT_EVENT, true);
    CHECK(alarm2_from(sensor_app.sensor.cfg.mac, 6000) != NULL);
    CHECK(sensor_app.sensor.sl.session);
}

// Nothing happens for 8 h: a v2 contact costs no more on our gateway than the other types (#203)
static void test_idle_cost(void)
{
    static const char *const types[] = {"type leak", "type contact2", "type motion2"};
    static const uint8_t ids[] = {SENSOR_LEAK_V2, SENSOR_CONTACT_V2, SENSOR_MOTION_V2};
    unsigned tx[3];
    for (int i = 0; i < 3; i++) {
        boot_world();
        handshake();
        CHECK(say(types[i], "ok", 100));
        pair_as(false, ids[i]);
        run(60000);
        unsigned tx0 = sn->tx_frames;
        run(8u * 3600000);
        tx[i] = sn->tx_frames - tx0;
        CHECK(tx[i] <= tx[0] && tx[i] <= 4 * 3);  // four heartbeats, each with a poll and (leak) the ACK of its B0
    }
}

// --- one rule for every sensor type and fault (#212): after the fault, within one heartbeat, the host knows the state ---

typedef enum { ST_ON, ST_LEAK, ST_CLIMATE } state_kind_t;

static const struct {
    const char *console;  // "type" command
    uint8_t type;
    state_kind_t kind;
} kinds[] = {
    {"type contact", SENSOR_CONTACT_V1, ST_ON}, {"type contact2", SENSOR_CONTACT_V2, ST_ON},
    {"type motion", SENSOR_MOTION_V1, ST_ON},   {"type motion2", SENSOR_MOTION_V2, ST_ON},
    {"type leak", SENSOR_LEAK_V2, ST_LEAK},     {"type climate", SENSOR_CLIMATE_V2, ST_CLIMATE},
};

typedef enum {
    FAULT_NONE,
    FAULT_DEAF,        // the gateway hears nothing for ms
    FAULT_NO_ACK,      // the sensor hears nothing for ms
    FAULT_GW_OFF,      // the gateway has no power for ms; then the host shakes hands with it again
    FAULT_POWER_OFF,   // the state changes while the sensor has no power
    FAULT_BROWNOUT,    // the same, and it starts from a brownout: silent for 5 min
    FAULT_HOST_STALL,  // the host does not read the gateway for ms
    FAULT_HOST_AWAY    // the same, and what the gateway sent it meanwhile is lost
} fault_t;

static const struct {
    const char *name;
    fault_t fault;
    uint32_t ms;
    // The most the sensor may spend from the change until the host has the state (plain, secured): frames sent, and
    // ms with the receiver on. About a fifth over what it takes; a change that needs more costs battery.
    unsigned max_tx[2];
    uint32_t max_rx_ms[2];
} faults[] = {
    {"none", FAULT_NONE, 0, {2, 2}, {30, 30}},
    {"deaf 1 s", FAULT_DEAF, 1000, {5, 5}, {1650, 1650}},
    {"deaf 10 s", FAULT_DEAF, 10000, {12, 24}, {4300, 8800}},
    {"no ACK 1 s", FAULT_NO_ACK, 1000, {5, 5}, {1000, 1000}},
    {"no ACK 10 min", FAULT_NO_ACK, 600000, {30, 38}, {14500, 18500}},
    {"gateway restart", FAULT_GW_OFF, 100, {5, 15}, {1000, 5000}},
    {"gateway off 1 h", FAULT_GW_OFF, 3600000, {50, 64}, {22000, 27500}},
    {"gateway off 24 h", FAULT_GW_OFF, 86400000, {160, 330}, {68000, 145000}},
    {"power off", FAULT_POWER_OFF, 0, {4, 8}, {80, 240}},
    {"brownout", FAULT_BROWNOUT, 0, {4, 8}, {60, 240}},
    {"host stalls 0.4 s", FAULT_HOST_STALL, 400, {2, 2}, {30, 30}},
    {"host away 10 s", FAULT_HOST_AWAY, 10000, {2, 2}, {30, 30}},
    {"host away 4 min", FAULT_HOST_AWAY, 240000, {2, 2}, {30, 30}},
};

// The world changes: the door, the motion, the water; the temperature goes to -5.25 degC and back to 21.50
static void set_world(state_kind_t kind, bool on)
{
    if (kind == ST_CLIMATE) {
        sn->climate_centi_c = on ? -525 : 2150;
        sn->climate_humidity = on ? 80 : 45;
    } else {
        host_input(sn, INPUT_EVENT, on);
    }
}

// Whether the last report the host got from the sensor since got index 0 has its state. That is the world's, but a
// motion sensor's own: it holds an active state for a while, and a PIR that is high at the start is no motion yet.
static bool host_knows(state_kind_t kind, bool on)
{
    const uint8_t *mac = sensor_app.sensor.cfg.mac;
    if (sensor_app.sensor.cfg.type == SENSOR_MOTION_V1 || sensor_app.sensor.cfg.type == SENSOR_MOTION_V2) {
        on = sensor_app.sensor.pir.active;
    }
    pump_host();
    for (size_t i = n_got; i-- > 0;) {
        const pkt_t *g = &got[i];
        if (kind == ST_LEAK) {
            if (g->cmd == HOST_ALARM2 && g->n >= 21 && !memcmp(g->p + 1, mac, 8)) {
                return g->p[15] == on;
            }
        } else if (g->cmd == HOST_ALARM && g->n > 24 && !memcmp(g->p + 9, mac, 8)) {
            const uint8_t *v = g->p + 8 + 14;
            if (kind == ST_CLIMATE && g->p[8] == APP_CLIMATE) {
                int centi = (int8_t)v[0] * 100 + (int8_t)v[1];
                return abs(centi - sn->climate_centi_c) < 50 && abs(v[2] - sn->climate_humidity) < 3;
            }
            if (kind == ST_ON && (g->p[8] == APP_EVENT || g->p[8] == APP_STATUS)) {
                return v[0] == on;
            }
        }
    }
    return false;
}

static void run_fault(size_t f, state_kind_t kind, bool on, bool secure)
{
    switch (faults[f].fault) {
        case FAULT_NONE:
            set_world(kind, on);
            break;
        case FAULT_DEAF:
        case FAULT_NO_ACK: {
            host_dev_t *d = faults[f].fault == FAULT_DEAF ? gw : sn;
            d->miss_frames = 1u << 30;
            set_world(kind, on);
            run(faults[f].ms);
            d->miss_frames = 0;
            break;
        }
        case FAULT_GW_OFF:
            gw->booted = false;
            set_world(kind, on);
            host_run(faults[f].ms);
            host_boot(gw);
            host_rx_init(&host_rx);
            run(100);
            handshake();
            if (secure) {
                push_net_key();  // the gateway keeps it in RAM only
            }
            break;
        case FAULT_POWER_OFF:
        case FAULT_BROWNOUT:
            set_world(kind, on);
            sn->reset_source = faults[f].fault == FAULT_BROWNOUT ? CHIP_RESET_VDDS : CHIP_RESET_PWR_ON;
            host_boot(sn);
            sn->reset_source = CHIP_RESET_PWR_ON;
            break;
        case FAULT_HOST_STALL:
            set_world(kind, on);
            host_run(faults[f].ms);
            break;
        case FAULT_HOST_AWAY: {
            uint8_t b[256];
            set_world(kind, on);
            for (uint32_t t = 0; t < faults[f].ms; t += 100) {
                host_run(100);
                while (host_console_take(gw, b, sizeof b)) {
                }
            }
            host_rx_init(&host_rx);
            break;
        }
    }
}

static void test_state_after_faults(void)
{
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        for (int secure = 0; secure < 2; secure++) {
            boot_world();
            sn->battery = true;
            sn->has_climate = kinds[k].kind == ST_CLIMATE;
            sn->no_input[INPUT_EVENT] = sn->has_climate;
            set_world(kinds[k].kind, false);
            host_boot(sn);
            run(400);
            handshake();
            if (secure) {
                push_net_key();
            }
            CHECK(say(kinds[k].console, "ok", 100) && sensor_app.sensor.cfg.type == kinds[k].type);
            pair_as(false, kinds[k].type);
            run(400000);
            CHECK(sensor_app.sensor.sl.session == (bool)secure);
            for (size_t f = 0; f < sizeof faults / sizeof faults[0]; f++) {
                for (int on = 1; on >= 0; on--) {
                    n_got = 0;
                    uint64_t rx0 = host_rx_on_us(sn);
                    unsigned tx0 = sn->tx_frames;
                    run_fault(f, kinds[k].kind, on, secure);
                    uint64_t end = host_now_us(), limit = end + sensor_heartbeat_ms(&sensor_app.sensor) * 1000ull;
                    if (faults[f].fault == FAULT_HOST_AWAY) {
                        // The gateway has it: no waiting for a heartbeat. (A motion sensor holds "active" for 5 min, a
                        // climate sensor measures every 27 s.)
                        limit = end + 10000000;
                        limit += sensor_app.sensor.pir.active ? 300000000 : kinds[k].kind == ST_CLIMATE ? 27000000 : 0;
                    }
                    while (!host_knows(kinds[k].kind, on) && host_now_us() < limit) {
                        run(500);
                    }
                    unsigned tx = sn->tx_frames - tx0;
                    uint32_t rx_ms = (uint32_t)((host_rx_on_us(sn) - rx0) / 1000);
                    bool ok = host_knows(kinds[k].kind, on);
                    // a wet leak sensor goes on trying at the short interval (#204)
                    unsigned half_more = kinds[k].kind == ST_LEAK && on ? 3 : 2;
                    unsigned max_tx = faults[f].max_tx[secure] * half_more / 2;
                    uint32_t max_rx_ms = faults[f].max_rx_ms[secure] * half_more / 2;
                    if (!ok || tx > max_tx || rx_ms > max_rx_ms) {
                        fprintf(stderr, "%s%s, %s, state %d: %s after %u s; %u frames sent, receiver on for %u ms\n",
                                kinds[k].console, secure ? " secured" : "", faults[f].name, on,
                                ok ? "known" : "not known", (unsigned)((host_now_us() - end) / 1000000), tx, rx_ms);
                    }
                    CHECK(ok && tx <= max_tx && rx_ms <= max_rx_ms);
                    run(400000);
                    CHECK(host_knows(kinds[k].kind, on));  // and it stays right
                }
            }
        }
    }
}

int main(void)
{
    test_pairing_and_events();
    test_battery_under_load();
    test_reset_keeps_the_pairing();
    test_heartbeat();
    test_inputs();
    test_change_while_off();
    test_battery_led();
    test_battery_console_awake();
    test_any_nv_page_boots();
    test_board_mac();
    test_retried_report();
    test_pair_again_as_another_type();
    test_ccfg_is_safe();
    test_ccfg_restore();
    test_gateway_on_any_pan();
    test_gateway_without_radio();
    test_sensor_without_radio();
    test_gateway_announces_itself();
    test_secure_link();
    test_gateway_skips_stray_bytes();
    test_gateway_build_info();
    test_software_sbl_entry_apps();
    test_zero_ladder_migration();
    test_motion_v1_pir_and_ota();
    test_two_reports_at_once();
    test_ota_multi_sensor_and_wildcard();
    test_repurposed_diy_profile_and_ota();
    test_ota_update();
    test_secure_ota_without_button();
    test_ota_lossy();
    test_ota_from_the_console();
    test_ota_reset_midway();
    test_ota_bad_crc();
    test_ota_battery();
    test_ota_staged_late_in_the_window();
    test_ota_resumable();
    test_ota_cross_slot_reloc();
    test_ota_unified_delta();
    test_ota_battery_per_page();
    test_ota_refused();
    test_ota_off_and_not_a_slot_image();
    test_sniffer_max_frame();
    test_sensor_app_edge_cases();
    test_ows_sensor_info();
    test_ack_frame_pending();
    test_ows_sensor_cmd();
    test_ows_sensor_rollback();
    test_ows_sensor_cfg();
    test_secure_downlink_cmd();
    test_secure_large_frame_retry();
    test_sl_session_loss_recovery();
    test_remote_seclink_provision();
    test_remote_roaming_migration();
    test_coverage_gaps();
    test_brownout_boot_suppression();
    test_battery_reliability();
    test_motion_in_tx_blank();
    test_unkeyed_outage_and_watchdog();
    test_leak_v2_app();
    test_climate_v2_app();
    test_low_battery_clears();
    test_idle_cost();
    test_state_after_faults();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
