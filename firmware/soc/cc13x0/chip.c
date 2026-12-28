#include "chip.h"

#include <stdbool.h>
#include <string.h>

#include "radio.h"
#include "uart.h"

#include <ti/devices/DeviceFamily.h>
// clang-format off: a TI include path, not a division
#include DeviceFamily_constructPath(driverlib/aon_batmon.h)
#include DeviceFamily_constructPath(driverlib/interrupt.h)
#include DeviceFamily_constructPath(driverlib/ioc.h)
#include DeviceFamily_constructPath(driverlib/prcm.h)
#include DeviceFamily_constructPath(driverlib/rfc.h)
#include DeviceFamily_constructPath(driverlib/sys_ctrl.h)
#include DeviceFamily_constructPath(driverlib/watchdog.h)
#include DeviceFamily_constructPath(inc/hw_aon_batmon.h)
#include DeviceFamily_constructPath(inc/hw_aon_sysctl.h)
#include DeviceFamily_constructPath(inc/hw_ccfg.h)
#include DeviceFamily_constructPath(inc/hw_fcfg1.h)
#include DeviceFamily_constructPath(inc/hw_ints.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_types.h)
#include DeviceFamily_constructPath(inc/hw_uart.h)
// clang-format on

#define ROM_VTOR          0x10000000u
#define ROM_SBL_ENTRY     0x10003c67u  // Thumb address of 0x10003c66 (DESIGN.md §6.6)
#define SBL_WDT_RELOAD    11250000u    // 7.5 s at 1.5 MHz -> hardware reset on 2nd timeout (~15 s)
#define WDT_COOKIE_ADDR   0x20003800u  // bottom word of 6 KB .stack (untouched by startup .bss clear across VECTRESET)
#define RST_DIAG_ADDR     0x20003804u  // 12 words of pre-cancel crash snapshot (48 B, ends at 0x20003834)
#define WDT_COOKIE_MAGIC  0x57445452u  // "WDTR": records a Stage-1 WDT NMI VECTRESET as CHIP_RESET_WARM
#define RST_COOKIE_PREFIX 0x52535400u  // "RST\0" | reason

uint64_t chip_ieee(void)
{
    return (uint64_t)HWREG(FCFG1_BASE + FCFG1_O_MAC_15_4_1) << 32 | HWREG(FCFG1_BASE + FCFG1_O_MAC_15_4_0);
}

static void cache_reset_info(uint8_t *out_src, uint8_t *out_reason, uint32_t out_diag[CHIP_RESET_DIAG_WORDS])
{
    static uint8_t cached_src;
    static uint8_t cached_reason;
    static uint32_t cached_diag[CHIP_RESET_DIAG_WORDS];
    static bool have_cached;
    if (!have_cached) {
        volatile uint32_t *cookie = (volatile uint32_t *)WDT_COOKIE_ADDR;
        volatile uint32_t *diag = (volatile uint32_t *)RST_DIAG_ADDR;
        uint32_t v = *cookie;
        memset(cached_diag, 0, sizeof cached_diag);
        if (v == WDT_COOKIE_MAGIC) {
            cached_src = CHIP_RESET_WARM;
            cached_reason = CHIP_RESET_REASON_WDT;
        } else {
            cached_src = (uint8_t)SysCtrlResetSourceGet();
            if ((v & 0xFFFFFF00u) == RST_COOKIE_PREFIX) {
                cached_reason = (uint8_t)(v & 0xFFu);
                for (int i = 0; i < CHIP_RESET_DIAG_WORDS; i++) {
                    cached_diag[i] = diag[i];
                }
            } else {
                cached_reason = CHIP_RESET_REASON_NONE;
            }
        }
        *cookie = 0u;
        for (int i = 0; i < CHIP_RESET_DIAG_WORDS; i++) {
            diag[i] = 0u;
        }
        have_cached = true;
    }
    if (out_src) {
        *out_src = cached_src;
    }
    if (out_reason) {
        *out_reason = cached_reason;
    }
    if (out_diag) {
        for (int i = 0; i < CHIP_RESET_DIAG_WORDS; i++) {
            out_diag[i] = cached_diag[i];
        }
    }
}

