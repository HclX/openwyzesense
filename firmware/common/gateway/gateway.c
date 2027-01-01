// Gateway core lifecycle, periodic timer tick, and host packet framing/resends.
// Subsystems live in gw_table.c, gw_seclink.c, gw_ota.c, gw_rf.c, and gw_host.c.
#include "gw_internal.h"

#include <string.h>

#include "host_proto.h"
#include "timeutil.h"
#include "wyze_app.h"

// An async packet the host does not ACK goes out 4 times in all, ~160 ms apart (stock dongle 77A85A36).
#define HOST_SENDS     4u
#define HOST_RESEND_MS 160u

// An alarm nobody ACKs is kept, as its sensor will not send it again (#201): the kept ones go out in order, one every
// HOST_KEPT_GAP_MS, then again after HOST_KEPT_EVERY_MS. A new alarm waits behind them: the host takes an event that is
// older than the last one for a copy.
#define HOST_KEPT_GAP_MS   20u
#define HOST_KEPT_EVERY_MS 5000u

void gw_init(gateway_t *gw, uint16_t pan, uint16_t short_addr, uint64_t ext, const uint8_t mac[8], const gw_io_t *io)
{
    memset(gw, 0, sizeof *gw);
    gw->pan = pan;
    gw->short_addr = short_addr;
    gw->ext = ext;
    memcpy(gw->mac, mac, 8);
    gw->io = *io;
    gw->chip_ieee = ext;
    gw->rng = (uint32_t)(ext ^ (ext >> 32)) | 1u;  // differs per chip; never 0 (xorshift)
    gw->addr_first = 0x0001;
    gw->addr_last = 0xFFFD;
    gw->flags = GW_FLAG_ANNOUNCE | GW_FLAG_DIAG;  // ours mark (#28) + seclink/seq diagnostics (#238)
}

uint32_t gw_next_random(gateway_t *gw)
{
    uint32_t x = gw->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    gw->rng = x;
    return x;
}

// Whether this host packet is one to keep. Not a keypad's: it carries no time, so a PIN that reaches the host minutes
// late would count as just typed.
static bool is_alarm(const uint8_t *pkt)
{
    uint16_t cmd = (uint16_t)((uint16_t)pkt[2] << 8 | pkt[4]);
    return cmd == HOST_ALARM || (cmd == HOST_ALARM2 && pkt[3] >= 11 && pkt[5 + 9] != SENSOR_KEYPAD);
}

static size_t count_unacked(const gateway_t *gw, bool kept)
{
    size_t n = 0;
    for (size_t i = 0; i < UNACKED_SLOTS; i++) {
        n += gw->unacked[i].used && gw->unacked[i].kept == kept;
    }
    return n;
}

static bool has_free_unacked(const gateway_t *gw)
{
    return count_unacked(gw, false) < GW_MAX_UNACKED;
}

static bool normal_alarms_full(const gateway_t *gw)
{
    size_t n = 0;
    for (size_t i = 0; i < UNACKED_SLOTS; i++) {
        n += gw->unacked[i].used && !gw->unacked[i].kept && is_alarm(gw->unacked[i].pkt);
    }
    return n >= GW_MAX_UNACKED;
}

uint8_t gw_alarms_waiting(const gateway_t *gw)
{
    uint8_t n = 0;
    for (size_t i = 0; i < UNACKED_SLOTS; i++) {
        n += gw->unacked[i].used && is_alarm(gw->unacked[i].pkt);
    }
    return n;
}

// The oldest kept alarm that came after the one with this order number; any, if after is NULL. UNACKED_SLOTS: none.
static size_t oldest_kept(const gateway_t *gw, const uint32_t *after)
{
    size_t oldest = UNACKED_SLOTS;
    for (size_t i = 0; i < UNACKED_SLOTS; i++) {
        if (!gw->unacked[i].used || !gw->unacked[i].kept || (after && !time_before(*after, gw->unacked[i].order))) {
            continue;
        }
        if (oldest == UNACKED_SLOTS || time_before(gw->unacked[i].order, gw->unacked[oldest].order)) {
            oldest = i;
        }
    }
    return oldest;
}

static void drop_alarm(gateway_t *gw, size_t i)
{
    gw->unacked[i].used = false;
    gw->alarms_lost++;
}

// Drops the oldest kept alarms until there are at most max
static void limit_kept(gateway_t *gw, size_t max)
{
    while (count_unacked(gw, true) > max) {
        drop_alarm(gw, oldest_kept(gw, NULL));
    }
}

static void kept_tick(gateway_t *gw)
{
    size_t i;
    while ((i = oldest_kept(gw, NULL)) < UNACKED_SLOTS && gw->now_ms - gw->unacked[i].at_ms >= GW_KEPT_MS) {
        drop_alarm(gw, i);
    }
    if (i == UNACKED_SLOTS) {
        gw->kept_round = false;
        gw->kept_next_ms = gw->now_ms + HOST_KEPT_EVERY_MS;  // for the first one to come
        return;
    }
    if (time_before(gw->now_ms, gw->kept_next_ms)) {
        return;
    }
    i = oldest_kept(gw, gw->kept_round ? &gw->kept_sent : NULL);
    gw->kept_round = i < UNACKED_SLOTS;
    if (!gw->kept_round) {
        gw->kept_next_ms = gw->now_ms + HOST_KEPT_EVERY_MS;
        return;
    }
    gw->io.host(gw->io.ctx, gw->unacked[i].pkt, gw->unacked[i].len);
    gw->kept_sent = gw->unacked[i].order;
    gw->kept_next_ms = gw->now_ms + HOST_KEPT_GAP_MS;
}

