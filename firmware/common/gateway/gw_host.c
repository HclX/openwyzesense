// Gateway host command dispatcher: stock Wyze dongle protocol (FACTS.md §9) and OWS 0x53F0 subcommands.
#include "gw_internal.h"

#include <string.h>

#include "build_info.h"
#include "endian.h"
#include "host_proto.h"
#include "mac154.h"
#include "seclink.h"
#include "timeutil.h"
#include "wyze_app.h"

static const char VERSION[] = "0.0.0.47 V1.8 Gateway GW3U";

// OWS_SUB_CCFG (gateway.h): two steps, both bound to the magic and this chip's address.
static void ccfg_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    static const uint8_t status_of[] = {GW_CCFG_OK, GW_CCFG_ALREADY_RIGHT, GW_CCFG_NOT_SAFE, GW_CCFG_FAILED};
    uint8_t out[6] = {0, GW_CCFG_REFUSED};
    size_t n = 2;
    bool ok = gw->io.ccfg && len >= 25 && !memcmp(payload, GW_CCFG_MAGIC, 16) && (payload[16] == 1 || payload[16] == 2);
    if (ok) {
        ok = ows_get_be64(payload + 17) == gw->chip_ieee;
    }
    if (ok) {
        out[0] = payload[16];
    }
    if (ok && payload[16] == 1) {
        int st = gw->io.ccfg(gw->io.ctx, false);
        if (st) {
            out[1] = status_of[st & 3];
        } else {  // armed: the nonce the confirm must carry
            uint8_t seed[16];
            memcpy(seed, &gw->now_ms, 4);
            memcpy(seed + 4, &gw->chip_ieee, 8);
            memcpy(seed + 12, &gw->ccfg_nonce, 4);
            gw->ccfg_nonce = crc32_ieee(seed, sizeof seed) | 1u;
            gw->ccfg_until = gw->now_ms + GW_CCFG_ARM_MS;
            gw->ccfg_armed = true;
            out[1] = GW_CCFG_OK;
            ows_put_be32(out + 2, gw->ccfg_nonce);
            n = 6;
        }
    } else if (ok) {
        if (gw->ccfg_armed && len >= 29 && ows_get_be32(payload + 25) == gw->ccfg_nonce &&
            time_before(gw->now_ms, gw->ccfg_until)) {
            out[1] = status_of[gw->io.ccfg(gw->io.ctx, true) & 3];
        }
        gw->ccfg_armed = false;  // one confirm per arm, whatever it was
    }
    gw_ows_send(gw, OWS_SUB_CCFG, out, n);
}

static void flags_apply(gateway_t *gw, const uint8_t *payload, size_t len, uint8_t out[8])
{
    if (len >= 4) {
        gw->flags = ows_get_be32(payload) & GW_FLAGS_SUPPORTED;
        memset(gw->seen, 0, sizeof gw->seen);
        if (!(gw->flags & GW_FLAG_OTA)) {
            gw_ota_reset(gw);
        }
    }
    ows_put_be32(out, gw->flags);
    ows_put_be32(out + 4, GW_FLAGS_SUPPORTED);
}

// OWS_SUB_BUILD_INFO (0x53F0 0x02): split into <= 55 B pages so each fits CH554 USB-HID (<= 56 B) and unacked[64].
static void build_info_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    uint8_t part = len ? payload[0] : 0;
    uint8_t out[OWS_MAX_PAYLOAD];
    if (!gw->build_info || gw->build_info_len < sizeof(build_info_t) || part > 2) {
        gw_ows_send(gw, OWS_SUB_BUILD_INFO, NULL, 0);
        return;
    }
    const uint8_t *raw = gw->build_info;
    if (part == 0) {
        memcpy(out, raw, 40);            // header(8) + id(8) + product(24)
        memcpy(out + 40, raw + 64, 12);  // app(12)
        gw_ows_send(gw, OWS_SUB_BUILD_INFO, out, OWS_BUILD_INFO_P0_LEN - 1);
    } else if (part == 1) {
        memcpy(out, raw + 8, 8);         // id(8)
        memcpy(out + 8, raw + 40, 24);   // board(24)
        memcpy(out + 32, raw + 76, 22);  // version[0..21](22)
        gw_ows_send(gw, OWS_SUB_BUILD_INFO, out, OWS_BUILD_INFO_P1_LEN - 1);
    } else {
        memcpy(out, raw + 8, 8);        // id(8)
        memcpy(out + 8, raw + 98, 18);  // version[22..39](18)
        gw_ows_send(gw, OWS_SUB_BUILD_INFO, out, OWS_BUILD_INFO_P2_LEN - 1);
    }
}

