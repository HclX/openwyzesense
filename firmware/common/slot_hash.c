#include "slot_hash.h"

#include <string.h>

#include "wyze_app.h"  // aes128_mmo_update

uint8_t slot_hash_page_count(uint32_t image_size)
{
    if (image_size < 8u || image_size > SLOT_SIZE - SLOT_IMAGE_OFFSET) {
        return 0;
    }
    uint32_t total = SLOT_IMAGE_OFFSET + image_size;
    return (uint8_t)((total + BOOT_PAGE - 1u) / BOOT_PAGE);
}

bool slot_hash_has_marker(const uint8_t *slot_base)
{
    return slot_base[SLOT_HASH_MARKER_OFF] == SLOT_HASH_MAGIC_0 &&
           slot_base[SLOT_HASH_MARKER_OFF + 1u] == SLOT_HASH_MAGIC_1;
}

void slot_hash_page(uint8_t page_idx, const uint8_t *slot_base, uint8_t out[SLOT_HASH_ENTRY_LEN])
{
    uint8_t h[16] = {0};
    uint8_t dom[16] = {'O', 'W', 'S', 'P', 0, 0, 0, page_idx, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t *data = page_idx == 0 ? slot_base + SLOT_IMAGE_OFFSET : slot_base + (uint32_t)page_idx * BOOT_PAGE;
    size_t len = page_idx == 0 ? (BOOT_PAGE - SLOT_IMAGE_OFFSET) : BOOT_PAGE;
    aes128_mmo_update(h, dom, sizeof dom);
    aes128_mmo_update(h, data, len);
    memcpy(out, h, SLOT_HASH_ENTRY_LEN);
}

void slot_hash_root(const uint8_t *slot_base, uint8_t out[SLOT_HASH_ROOT_LEN])
{
    uint8_t h[16] = {0};
    uint8_t dom[16] = {'O', 'W', 'S', 'R', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    aes128_mmo_update(h, dom, sizeof dom);
    aes128_mmo_update(h, slot_base, 0x40u);
    aes128_mmo_update(h, slot_base + SLOT_HASH_TABLE_OFF, SLOT_HASH_TABLE_LEN);
    memcpy(out, h, SLOT_HASH_ROOT_LEN);
}

bool slot_hash_header_valid(const uint8_t *slot_base, uint32_t image_size)
{
    uint8_t count = slot_hash_page_count(image_size);
    if (!count || !slot_hash_has_marker(slot_base)) {
        return false;
    }
    if (slot_base[SLOT_HASH_MARKER_OFF + 2u] != SLOT_HASH_FORMAT || slot_base[SLOT_HASH_MARKER_OFF + 3u] != count) {
        return false;
    }
    uint8_t root[SLOT_HASH_ROOT_LEN];
    slot_hash_root(slot_base, root);
    return memcmp(root, slot_base + SLOT_HASH_ROOT_OFF, SLOT_HASH_ROOT_LEN) == 0;
}

bool slot_hash_page_matches(const uint8_t *slot_base, uint8_t page_idx)
{
    if (page_idx >= SLOT_PAGES) {
        return false;
    }
    uint8_t got[SLOT_HASH_ENTRY_LEN];
    slot_hash_page(page_idx, slot_base, got);
    return memcmp(got, slot_base + SLOT_HASH_TABLE_OFF + (size_t)page_idx * SLOT_HASH_ENTRY_LEN, SLOT_HASH_ENTRY_LEN) ==
           0;
}

bool slot_hash_can_resume(const uint8_t *slot_base, int slot, uint32_t board_id, uint32_t version, uint32_t size,
                          uint32_t crc)
{
    if (!slot_base || slot < 0 || slot > 1) {
        return false;
    }
    const slot_header_t *h = (const slot_header_t *)(const void *)slot_base;
    if (h->magic != SLOT_MAGIC || h->board_id != board_id || h->version != version || h->size != size ||
        h->crc != crc || h->slot != (uint32_t)slot) {
        return false;
    }
    if (h->confirmed != 0xFFFFFFFFu) {
        return false;
    }
    for (int i = 0; i < SLOT_ATTEMPTS; i++) {
        if (h->attempts[i] != 0xFFFFFFFFu) {
            return false;
        }
    }
    return slot_hash_header_valid(slot_base, size);
}

uint32_t slot_hash_next_needed(const uint8_t *slot_base, uint32_t total, uint8_t from_page)
{
    if (total <= SLOT_IMAGE_OFFSET || total > SLOT_SIZE) {
        return 0;
    }
    uint8_t count = slot_hash_page_count(total - SLOT_IMAGE_OFFSET);
    for (uint8_t p = from_page; p < count; p++) {
        if (!slot_hash_page_matches(slot_base, p)) {
            return (uint32_t)p * BOOT_PAGE;
        }
    }
    return total;
}
