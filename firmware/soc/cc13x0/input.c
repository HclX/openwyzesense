#include "input.h"

#include <ti/drivers/PIN.h>
#include <ti/drivers/pin/PINCC26XX.h>

#include "clock.h"

// Matches hal/board.h BOARD_PULL_* without pulling in board_config.h (soc_cc13x0 is board-independent)
enum { PULL_UP = 0, PULL_NONE = 1, PULL_DOWN = 2 };

void input_init(const int dio[INPUT_COUNT], const bool active_low[INPUT_COUNT], const int pull[INPUT_COUNT],
                int event_alt_dio, int event_enable_dio);

static PIN_State pin_state;
static PIN_Handle pin_handle;
static int dios[INPUT_COUNT] = {-1, -1, -1, -1};
static int alt_dio = -1;
static int enable_dio = -1;
static bool event_power_on = true;
static bool event_irq_on = true;
static bool probe_enabled = true;
static bool base_lows[INPUT_COUNT];
static bool lows[INPUT_COUNT];
static int base_pulls[INPUT_COUNT];
static int pulls[INPUT_COUNT];

static void edge(PIN_Handle h, PIN_Id id)  // software interrupt context
{
    (void)h, (void)id;
    clock_wake();
}

static uint32_t pull_flags(int pull)
{
    return pull == PULL_NONE ? PIN_NOPULL : pull == PULL_DOWN ? PIN_PULLDOWN : PIN_PULLUP;
}

static PIN_Config pin_cfg(int dio, int pull)
{
    return PIN_ID(dio) | PIN_INPUT_EN | PIN_HYSTERESIS | pull_flags(pull) | PIN_IRQ_BOTHEDGES;
}

static PIN_Config pin_cfg_disabled(int dio)
{
    return PIN_ID(dio) | PIN_INPUT_DIS | PIN_NOPULL | PIN_IRQ_DIS;
}

static void apply_front_end_pin(int dio, int pull, bool powered)
{
    if (!pin_handle || dio < 0) {
        return;
    }
    if (powered) {
        uint32_t irq = event_irq_on ? PIN_IRQ_BOTHEDGES : PIN_IRQ_DIS;
        PIN_setConfig(pin_handle, PIN_BM_INPUT_EN | PIN_BM_HYSTERESIS | PIN_BM_PULLING | PIN_BM_IRQ,
                      PIN_ID(dio) | PIN_INPUT_EN | PIN_HYSTERESIS | pull_flags(pull) | irq);
    } else {
        PIN_setConfig(pin_handle, PIN_BM_INPUT_EN | PIN_BM_PULLING | PIN_BM_IRQ, pin_cfg_disabled(dio));
    }
}

void input_init(const int dio[INPUT_COUNT], const bool active_low[INPUT_COUNT], const int pull[INPUT_COUNT],
                int event_alt_dio, int event_enable_dio)
{
    PIN_Config cfg[INPUT_COUNT + 3];
    int n = 0;
    pin_handle = NULL;
    alt_dio = event_alt_dio;
    enable_dio = event_enable_dio;
    event_power_on = event_enable_dio < 0;
    event_irq_on = true;
    probe_enabled = true;
    for (int i = 0; i < INPUT_COUNT; i++) {
        dios[i] = dio[i];
        base_lows[i] = lows[i] = active_low[i];
        base_pulls[i] = pulls[i] = pull[i];
        if (dio[i] < 0) {
            continue;
        }
        bool gated = event_enable_dio >= 0 && i != INPUT_BUTTON;
        // pulled as the board says (a switch to GND: up; push-pull PIR comparator: none); interrupts on both edges,
        // which also wake the chip from standby (PIN_init selects the pad event as a wake-up source). Front-end gated
        // inputs start disabled until input_set_event_power(true) so unpowered pins cannot float/leak CMOS current.
        cfg[n++] = gated ? pin_cfg_disabled(dio[i]) : pin_cfg(dio[i], pull[i]);
        if (i == INPUT_EVENT && event_alt_dio >= 0 && event_alt_dio != dio[i]) {
            cfg[n++] = gated ? pin_cfg_disabled(event_alt_dio) : pin_cfg(event_alt_dio, pull[i]);
        }
    }
    if (event_enable_dio >= 0) {
        // stock wyze_motion_v1 0x8080080b: push-pull max drive strength, initially low until enabled
        cfg[n++] = PIN_ID(event_enable_dio) | PIN_GPIO_OUTPUT_EN | PIN_GPIO_LOW | PIN_PUSHPULL | PIN_DRVSTR_MAX;
    }
    cfg[n] = PIN_TERMINATE;
    if (!n) {
        return;
    }
    pin_handle = PIN_open(&pin_state, cfg);
    if (pin_handle) {
        PIN_registerIntCb(pin_handle, edge);
    }
}

