// Gateway core lifecycle, periodic timer tick, and host packet framing/resends.
// Subsystems live in gw_table.c, gw_seclink.c, gw_ota.c, gw_rf.c, and gw_host.c.
#include "gw_internal.h"

#include <string.h>

#include "host_proto.h"
#include "timeutil.h"

// An async packet the host does not ACK goes out 4 times in all, ~160 ms apart (stock dongle 77A85A36).
#define HOST_SENDS     4u
#define HOST_RESEND_MS 160u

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
    gw->flags = GW_FLAG_ANNOUNCE;  // our devices recognise each other by default (R3 amended, #28)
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

static bool has_free_unacked(const gateway_t *gw)
{
    for (size_t i = 0; i < GW_MAX_UNACKED; i++) {
        if (!gw->unacked[i].used) {
            return true;
        }
    }
    return false;
}

void gw_host_send(gateway_t *gw, uint16_t cmd, const uint8_t *payload, size_t n)
{
    uint8_t pkt[HOST_MAX_PACKET];
    size_t len = host_build(pkt, cmd, payload, n, true);
    if (!len) {
        return;
    }
    gw->io.host(gw->io.ctx, pkt, len);
    if (cmd >> 8 != HOST_ASYNC || len > sizeof gw->unacked[0].pkt) {
        return;
    }
    for (size_t i = 0; i < GW_MAX_UNACKED; i++) {  // keep it for resending until ACKed
        if (gw->unacked[i].used) {
            continue;
        }
        gw->unacked[i].used = true;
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
    if (gw->time_req_armed && time_reached(now_ms, gw->next_time_req_ms)) {
        gw->next_time_req_ms = now_ms + GW_TIME_REQ_EVERY_MS;
        gw_host_send(gw, HOST_TIME_SYNC_REQ, NULL, 0);
    }
    for (;;) {
        size_t oldest = GW_MAX_UNACKED;
        for (size_t i = 0; i < GW_MAX_UNACKED; i++) {
            if (!gw->unacked[i].used || time_before(now_ms, gw->unacked[i].next_ms)) {
                continue;
            }
            if (oldest == GW_MAX_UNACKED || time_before(gw->unacked[i].order, gw->unacked[oldest].order)) {
                oldest = i;
            }
        }
        if (oldest == GW_MAX_UNACKED) {
            break;
        }
        gw->io.host(gw->io.ctx, gw->unacked[oldest].pkt, gw->unacked[oldest].len);
        gw->unacked[oldest].next_ms = now_ms + HOST_RESEND_MS;
        if (++gw->unacked[oldest].sends == HOST_SENDS) {
            gw->unacked[oldest].used = false;
        }
    }
    gw_pump_sensor_list(gw);
}
