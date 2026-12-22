// board.h for CC13x0 boards: the objects the TI drivers expect, and the board's pins (board_config.h).
#include "board.h"
#include "boot.h"
#include "boot_slot.h"

#include <string.h>

#include <NoRTOS.h>  // needs stdint.h first (board.h)

#include <ti/devices/DeviceFamily.h>
// clang-format off: a TI include path, not a division
#include DeviceFamily_constructPath(driverlib/aux_wuc.h)
#include DeviceFamily_constructPath(driverlib/gpio.h)
#include DeviceFamily_constructPath(driverlib/rom.h)
#include DeviceFamily_constructPath(inc/hw_adi.h)
#include DeviceFamily_constructPath(inc/hw_adi_4_aux.h)
#include DeviceFamily_constructPath(inc/hw_aux_anaif.h)
#include DeviceFamily_constructPath(inc/hw_aux_wuc.h)
#include DeviceFamily_constructPath(driverlib/ioc.h)
#include DeviceFamily_constructPath(driverlib/osc.h)
#include DeviceFamily_constructPath(driverlib/prcm.h)
#include DeviceFamily_constructPath(driverlib/rfc.h)
// clang-format on
#include <ti/drivers/PIN.h>
#include <ti/drivers/dpl/ClockP.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/drivers/Power.h>
#include <ti/drivers/pin/PINCC26XX.h>
#include <ti/drivers/power/PowerCC26XX.h>
#include <ti/drivers/rf/RF.h>

#include "clock.h"
#include "input.h"
#include "radio.h"
#include "uart.h"

#ifdef BOARD_LOW_POWER  // the board itself (a test build may keep it awake: OWS_LOW_POWER below)
#define BOARD_BATTERY BOARD_LOW_POWER
#else
#define BOARD_BATTERY 0
#endif
#ifdef OWS_LOW_POWER  // a test build's override (firmware/CMakeLists.txt)
#undef BOARD_LOW_POWER
#define BOARD_LOW_POWER OWS_LOW_POWER
#endif
#ifndef BOARD_LOW_POWER
#define BOARD_LOW_POWER 0
#endif
#ifndef BOARD_MAC_IN_CCFG
#define BOARD_MAC_IN_CCFG 0
#endif
#ifndef BOARD_HAS_FACTORY_MAC
#define BOARD_HAS_FACTORY_MAC BOARD_MAC_IN_CCFG
#endif
#ifndef BOARD_MAC_ADDR
#define BOARD_MAC_ADDR 0x1FFCCu
#endif
#ifndef BOARD_TX_POWER
#define BOARD_TX_POWER 0u
#endif
#ifndef BOARD_USB_HID
#define BOARD_USB_HID 0
#endif

