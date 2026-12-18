// Gateway-side OTA update wave staging and block relay (common/ota.h, docs/design/ota.md).
#include "gw_internal.h"

#include <string.h>

#include "boot_slot.h"
#include "endian.h"
#include "host_proto.h"
#include "ota.h"
#include "seclink.h"

static bool ota_has_targets(const gateway_t *gw)
{
    for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
        if (gw->ota.targets[i].used) {
            return true;
        }
    }
    return false;
}

static bool ota_is_wildcard_mac(const uint8_t mac[8])
{
    static const uint8_t zero[8];
    return !memcmp(mac, "********", 8) || !memcmp(mac, zero, 8);
}

static void ota_clear_wildcard_flags(gateway_t *gw)
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        gw->sensors[i].wildcard_done = false;
        gw->sensors[i].wildcard_skip = false;
    }
}

void gw_ota_clear_active(gateway_t *gw)
{
    gw->ota.active_src = 0;
    gw->ota.started = false;
    gw->ota.want_len = 0;
    gw->ota.filled = 0;
}

void gw_ota_reset(gateway_t *gw)
{
    memset(&gw->ota, 0, sizeof gw->ota);
    ota_clear_wildcard_flags(gw);
}

// Whether src is an eligible joined sensor in the staged wave; sets mac_out (8 bytes) when matched.
bool gw_ota_target_for(const gateway_t *gw, uint16_t src, uint8_t mac_out[8])
{
    static const uint8_t zero[8];
    if (!gw->ota.staged || gw_joining(gw, src)) {
        return false;
    }
    for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
        if (gw->ota.targets[i].used && !gw->ota.targets[i].associating &&
            gw_short_of(gw, gw->ota.targets[i].mac) == src) {
            if (mac_out) {
                memcpy(mac_out, gw->ota.targets[i].mac, 8);
            }
            return true;
        }
    }
    if (!gw->ota.wildcard) {
        return false;
    }
    size_t match = GW_MAX_SENSORS;
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == src) {
            if (match != GW_MAX_SENSORS) {
                return false;  // two sensors sharing one stock short_addr: require explicit MAC target
            }
            match = i;
        }
    }
    bool skip_active = gw->now_ms - gw->ota.wildcard_skip_ms < 15000u;
    if (match >= GW_MAX_SENSORS || !memcmp(gw->sensors[match].mac, zero, 8) || gw->sensors[match].wildcard_done ||
        (skip_active && gw->sensors[match].wildcard_skip)) {
        return false;
    }
    if (mac_out) {
        memcpy(mac_out, gw->sensors[match].mac, 8);
    }
    return true;
}

bool gw_ota_in_transfer(const gateway_t *gw, uint16_t src)
{
    return gw->ota.active_src == src && gw->ota.started;
}

// Whether src can be handed an OTA offer right now (staged for src, not already transferring, and buffer is free).
bool gw_ota_can_offer_now(const gateway_t *gw, uint16_t src)
{
    if (!gw_ota_target_for(gw, src, NULL) || gw_ota_in_transfer(gw, src)) {
        return false;
    }
    if (gw->ota.active_src != 0 && gw->ota.active_src != src) {
        uint32_t limit = gw->ota.started ? GW_OTA_IDLE_MS : GW_OTA_OFFER_MS;
        if (gw->now_ms - gw->ota.active_ms < limit) {
            return false;
        }
    }
    return true;
}

// Serializes the single block buffer (OTA_BLOCK bytes) to one active sensor at a time; yields if active goes silent.
static bool ota_acquire_for(gateway_t *gw, uint16_t src, uint8_t mac_out[8])
{
    if (!gw_ota_target_for(gw, src, mac_out)) {
        return false;
    }
    if (gw->ota.active_src != 0 && gw->ota.active_src != src) {
        uint32_t limit = gw->ota.started ? GW_OTA_IDLE_MS : GW_OTA_OFFER_MS;
        if (gw->now_ms - gw->ota.active_ms < limit) {
            return false;
        }
        gw_ota_clear_active(gw);
    }
    return true;
}

void gw_ota_finish_target(gateway_t *gw, uint16_t src, const uint8_t mac[8], uint8_t status)
{
    for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
        if (gw->ota.targets[i].used &&
            (!memcmp(gw->ota.targets[i].mac, mac, 8) || gw_short_of(gw, gw->ota.targets[i].mac) == src)) {
            gw->ota.targets[i].used = false;
        }
    }
    if (gw->ota.wildcard) {
        for (size_t i = 0; i < gw->n_sensors; i++) {
            if (gw->sensors[i].short_addr == src || !memcmp(gw->sensors[i].mac, mac, 8)) {
                if (status == OTA_DONE_OK) {
                    gw->sensors[i].wildcard_done = true;
                } else {
                    gw->sensors[i].wildcard_skip = true;
                    gw->ota.wildcard_skip_ms = gw->now_ms;
                }
            }
        }
    }
    if (gw->ota.active_src == src || !memcmp(gw->ota.active_mac, mac, 8)) {
        gw_ota_clear_active(gw);
    }
    gw->ota.staged = gw->ota.wildcard || ota_has_targets(gw);
}

