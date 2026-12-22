// Sensor OTA slot callbacks and APP_OWS_INFO callback (docs/design/ota.md).
#include "sensor_app_internal.h"

#include <string.h>

#include "boot.h"
#include "chip.h"
#include "endian.h"
#include "ota.h"
#include "slot_hash.h"

#define OTA_LOCAL_WRITE_CHUNK 128u  // 4 B-aligned RAM buffer (32 writes/page, 2 writes/row << CC1310 83/row cap)

enum {
    OTA_D_MODE = 0,
    OTA_D_L1,
    OTA_D_L2,
    OTA_D_OP,
    OTA_D_LIT,
    OTA_D_COPY0,
    OTA_D_COPY1,
};

typedef __typeof__(((sensor_app_t *)0)->ota_d) ota_delta_t;

static void ota_reloc_words(const sensor_app_t *a, uint32_t *words, uint32_t page_off, size_t copy_len)
{
    uint32_t slot_span = (uint32_t)(SLOT_B_BASE - SLOT_A_BASE);
    uint32_t delta = a->ota_offer_slot == 1 ? slot_span : (0u - slot_span);
    uint8_t *chunk = (uint8_t *)words;
    for (uint32_t k = 0; k < copy_len / 4u; k++) {
        uint32_t w_idx = (page_off >> 2) + k;
        if (a->ota_reloc_bmap[w_idx >> 3] & (1u << (w_idx & 7u))) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
            words[k] += delta;
#else
            ows_put_le32(chunk + 4u * k, ows_get_le32(chunk + 4u * k) + delta);
#endif
        }
    }
    (void)chunk;
}

// Append one decoded pre-relocation byte into `d->words` (128 B aligned buffer), flushing each 128 B chunk.
__attribute__((noinline)) static uint8_t ota_patch_put(ota_delta_t *d, sensor_app_t *a, uint32_t valid_len,
                                                       uint8_t byte)
{
    uint32_t at = (uint32_t)d->out + d->fill;
    if (at >= valid_len) {
        return 0xFFu;
    }
    if (d->skip) {
        d->out++;
        return OTA_DONE_OK;
    }
    uint8_t *buf = (uint8_t *)d->words;
    buf[d->fill++] = byte;
    if (d->fill == OTA_LOCAL_WRITE_CHUNK || at + 1u == valid_len) {
        if (d->out == 0) {
            chip_watchdog_feed();
        }
        ota_reloc_words(a, d->words, d->out, d->fill);
        if (!boot_update_write((uint32_t)d->page * BOOT_PAGE + d->out, buf, d->fill)) {
            return OTA_DONE_FLASH;
        }
        d->out = (uint16_t)(d->out + d->fill);
        d->fill = 0;
    }
    return OTA_DONE_OK;
}