#ifndef BOARD_INPUT_EVENT_DIO
#define BOARD_INPUT_EVENT_DIO -1
#endif
#ifndef BOARD_INPUT_EVENT_ALT_DIO
#define BOARD_INPUT_EVENT_ALT_DIO -1
#endif
#ifndef BOARD_INPUT_EVENT_ENABLE_DIO
#define BOARD_INPUT_EVENT_ENABLE_DIO (-1)
#endif
#ifndef BOARD_INPUT_EVENT_ACTIVE_LOW
#define BOARD_INPUT_EVENT_ACTIVE_LOW 1
#endif
#ifndef BOARD_INPUT_BUTTON_DIO
#define BOARD_INPUT_BUTTON_DIO -1
#endif
#ifndef BOARD_INPUT_BUTTON_ACTIVE_LOW
#define BOARD_INPUT_BUTTON_ACTIVE_LOW 1
#endif
#ifndef BOARD_INPUT_PROBE_EVENT_DIO
#define BOARD_INPUT_PROBE_EVENT_DIO -1
#endif
#ifndef BOARD_INPUT_PROBE_EVENT_ACTIVE_LOW
#define BOARD_INPUT_PROBE_EVENT_ACTIVE_LOW 1
#endif
#ifndef BOARD_INPUT_PROBE_EVENT_PULL
#define BOARD_INPUT_PROBE_EVENT_PULL BOARD_PULL_NONE
#endif
#ifndef BOARD_INPUT_PROBE_PRESENT_DIO
#define BOARD_INPUT_PROBE_PRESENT_DIO -1
#endif
#ifndef BOARD_INPUT_PROBE_PRESENT_ACTIVE_LOW
#define BOARD_INPUT_PROBE_PRESENT_ACTIVE_LOW 1
#endif
#ifndef BOARD_INPUT_PROBE_PRESENT_PULL
#define BOARD_INPUT_PROBE_PRESENT_PULL BOARD_PULL_NONE
#endif
#ifndef BOARD_CLIMATE_SDA_DIO
#define BOARD_CLIMATE_SDA_DIO -1
#endif
#ifndef BOARD_CLIMATE_SCL_DIO
#define BOARD_CLIMATE_SCL_DIO -1
#endif
#ifndef BOARD_CLIMATE_PWR_DIO
#define BOARD_CLIMATE_PWR_DIO -1
#endif
// pulled to the inactive level unless the board says otherwise (a switch to GND that is "active" when open, or a
// push-pull comparator output with BOARD_PULL_NONE)
#ifndef BOARD_INPUT_EVENT_PULL_UP
#define BOARD_INPUT_EVENT_PULL_UP BOARD_INPUT_EVENT_ACTIVE_LOW
#endif
#ifndef BOARD_INPUT_BUTTON_PULL_UP
#define BOARD_INPUT_BUTTON_PULL_UP BOARD_INPUT_BUTTON_ACTIVE_LOW
#endif
#ifndef BOARD_INPUT_EVENT_PULL
#define BOARD_INPUT_EVENT_PULL (BOARD_INPUT_EVENT_PULL_UP ? BOARD_PULL_UP : BOARD_PULL_DOWN)
#endif
#ifndef BOARD_INPUT_BUTTON_PULL
#define BOARD_INPUT_BUTTON_PULL (BOARD_INPUT_BUTTON_PULL_UP ? BOARD_PULL_UP : BOARD_PULL_DOWN)
#endif

void clock_init(void);  // clock.c
void climate_init(int sda_dio, int scl_dio, int pwr_dio);
void input_init(const int dio[INPUT_COUNT], const bool active_low[INPUT_COUNT], const int pull[INPUT_COUNT],
                int event_alt_dio, int event_enable_dio);

const PINCC26XX_HWAttrs PINCC26XX_hwAttrs = {
    .intPriority = ~0,
    .swiPriority = 0,
};

// A battery board (BOARD_LOW_POWER) goes to standby whenever the app waits; a gateway or a board with a console
// stays awake (mains-powered, always receiving). The RC oscillators stay calibrated either way.
const PowerCC26XX_Config PowerCC26XX_config = {
    .policyInitFxn = NULL,
    .policyFxn = BOARD_LOW_POWER ? &PowerCC26XX_standbyPolicy : NULL,
    .calibrateFxn = &PowerCC26XX_calibrate,
    .enablePolicy = BOARD_LOW_POWER,
    .calibrateRCOSC_LF = true,
    .calibrateRCOSC_HF = true,
};

const RFCC26XX_HWAttrsV2 RFCC26XX_hwAttrs = {
    .hwiPriority = ~0,
    .swiPriority = 0,
    // On battery boards, let the RF driver request XOSC_HF only while the radio is active so non-RF standby wakeups
    // (climate sampling, leak pulsing, debounce, PIR ticks) stay on RCOSC_HF without crystal startup / TDC calibration.
    .xoscHfAlwaysNeeded = !BOARD_LOW_POWER,
    .globalCallback = NULL,
    .globalEventMask = 0,
};

