// CC1310F128 flash coredump implementation for single-image gateways (pages 24..29 = 0x18000..0x1DFFF).
// Page 30 (0x1E000 NV) and page 31 (0x1F000 CCFG) are never touched.
#include "coredump.h"

#include <string.h>

#include "build_info.h"
#include "chip.h"
#include "clock.h"
#include "endian.h"
#include "mac154.h"

#include <ti/devices/DeviceFamily.h>
// clang-format off: a TI include path, not a division
#include DeviceFamily_constructPath(driverlib/aon_rtc.h)
#include DeviceFamily_constructPath(driverlib/flash.h)
#include DeviceFamily_constructPath(driverlib/interrupt.h)
#include DeviceFamily_constructPath(driverlib/vims.h)
#include DeviceFamily_constructPath(inc/hw_aon_rtc.h)
#include DeviceFamily_constructPath(inc/hw_ints.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_prcm.h)
#include DeviceFamily_constructPath(inc/hw_rfc_dbell.h)
#include DeviceFamily_constructPath(inc/hw_types.h)
// clang-format on
#include <ti/drivers/dpl/HwiP.h>

#define CD_FLASH_ADDR  0x00018000u  // page 24
#define CD_PAGE_SIZE   0x00001000u  // 4 KB
#define CD_NUM_PAGES   6u           // pages 24..29 = 24 KB (stops at 0x1E000 before NV page 30)
#define CD_REGION_SIZE (CD_PAGE_SIZE * CD_NUM_PAGES)
#define CD_PROG_CHUNK  64u

_Static_assert(CD_FLASH_ADDR + CD_REGION_SIZE == 0x0001E000u, "coredump must end strictly before NV page 30");
_Static_assert(COREDUMP_TOTAL_LEN <= CD_REGION_SIZE, "coredump must fit inside pages 24..29");

static uint32_t flash_begin(void)
{
    uint32_t key = HwiP_disable();
    VIMSModeSet(VIMS_BASE, VIMS_MODE_DISABLED);
    while (VIMSModeGet(VIMS_BASE) != VIMS_MODE_DISABLED) {
    }
    return key;
}

static void flash_end(uint32_t key)
{
    VIMSModeSet(VIMS_BASE, VIMS_MODE_ENABLED);
    HwiP_restore(key);
}

static bool slot_is_erased(void)
{
    // Fast-path check: first word is magic (0xFFFFFFFF when erased).
    const volatile uint32_t *p = (const volatile uint32_t *)CD_FLASH_ADDR;
    if (p[0] != 0xFFFFFFFFu) {
        return false;
    }
    // Verify entire coredump range is 0xFF so we never program over partially written flash.
    const uint32_t words = COREDUMP_TOTAL_LEN / 4u;
    for (uint32_t i = 0; i < words; i++) {
        if (p[i] != 0xFFFFFFFFu) {
            return false;
        }
    }
    return true;
}

bool coredump_is_erased(void)
{
    return slot_is_erased();
}

bool coredump_present(coredump_hdr_t *out)
{
    const coredump_hdr_t *h = (const coredump_hdr_t *)CD_FLASH_ADDR;
    if (h->magic != COREDUMP_MAGIC || h->version != COREDUMP_VERSION || h->total_len != COREDUMP_TOTAL_LEN) {
        return false;
    }
    if (out) {
        memcpy(out, h, sizeof *out);
    }
    return true;
}

size_t coredump_read(uint32_t offset, uint8_t *out, size_t len)
{
    if (!out || !len || !coredump_present(NULL) || offset >= COREDUMP_TOTAL_LEN) {
        return 0;
    }
    size_t avail = COREDUMP_TOTAL_LEN - offset;
    size_t n = len < avail ? len : avail;
    memcpy(out, (const uint8_t *)(CD_FLASH_ADDR + offset), n);
    return n;
}

uint8_t coredump_clear(bool force, uint32_t now_ms)
{
    bool has_valid = coredump_present(NULL);
    bool erased = !has_valid && slot_is_erased();
    if (erased) {
        return COREDUMP_ST_EMPTY;
    }
    if (!force && now_ms < COREDUMP_CLEAR_MIN_MS) {
        return COREDUMP_ST_THROTTLED;
    }
    uint32_t key = flash_begin();
    bool ok = true;
    for (uint32_t i = 0; i < CD_NUM_PAGES; i++) {
        if (FlashSectorErase(CD_FLASH_ADDR + i * CD_PAGE_SIZE) != FAPI_STATUS_SUCCESS) {
            ok = false;
            break;
        }
    }
    flash_end(key);
    return ok ? COREDUMP_ST_OK : COREDUMP_ST_FAIL;
}

static uint32_t calc_sram_crc(const uint8_t *base, size_t len)
{
    return crc32_ieee(base, len);
}

