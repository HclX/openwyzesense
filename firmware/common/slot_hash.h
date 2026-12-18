// Per-page AES-MMO hash table in the 256-byte OWSI slot header (issue #134), for resumable OTA.
//
// Header layout (bytes 0x50..0xD3, previously unused 0xFF):
//   0x50..0x53  marker: 'P', 'H', format (1), page_count (1..14)
//   0x54..0xC3  14 x 8 B page hashes (first 8 B of AES-MMO); pages >= page_count are 0xFF
//   0xC4..0xD3  16 B root hash: AES-MMO("OWSR" || 0^12 || header[0x00..0x3F] || table[0x54..0xC3])
//
// Kept in a separate translation unit from boot_slot.c so boot-<board>.elf never links AES.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "boot_slot.h"

#define SLOT_PAGES           (SLOT_SIZE / BOOT_PAGE)  // 14 pages per 56 KB slot
#define SLOT_HASH_MARKER_OFF 0x50u
#define SLOT_HASH_TABLE_OFF  0x54u
#define SLOT_HASH_ENTRY_LEN  8u
#define SLOT_HASH_TABLE_LEN  ((size_t)SLOT_PAGES * SLOT_HASH_ENTRY_LEN)  // 112 B
#define SLOT_HASH_ROOT_OFF   0xC4u
#define SLOT_HASH_ROOT_LEN   16u
#define SLOT_HASH_MAGIC_0    'P'
#define SLOT_HASH_MAGIC_1    'H'
#define SLOT_HASH_FORMAT     1u

// Number of 4 KB pages occupied by header (256 B) + image_size bytes (1..SLOT_PAGES, or 0 if invalid).
uint8_t slot_hash_page_count(uint32_t image_size);

// Whether the slot header at slot_base has the 'P','H' table marker (as opposed to a legacy 0xFF header).
bool slot_hash_has_marker(const uint8_t *slot_base);

// Compute the 8-byte AES-MMO hash of page page_idx (0: bytes 0x100..0xFFF; 1..13: bytes k*0x1000..+0xFFF).
void slot_hash_page(uint8_t page_idx, const uint8_t *slot_base, uint8_t out[SLOT_HASH_ENTRY_LEN]);

// Compute the 16-byte AES-MMO root hash over header[0x00..0x3F] and table[0x54..0xC3].
void slot_hash_root(const uint8_t *slot_base, uint8_t out[SLOT_HASH_ROOT_LEN]);

// Verify marker, format, page_count (matching image_size), and root hash of the slot header at slot_base.
bool slot_hash_header_valid(const uint8_t *slot_base, uint32_t image_size);

// Whether the bytes currently in flash for page_idx match entry page_idx in slot_base's table.
bool slot_hash_page_matches(const uint8_t *slot_base, uint8_t page_idx);

// Whether slot_base already holds a valid, unconfirmed, untouched-attempts header for this exact offer.
bool slot_hash_can_resume(const uint8_t *slot_base, int slot, uint32_t board_id, uint32_t version, uint32_t size,
                          uint32_t crc);

// Starting at page from_page, skip consecutive pages whose flash content matches the table.
// Returns the byte offset of the first mismatching page (p * BOOT_PAGE), or total if all remaining pages match.
uint32_t slot_hash_next_needed(const uint8_t *slot_base, uint32_t total, uint8_t from_page);