static bool normalize_mac(const uint8_t in[8], uint8_t out[8])
{
    for (int i = 0; i < 8; i++) {
        uint8_t c = in[i];
        if (c >= 'a' && c <= 'f') {
            c = (uint8_t)(c - 'a' + 'A');
        }
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
        out[i] = c;
    }
    return memcmp(out, "00000000", 8) != 0;
}

static uint8_t apply_network(gateway_t *gw, uint16_t pan, uint16_t short_addr, uint64_t ext)
{
    if (pan == 0x0000 || pan == 0xFFFF || short_addr >= 0xFFFE) {
        return GW_CCFG_REFUSED;
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == short_addr) {
            return GW_CCFG_REFUSED;
        }
    }
    uint16_t old_pan = gw->pan;
    uint16_t old_short = gw->short_addr;
    uint64_t old_ext = gw->ext;
    gw->pan = pan;
    gw->short_addr = short_addr;
    gw->ext = ext;
    if (gw->nv && !gw_save_network(gw)) {
        gw->pan = old_pan;
        gw->short_addr = old_short;
        gw->ext = old_ext;
        return GW_CCFG_FAILED;
    }
    if (gw->nv && pan != old_pan) {
        for (size_t i = 0; i < gw->n_sensors; i++) {
            if (!gw_nv_save_sensor(gw, &gw->sensors[i])) {
                return GW_CCFG_FAILED;
            }
        }
    }
    gw->permit = false;
    memset(gw->pending, 0, sizeof gw->pending);
    memset(gw->joining, 0, sizeof gw->joining);
    memset(gw->seen, 0, sizeof gw->seen);
    gw_ota_clear_active(gw);
    for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
        gw->ota.targets[i].associating = false;
    }
    return GW_CCFG_OK;
}

// OWS_SUB_NETWORK (0x53F0 0x04): [] queries, [pan_le16, short_le16, ext_le64] sets coordinator identity in OWNV item 1.
static void network_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    uint8_t out[13];
    uint8_t st = GW_CCFG_REFUSED;
    if (len == 0) {
        st = GW_CCFG_OK;
    } else if (len == 12) {
        st = apply_network(gw, ows_get_le16(payload), ows_get_le16(payload + 2), ows_get_le64(payload + 4));
    }
    out[0] = st;
    ows_put_le16(out + 1, gw->pan);
    ows_put_le16(out + 3, gw->short_addr);
    ows_put_le64(out + 5, gw->ext);
    gw_ows_send(gw, OWS_SUB_NETWORK, out, sizeof out);
}

static void nv_import_add_sensor(gateway_t *gw, const uint8_t *payload, size_t len, uint8_t out[20])
{
    uint8_t mac[8];
    if (len < 12 || len > 15 || !normalize_mac(payload + 1, mac)) {
        out[1] = GW_CCFG_REFUSED;
        out[2] = (uint8_t)gw->n_sensors;
        gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 3);
        return;
    }
    uint16_t addr = ows_get_le16(payload + 9);
    uint8_t type = payload[11];
    bool have_sub = len == 14 || len == 15;
    bool have_flags = len == 13 || len == 15;  // the secured mark carried over in a handover (#28)
    uint16_t sub = have_sub ? ows_get_le16(payload + 12) : 0;
    if (addr == 0x0000 || addr >= 0xFFFE || addr == gw->short_addr) {
        out[1] = GW_CCFG_REFUSED;
        out[2] = (uint8_t)gw->n_sensors;
        gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 3);
        return;
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (memcmp(gw->sensors[i].mac, mac, 8) != 0 &&
            (gw->sensors[i].short_addr == addr || (have_sub && gw->sensors[i].nv_sub == sub))) {
            out[1] = GW_CCFG_REFUSED;
            out[2] = (uint8_t)gw->n_sensors;
            gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 3);
            return;
        }
    }
    gw_sensor_t *s = gw_sensor_by_mac(gw, mac);
    bool added = !s;
    uint16_t target_sub = s ? (have_sub ? sub : s->nv_sub) : (have_sub ? sub : gw_free_sub(gw));
    if (!s) {
        if (gw->n_sensors >= GW_MAX_SENSORS) {
            out[1] = 0xE1;
            out[2] = (uint8_t)gw->n_sensors;
            gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 3);
            return;
        }
        s = &gw->sensors[gw->n_sensors++];
        memset(s, 0, sizeof *s);
        memcpy(s->mac, mac, 8);
        s->nv_sub = target_sub;
    } else if (have_sub && s->nv_sub != sub) {
        if (gw->nv) {
            nv_delete(gw->nv, NV_SENSOR, s->nv_sub);
        }
        s->nv_sub = sub;
    }
    s->short_addr = addr;
    s->type = type;
    if (have_flags) {
        s->secure = (payload[len - 1] & OWS_NV_SENSOR_SECURE) != 0;
    }
    bool ok = gw_nv_save_sensor(gw, s) && (!added || gw_nv_save_count(gw));
    gw_sort_sensors(gw);
    out[1] = ok ? GW_CCFG_OK : GW_CCFG_FAILED;
    out[2] = (uint8_t)gw->n_sensors;
    gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 3);
}