static bool program_chunk(uint32_t dst_addr, const uint8_t *src, size_t len)
{
    uint8_t tmp[CD_PROG_CHUNK];
    while (len) {
        size_t n = len < sizeof tmp ? len : sizeof tmp;
        memcpy(tmp, src, n);
        uint32_t status = FlashProgram(tmp, dst_addr, n);
        if (status != FAPI_STATUS_SUCCESS) {
            return false;
        }
        src += n;
        dst_addr += n;
        len -= n;
    }
    return true;
}

void __attribute__((noreturn)) coredump_save_and_reset(uint8_t reason, const uint32_t regs[17])
{
    __asm__ volatile("cpsid i");

    // Throttle / anti-wear: NEVER erase or overwrite an already-occupied slot during a crash loop.
    // The host reads the dump after reboot and sends OWS_SUB_COREDUMP CLEAR (rate-limited by uptime).
    if (slot_is_erased()) {
        // Capture registers & metadata before disabling VIMS.
        const uint8_t *sram = (const uint8_t *)COREDUMP_SRAM_ADDR;
        uint32_t pdstat0 = HWREG(PRCM_BASE + PRCM_O_PDSTAT0);
        bool rfc_on = (pdstat0 & PRCM_PDSTAT0_RFC_ON) != 0;

        coredump_hdr_t hdr;
        memset(&hdr, 0, sizeof hdr);
        hdr.magic = COREDUMP_MAGIC;
        hdr.version = COREDUMP_VERSION;
        hdr.reason = reason;
        hdr.reset_source = chip_reset_source();
        hdr.flags = 0x01u;
        hdr.build_id = ows_get_be64(build_info.id);
        hdr.uptime_ms = clock_now_ms();
        hdr.sram_addr = COREDUMP_SRAM_ADDR;
        hdr.sram_len = COREDUMP_SRAM_LEN;
        hdr.total_len = COREDUMP_TOTAL_LEN;
        if (regs) {
            memcpy(hdr.regs, regs, sizeof hdr.regs);
        }
        hdr.cfsr = *(volatile uint32_t *)0xE000ED28u;
        hdr.hfsr = *(volatile uint32_t *)0xE000ED2Cu;
        hdr.bfar = *(volatile uint32_t *)0xE000ED38u;
        hdr.mmfar = *(volatile uint32_t *)0xE000ED34u;
        hdr.icsr = *(volatile uint32_t *)0xE000ED04u;
        hdr.rtc_now = AONRTCCurrentCompareValueGet();
        hdr.rtc_ch0cmp = HWREG(AON_RTC_BASE + AON_RTC_O_CH0CMP);
        hdr.prcm_pdstat0 = pdstat0;
        if (rfc_on) {
            hdr.rfc_cmdsta = HWREG(RFC_DBELL_BASE + RFC_DBELL_O_CMDSTA);
            hdr.rfc_cpeifg = HWREG(RFC_DBELL_BASE + RFC_DBELL_O_RFCPEIFG);
        } else {
            hdr.rfc_cmdsta = 0xFEu;
            hdr.rfc_cpeifg = 0u;
        }

        // Write SRAM first, then compute CRC32 over the *flash* copy (so stack changes during
        // program_chunk() never cause a CRC mismatch), and finally write header (with magic) last.
        VIMSModeSet(VIMS_BASE, VIMS_MODE_DISABLED);
        while (VIMSModeGet(VIMS_BASE) != VIMS_MODE_DISABLED) {
        }
        if (program_chunk(CD_FLASH_ADDR + COREDUMP_HDR_LEN, sram, COREDUMP_SRAM_LEN)) {
            hdr.sram_crc32 = calc_sram_crc((const uint8_t *)(CD_FLASH_ADDR + COREDUMP_HDR_LEN), COREDUMP_SRAM_LEN);
            (void)program_chunk(CD_FLASH_ADDR, (const uint8_t *)&hdr, sizeof hdr);
        }
        VIMSModeSet(VIMS_BASE, VIMS_MODE_ENABLED);
    }

    chip_reset();
    for (;;) {
    }
}

__attribute__((used)) void coredump_hardfault_c(const uint32_t *exc_frame)
{
    uint32_t regs[17];
    memset(regs, 0, sizeof regs);
    if (exc_frame) {
        regs[0] = exc_frame[0];                // r0
        regs[1] = exc_frame[1];                // r1
        regs[2] = exc_frame[2];                // r2
        regs[3] = exc_frame[3];                // r3
        regs[12] = exc_frame[4];               // r12
        regs[14] = exc_frame[5];               // lr
        regs[15] = exc_frame[6];               // pc
        regs[16] = exc_frame[7];               // xpsr
        regs[13] = (uint32_t)(exc_frame + 8);  // approximate pre-exception sp
    }
    coredump_save_and_reset(COREDUMP_REASON_HARDFAULT, regs);
}

static void __attribute__((naked)) coredump_hardfault_isr(void)
{
    __asm__ volatile("tst lr, #4\n"
                     "ite eq\n"
                     "mrseq r0, msp\n"
                     "mrsne r0, psp\n"
                     "b coredump_hardfault_c\n");
}

void coredump_init(void)
{
    IntRegister(INT_HARD_FAULT, coredump_hardfault_isr);
}