void gw_ota_on_associate(gateway_t *gw, const uint8_t mac[8])
{
    if (!gw->ota.staged) {
        return;
    }
    for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
        if (gw->ota.targets[i].used && !memcmp(gw->ota.targets[i].mac, mac, 8)) {
            gw->ota.targets[i].associating = true;
        }
    }
    if (gw->ota.active_src && !memcmp(gw->ota.active_mac, mac, 8)) {
        gw_ota_clear_active(gw);
    }
}

void gw_ota_on_join_announce(gateway_t *gw, const uint8_t mac[8])
{
    if (!gw->ota.staged) {
        return;
    }
    for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
        if (gw->ota.targets[i].used && !memcmp(gw->ota.targets[i].mac, mac, 8)) {
            gw->ota.targets[i].associating = false;
        }
    }
}

void gw_ota_on_status(gateway_t *gw, uint16_t src)
{
    if (!gw->ota.staged) {
        return;
    }
    if (gw->ota.wildcard) {
        for (size_t i = 0; i < gw->n_sensors; i++) {
            if (gw->sensors[i].short_addr == src) {
                gw->sensors[i].wildcard_skip = false;
            }
        }
    }
    if (gw->ota.active_src == src && gw_ota_target_for(gw, src, NULL)) {
        gw->ota.started = false;
        gw->ota.want_len = 0;
        gw->ota.filled = 0;
    }
}

// C1: the sensor wants the block at an offset of a slot build; ask the host for it, unless we have it (a repeat).
void gw_ota_request(gateway_t *gw, uint16_t src, const uint8_t *pt)
{
    uint8_t need[14], mac[8], slot = pt[9];
    uint32_t off = ows_get_be32(pt + 10);
    if (!ota_acquire_for(gw, src, mac) || slot > 1) {
        return;
    }
    uint32_t total = SLOT_IMAGE_OFFSET + ows_get_be32(gw->ota.offer + 8 + (size_t)8 * slot);
    uint32_t rem = ota_segment_rem(off, total, (gw->ota.caps & OTA_CAP_RELOC) != 0);
    if (!rem) {
        return;
    }
    bool same_sensor = gw->ota.active_src == src && gw->ota.started;
    gw->ota.active_src = src;
    memcpy(gw->ota.active_mac, mac, 8);
    gw->ota.active_ms = gw->now_ms;
    gw->ota.started = true;
    if (same_sensor && off == gw->ota.want && slot == gw->ota.want_slot && gw->ota.want_len &&
        gw->ota.filled == gw->ota.want_len) {
        return;
    }
    gw->ota.want = off;
    gw->ota.want_slot = slot;
    gw->ota.want_len = (uint8_t)(rem < OTA_BLOCK ? rem : OTA_BLOCK);
    gw->ota.filled = 0;
    memcpy(need, mac, 8);
    need[8] = slot;
    ows_put_be32(need + 9, off);
    need[13] = gw->ota.want_len;
    gw_ows_send(gw, OWS_SUB_OTA_NEED, need, sizeof need);
}

// A data request from the sensor being updated: its offer, or the block it asked for once the host sent all of it.
bool gw_ota_poll(gateway_t *gw, uint16_t src, uint8_t seq)
{
    uint8_t pt[1 + 6 + OTA_BLOCK], mac[8];
    if (!ota_acquire_for(gw, src, mac)) {
        return false;
    }
    bool sec = gw_session_of(gw, src) != NULL;
    if (gw->ota.active_src != src || !gw->ota.started) {
        gw->ota.active_src = src;
        memcpy(gw->ota.active_mac, mac, 8);
        gw->ota.active_ms = gw->now_ms;
        gw->ota.started = false;
        gw->ota.want_len = 0;
        gw->ota.filled = 0;
        gw_send_ack(gw, seq, true);
        size_t extra = gw->ota.caps ? 1u : 0u;
        if (sec) {
            pt[0] = APP_OURS;
            pt[1] = APP_OTA_OFFER;
            memcpy(pt + 2, gw->ota.offer, OTA_OFFER_LEN);
            pt[2 + OTA_OFFER_LEN] = gw->ota.caps;
            gw_send_app(gw, src, pt, 2u + OTA_OFFER_LEN + extra);  // sealed for a secured sensor (#28)
        } else {
            // Unsecured / pre-seclink (v0.2.11) sensor: legacy 0xC0 offer (AES-ECB pads 25 or 26 B to 32 B)
            pt[0] = 0xC0;
            memcpy(pt + 1, gw->ota.offer, OTA_OFFER_LEN);
            pt[1 + OTA_OFFER_LEN] = gw->ota.caps;
            gw_send_data(gw, src, pt, 1u + OTA_OFFER_LEN + extra);
        }
        return true;
    }
    if (!gw->ota.want_len || gw->ota.filled != gw->ota.want_len) {
        return false;
    }
    gw_send_ack(gw, seq, true);
    if (sec) {
        pt[0] = APP_OURS;
        pt[1] = APP_OTA_BLOCK;
        ows_put_be32(pt + 2, gw->ota.want);
        pt[6] = gw->ota.want_len;
        memcpy(pt + 7, gw->ota.block, gw->ota.want_len);
        gw_send_app(gw, src, pt, 7u + gw->ota.want_len);
    } else {
        pt[0] = 0xC2;
        ows_put_be32(pt + 1, gw->ota.want);
        pt[5] = gw->ota.want_len;
        memcpy(pt + 6, gw->ota.block, gw->ota.want_len);
        gw_send_data(gw, src, pt, 6u + gw->ota.want_len);
    }
    return true;
}

