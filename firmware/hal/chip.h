// The chip: its factory address and its battery monitor.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// The IEEE 802.15.4 address programmed at the factory.
uint64_t chip_ieee(void);

// Die temperature, degC.
int chip_temperature_c(void);

// Supply (battery) voltage, mV.
uint32_t chip_battery_mv(void);

// The supply under a flash erase / program (#75): an old cell sags then too, and a write at low battery is how the
// stock v1 lost its MAC (known-issues.md §1). chip_flash_begin() just before the operation, chip_flash_end() just
// after it (with interrupts still held): the battery as it read at its end. chip_flash_mv(): the last operation's,
// chip_flash_min_mv(): the lowest since boot; 0: none yet.
void chip_flash_begin(void);
void chip_flash_end(void);
uint32_t chip_flash_mv(void);
uint32_t chip_flash_min_mv(void);

// Call-site reason persisted across VECTRESET by chip_reset_with_reason() (reported as byte 3 of OWS_SUB_GW_BOOT).
#define CHIP_RESET_REASON_NONE       0u
#define CHIP_RESET_REASON_WDT        1u
#define CHIP_RESET_REASON_FS_STUCK   2u
#define CHIP_RESET_REASON_RX_STOP_RX 3u
#define CHIP_RESET_REASON_RX_STOP_TX 4u
#define CHIP_RESET_REASON_TX_STUCK   5u
#define CHIP_RESET_REASON_RX_CHECK   6u
#define CHIP_RESET_REASON_SW         7u

#define CHIP_RESET_DIAG_WORDS 12

// A full system reset (the boot selector picks the slot to run again).
void chip_reset(void);
void chip_reset_with_reason(uint8_t reason);
void chip_reset_with_diag12(uint8_t reason, const uint32_t d[CHIP_RESET_DIAG_WORDS]);

// The hardware watchdog (#85): started once, then fed at least every timeout_ms. On the 1st timeout (timeout_ms), an
// NMI handler triggers a clean VECTRESET through the boot selector (recording CHIP_RESET_WARM and avoiding CC1310 ROM
// Halt-In-Boot even when XDS110/JTAG_PD is active); if bus-locked, the 2nd timeout (2 x timeout_ms) forces a full
// hardware pin-emulated reset. Pauses while a debugger halts the CPU. Ticks at 1.5 MHz in Active/Idle and 32.768 kHz
// in Standby, so a 120 s sensor timeout recovers an Active/RF hang in 2 min with zero extra wakeups across 1 h sleeps.
void chip_watchdog_start(uint32_t timeout_ms);
void chip_watchdog_feed(void);

// Hardware reset reason (CC13x0 SysCtrlResetSourceGet(): 0=PWR_ON, 1=PIN, 2=VDDS, 3=VDD, 4=VDDR, 5=CLK, 6=SYSRESET, 7=WARM/WDT).
#define CHIP_RESET_PWR_ON   0u
#define CHIP_RESET_PIN      1u
#define CHIP_RESET_VDDS     2u
#define CHIP_RESET_VDD      3u
#define CHIP_RESET_VDDR     4u
#define CHIP_RESET_CLK      5u
#define CHIP_RESET_SYSRESET 6u
#define CHIP_RESET_WARM     7u

uint8_t chip_reset_source(void);
uint8_t chip_reset_reason(void);
void chip_reset_diag12(uint32_t out[CHIP_RESET_DIAG_WORDS]);

static inline bool chip_reset_is_brownout(uint8_t src)
{
    return src == CHIP_RESET_VDDS || src == CHIP_RESET_VDD || src == CHIP_RESET_VDDR;
}

static inline bool chip_reset_is_unattended_fault(uint8_t src)
{
    return chip_reset_is_brownout(src) || src == CHIP_RESET_CLK || src == CHIP_RESET_WARM;
}

// True when the chip's CCFG enables the ROM serial bootloader ((BL_CONFIG >> 24) == 0xC5).
bool chip_can_enter_sbl(void);

// Enters the CC13x0 ROM serial bootloader over UART0 without toggling backdoor or reset pins (DESIGN.md §6.6).
// Returns false if the CCFG disables the bootloader (never returns on hardware when enabled).
bool chip_enter_sbl(void);