// OpenOCD resets the CC13x0 with VECTRESET, which restarts only the CPU. The TI drivers assume power-on state,
// and two leftovers hang the RF driver forever: an RF core that is still powered and booted (its BOOT_DONE has
// come and gone), and an HF clock still on the crystal (the Power driver then never schedules the switch to it,
// and the RF driver waits for one). Put both back as after power-on.
static void undo_cpu_only_reset(void)
{
    // only if it is on: RFCClockDisable() writes inside the RF core, a bus fault when its domain is off
    if (PRCMPowerDomainStatus(PRCM_DOMAIN_RFCORE) != PRCM_DOMAIN_POWER_OFF) {
        RFCClockDisable();
        PRCMPowerDomainOff(PRCM_DOMAIN_RFCORE);
        while (PRCMPowerDomainStatus(PRCM_DOMAIN_RFCORE) != PRCM_DOMAIN_POWER_OFF) {
        }
    }
    if (OSCClockSourceGet(OSC_SRC_CLK_HF) != OSC_RCOSC_HF) {
        OSCHF_SwitchToRcOscTurnOffXosc();
    }
}

static const int led_dio[] = {BOARD_LED_OK_DIO, BOARD_LED_ERROR_DIO};

// A battery board stays out of standby for its first DEBUG_WINDOW_MS: cheap insurance for a board wired by TMS/TCK
// only (no reset line). Standby itself does not lock the debugger out (the LaunchPad, sleeping at once, was reached
// over 2-pin and 4-pin JTAG without a reset, 2026-10-24); a v1 contact that became unreachable after our image went
// on was more likely damaged.
#ifdef OWS_DEBUG_WINDOW_MS
#define DEBUG_WINDOW_MS OWS_DEBUG_WINDOW_MS
#else
#define DEBUG_WINDOW_MS 10000
#endif
#define CONSOLE_AWAKE_MS (5u * 60 * 1000)

static ClockP_Struct debug_window;
static bool debug_window_ready;
static volatile bool console_awake;
static bool permanently_awake;

static uint32_t ms_to_ticks(uint32_t ms)
{
    // Pure 32-bit math (no __aeabi_uldivmod): ClockP_getSystemTickPeriod() is 10 us on CC13x0.
    uint32_t period = ClockP_getSystemTickPeriod();
    uint32_t q = 1000u / period;
    uint32_t r = 1000u % period;
    return ms * q + (ms / period) * r + ((ms % period) * r) / period;
}

static void debug_window_over(uintptr_t arg)
{
    (void)arg;
    uintptr_t key = HwiP_disable();
    bool sleep = console_awake;
    if (console_awake) {
        console_awake = false;
        Power_releaseConstraint(PowerCC26XX_DISALLOW_STANDBY);
    }
    HwiP_restore(key);
    if (sleep && !permanently_awake) {
        uart_sleep();
    }
}