// OWS_SUB_NV_IMPORT (0x53F0 0x06): zero-ladder sensor-table import & export (CLEAR / SET_NET / ADD_SENSOR / GET_SENSOR).
static void nv_import_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    uint8_t out[20];
    if (len < 1) {
        out[0] = 0;
        out[1] = GW_CCFG_REFUSED;
        gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 2);
        return;
    }
    uint8_t op = payload[0];
    out[0] = op;
    if (op == OWS_NV_CLEAR) {
        if (len != 1) {
            out[1] = GW_CCFG_REFUSED;
            gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 2);
            return;
        }
        gw->permit = false;
        gw->list_active = false;
        memset(gw->pending, 0, sizeof gw->pending);
        memset(gw->joining, 0, sizeof gw->joining);
        memset(gw->seen, 0, sizeof gw->seen);
        memset(gw->sessions, 0, sizeof gw->sessions);
        gw_ota_reset(gw);
        for (size_t i = 0; i < gw->n_sensors; i++) {
            if (gw->nv) {
                nv_delete(gw->nv, NV_SENSOR, gw->sensors[i].nv_sub);
            }
        }
        gw->n_sensors = 0;
        out[1] = gw_nv_save_count(gw) ? GW_CCFG_OK : GW_CCFG_FAILED;
        gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 2);
        return;
    }
    if (op == OWS_NV_SET_NET) {
        if (len != 13) {
            out[1] = GW_CCFG_REFUSED;
        } else {
            out[1] = apply_network(gw, ows_get_le16(payload + 1), ows_get_le16(payload + 3), ows_get_le64(payload + 5));
        }
        gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 2);
        return;
    }
    if (op == OWS_NV_ADD_SENSOR) {
        nv_import_add_sensor(gw, payload, len, out);
        return;
    }
    if (op == OWS_NV_GET_SENSOR) {
        if ((len != 2 && len != 3) || payload[1] >= gw->n_sensors) {
            out[1] = GW_CCFG_REFUSED;
            out[2] = (uint8_t)gw->n_sensors;
            out[3] = len >= 2 ? payload[1] : 0;
            gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 4);
            return;
        }
        uint8_t idx = payload[1];
        const gw_sensor_t *s = &gw->sensors[idx];
        out[1] = GW_CCFG_OK;
        out[2] = (uint8_t)gw->n_sensors;
        out[3] = idx;
        ows_put_le16(out + 4, s->nv_sub);
        memcpy(out + 6, s->mac, 8);
        ows_put_le16(out + 14, s->short_addr);
        out[16] = s->type;
        out[17] = s->secure ? OWS_NV_SENSOR_SECURE : 0;  // only when asked: older hosts expect 17 bytes
        gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, len == 3 ? 18 : 17);
        return;
    }
    out[1] = GW_CCFG_REFUSED;
    gw_ows_send(gw, OWS_SUB_NV_IMPORT, out, 2);
}

// OWS_SUB_ADDR_RANGE (0x53F0 0x23): [] queries, [first_le16, last_le16] sets the addresses new sensors get.
static void addr_range_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    uint8_t out[5];
    uint8_t st = GW_CCFG_REFUSED;
    if (len == 0) {
        st = GW_CCFG_OK;
    } else if (len == 4) {
        uint16_t first = ows_get_le16(payload);
        uint16_t last = ows_get_le16(payload + 2);
        if (first != 0 && first <= last && last <= 0xFFFD) {
            gw->addr_first = first;
            gw->addr_last = last;
            st = GW_CCFG_OK;
        }
    }
    out[0] = st;
    ows_put_le16(out + 1, gw->addr_first);
    ows_put_le16(out + 3, gw->addr_last);
    gw_ows_send(gw, OWS_SUB_ADDR_RANGE, out, sizeof out);
}