// Reconstruct page `page_idx` (1..13) from the active running slot in RAM using ephemeral 128 B `bmap`.
// Pass 0 verifies the AES-MMO page hash in RAM without touching flash; Pass 1 programs 128 B RAM chunks.
// Returns: 1 reconstructed & verified, 0 hash mismatch (fall back to raw RF download), -1 flash hardware error.
static int ota_try_reloc_page(sensor_app_t *a, const uint8_t *slot_flash, uint32_t total, uint8_t page_idx)
{
    const uint8_t *active_flash = boot_running_flash();
    uint32_t page_base = (uint32_t)page_idx * BOOT_PAGE;
    uint32_t valid_len = total - page_base < BOOT_PAGE ? total - page_base : BOOT_PAGE;
    const uint8_t *src_page = active_flash + page_base;

    uint32_t *words = a->ota_d.words;
    uint8_t *chunk = (uint8_t *)words;
    uint8_t h[16];
    memset(h, 0, sizeof h);
    memset(chunk, 0, 16);
    words[0] = 0x5053574Fu;  // "OWSP" in little-endian
    chunk[7] = page_idx;
    aes128_mmo_update(h, chunk, 16);

    for (uint32_t off = 0; off < BOOT_PAGE; off += OTA_LOCAL_WRITE_CHUNK) {
        size_t copy_len = off >= valid_len                          ? 0u
                          : valid_len - off < OTA_LOCAL_WRITE_CHUNK ? (size_t)(valid_len - off)
                                                                    : OTA_LOCAL_WRITE_CHUNK;
        memset(chunk, 0xFF, OTA_LOCAL_WRITE_CHUNK);
        if (copy_len) {
            memcpy(chunk, src_page + off, copy_len);
        }
        ota_reloc_words(a, words, off, copy_len);
        aes128_mmo_update(h, chunk, OTA_LOCAL_WRITE_CHUNK);
    }
    if (memcmp(h, slot_flash + SLOT_HASH_TABLE_OFF + (size_t)page_idx * SLOT_HASH_ENTRY_LEN, SLOT_HASH_ENTRY_LEN) !=
        0) {
        return 0;
    }
    a->ota_d.page = page_idx;
    a->ota_d.skip = false;
    a->ota_d.out = 0;
    a->ota_d.fill = 0;
    for (uint32_t i = 0; i < valid_len; i++) {
        if (ota_patch_put(&a->ota_d, a, valid_len, src_page[i]) != OTA_DONE_OK) {
            return -1;
        }
    }
    return slot_hash_page_matches(slot_flash, page_idx) ? 1 : 0;
}

__attribute__((noinline)) static uint8_t ota_write_delta(ota_delta_t *d, sensor_app_t *a, const uint8_t *slot_flash,
                                                         uint32_t total, const uint8_t *data, size_t len)
{
    const uint8_t *active_flash = boot_running_flash();
    uint8_t ret = OTA_DONE_OK;
    size_t pos = 0;
    for (;;) {
        uint32_t page_base = (uint32_t)d->page * BOOT_PAGE;
        if (page_base >= total) {
            break;
        }
        if (d->state != OTA_D_L2 && pos == len) {
            return OTA_DONE_OK;
        }
        uint32_t valid_len = total - page_base < BOOT_PAGE ? total - page_base : BOOT_PAGE;
        const uint8_t *emit = NULL;
        uint16_t emit_n = 0;
        uint8_t lit_byte;
        switch (d->state) {
            case OTA_D_MODE: {
                uint8_t m = data[pos++];
                if (m == OTA_DELTA_MODE_RAW) {
                    d->page++;
                } else if (m == OTA_DELTA_MODE_RELOC_SPARSE || m == OTA_DELTA_MODE_PATCH) {
                    d->is_patch = (m == OTA_DELTA_MODE_PATCH);
                    d->fill = 0;
                    memset(a->ota_reloc_bmap, 0, sizeof a->ota_reloc_bmap);
                    d->state = OTA_D_L1;
                } else {
                    goto finish_stream;
                }
                break;
            }
            case OTA_D_L1:
                d->l1[d->fill++] = data[pos++];
                if (d->fill < sizeof d->l1) {
                    break;
                }
                d->idx = 0;
                d->state = OTA_D_L2;
                /* fallthrough */
            case OTA_D_L2:
                while (d->idx < OTA_RELOC_BMAP_LEN) {
                    uint8_t i = d->idx;
                    if (d->l1[i >> 3] & (1u << (i & 7u))) {
                        if (pos == len) {
                            return OTA_DONE_OK;
                        }
                        a->ota_reloc_bmap[i] = data[pos++];
                    }
                    d->idx++;
                }
                d->fill = 0;
                d->out = 0;
                d->skip = slot_hash_page_matches(slot_flash, d->page);
                if (d->is_patch) {
                    d->state = OTA_D_OP;
                } else {
                    if (!d->skip && ota_try_reloc_page(a, slot_flash, total, d->page) < 0) {
                        ret = OTA_DONE_FLASH;
                        goto clear_and_ret;
                    }
                    d->page++;
                    d->state = OTA_D_MODE;
                }
                break;
            case OTA_D_OP: {
                uint8_t op = data[pos++];
                if ((op & 0x80u) == 0) {
                    d->op_len = (uint16_t)op + 1u;
                    d->state = OTA_D_LIT;
                } else {
                    d->op_len = (uint16_t)(op & 0x7Fu) + 4u;
                    d->state = OTA_D_COPY0;
                }
                break;
            }
            case OTA_D_LIT:
                lit_byte = data[pos++];
                emit = &lit_byte;
                emit_n = 1;
                if (--d->op_len == 0) {
                    d->state = OTA_D_OP;
                }
                break;
            case OTA_D_COPY0:
                d->src_lo = data[pos++];
                d->state = OTA_D_COPY1;
                break;
            case OTA_D_COPY1: {
                uint16_t src_off = (uint16_t)(d->src_lo | ((uint16_t)data[pos++] << 8));
                if (!active_flash || (uint32_t)src_off + d->op_len > SLOT_SIZE) {
                    goto finish_stream;
                }
                emit = active_flash + src_off;
                emit_n = d->op_len;
                d->state = OTA_D_OP;
                break;
            }
            default:
                goto finish_stream;
        }
        while (emit_n--) {
            uint8_t st = ota_patch_put(d, a, valid_len, *emit++);
            if (st == 0xFFu) {
                goto finish_stream;
            }
            if (st != OTA_DONE_OK) {
                ret = st;
                goto clear_and_ret;
            }
        }
        if (d->state == OTA_D_OP && d->out == valid_len) {
            d->page++;
            d->state = OTA_D_MODE;
        }
    }

finish_stream:
    d->active = false;
    a->ota_reloc = false;
clear_and_ret:
    memset(a->ota_reloc_bmap, 0, sizeof a->ota_reloc_bmap);
    d->fill = 0;
    return ret;
}