void input_set_event_power(bool on)
{
    if (!pin_handle || enable_dio < 0) {
        return;
    }
    event_power_on = on;
    PIN_setOutputValue(pin_handle, (PIN_Id)enable_dio, on ? 1u : 0u);
    apply_front_end_pin(dios[INPUT_EVENT], pulls[INPUT_EVENT], on);
    if (alt_dio >= 0 && alt_dio != dios[INPUT_EVENT]) {
        apply_front_end_pin(alt_dio, pulls[INPUT_EVENT], on);
    }
    apply_front_end_pin(dios[INPUT_PROBE_PRESENT], pulls[INPUT_PROBE_PRESENT], on);
    if (dios[INPUT_PROBE_EVENT] >= 0) {
        apply_front_end_pin(dios[INPUT_PROBE_EVENT], pulls[INPUT_PROBE_EVENT], on && probe_enabled);
    }
}

void input_set_event_irq(bool enable)
{
    if (enable == event_irq_on || !pin_handle || dios[INPUT_EVENT] < 0) {
        return;
    }
    event_irq_on = enable;
    uint32_t irq = (enable && event_power_on) ? PIN_IRQ_BOTHEDGES : PIN_IRQ_DIS;
    PIN_setConfig(pin_handle, PIN_BM_IRQ, PIN_ID(dios[INPUT_EVENT]) | irq);
    if (alt_dio >= 0 && alt_dio != dios[INPUT_EVENT]) {
        PIN_setConfig(pin_handle, PIN_BM_IRQ, PIN_ID(alt_dio) | irq);
    }
    if (dios[INPUT_PROBE_PRESENT] >= 0) {
        PIN_setConfig(pin_handle, PIN_BM_IRQ, PIN_ID(dios[INPUT_PROBE_PRESENT]) | irq);
    }
    if (dios[INPUT_PROBE_EVENT] >= 0 && probe_enabled) {
        PIN_setConfig(pin_handle, PIN_BM_IRQ, PIN_ID(dios[INPUT_PROBE_EVENT]) | irq);
    }
}

void input_set_probe_enabled(bool enable)
{
    if (enable == probe_enabled || !pin_handle || dios[INPUT_PROBE_EVENT] < 0) {
        return;
    }
    probe_enabled = enable;
    apply_front_end_pin(dios[INPUT_PROBE_EVENT], pulls[INPUT_PROBE_EVENT], enable && event_power_on);
}

void input_configure_event(bool invert, int pull)
{
    lows[INPUT_EVENT] = invert ? !base_lows[INPUT_EVENT] : base_lows[INPUT_EVENT];
    int p = (pull >= PULL_UP && pull <= PULL_DOWN) ? pull : base_pulls[INPUT_EVENT];
    if (p == pulls[INPUT_EVENT]) {
        return;
    }
    pulls[INPUT_EVENT] = p;
    if (pin_handle && event_power_on && dios[INPUT_EVENT] >= 0) {
        PIN_setConfig(pin_handle, PIN_BM_PULLING, pin_cfg(dios[INPUT_EVENT], p));
        if (alt_dio >= 0 && alt_dio != dios[INPUT_EVENT]) {
            PIN_setConfig(pin_handle, PIN_BM_PULLING, pin_cfg(alt_dio, p));
        }
    }
}

bool input_present(int input)
{
    return input >= 0 && input < INPUT_COUNT && dios[input] >= 0;
}

bool input_level(int input)
{
    if (!input_present(input) || (input == INPUT_PROBE_EVENT && !probe_enabled) ||
        (enable_dio >= 0 && input != INPUT_BUTTON && !event_power_on)) {
        return false;
    }
    bool high = PIN_getInputValue(dios[input]) != 0;
    bool active = lows[input] ? !high : high;
    if (input == INPUT_EVENT && alt_dio >= 0) {
        bool alt_high = PIN_getInputValue(alt_dio) != 0;
        active = active || (lows[input] ? !alt_high : alt_high);
    }
    return active;
}
