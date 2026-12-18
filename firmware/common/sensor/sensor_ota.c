// Sensor-side OTA protocol handling (common/ota.h, docs/design/ota.md).
#include "sensor_internal.h"

#include <string.h>

#include "boot_slot.h"
#include "endian.h"
#include "ota.h"
#include "seclink.h"

void sensor_ota_request(sensor_t *s, uint32_t now)
{
    uint8_t pt[15] = {APP_OURS, APP_OTA_REQUEST};
    memcpy(pt + 2, s->cfg.mac, 8);
    pt[10] = s->ota.offer.slot;
    ows_put_be32(pt + 11, s->ota.offset);
    sensor_send_report_msg(s, pt, sizeof pt, now);  // sealed with a session
}

void sensor_ota_send_done(sensor_t *s, uint32_t now)
{
    uint8_t pt[17] = {APP_OURS, APP_OTA_DONE};
    memcpy(pt + 2, s->cfg.mac, 8);
    pt[10] = s->ota.status;
    ows_put_be32(pt + 11, s->ota.offer.version);
    size_t len = 15;
    if (s->ota.detail) {
        ows_put_be16(pt + 15, s->ota.detail);
        len = 17;
    }
    sensor_send_report_msg(s, pt, len, now);
}

// The update ends (status in s->ota.status): tell the gateway (C3), then the app (ota_end, on C3's ACK or failure).
void sensor_ota_finish(sensor_t *s, uint8_t status, uint32_t now)
{
    s->ota.active = false;
    s->ota.status = status;
    s->polls_left = 0;
    sensor_schedule(s, ACT_OTA_DONE, now + SENSOR_OTA_GAP_MS);
}

void sensor_ota_ended(sensor_t *s, uint32_t now)
{
    if (s->io.ota_end) {
        s->io.ota_end(s->io.ctx, s->ota.status);
    }
    sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
}

// No block came for a request: ask again, or give up.
void sensor_ota_no_block(sensor_t *s, uint32_t now)
{
    if (++s->ota.rounds >= SENSOR_OTA_MAX_ROUNDS) {
        sensor_ota_finish(s, OTA_DONE_GAVE_UP, now);
    } else {
        sensor_next_step(s, now + SENSOR_OTA_POLL_GAP_MS);
    }
}

// pt: the message after APP_OURS (its sub-ID first); sealed: it came in an SL_FRAME.
bool sensor_ota_offered(sensor_t *s, const uint8_t *pt, size_t n, bool sealed, uint32_t now)
{
    if (n < 1 + OTA_OFFER_LEN || !s->io.ota_offer || s->state != SENSOR_JOINED) {
        return false;
    }
    if (s->ota.active) {
        return false;  // the same offer again (the gateway repeats it until we answer)
    }
    sensor_ota_offer_t o = {
        .board_id = ows_get_be32(pt + 1),
        .version = ows_get_be32(pt + 5),
        .size = {ows_get_be32(pt + 9), ows_get_be32(pt + 17)},
        .crc = {ows_get_be32(pt + 13), ows_get_be32(pt + 21)},
        .slot = 0,
        .sealed = sealed,
        .caps = n > 1u + OTA_OFFER_LEN ? (uint8_t)(pt[1 + OTA_OFFER_LEN] & OTA_CAPS_SUPPORTED) : 0u,
        .start_offset = 0,
    };
    s->ota.detail = 0;
    uint8_t st = s->io.ota_offer(s->io.ctx, &o);
    if (st == OTA_DONE_OK && (o.slot > 1 || !o.size[o.slot] || o.size[o.slot] > SLOT_SIZE - SLOT_IMAGE_OFFSET)) {
        st = OTA_DONE_REFUSED;
    }
    s->ota.offer = o;
    s->polls_left = 0;
    if (st != OTA_DONE_OK) {
        sensor_ota_finish(s, st, now);
        return true;
    }
    s->ota.active = true;
    s->ota.total = SLOT_IMAGE_OFFSET + o.size[o.slot];
    bool allow_reloc = (o.caps & OTA_CAP_RELOC) != 0;
    s->ota.offset = (o.start_offset == s->ota.total || ota_segment_rem(o.start_offset, s->ota.total, allow_reloc) > 0)
                        ? o.start_offset
                        : 0;
    s->ota.rounds = 0;
    if (s->ota.offset == s->ota.total) {
        sensor_ota_finish(s, s->io.ota_check(s->io.ctx, &s->ota.offer), now);
    } else {
        sensor_next_step(s, now + SENSOR_REPORT_GAP_MS);
    }
    return true;
}

bool sensor_ota_block(sensor_t *s, const uint8_t *pt, size_t n, uint32_t now)
{
    if (n < 6) {
        return false;
    }
    uint32_t off = ows_get_be32(pt + 1);
    uint8_t len = pt[5];
    bool allow_reloc = (s->ota.offer.caps & OTA_CAP_RELOC) != 0;
    uint32_t rem = s->ota.active ? ota_segment_rem(off, s->ota.total, allow_reloc) : 0;
    if (off != s->ota.offset || !len || len > OTA_BLOCK || 6u + len > n || len > rem) {
        return false;
    }
    uint32_t next_off = off + len;
    uint8_t st = s->io.ota_write(s->io.ctx, off, pt + 6, len, &next_off);
    if (st != OTA_DONE_OK) {
        sensor_ota_finish(s, st, now);
        return true;
    }
    s->ota.offset = next_off;
    s->ota.rounds = 0;
    s->polls_left = 0;
    if (s->ota.offset == s->ota.total) {
        sensor_ota_finish(s, s->io.ota_check(s->io.ctx, &s->ota.offer), now);
    } else {
        sensor_next_step(s, now + SENSOR_OTA_GAP_MS);
    }
    return true;
}