// Advance across already-matching target pages, returning `ota_delta_offset()` for whole-image sparse+bindiff delta,
// `ota_reloc_offset(p)` for an untried cross-slot page `p >= 1`, `p * BOOT_PAGE` for raw RF download, or `total`.
static uint32_t ota_next_work(sensor_app_t *a, const uint8_t *slot_flash, uint32_t total, uint8_t from_page)
{
    uint32_t next = slot_hash_next_needed(slot_flash, total, from_page);
    uint8_t p = (uint8_t)(next / BOOT_PAGE);
    if (next < total && p >= 1u) {
        if (a->ota_d.active) {
            a->ota_d.state = OTA_D_MODE;
            a->ota_d.page = 1;
            a->ota_d.fill = 0;
            return ota_delta_offset(a->ota_d.crc14);
        }
        if (a->ota_reloc && !(a->ota_reloc_tried & (uint16_t)(1u << p))) {
            return ota_reloc_offset(p);
        }
    }
    return next;
}

void sensor_app_ota_open_window(sensor_app_t *a)
{
    a->ota_window = true;
    a->ota_window_until = a->now_ms + OTA_WINDOW_MS;
    a->next_ota_poll = a->now_ms + OTA_POLL_EVERY_MS;
}

void sensor_app_ota_close_window(sensor_app_t *a)
{
    a->ota_window = false;
}

#if OWS_SENSOR_CONSOLE
#define OTA_WHY(s) (s)
#else
#define OTA_WHY(s) ((const char *)1)
#endif