void gw_host_send(gateway_t *gw, uint16_t cmd, const uint8_t *payload, size_t n)
{
    uint8_t pkt[HOST_MAX_PACKET];
    size_t len = host_build(pkt, cmd, payload, n, true);
    if (!len) {
        return;
    }
    bool fits = len <= sizeof gw->unacked[0].pkt;
    bool alarm = fits && is_alarm(pkt);
    bool behind = alarm && (count_unacked(gw, true) > 0 || normal_alarms_full(gw));
    if (!behind) {
        gw->io.host(gw->io.ctx, pkt, len);
    }
    if (cmd >> 8 != HOST_ASYNC || !fits) {
        return;
    }
    bool kept = behind || !has_free_unacked(gw);
    if (kept && !alarm) {
        return;
    }
    if (kept) {
        limit_kept(gw, GW_MAX_KEPT - 1);
        if (count_unacked(gw, true) > 0 && !gw->kept_round) {
            gw->kept_next_ms = gw->now_ms;  // a new alarm does not wait for the next round
        } else if (count_unacked(gw, true) == 0) {
            gw->kept_next_ms = gw->now_ms + HOST_RESEND_MS;  // let earlier un-ACKed alarms retry first
        }
    }
    for (size_t i = 0; i < UNACKED_SLOTS; i++) {  // keep it for resending until ACKed
        if (gw->unacked[i].used) {
            continue;
        }
        gw->unacked[i].used = true;
        gw->unacked[i].kept = kept;
        gw->unacked[i].at_ms = gw->now_ms;
        gw->unacked[i].sends = 1;
        gw->unacked[i].order = gw->unacked_order++;
        gw->unacked[i].next_ms = gw->now_ms + HOST_RESEND_MS;
        gw->unacked[i].len = (uint8_t)len;
        memcpy(gw->unacked[i].pkt, pkt, len);
        return;
    }
}

void gw_ows_send(gateway_t *gw, uint8_t sub_id, const uint8_t *payload, size_t n)
{
    uint8_t buf[OWS_MAX_PAYLOAD];
    if (1 + n > sizeof buf) {
        return;
    }
    buf[0] = sub_id;
    if (n) {
        memcpy(buf + 1, payload, n);
    }
    gw_host_send(gw, HOST_OWS_RSP, buf, 1 + n);
}

void gw_pump_sensor_list(gateway_t *gw)
{
    while (gw->list_active && gw->list_cursor < gw->list_limit && gw->list_cursor < gw->n_sensors &&
           has_free_unacked(gw)) {
        gw_host_send(gw, HOST_SENSOR_LIST_ITEM, gw->sensors[gw->list_cursor++].mac, 8);
    }
    if (gw->list_cursor >= gw->list_limit || gw->list_cursor >= gw->n_sensors) {
        gw->list_active = false;
    }
}

void gw_tick(gateway_t *gw, uint32_t now_ms)
{
    gw->now_ms = now_ms;
    if (gw->beacon_due && time_reached(now_ms, gw->beacon_at_ms)) {
        gw->beacon_due = false;
        gw_send_beacon(gw);  // with the permit as it is now
    }
    gw_expire_joining(gw);
    gw_diag_flush(gw, now_ms);
    if (gw->time_req_armed && time_reached(now_ms, gw->next_time_req_ms)) {
        gw->next_time_req_ms = now_ms + GW_TIME_REQ_EVERY_MS;
        gw_host_send(gw, HOST_TIME_SYNC_REQ, NULL, 0);
    }
    for (;;) {
        size_t oldest = UNACKED_SLOTS;
        for (size_t i = 0; i < UNACKED_SLOTS; i++) {
            if (!gw->unacked[i].used || gw->unacked[i].kept || time_before(now_ms, gw->unacked[i].next_ms)) {
                continue;
            }
            if (oldest == UNACKED_SLOTS || time_before(gw->unacked[i].order, gw->unacked[oldest].order)) {
                oldest = i;
            }
        }
        if (oldest == UNACKED_SLOTS) {
            break;
        }
        gw->io.host(gw->io.ctx, gw->unacked[oldest].pkt, gw->unacked[oldest].len);
        gw->unacked[oldest].next_ms = now_ms + HOST_RESEND_MS;
        if (++gw->unacked[oldest].sends == HOST_SENDS) {
            if (is_alarm(gw->unacked[oldest].pkt)) {
                gw->unacked[oldest].kept = true;
                limit_kept(gw, GW_MAX_KEPT);
            } else {
                gw->unacked[oldest].used = false;
            }
        }
    }
    kept_tick(gw);
    gw_pump_sensor_list(gw);
}