void board_init(void)
{
    static const PIN_Config no_pins[] = {PIN_TERMINATE};  // the PIN driver, for the inputs (input.c)
    static const int input_dio[INPUT_COUNT] = {BOARD_INPUT_EVENT_DIO, BOARD_INPUT_BUTTON_DIO,
                                               BOARD_INPUT_PROBE_EVENT_DIO, BOARD_INPUT_PROBE_PRESENT_DIO};
    static const bool input_low[INPUT_COUNT] = {BOARD_INPUT_EVENT_ACTIVE_LOW, BOARD_INPUT_BUTTON_ACTIVE_LOW,
                                                BOARD_INPUT_PROBE_EVENT_ACTIVE_LOW,
                                                BOARD_INPUT_PROBE_PRESENT_ACTIVE_LOW};
    static const int input_pull[INPUT_COUNT] = {BOARD_INPUT_EVENT_PULL, BOARD_INPUT_BUTTON_PULL,
                                                BOARD_INPUT_PROBE_EVENT_PULL, BOARD_INPUT_PROBE_PRESENT_PULL};
    undo_cpu_only_reset();
    Power_init();
    PIN_init(no_pins);  // init resets every pin: before the LEDs and UART
    Power_setDependency(PowerCC26XX_PERIPH_GPIO);
    for (unsigned i = 0; i < sizeof led_dio / sizeof led_dio[0]; i++) {
        if (led_dio[i] < 0) {
            continue;
        }
        IOCPinTypeGpioOutput((uint32_t)led_dio[i]);
        GPIO_clearDio((uint32_t)led_dio[i]);
    }
    NoRTOS_start();
    debug_window_ready = false;
    console_awake = false;
    permanently_awake = false;
    if (BOARD_LOW_POWER && DEBUG_WINDOW_MS != 0) {
        ClockP_Params cp;
        ClockP_Params_init(&cp);
        cp.startFlag = true;
        console_awake = true;
        Power_setConstraint(PowerCC26XX_DISALLOW_STANDBY);
        ClockP_construct(&debug_window, debug_window_over, ms_to_ticks(DEBUG_WINDOW_MS), &cp);
        debug_window_ready = true;
    }
    clock_init();
#ifdef OWS_NO_CONSOLE
    uart_init(-1, -1);
#else
    uart_init(BOARD_UART_RX, BOARD_UART_TX);
#endif
    input_init(input_dio, input_low, input_pull, BOARD_INPUT_EVENT_ALT_DIO, BOARD_INPUT_EVENT_ENABLE_DIO);
#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
    IOCPortConfigureSet((uint32_t)BOARD_BATTERY_ADC_DIO, IOC_PORT_GPIO, IOC_NO_IOPULL | IOC_INPUT_DISABLE);
#endif
#if BOARD_CLIMATE_SDA_DIO >= 0
    climate_init(BOARD_CLIMATE_SDA_DIO, BOARD_CLIMATE_SCL_DIO, BOARD_CLIMATE_PWR_DIO);
#endif
#if BOARD_TX_POWER
    radio_set_tx_power(BOARD_TX_POWER);
#endif
}

bool board_battery(void)
{
    return BOARD_BATTERY;
}

bool board_usb_hid(void)
{
    return BOARD_USB_HID;
}

void board_led(int led, bool on)
{
    if (led < 0 || led >= (int)(sizeof led_dio / sizeof led_dio[0]) || led_dio[led] < 0) {
        return;
    }
    GPIO_writeDio((uint32_t)led_dio[led], on ? 1 : 0);
}

void board_keep_awake(void)
{
    if (!permanently_awake) {
        Power_setConstraint(PowerCC26XX_DISALLOW_STANDBY);
        permanently_awake = true;
    }
}

void board_console_touch(void)
{
    if (!debug_window_ready) {
        return;
    }
    uintptr_t key = HwiP_disable();
    if (console_awake) {
        ClockP_Handle h = ClockP_handle(&debug_window);
        ClockP_stop(h);
        ClockP_setTimeout(h, ms_to_ticks(CONSOLE_AWAKE_MS));
        ClockP_start(h);
    }
    HwiP_restore(key);
}

void board_console_sleep(void)
{
    uintptr_t key = HwiP_disable();
    if (debug_window_ready) {
        ClockP_stop(ClockP_handle(&debug_window));
    }
    bool sleep = console_awake;
    if (console_awake) {
        console_awake = false;
        Power_releaseConstraint(PowerCC26XX_DISALLOW_STANDBY);
    }
    HwiP_restore(key);
    if ((sleep || !debug_window_ready) && !permanently_awake) {
        uart_sleep();
    }
}

bool board_console_awake(void)
{
    return !BOARD_LOW_POWER || permanently_awake || console_awake;
}