uint8_t sensor_app_ota_offer(void *ctx, sensor_ota_offer_t *o)
{
    sensor_app_t *a = ctx;
    uint32_t mv = sensor_app_battery_mv(a);  // the lower of idle and loaded (#75)
    uint32_t min_mv = sensor_app_eff_ota_min_mv(a) + (a->ota_bat_deferred ? OTA_BAT_HYSTERESIS_MV : 0u);
    uint32_t rail_low = sensor_app_rail_mv_if_low();
    int slot = boot_running_slot();
    uint8_t dst = slot == 0 ? 1u : 0u;
    o->slot = dst;  // the build for the slot not running

    const char *why = NULL;
    bool low_bat = false;
    if (slot < 0) {
        why = OTA_WHY("not a slot image");
    } else if (sensor_is_secured(&a->sensor) && !o->sealed) {
        why = OTA_WHY("unsealed offer");
    } else if (o->board_id != boot_board()) {
        why = OTA_WHY("another board");
    } else if (o->version <= boot_running_version()) {
        why = OTA_WHY("not newer");
    } else if (mv < min_mv || rail_low) {
        why = OTA_WHY("battery low");
        low_bat = true;
    }

    a->ota_has_table = false;
    a->ota_reloc = false;
    a->ota_d.active = false;
    a->ota_reloc_tried = 0;
    if (!why) {
        const uint8_t *active_flash = boot_running_flash();
        uint32_t sz = o->size[dst];
        uint32_t crc = o->crc[dst];
        a->ota_offer_size = sz;
        a->ota_offer_crc = crc;
        a->ota_offer_version = o->version;
        a->ota_offer_slot = dst;
        a->ota_reloc = (o->caps & OTA_CAP_RELOC) != 0 && active_flash != NULL;
        a->ota_d.active = (o->caps & OTA_CAP_DELTA) != 0 && active_flash != NULL;
        if (active_flash) {
            a->ota_d.crc14 = (uint16_t)(((const slot_header_t *)(const void *)active_flash)->crc & OTA_DELTA_CRC_MASK);
        }
        const uint8_t *slot_flash = boot_update_flash();
        if (slot_hash_can_resume(slot_flash, dst, o->board_id, o->version, sz, crc)) {
            uint32_t resume_at = ota_next_work(a, slot_flash, SLOT_IMAGE_OFFSET + sz, 0);
            if (resume_at != 0) {
                a->ota_has_table = true;
                o->start_offset = resume_at;
            }
        }
    }
    sensor_console_ota_offer(o, why);
    if (!why) {
        sensor_app_led_blink(a, LED_BLINK_MS, 3);
        return OTA_DONE_OK;
    }
    if (low_bat) {
        a->sensor.ota.detail = (uint16_t)(mv < min_mv ? mv : rail_low);
        return OTA_DEFERRED_BATTERY;
    }
    return OTA_DONE_REFUSED;
}