uint8_t chip_reset_source(void)
{
    uint8_t src = 0u;
    cache_reset_info(&src, NULL, NULL);
    return src;
}

uint8_t chip_reset_reason(void)
{
    uint8_t reason = 0u;
    cache_reset_info(NULL, &reason, NULL);
    return reason;
}

void chip_reset_diag12(uint32_t out[CHIP_RESET_DIAG_WORDS])
{
    cache_reset_info(NULL, NULL, out);
}

static void batmon_on(void)
{
    static bool on;
    if (!on) {
        AONBatMonEnable(), on = true;
    }
}

int chip_temperature_c(void)
{
    batmon_on();
    return (int)AONBatMonTemperatureGetDegC();
}

uint32_t chip_battery_mv(void)
{
    batmon_on();
    return (AONBatMonBatteryVoltageGet() * 1000u) >> 8;  // 3.8 fixed-point volts
}

// A flash operation runs in ROM with interrupts off, so it cannot be sampled while it runs: BATMON measures
// continuously meanwhile, and its latest reading, taken the moment the operation returns, is from its end
static uint32_t flash_meascfg, flash_raw = UINT32_MAX, flash_min_raw = UINT32_MAX;

void chip_flash_begin(void)
{
    batmon_on();
    flash_meascfg = HWREG(AON_BATMON_BASE + AON_BATMON_O_MEASCFG);
    HWREG(AON_BATMON_BASE + AON_BATMON_O_MEASCFG) = AON_BATMON_MEASCFG_PER_CONT;
}

void chip_flash_end(void)
{
    flash_raw = AONBatMonBatteryVoltageGet();
    HWREG(AON_BATMON_BASE + AON_BATMON_O_MEASCFG) = flash_meascfg;
    if (flash_raw < flash_min_raw) {
        flash_min_raw = flash_raw;
    }
}

uint32_t chip_flash_mv(void)
{
    return flash_raw == UINT32_MAX ? 0 : (flash_raw * 1000u) >> 8;
}

uint32_t chip_flash_min_mv(void)
{
    return flash_min_raw == UINT32_MAX ? 0 : (flash_min_raw * 1000u) >> 8;
}

