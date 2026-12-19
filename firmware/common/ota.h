// OTA updates between our gateway and our sensors (docs/design/ota.md): the messages, ours only. They are our
// messages (seclink.h): first byte APP_OURS (0x4F), then the sub-ID below in place of a type byte (they were C0-C3,
// which collide with the stock gateway's 0xC0 command), sealed in an SL_FRAME when the link is secured. Our gateway
// offers an update only with GW_FLAG_OTA on and only to the sensor(s) its host stages (up to GW_MAX_OTA_TARGETS MACs
// or wildcard "********"). A sensor takes a sealed offer at any time (it can only come from its own gateway: #28),
// an unsealed one only in the window opened by a short press of its button.
//
//   offer   gateway -> sensor  4F 10, board ID, version, then size and CRC-32 of the slot-A build, of the slot-B build
//                              (4 bytes each; as in each build's slot header)[, caps (1: OTA_CAP_*)]
//   request sensor -> gateway  4F 11, MAC (8), slot (1: 0 A, 1 B, the build it wants), offset (4)
//   block   gateway -> sensor  4F 12, offset (4), length (1), data (length <= OTA_BLOCK)
//   done    sensor -> gateway  4F 13, MAC (8), status (1, OTA_DONE_*), version (4) [, detail (2)]
// All numbers big-endian. Offsets count from the start of the slot image (its 256-byte header, then the image: what
// tools/slot_image.py writes), or from OTA_RELOC_BASE when OTA_CAP_RELOC is negotiated (#183); the sensor writes into
// its other slot and checks it at the end.
//
// The gateway keeps no image: it asks its host for each block, in pieces small enough for the dongle's USB link
// (host_proto.h HOST_OWS_CMD / HOST_OWS_RSP + OWS_SUB_OTA_*):
//   0x53F0 0x10 offer   host -> gw   MAC (8, or "********"), the C0 fields after its type (24)[, caps (1)]; size 0: cancel
//                                    -> 0x53F1 0x10: status (0 staged, OTA_HOST_REFUSED: GW_FLAG_OTA off, malformed)
//   0x53F1 0x11 need    gw -> host   MAC (8), slot (1), offset (4), length (1)
//   0x53F0 0x12 data    host -> gw   offset (4), data (<= OTA_HOST_CHUNK) of the block needed
//   0x53F1 0x13 done    gw -> host   MAC (8), status (1), version (4) [, detail (2)]
// Up to GW_MAX_OTA_TARGETS sensors (or wildcard "********") may be staged in one wave; one active block stream at a
// time, and a distinct offer payload replaces the staged wave.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "endian.h"

// Sub-IDs after APP_OURS (the same numbers as the host protocol's OWS_SUB_OTA_*)
enum { APP_OTA_OFFER = 0x10, APP_OTA_REQUEST = 0x11, APP_OTA_BLOCK = 0x12, APP_OTA_DONE = 0x13 };

// image bytes per block: 4F 12 off(4) len(1) + 80 = 87, sealed + 15 = 102 -> 112 encrypted, in a 127-byte frame
#define OTA_BLOCK        80
#define OTA_OFFER_LEN    24  // the offer after its sub-ID: board ID, version, size A, CRC A, size B, CRC B
#define OTA_HOST_CHUNK   32  // image bytes per 0x53F0 0x12 packet (37 B payload, 44 B in all with framing)
#define OTA_HOST_REFUSED 0xE0

// Optional 25th offer byte (OTA capabilities negotiated end-to-end across host <-> gateway <-> sensor, #183):
#define OTA_CAP_RELOC      0x01u  // ephemeral per-page 128 B word-relocation bitmap at OTA_RELOC_BASE + page * 128
#define OTA_CAP_DELTA      0x02u  // unified whole-image sparse-reloc + COPY_ACTIVE/LITERAL stream at OTA_DELTA_BASE
#define OTA_CAPS_SUPPORTED (OTA_CAP_RELOC | OTA_CAP_DELTA)

// Virtual offset window for ephemeral per-page 1,024-bit (128 B) relocation bitmaps (pages 1..13, never stored in .img)
#define OTA_RELOC_BASE     0x80000000u
#define OTA_RELOC_BMAP_LEN 128u
#define OTA_PAGE_BYTES     4096u

// Self-identifying linear virtual offset window for unified sparse-reloc + bindiff stream (#183):
//   0xC0000000 | ((active_slot_crc32 & 0x3FFF) << 16) | stream_off_16
#define OTA_DELTA_BASE     0xC0000000u
#define OTA_DELTA_TAG_MASK 0xC0000000u
#define OTA_DELTA_CRC_MASK 0x3FFFu
#define OTA_DELTA_MAX_LEN  0x10000u

enum {
    OTA_DELTA_MODE_RAW = 0x00,
    OTA_DELTA_MODE_RELOC_SPARSE = 0x01,
    OTA_DELTA_MODE_PATCH = 0x02,
    OTA_DELTA_MODE_END = 0xFF,
};

static inline uint32_t ota_reloc_offset(uint8_t page)
{
    return OTA_RELOC_BASE + (uint32_t)page * OTA_RELOC_BMAP_LEN;
}

static inline uint32_t ota_delta_offset(uint32_t active_crc14)
{
    return OTA_DELTA_BASE | ((active_crc14 & OTA_DELTA_CRC_MASK) << 16);
}

static inline bool ota_is_delta_offset(uint32_t off)
{
    return (off & OTA_DELTA_TAG_MASK) == OTA_DELTA_BASE;
}

// Remaining valid bytes in the current linear transfer segment ([0..total) raw image, [OTA_DELTA_BASE..+64K) unified
// delta stream when OTA_CAP_DELTA is negotiated, or one page's 128 B relocation bitmap when OTA_CAP_RELOC is set).
// Returns 0 when off == total (transfer complete) or out of bounds.
static inline uint32_t ota_segment_rem(uint32_t off, uint32_t total, uint8_t caps)
{
    if (off < total) {
        return total - off;
    }
    if (ota_is_delta_offset(off)) {
        return (caps & OTA_CAP_DELTA) ? (OTA_DELTA_MAX_LEN - (off & 0xFFFFu)) : 0u;
    }
    if (!(caps & OTA_CAP_RELOC) || off < OTA_RELOC_BASE) {
        return 0;
    }
    uint32_t p = (off - OTA_RELOC_BASE) / OTA_RELOC_BMAP_LEN;
    if (p == 0 || p >= 14u || p * OTA_PAGE_BYTES >= total) {
        return 0;
    }
    return OTA_RELOC_BMAP_LEN - (off % OTA_RELOC_BMAP_LEN);
}

enum {
    OTA_DONE_OK = 0,
    OTA_DONE_BAD_CRC = 1,
    OTA_DONE_REFUSED = 2,
    OTA_DONE_GAVE_UP = 3,
    OTA_DONE_FLASH = 4,
    OTA_DEFERRED_BATTERY = 5,  // battery too low to start or continue; detail (if present) is battery_mv
};

static inline uint32_t ota_be32(const uint8_t *p)
{
    return ows_get_be32(p);
}

static inline void ota_put_be32(uint8_t *p, uint32_t v)
{
    ows_put_be32(p, v);
}