uint8_t sensor_app_ota_write(void *ctx, uint32_t off, const uint8_t *data, size_t len, uint32_t *next_off)
{
    sensor_app_t *a = ctx;
    uint32_t mv = sensor_app_battery_mv(a);
    uint32_t min_mv = sensor_app_eff_ota_min_mv(a);
    uint32_t rail_low = sensor_app_rail_mv_if_low();
    if (mv < min_mv || rail_low) {
        sensor_console_puts("ota deferred: battery low\r\n");
        a->ota_bat_deferred = true;
        a->sensor.ota.detail = (uint16_t)(mv < min_mv ? mv : rail_low);
        return OTA_DEFERRED_BATTERY;
    }
    uint32_t total = SLOT_IMAGE_OFFSET + a->ota_offer_size;
    const uint8_t *slot_flash = boot_update_flash();
    if (ota_is_delta_offset(off)) {
        if (!a->ota_d.active || !a->ota_has_table || !slot_flash) {
            return OTA_DONE_REFUSED;
        }
        uint8_t st = ota_write_delta(&a->ota_d, a, slot_flash, total, data, len);
        if (st == OTA_DONE_OK) {
            *next_off = a->ota_d.active ? (off + (uint32_t)len) : slot_hash_next_needed(slot_flash, total, 1);
        }
        return st;
    }
    if (off >= OTA_RELOC_BASE) {
        if (!a->ota_reloc || !a->ota_has_table || !slot_flash) {
            return OTA_DONE_REFUSED;
        }
        uint32_t p = (off - OTA_RELOC_BASE) / OTA_RELOC_BMAP_LEN;
        uint32_t k = off % OTA_RELOC_BMAP_LEN;
        memcpy(a->ota_reloc_bmap + k, data, len);
        if (k + len < OTA_RELOC_BMAP_LEN) {
            *next_off = off + (uint32_t)len;
            return OTA_DONE_OK;
        }
        a->ota_reloc_tried |= (uint16_t)(1u << p);
        int rc = ota_try_reloc_page(a, slot_flash, total, (uint8_t)p);
        memset(a->ota_reloc_bmap, 0, sizeof a->ota_reloc_bmap);
        if (rc < 0) {
            return OTA_DONE_FLASH;
        }
        *next_off = rc > 0 ? ota_next_work(a, slot_flash, total, (uint8_t)(p + 1u)) : p * BOOT_PAGE;
        return OTA_DONE_OK;
    }

    uint32_t boundary = (off / BOOT_PAGE + 1u) * BOOT_PAGE;
    if (a->ota_has_table && off + len > boundary) {
        // Block straddles a 4 KB page boundary: finish current page first, then check/relocate the next page
        size_t tail = boundary - off;
        if (!boot_update_write(off, data, tail)) {
            return OTA_DONE_FLASH;
        }
        uint32_t next = ota_next_work(a, slot_flash, total, (uint8_t)(boundary / BOOT_PAGE));
        if (next != boundary) {
            *next_off = next;
            return OTA_DONE_OK;
        }
        return boot_update_write(boundary, data + tail, len - tail) ? OTA_DONE_OK : OTA_DONE_FLASH;
    }
    if (!boot_update_write(off, data, len)) {
        return OTA_DONE_FLASH;
    }
    if (!a->ota_has_table && off < SLOT_IMAGE_OFFSET && off + len >= SLOT_IMAGE_OFFSET && slot_flash &&
        slot_hash_has_marker(slot_flash)) {
        if (!slot_hash_can_resume(slot_flash, a->ota_offer_slot, boot_board(), a->ota_offer_version, a->ota_offer_size,
                                  a->ota_offer_crc)) {
            return OTA_DONE_BAD_CRC;
        }
        a->ota_has_table = true;
    }
    if (a->ota_has_table && off + len < total && (off + len) % BOOT_PAGE == 0) {
        *next_off = ota_next_work(a, slot_flash, total, (uint8_t)((off + len) / BOOT_PAGE));
    }
    return OTA_DONE_OK;
}

uint8_t sensor_app_ota_check(void *ctx, const sensor_ota_offer_t *o)
{
    (void)ctx;
    if (!boot_update_ok(o->version)) {
        return OTA_DONE_BAD_CRC;
    }
    const uint8_t *slot_flash = boot_update_flash();
    if (!slot_flash) {
        return OTA_DONE_BAD_CRC;
    }
    const slot_header_t *h = (const slot_header_t *)(const void *)slot_flash;
    if (h->size != o->size[o->slot] || h->crc != o->crc[o->slot]) {
        return OTA_DONE_BAD_CRC;
    }
    if (slot_hash_has_marker(slot_flash) && !slot_hash_header_valid(slot_flash, o->size[o->slot])) {
        return OTA_DONE_BAD_CRC;
    }
    return OTA_DONE_OK;
}

void sensor_app_ota_end(void *ctx, uint8_t status)
{
    sensor_app_t *a = ctx;
    sensor_console_ota_end(status);
    if (status == OTA_DONE_OK) {
        a->ota_bat_deferred = false;
    }
    if (status != OTA_DONE_REFUSED) {
        sensor_app_ota_close_window(a);
    }
    if (status != OTA_DONE_OK) {
        if (status != OTA_DONE_REFUSED && status != OTA_DEFERRED_BATTERY && !a->led_edges) {
            sensor_app_led_blink(a, LED_BLINK_MS, 4);
        }
        return;
    }
    sensor_console_flush();
    chip_reset();  // the boot selector takes the new image, on probation
}

bool sensor_app_get_ows_info(void *ctx, uint32_t *board_id, uint32_t *version, int8_t *slot, bool *confirmed,
                             bool *ota_window)
{
    const sensor_app_t *a = ctx;
    *board_id = boot_board();
    *version = boot_running_version();
    *slot = (int8_t)boot_running_slot();
    *confirmed = a->confirmed;
    *ota_window = a->ota_window;
    return true;
}