// A restart through the boot selector, as a debugger's reset does it (CPU only, VECTRESET): the selector, then the
// app's start-up, which already undoes what survives it (board.c: the RF core, the HF crystal). Not a system
// reset: SysCtrlSystemReset (and HapiResetDevice) on the LaunchPad, its debugger keeping the JTAG power domain on,
// left the ROM boot code waiting for a pin wake-up (always from a running app; 2026-10-24, test_hw_ota.py).
static void __attribute__((noreturn)) chip_reset_internal(bool from_wdt, uint8_t reason,
                                                          const uint32_t d[CHIP_RESET_DIAG_WORDS])
{
    volatile uint32_t *const icer = (volatile uint32_t *)0xE000E180, *const icpr = (volatile uint32_t *)0xE000E280;
    uintptr_t zero;
    uint32_t ipsr;
    __asm__ volatile("cpsid i\n\tmrs %0, ipsr" : "=r"(ipsr));
    *(volatile uint32_t *)WDT_COOKIE_ADDR = from_wdt ? WDT_COOKIE_MAGIC : (RST_COOKIE_PREFIX | (uint32_t)reason);
    volatile uint32_t *diag = (volatile uint32_t *)RST_DIAG_ADDR;
    for (int i = 0; i < CHIP_RESET_DIAG_WORDS; i++) {
        diag[i] = d ? d[i] : 0u;
    }
    for (int i = 0; i < 2; i++) {
        icer[i] = 0xFFFFFFFFu, icpr[i] = 0xFFFFFFFFu;  // every interrupt off, none pending
    }
    *(volatile uint32_t *)0xE000E010 = 0;                        // SysTick off
    *(volatile uint32_t *)0xE000ED04 = (1u << 27) | (1u << 25);  // PendSV, SysTick not pending
    *(volatile uint32_t *)0xE000ED08 = 0;                        // VTOR: the selector's table
    __asm__ volatile("" : "=r"(zero) : "0"(0u));                 // flash starts at address 0: not a C null pointer
    const uint32_t *vt = (const uint32_t *)zero;
    if (ipsr != 0u) {
        // Exception context (e.g. WDT NMI, IPSR=2): return to Thread Mode via an 8-word EXC_RETURN frame at the top of
        // the boot selector's stack so SHCSR.NMIACT and active exception priority clear before entering resetISR.
        uint32_t *frame = (uint32_t *)(uintptr_t)(vt[0] - 32u);
        for (int i = 0; i < 5; i++) {
            frame[i] = 0u;
        }
        frame[5] = 0xFFFFFFFFu;
        frame[6] = vt[1] & ~1u;
        frame[7] = 0x01000000u;  // xPSR.T = 1 (Thumb)
        uint32_t ctrl = 0u, exc_ret = 0xFFFFFFF9u;
        __asm__ volatile("msr control, %0\n\tmsr msp, %1\n\tdsb\n\tisb\n\tcpsie if\n\tbx %2"
                         :
                         : "r"(ctrl), "r"(frame), "r"(exc_ret)
                         : "memory");
    }
    __asm__ volatile("dsb\n\tisb\n\tmsr msp, %0\n\tcpsie i\n\tbx %1" : : "r"(vt[0]), "r"(vt[1]) : "memory");
    for (;;) {
    }
}

void chip_reset_with_diag12(uint8_t reason, const uint32_t d[CHIP_RESET_DIAG_WORDS])
{
    chip_reset_internal(false, reason, d);
}

void chip_reset_with_reason(uint8_t reason)
{
    chip_reset_internal(false, reason, NULL);
}

void chip_reset(void)
{
    chip_reset_internal(false, CHIP_RESET_REASON_SW, NULL);
}

// If JTAG_PD was latched on (by OpenOCD/UniFlash without power-cycling, or by TCK pad noise in the field),
// SetupTrimDevice() sets AON_SYSCTL:RESETCTL.BOOT_DET = 0b11 (or hardware sets 0b01), which causes the CC1310 ROM
// to Halt-In-Boot (powering off the CPU forever) on any hardware WDT or brownout reset. Switching 0b01/0b11 -> 0b10
// (with SysCtrlAonSync() latching the 32 kHz AON write before clearing the strobe) disarms Halt-In-Boot.
static void disarm_halt_in_boot(void)
{
    uint32_t r = HWREG(AON_SYSCTL_BASE + AON_SYSCTL_O_RESETCTL);
    uint32_t det =
        (r & (AON_SYSCTL_RESETCTL_BOOT_DET_1_M | AON_SYSCTL_RESETCTL_BOOT_DET_0_M)) >> AON_SYSCTL_RESETCTL_BOOT_DET_0_S;
    if (det == 1u || det == 3u) {
        uint32_t base = r & ~(AON_SYSCTL_RESETCTL_SYSRESET_M | AON_SYSCTL_RESETCTL_BOOT_DET_1_CLR_M |
                              AON_SYSCTL_RESETCTL_BOOT_DET_0_CLR_M | AON_SYSCTL_RESETCTL_BOOT_DET_1_SET_M |
                              AON_SYSCTL_RESETCTL_BOOT_DET_0_SET_M);
        HWREG(AON_SYSCTL_BASE + AON_SYSCTL_O_RESETCTL) =
            base | AON_SYSCTL_RESETCTL_BOOT_DET_1_SET_M | AON_SYSCTL_RESETCTL_BOOT_DET_0_CLR_M;
        SysCtrlAonSync();
        HWREG(AON_SYSCTL_BASE + AON_SYSCTL_O_RESETCTL) = base;
        SysCtrlAonSync();
    }
}