static void ows_command(gateway_t *gw, const host_pkt_t *h)
{
    uint8_t out[8];
    // Legacy un-sub-IDed 0x53F0 flags query (len == 0) or 4-byte set (payload[0] == 0: no OWS_SUB_* uses 0x00)
    if (h->len == 0 || (h->len == 4 && h->payload[0] == 0x00)) {
        flags_apply(gw, h->payload, h->len, out);
        gw_host_send(gw, HOST_OWS_RSP, out, 8);
        return;
    }
    const uint8_t *sub = h->payload + 1;
    size_t sub_len = h->len - 1;
    switch (h->payload[0]) {
        case OWS_SUB_FLAGS:
            if (sub_len == 0 || sub_len == 4) {
                flags_apply(gw, sub, sub_len, out);
                gw_ows_send(gw, OWS_SUB_FLAGS, out, 8);
            }
            break;
        case OWS_SUB_BUILD_INFO:
            build_info_command(gw, sub, sub_len);
            break;
        case OWS_SUB_CCFG:
            ccfg_command(gw, sub, sub_len);
            break;
        case OWS_SUB_NETWORK:
            network_command(gw, sub, sub_len);
            break;
        case OWS_SUB_ENTER_SBL:
            if (!gw->usb_hid && sub_len == 4 && !memcmp(sub, "OSBL", 4) && gw->io.sbl &&
                gw->io.sbl(gw->io.ctx, false)) {
                gw_ows_send(gw, OWS_SUB_ENTER_SBL, (const uint8_t *)"\x00", 1);
                gw->io.sbl(gw->io.ctx, true);
            } else {
                gw_ows_send(gw, OWS_SUB_ENTER_SBL, (const uint8_t *)"\xE0", 1);
            }
            break;
        case OWS_SUB_HOST_STATS: {
            uint8_t out[5];
            ows_put_be32(out, gw->alarms_lost);
            out[4] = gw_alarms_waiting(gw);
            gw_ows_send(gw, OWS_SUB_HOST_STATS, out, sizeof out);
            break;
        }
        case OWS_SUB_NV_IMPORT:
            nv_import_command(gw, sub, sub_len);
            break;
        case OWS_SUB_OTA_OFFER:
            gw_ota_offer_command(gw, sub, sub_len);
            break;
        case OWS_SUB_OTA_DATA:
            gw_ota_data_command(gw, sub, sub_len);
            break;
        case OWS_SUB_ADDR_RANGE:
            addr_range_command(gw, sub, sub_len);
            break;
        case OWS_SUB_REQ_SENSOR_INFO: {
            uint8_t st = GW_CCFG_REFUSED;
            if (sub_len == 8) {
                gw_sensor_t *s = gw_sensor_by_mac(gw, sub);
                if (s) {
                    s->info_req = true;
                    st = GW_CCFG_OK;
                }
            }
            gw_ows_send(gw, OWS_SUB_REQ_SENSOR_INFO, &st, 1);
            break;
        }
        case OWS_SUB_NET_KEY:  // the secured link's network key: RAM only, pushed by the host at every start
            if (sub_len == 16) {
                memcpy(gw->net_key, sub, 16);
                gw->have_net_key = true;
            }
            out[0] = gw->have_net_key;
            gw_ows_send(gw, OWS_SUB_NET_KEY, out, 1);
            break;
        case OWS_SUB_SENSOR_CMD: {
            uint8_t st = GW_CCFG_REFUSED;
            if (sub_len >= 12) {
                uint8_t op = sub[9];
                uint8_t plen = sub[11];
                if (plen <= OWS_CMD_MAX_DATA && sub_len == (size_t)(12 + plen)) {
                    gw_sensor_t *s = gw_sensor_by_mac(gw, sub);
                    if (s && !gw_joining(gw, s->short_addr)) {
                        if (op == OWS_CMD_CANCEL) {
                            gw_cancel_downlinks(gw, s->short_addr);
                            st = GW_CCFG_OK;
                        } else {
                            uint8_t c6[5 + OWS_CMD_MAX_DATA];
                            c6[0] = APP_OWS_CMD;
                            memcpy(c6 + 1, sub + 8, (size_t)(4 + plen));
                            if (gw_queue_downlink(gw, s->short_addr, c6, (size_t)(5 + plen))) {
                                st = GW_CCFG_OK;
                            }
                        }
                    }
                }
            }
            gw_ows_send(gw, OWS_SUB_SENSOR_CMD, &st, 1);
            break;
        }
        case OWS_SUB_PROVISION_KEY: {
            uint8_t st = GW_CCFG_REFUSED;
            if (sub_len == 8 && gw->have_net_key && (gw->flags & GW_FLAG_ANNOUNCE)) {
                gw_sensor_t *s = gw_sensor_by_mac(gw, sub);
                if (s && !gw_joining(gw, s->short_addr) && !s->secure) {
                    uint8_t key[2 + 16] = {APP_OURS, SL_KEY};
                    sl_sensor_key(gw->net_key, sub, key + 2);
                    if (gw_queue_downlink(gw, s->short_addr, key, sizeof key)) {
                        s->info_req = true;  // send B0 (A6_OURS_SECURE + FP=1) right before SL_KEY
                        st = GW_CCFG_OK;
                    }
                }
            }
            gw_ows_send(gw, OWS_SUB_PROVISION_KEY, &st, 1);
            break;
        }
        case OWS_SUB_SECLINK_DIAG:
            gw_diag_command(gw, sub, sub_len);
            break;
        default:
            break;
    }
}

