// Sensor OTA slot callbacks and APP_OWS_INFO callback (docs/design/ota.md).
#include "sensor_app_internal.h"

#include "boot.h"
#include "chip.h"
#include "ota.h"
#include "slot_hash.h"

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

uint8_t sensor_app_ota_offer(void *ctx, sensor_ota_offer_t *o)
{
    sensor_app_t *a = ctx;
    uint32_t mv = sensor_app_battery_mv(a);  // the lower of idle and loaded (#75)
    uint32_t min_mv = sensor_app_eff_ota_min_mv(a) + (a->ota_bat_deferred ? OTA_BAT_HYSTERESIS_MV : 0u);
    int slot = boot_running_slot();
    o->slot = slot == 0 ? 1 : 0;  // the build for the slot not running

    const char *why = NULL;
    bool low_bat = false;
    if (slot < 0) {
        why = "not a slot image";
    } else if (sensor_is_secured(&a->sensor) && !o->sealed) {
        why = "unsealed offer";
    } else if (o->board_id != boot_board()) {
        why = "another board";
    } else if (o->version <= boot_running_version()) {
        why = "not newer";
    } else if (mv < min_mv) {
        why = "battery low";
        low_bat = true;
    }

    a->ota_has_table = false;
    if (!why) {
        a->ota_offer_size = o->size[o->slot];
        a->ota_offer_crc = o->crc[o->slot];
        a->ota_offer_version = o->version;
        a->ota_offer_slot = o->slot;
        const uint8_t *slot_flash = boot_update_flash();
        if (slot_hash_can_resume(slot_flash, o->slot, o->board_id, o->version, o->size[o->slot], o->crc[o->slot])) {
            a->ota_has_table = true;
            o->start_offset = slot_hash_next_needed(slot_flash, SLOT_IMAGE_OFFSET + o->size[o->slot], 0);
        }
    }
    sensor_console_ota_offer(o, why);
    if (!why) {
        sensor_app_led_blink(a, LED_BLINK_MS, 3);
        return OTA_DONE_OK;
    }
    if (low_bat) {
        a->sensor.ota.detail = (uint16_t)mv;
        return OTA_DEFERRED_BATTERY;
    }
    return OTA_DONE_REFUSED;
}

uint8_t sensor_app_ota_write(void *ctx, uint32_t off, const uint8_t *data, size_t len, uint32_t *next_off)
{
    sensor_app_t *a = ctx;
    uint32_t mv = sensor_app_battery_mv(a);
    if (mv < sensor_app_eff_ota_min_mv(a)) {
        sensor_console_puts("ota deferred: battery low\r\n");
        a->ota_bat_deferred = true;
        a->sensor.ota.detail = (uint16_t)mv;
        return OTA_DEFERRED_BATTERY;
    }
    uint32_t total = SLOT_IMAGE_OFFSET + a->ota_offer_size;
    const uint8_t *slot_flash = boot_update_flash();
    uint32_t boundary = (off / BOOT_PAGE + 1u) * BOOT_PAGE;
    if (a->ota_has_table && off + len > boundary) {
        // Block straddles a 4 KB page boundary: finish current page first, then hash-check the next page before erasing
        size_t tail = boundary - off;
        if (!boot_update_write(off, data, tail)) {
            return OTA_DONE_FLASH;
        }
        uint32_t skip = slot_hash_next_needed(slot_flash, total, (uint8_t)(boundary / BOOT_PAGE));
        if (skip > boundary) {
            *next_off = skip;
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
        *next_off = slot_hash_next_needed(slot_flash, total, (uint8_t)((off + len) / BOOT_PAGE));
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