static void wdt_nmi_isr(void)
{
    if (WatchdogIntStatus()) {
        WatchdogUnlock();
        // Expand reload to 7.5 s before VECTRESET so dual-slot boot_choose() CRC-32 (~150 ms) never re-triggers NMI
        // while VTOR points at selector_vectors[] (e.g. after `wdt test`'s 150 ms reload when both slots are valid).
        WatchdogReloadSet(SBL_WDT_RELOAD);
        WatchdogIntClear();
        (void)WatchdogIntStatus();
        WatchdogLock();
    }
    chip_reset_internal(true, CHIP_RESET_REASON_WDT, NULL);
}

void chip_watchdog_start(uint32_t timeout_ms)
{
    disarm_halt_in_boot();
    IntRegister(INT_NMI_FAULT, wdt_nmi_isr);
    WatchdogUnlock();
    WatchdogReloadSet(timeout_ms * 1500u);  // the watchdog clock: 48 MHz / 32
    WatchdogIntTypeSet(WATCHDOG_INT_TYPE_NMI);
    WatchdogStallEnable();  // paused while a debugger halts the CPU
    WatchdogResetEnable();  // 2nd-timeout hardware pin-reset backstop if NMI cannot run
    WatchdogEnable();
    WatchdogLock();
}

void chip_watchdog_feed(void)
{
    disarm_halt_in_boot();
    WatchdogUnlock();
    WatchdogIntClear();  // reloads the counter
    WatchdogLock();
}

bool chip_can_enter_sbl(void)
{
    return (HWREG(CCFG_BASE + CCFG_O_BL_CONFIG) >> 24) == 0xC5u;
}

bool chip_enter_sbl(void)
{
    if (!chip_can_enter_sbl()) {
        return false;
    }
    uart_flush();
    radio_rx_stop();
    if (PRCMPowerDomainStatus(PRCM_DOMAIN_RFCORE) != PRCM_DOMAIN_POWER_OFF) {
        RFCClockDisable();
        PRCMPowerDomainOff(PRCM_DOMAIN_RFCORE);
        while (PRCMPowerDomainStatus(PRCM_DOMAIN_RFCORE) != PRCM_DOMAIN_POWER_OFF) {
        }
    }
    WatchdogUnlock();
    WatchdogReloadSet(SBL_WDT_RELOAD);
    WatchdogResetEnable();
    WatchdogEnable();
    WatchdogLock();

    volatile uint32_t *const icer = (volatile uint32_t *)0xE000E180;
    volatile uint32_t *const icpr = (volatile uint32_t *)0xE000E280;
    __asm__ volatile("cpsid i");
    *(volatile uint32_t *)0xE000E010 = 0;                        // SysTick off
    *(volatile uint32_t *)0xE000ED04 = (1u << 27) | (1u << 25);  // PendSV, SysTick not pending
    for (int i = 0; i < 2; i++) {
        icer[i] = 0xFFFFFFFFu;
        icpr[i] = 0xFFFFFFFFu;
    }
    HWREG(UART0_BASE + UART_O_CTL) = 0;
    for (uint32_t dio = 0; dio < 32; dio++) {
        uint32_t port = IOCPortConfigureGet(dio) & IOC_IOID_MASK;
        if (port == IOC_PORT_MCU_UART0_RX || port == IOC_PORT_MCU_UART0_TX) {
            IOCPortConfigureSet(dio, IOC_PORT_GPIO, IOC_STD_INPUT);
        }
    }
    *(volatile uint32_t *)0xE000ED08 = ROM_VTOR;
    uint32_t ctrl = 0;
    uintptr_t entry = ROM_SBL_ENTRY;
    __asm__ volatile("msr control, %0\n\tdsb\n\tisb\n\tcpsie i\n\tbx %1" : : "r"(ctrl), "r"(entry) : "memory");
    for (;;) {
    }
}