void gw_host(gateway_t *gw, const uint8_t *pkt, size_t len)
{
    host_pkt_t h;
    uint8_t ack[8], out[16];
    if (!host_parse(pkt, len, &h) || h.to_host) {
        return;
    }
    if (h.cmd == HOST_ACK) {  // the host has it: stop resending the oldest matching packet
        size_t match = UNACKED_SLOTS;
        for (size_t i = 0; i < UNACKED_SLOTS; i++) {
            if (!gw->unacked[i].used || gw_unacked_cmd(gw, i) != h.acked) {
                continue;
            }
            if (match == UNACKED_SLOTS || time_before(gw->unacked[i].order, gw->unacked[match].order)) {
                match = i;
            }
        }
        if (match < UNACKED_SLOTS) {
            gw->unacked[match].used = false;
            gw_pump_sensor_list(gw);
        }
        return;
    }
    if (h.cmd >> 8 == HOST_ASYNC) {
        gw->io.host(gw->io.ctx, ack, host_build_ack(ack, h.cmd, true));
    }

    switch (h.cmd) {
        case HOST_UPDATE_MODE:  // stock answers 0x4313; dongle CH554 resets in HW, direct-UART gateways jump to SBL
            gw_host_send(gw, h.cmd + 1, NULL, 0);
            if (!gw->usb_hid && gw->io.sbl && gw->io.sbl(gw->io.ctx, false)) {
                gw->io.sbl(gw->io.ctx, true);
            }
            break;
        case HOST_INQUIRY:
            gw_host_send(gw, h.cmd + 1, (const uint8_t *)"\x01", 1);
            break;
        case HOST_GET_ENR:  // stock: a per-dongle function of the token (open); the host checks the length
            memset(out, 0, 16);
            gw_host_send(gw, h.cmd + 1, out, 16);
            break;
        case HOST_GET_MAC:
            gw_host_send(gw, h.cmd + 1, gw->mac, 8);
            break;
        case HOST_GET_VERSION:
            gw_host_send(gw, h.cmd + 1, (const uint8_t *)VERSION, sizeof VERSION - 1);
            break;
        case HOST_FINISH_AUTH:
            gw_host_send(gw, h.cmd + 1, NULL, 0);
            gw->time_req_armed = true;
            gw->next_time_req_ms = gw->now_ms + GW_TIME_REQ_FIRST_MS;
            break;
        case HOST_SET_SCAN:
            gw->permit = h.len && h.payload[0] == 1;
            gw_host_send(gw, h.cmd + 1, NULL, 0);  // empty, as the stock dongle answers
            break;
        case HOST_GET_R1: {  // MAC + 16-byte token -> A4 on that sensor's next poll
            int32_t s = h.len >= 24 ? gw_short_of(gw, h.payload) : -1;
            gw_pending_t *p = s >= 0 ? gw_queue(gw, (uint64_t)s, PEND_JOIN_TOKEN) : NULL;
            if (p) {
                memcpy(p->data, h.payload + 8, 16);
            }
            break;
        }
        case HOST_VERIFY_SENSOR: {  // MAC + ff 04 -> A6 (ff 04 00 00 + clock)
            int32_t s = h.len >= 10 ? gw_short_of(gw, h.payload) : -1;
            gw_pending_t *p = s >= 0 ? gw_queue(gw, (uint64_t)s, PEND_JOIN_DONE) : NULL;
            if (p) {
                memcpy(p->data, h.payload + 8, 2);
            }
            if (s >= 0) {  // a (re)pairing: no session until it says hello with the key it gets now
                gw_drop_session(gw, (uint16_t)s);
                for (size_t i = 0; i < gw->n_sensors; i++) {
                    if (gw->sensors[i].short_addr == (uint16_t)s && gw->sensors[i].secure) {
                        gw->sensors[i].secure = false;  // a sensor back on stock firmware reports again
                        gw_nv_save_sensor(gw, &gw->sensors[i]);
                    }
                }
            }
            if (p && gw->have_net_key && (gw->flags & GW_FLAG_ANNOUNCE)) {  // its key, after the A6 (4.1 F1: in clear)
                uint8_t key[2 + 16] = {APP_OURS, SL_KEY};
                sl_sensor_key(gw->net_key, h.payload, key + 2);
                gw_queue_ours(gw, (uint16_t)s, key, sizeof key);
            }
            if (h.len >= 8) {
                gw_forget_joining_mac(gw, h.payload);
            }
            if (s >= 0) {
                gw_forget_joining_short(gw, (uint16_t)s);
            }
            gw_host_send(gw, h.cmd + 1, NULL, 0);
            break;
        }
        case HOST_SEND_KEYPAD: {  // MAC(8) + 0xE9 + n + data[n] -> RF keypad reply on the next poll
            if (h.len < 10 || h.payload[8] != 0xE9) {
                break;
            }
            size_t n = h.payload[9];
            if (h.len < 10 + n || n < 1 || n > sizeof(((gw_pending_t *)0)->data) - 2) {
                break;
            }
            int32_t s = gw_short_of(gw, h.payload);
            gw_pending_t *p = s >= 0 ? gw_queue(gw, (uint64_t)s, PEND_KEYPAD_REPLY) : NULL;
            if (p) {
                p->data[0] = 0xE9;
                p->data[1] = (uint8_t)n;
                memcpy(p->data + 2, h.payload + 10, n);
                p->len = (uint8_t)(2 + n);
            }
            break;
        }
        case HOST_GET_SENSOR_COUNT:
            out[0] = (uint8_t)gw->n_sensors;
            gw_host_send(gw, h.cmd + 1, out, 1);
            break;
        case HOST_GET_SENSOR_LIST: {
            size_t n = h.len ? h.payload[0] : gw->n_sensors;
            if (n > gw->n_sensors) {
                n = gw->n_sensors;
            }
            gw->list_cursor = 0;
            gw->list_limit = (uint16_t)n;
            gw->list_active = n > 0;
            gw_pump_sensor_list(gw);
            break;
        }
        case HOST_DELETE_SENSOR:
            if (h.len < 8) {
                break;
            }
            gw_remove_sensor(gw, h.payload);
            memcpy(out, h.payload, 8);
            out[8] = 0xFF;
            gw_host_send(gw, h.cmd + 1, out, 9);
            break;
        case HOST_DELETE_ALL:
            memset(gw->joining, 0, sizeof gw->joining);
            gw->list_active = false;
            while (gw->n_sensors) {
                gw_remove_sensor(gw, gw->sensors[0].mac);
            }
            gw_host_send(gw, h.cmd + 1, (const uint8_t *)"\xff", 1);
            break;
        case HOST_TIME_SYNC:
            if (h.len >= 8) {
                gw->clock_ms = ows_get_be64(h.payload);
            }
            break;
        case HOST_OWS_BUILD_INFO_LEGACY:  // temporary read-only alias (-> 0x53FB) for rolling ESP updates
            gw_host_send(gw, h.cmd + 1, gw->build_info, gw->build_info ? gw->build_info_len : 0);
            break;
        case HOST_OWS_CMD:
            ows_command(gw, &h);
            break;
        default:
            break;
    }
}