// OWS_SUB_OTA_OFFER (0x53F0 0x10): stage an update for one/many sensors (or wildcard "********"), or cancel (size_a=0).
void gw_ota_offer_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    uint8_t st = OTA_HOST_REFUSED;
    bool ok = len == 8u + OTA_OFFER_LEN || len == 8u + OTA_OFFER_LEN + 1u;
    uint8_t caps = (ok && len > 8u + OTA_OFFER_LEN) ? (uint8_t)(payload[8 + OTA_OFFER_LEN] & OTA_CAPS_SUPPORTED) : 0u;
    uint32_t size_a = ok ? ows_get_be32(payload + 16) : 0;
    uint32_t size_b = ok ? ows_get_be32(payload + 24) : 0;
    if ((gw->flags & GW_FLAG_OTA) && ok && size_a <= SLOT_SIZE - SLOT_IMAGE_OFFSET &&
        size_b <= SLOT_SIZE - SLOT_IMAGE_OFFSET) {
        const uint8_t *mac = payload;
        bool wild = ota_is_wildcard_mac(mac);
        if (size_a == 0) {
            if (wild) {
                gw_ota_reset(gw);
            } else {
                for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
                    if (gw->ota.targets[i].used && !memcmp(gw->ota.targets[i].mac, mac, 8)) {
                        gw->ota.targets[i].used = false;
                    }
                }
                if (gw->ota.active_src && !memcmp(gw->ota.active_mac, mac, 8)) {
                    gw_ota_clear_active(gw);
                }
                gw->ota.staged = gw->ota.wildcard || ota_has_targets(gw);
            }
            st = 0;
        } else {
            if (!gw->ota.staged || memcmp(gw->ota.offer, payload + 8, OTA_OFFER_LEN) != 0 || gw->ota.caps != caps) {
                gw_ota_reset(gw);
                memcpy(gw->ota.offer, payload + 8, OTA_OFFER_LEN);
                gw->ota.caps = caps;
            }
            if (wild) {
                gw->ota.wildcard = true;
                ota_clear_wildcard_flags(gw);
                gw->ota.staged = true;
                st = 0;
            } else {
                size_t slot = GW_MAX_OTA_TARGETS;
                for (size_t i = 0; i < GW_MAX_OTA_TARGETS; i++) {
                    if (gw->ota.targets[i].used && !memcmp(gw->ota.targets[i].mac, mac, 8)) {
                        slot = i;
                        break;
                    }
                }
                for (size_t i = 0; slot == GW_MAX_OTA_TARGETS && i < GW_MAX_OTA_TARGETS; i++) {
                    if (!gw->ota.targets[i].used) {
                        slot = i;
                    }
                }
                if (slot < GW_MAX_OTA_TARGETS) {
                    gw->ota.targets[slot].used = true;
                    gw->ota.targets[slot].associating = false;
                    memcpy(gw->ota.targets[slot].mac, mac, 8);
                    if (gw->ota.active_src && !memcmp(gw->ota.active_mac, mac, 8)) {
                        gw_ota_clear_active(gw);
                    }
                    gw->ota.staged = true;
                    st = 0;
                }
            }
        }
    }
    gw_ows_send(gw, OWS_SUB_OTA_OFFER, &st, 1);
}

// OWS_SUB_OTA_DATA (0x53F0 0x12): the next piece of the block asked for.
void gw_ota_data_command(gateway_t *gw, const uint8_t *payload, size_t len)
{
    if (!gw->ota.staged || !gw->ota.started || len < 5 || ows_get_be32(payload) != gw->ota.want + gw->ota.filled) {
        return;
    }
    size_t n = len - 4;
    if (n > (size_t)(gw->ota.want_len - gw->ota.filled)) {
        return;
    }
    memcpy(gw->ota.block + gw->ota.filled, payload + 4, n);
    gw->ota.filled = (uint8_t)(gw->ota.filled + n);
}