bool board_mac(uint8_t mac[8])
{
    if (!BOARD_HAS_FACTORY_MAC) {
        return false;
    }
    uint8_t m[8];
    memcpy(m, (const void *)(uintptr_t)BOARD_MAC_ADDR, 8);  // CCFG 0x1FFCC or Flash Page 29 0x1D000: ASCII MAC
    for (int i = 0; i < 8; i++) {                           // erased, zeroed (known-issues.md §1) or garbage: not a MAC
        if (!((m[i] >= '0' && m[i] <= '9') || (m[i] >= 'A' && m[i] <= 'F'))) {
            return false;  // mac untouched: the caller's fallback stands
        }
    }
    if (!memcmp(m, "00000000", 8)) {
        return false;
    }
    memcpy(mac, m, 8);
    return true;
}

bool board_expects_mac(void)
{
    return BOARD_HAS_FACTORY_MAC;
}

uint16_t board_tx_power(void)
{
    return BOARD_TX_POWER;
}

#ifndef BOARD_FORCE_VDDR_HH
#define BOARD_FORCE_VDDR_HH 0
#endif

bool board_allows_tx_power_14dbm(void)
{
    return BOARD_FORCE_VDDR_HH != 0;
}

#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
static uint8_t adc_tx_state;  // 0: idle, 1: 1 conversion in flight, 2: done for this frame
static uint32_t adc_tx_min_mv;
static uint32_t adc_last_mv;

static void adc_disable_common(void)
{
    // Match TI driverlib AUXADCDisable() (driverlib/aux_adc.c:87-107) byte-for-byte:
    // disable ref & ADC0, clear scaling, flush FIFO (EN -> FLUSH -> EN), gate ADCCLK, then disable ADCCTL.
    HWREGB(AUX_ADI4_BASE + ADI_O_CLR + ADI_4_AUX_O_ADCREF0) =
        ADI_4_AUX_ADCREF0_EN_M | ADI_4_AUX_ADCREF0_REF_ON_IDLE_M | ADI_4_AUX_ADCREF0_SRC_M;
    HWREGB(AUX_ADI4_BASE + ADI_O_CLR + ADI_4_AUX_O_ADC0) =
        ADI_4_AUX_ADC0_EN_M | ADI_4_AUX_ADC0_RESET_N_M | ADI_4_AUX_ADC0_SMPL_MODE_M | ADI_4_AUX_ADC0_SMPL_CYCLE_EXP_M;
    HWREGB(AUX_ADI4_BASE + ADI_O_CLR + ADI_4_AUX_O_ADC1) = ADI_4_AUX_ADC1_SCALE_DIS_M;
    HWREGBITW(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCCTL, 1) = 1;  // CMD: EN(1) -> FLUSH(3)
    HWREGBITW(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCCTL, 1) = 0;  // CMD: FLUSH(3) -> EN(1)
    HWREG(AUX_WUC_BASE + AUX_WUC_O_ADCCLKCTL) = 0;
    HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCCTL) = 0;
    AUXWUCClockDisable(AUX_WUC_ADC_CLOCK | AUX_WUC_ANAIF_CLOCK | AUX_WUC_ADI_CLOCK);
}

