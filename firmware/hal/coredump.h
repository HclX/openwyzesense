// Persistent flash coredump for always-on single-image gateways (CC1310F128 pages 24..29 = 24 KB).
// Captures a full 20 KB SRAM snapshot plus CPU/key peripheral registers before reset, with strict flash-wear
// throttling: at most one dump is kept in flash until the host explicitly clears it, and clear is rate-limited
// by minimum uptime.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define COREDUMP_MAGIC        0x4443574Fu  // "OWCD"
#define COREDUMP_VERSION      1u
#define COREDUMP_SRAM_ADDR    0x20000000u
#define COREDUMP_SRAM_LEN     0x00005000u  // 20 KB CC1310F128 SRAM
#define COREDUMP_HDR_LEN      160u
#define COREDUMP_TOTAL_LEN    (COREDUMP_HDR_LEN + COREDUMP_SRAM_LEN)
#define COREDUMP_MAX_READ     48u  // fits [0x2B, 0x01, st, off(4), data(<=48)] <= 55 B CH554-safe
#define COREDUMP_CLEAR_MIN_MS 60000u

// Call-site crash reason stored in coredump_hdr_t.reason (and reported by OWS_SUB_COREDUMP INFO).
enum {
    COREDUMP_REASON_NONE = 0,
    COREDUMP_REASON_WDT = 1,
    COREDUMP_REASON_FS_STUCK = 2,
    COREDUMP_REASON_RX_STOP_RX = 3,
    COREDUMP_REASON_RX_STOP_TX = 4,
    COREDUMP_REASON_TX_STUCK = 5,
    COREDUMP_REASON_RX_CHECK = 6,
    COREDUMP_REASON_HARDFAULT = 7,
    COREDUMP_REASON_SW = 8,
};

// Sub-operations under OWS_SUB_COREDUMP (0x2B).
enum {
    COREDUMP_OP_INFO = 0x00,
    COREDUMP_OP_READ = 0x01,
    COREDUMP_OP_CLEAR = 0x02,
};

// Status codes for READ / CLEAR replies.
enum {
    COREDUMP_ST_OK = 0,
    COREDUMP_ST_EMPTY = 1,
    COREDUMP_ST_THROTTLED = 2,
    COREDUMP_ST_FAIL = 3,
    COREDUMP_ST_RANGE = 4,
};

typedef struct __attribute__((packed)) {
    uint32_t magic;         // COREDUMP_MAGIC
    uint8_t version;        // COREDUMP_VERSION
    uint8_t reason;         // COREDUMP_REASON_*
    uint8_t reset_source;   // CHIP_RESET_*
    uint8_t flags;          // bit 0: sram_valid
    uint64_t build_id;      // build_info.id (0 if unavailable)
    uint32_t uptime_ms;     // clock_now_ms() at crash time
    uint32_t sram_addr;     // COREDUMP_SRAM_ADDR
    uint32_t sram_len;      // COREDUMP_SRAM_LEN
    uint32_t total_len;     // COREDUMP_TOTAL_LEN
    uint32_t sram_crc32;    // IEEE CRC-32 over the 20 KB SRAM image
    uint32_t regs[17];      // r0..r12, sp, lr, pc, xpsr (0 if not captured)
    uint32_t cfsr;          // SCB->CFSR (0xE000ED28)
    uint32_t hfsr;          // SCB->HFSR (0xE000ED2C)
    uint32_t bfar;          // SCB->BFAR (0xE000ED38)
    uint32_t mmfar;         // SCB->MMFAR (0xE000ED34)
    uint32_t icsr;          // SCB->ICSR (0xE000ED04)
    uint32_t rtc_now;       // AONRTCCurrentCompareValueGet()
    uint32_t rtc_ch0cmp;    // AON_RTC:CH0CMP
    uint32_t prcm_pdstat0;  // PRCM:PDSTAT0
    uint32_t rfc_cmdsta;    // RFC_DBELL:CMDSTA (0xFE if RFCORE off)
    uint32_t rfc_cpeifg;    // RFC_DBELL:RFCPEIFG (0 if RFCORE off)
    uint8_t reserved[16];   // pad to exact 160 B
} coredump_hdr_t;

// Checked in C11/C17 firmware and host builds.
_Static_assert(sizeof(coredump_hdr_t) == COREDUMP_HDR_LEN, "coredump_hdr_t must be 160 bytes");

// Info state reported in rsp[2] of COREDUMP_OP_INFO.
enum {
    COREDUMP_INFO_EMPTY = 0,    // region is erased (all 0xFF), ready to capture a crash
    COREDUMP_INFO_PRESENT = 1,  // valid coredump header present (magic == COREDUMP_MAGIC)
    COREDUMP_INFO_DIRTY = 2,    // non-0xFF without valid magic (e.g. leftover stock flash or partial write)
};

// Read-only metadata check (0 flash writes). Returns true if a valid header is stored.
bool coredump_present(coredump_hdr_t *out);

// Read-only check (0 flash writes). Returns true if the entire coredump range is erased (all 0xFF).
bool coredump_is_erased(void);

// Copies up to `len` bytes starting at `offset` (0..COREDUMP_TOTAL_LEN). Returns bytes copied (0 if empty/out of range).
size_t coredump_read(uint32_t offset, uint8_t *out, size_t len);

// Erases the coredump region if present. Enforces COREDUMP_CLEAR_MIN_MS uptime throttle unless `force` is true.
uint8_t coredump_clear(bool force, uint32_t now_ms);

// Captures CPU/peripheral state + full 20 KB SRAM into flash (ONLY if the slot is currently empty/erased —
// never overwrites or erases during a crash loop). Safe to call from HardFault/NMI or normal context.
// Does NOT return: calls chip_reset() when done.
void __attribute__((noreturn)) coredump_save_and_reset(uint8_t reason, const uint32_t regs[17]);

// Installs the Cortex-M3 HardFault handler that calls coredump_save_and_reset(COREDUMP_REASON_HARDFAULT, regs).
void coredump_init(void);