static bool adc_enable_common(void)
{
    AUXWUCClockEnable(AUX_WUC_ADI_CLOCK | AUX_WUC_ANAIF_CLOCK | AUX_WUC_ADC_CLOCK);
    HapiSelectADCCompBInput(BOARD_BATTERY_ADC_INPUT);
    HWREGB(AUX_ADI4_BASE + ADI_O_SET + ADI_4_AUX_O_ADCREF0) = ADI_4_AUX_ADCREF0_EN_M;
    HWREG(AUX_WUC_BASE + AUX_WUC_O_ADCCLKCTL) = AUX_WUC_ADCCLKCTL_REQ_M;
    uint32_t t0 = clock_now_ms();
    while (!(HWREG(AUX_WUC_BASE + AUX_WUC_O_ADCCLKCTL) & AUX_WUC_ADCCLKCTL_ACK_M)) {
        if ((uint32_t)(clock_now_ms() - t0) > 5u) {
            adc_disable_common();
            return false;
        }
    }
    HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCCTL) = AUX_ANAIF_ADCCTL_START_SRC_NO_EVENT0 | AUX_ANAIF_ADCCTL_CMD_EN;
    // Match TI driverlib AUXADCEnableSync ordering: configure sample time before releasing reset/enable.
    HWREGB(AUX_ADI4_BASE + ADI_O_SET + ADI_4_AUX_O_ADC0) = (15u << ADI_4_AUX_ADC0_SMPL_CYCLE_EXP_S);
    HWREGB(AUX_ADI4_BASE + ADI_O_SET + ADI_4_AUX_O_ADC0) = ADI_4_AUX_ADC0_EN_M | ADI_4_AUX_ADC0_RESET_N_M;
    HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCTRIG) = AUX_ANAIF_ADCTRIG_START_M;
    return true;
}

static uint32_t adc_read_sample_mv(void)
{
    uint32_t raw = HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCFIFO);
    // Nominal uncalibrated 4.3 V fixed-reference full scale (verified 1:1 on contact_v2 & motion_v2).
    return (raw * 4300u) >> 12;
}
#endif

uint32_t board_battery_adc_mv(void)
{
#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
    if (adc_tx_state == 1) {
        return adc_last_mv;
    }
    if (!adc_enable_common()) {
        return adc_last_mv;
    }
    uint32_t t0 = clock_now_ms();
    while (HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCFIFOSTAT) & AUX_ANAIF_ADCFIFOSTAT_EMPTY_M) {
        if ((uint32_t)(clock_now_ms() - t0) > 30u) {
            adc_disable_common();
            return adc_last_mv;
        }
    }
    uint32_t mv = adc_read_sample_mv();
    adc_disable_common();
    if (mv) {
        adc_last_mv = mv;
    }
    return adc_last_mv;
#else
    return 0u;
#endif
}

#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
uint32_t board_battery_adc_tx(int phase)
{
    if (phase == 0) {
        adc_tx_min_mv = 0u;
        adc_tx_state = 0u;
        return 0u;
    }
    if (phase == 1) {
        if (adc_tx_state == 0u) {
            adc_tx_state = adc_enable_common() ? 1u : 2u;
        } else if (adc_tx_state == 1u &&
                   !(HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCFIFOSTAT) & AUX_ANAIF_ADCFIFOSTAT_EMPTY_M)) {
            uint32_t mv = adc_read_sample_mv();
            adc_disable_common();
            adc_tx_state = 2u;
            if (mv) {
                adc_tx_min_mv = mv;
                adc_last_mv = mv;
            }
        }
        return 0u;
    }
    if (adc_tx_state == 1u) {
        if (!(HWREG(AUX_ANAIF_BASE + AUX_ANAIF_O_ADCFIFOSTAT) & AUX_ANAIF_ADCFIFOSTAT_EMPTY_M)) {
            uint32_t mv = adc_read_sample_mv();
            if (mv) {
                adc_tx_min_mv = mv;
                adc_last_mv = mv;
            }
        }
        adc_disable_common();
        adc_tx_state = 2u;
    }
    return adc_tx_min_mv;
}
#endif

uint32_t boot_board(void)
{
    return boot_board_id(BOARD_NAME);
}

uint32_t board_pin_levels(uint32_t mask, int pull)
{
    uint32_t p = pull == BOARD_PULL_UP ? IOC_IOPULL_UP : pull == BOARD_PULL_DOWN ? IOC_IOPULL_DOWN : IOC_NO_IOPULL;
    for (uint32_t d = 0; d < 32; d++) {
        if (mask >> d & 1) {
            IOCPortConfigureSet(d, IOC_PORT_GPIO, (IOC_STD_INPUT & ~IOC_NO_IOPULL) | p);
        }
    }
    return GPIO_readMultiDio(mask);
}
