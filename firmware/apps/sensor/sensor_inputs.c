// Sensor inputs: debounce, button short/long press, PIR blanking, leak probe/pulsing, and SHTC3 climate sampling.
#include "sensor_app_internal.h"

#include "sensor_profile.h"

#include "chip.h"
#include "climate.h"
#include "input.h"
#include "timeutil.h"

static bool is_event_input(int input)
{
#if BOARD_HAS_PROBE
    return input == INPUT_EVENT || input == INPUT_PROBE_EVENT || input == INPUT_PROBE_PRESENT;
#else
    return input == INPUT_EVENT;
#endif
}

void sensor_app_sync_leak_fields(sensor_app_t *a)
{
    bool wet = input_present(INPUT_EVENT) && a->in[INPUT_EVENT].level;
#if BOARD_HAS_PROBE
    bool avail = input_present(INPUT_PROBE_PRESENT) && a->in[INPUT_PROBE_PRESENT].level;
    bool probe_wet = avail && input_present(INPUT_PROBE_EVENT) && a->in[INPUT_PROBE_EVENT].level;
#else
    bool avail = false;
    bool probe_wet = false;
#endif
    a->sensor.leak[0] = wet ? 1u : 0u;
    a->sensor.leak[1] = probe_wet ? 1u : 0u;
    a->sensor.leak[2] = avail ? 1u : 0u;
    a->sensor.state_byte = a->sensor.leak[2];
}

void sensor_app_sync_probe_input(sensor_app_t *a)
{
#if BOARD_HAS_PROBE
    if (!input_present(INPUT_PROBE_EVENT) || !input_present(INPUT_PROBE_PRESENT)) {
        return;
    }
    bool avail = a->in[INPUT_PROBE_PRESENT].level;
    input_set_probe_enabled(avail);
    bool pv = avail ? input_level(INPUT_PROBE_EVENT) : false;
    a->in[INPUT_PROBE_EVENT].level = pv;
    a->in[INPUT_PROBE_EVENT].seen = pv;
    a->in[INPUT_PROBE_EVENT].since = a->now_ms;
#else
    (void)a;
#endif
}

void sensor_app_apply_event_cfg(sensor_app_t *a)
{
#if BOARD_HAS_EVENT
    input_configure_event(a->event_invert, a->event_pull);
    if (input_present(INPUT_EVENT)) {
        bool v = input_level(INPUT_EVENT);
        a->in[INPUT_EVENT].level = v;
        a->in[INPUT_EVENT].seen = v;
        a->in[INPUT_EVENT].since = a->now_ms;
        if (sensor_profile(a->sensor.cfg.type)->kind == SENSOR_KIND_LEAK) {
            sensor_app_sync_leak_fields(a);
        } else {
            a->sensor.state_byte = v;
        }
    }
#else
    (void)a;
#endif
}

void sensor_app_update_event_power(sensor_app_t *a)
{
    bool want = a->sensor.state != SENSOR_IDLE || board_console_awake() ||
                (input_present(INPUT_BUTTON) && a->in[INPUT_BUTTON].level);
    if (want != a->event_powered) {
        a->event_powered = want;
        input_set_event_power(want);
    }
}

#if BOARD_HAS_PULSE
static bool event_inputs_debouncing(const sensor_app_t *a)
{
    for (int i = 0; i < INPUT_COUNT; i++) {
        if (!is_event_input(i) || !input_present(i)) {
            continue;
        }
#if BOARD_HAS_PROBE
        if (i == INPUT_PROBE_EVENT && input_present(INPUT_PROBE_PRESENT) && !a->in[INPUT_PROBE_PRESENT].level) {
            continue;
        }
#endif
        if (a->in[i].seen != a->in[i].level) {
            return true;
        }
    }
    return false;
}
#endif

bool sensor_app_pulse_can_sleep(const sensor_app_t *a)
{
#if BOARD_HAS_PULSE
    return a->event_pulse_ms != 0 && a->sensor.state == SENSOR_JOINED && !board_console_awake() &&
           !(input_present(INPUT_BUTTON) && a->in[INPUT_BUTTON].level) && !a->watch_until && !a->ota_window &&
           !sensor_listening(&a->sensor);
#else
    (void)a;
    return false;
#endif
}

void sensor_app_pulse_prepare(sensor_app_t *a)
{
#if BOARD_HAS_PULSE
    if (!sensor_app_pulse_can_sleep(a)) {
        if (a->event_pulse_active || (a->event_pulse_ms && !a->event_powered)) {
            a->event_pulse_active = false;
            a->event_pulse_settled = false;
            if (!a->event_blanked) {
                input_set_event_irq(true);
            }
        }
        sensor_app_update_event_power(a);
#if BOARD_HAS_PROBE
        if (a->event_powered && input_present(INPUT_PROBE_PRESENT) && input_present(INPUT_PROBE_EVENT)) {
            input_set_probe_enabled(a->in[INPUT_PROBE_PRESENT].level);
        }
#endif
        return;
    }
    if (!a->event_powered) {
        if (time_reached(a->now_ms, a->event_pulse_at)) {
            a->event_pulse_active = true;
            a->event_pulse_settled = false;
            a->event_pulse_at = a->now_ms + LEAK_PULSE_SETTLE_MS;
            a->event_powered = true;
            input_set_event_power(true);
#if BOARD_HAS_PROBE
            if (input_present(INPUT_PROBE_PRESENT) && input_present(INPUT_PROBE_EVENT)) {
                input_set_probe_enabled(a->in[INPUT_PROBE_PRESENT].level);
            }
#endif
        }
    } else if (a->event_pulse_active && !a->event_pulse_settled && time_reached(a->now_ms, a->event_pulse_at)) {
        a->event_pulse_settled = true;
#if BOARD_HAS_PROBE
        if (input_present(INPUT_PROBE_PRESENT) && input_present(INPUT_PROBE_EVENT)) {
            input_set_probe_enabled(a->in[INPUT_PROBE_PRESENT].level);
        }
#endif
    }
#else
    sensor_app_update_event_power(a);
#endif
}

void sensor_app_pulse_finish(sensor_app_t *a)
{
#if BOARD_HAS_PULSE
    if (sensor_app_pulse_can_sleep(a)) {
        if (a->event_powered && (!a->event_pulse_active || a->event_pulse_settled) && !event_inputs_debouncing(a)) {
            input_set_event_irq(false);
#if BOARD_HAS_PROBE
            input_set_probe_enabled(false);
#endif
            a->event_powered = false;
            input_set_event_power(false);
            a->event_pulse_active = false;
            a->event_pulse_settled = false;
            a->event_pulse_at = a->now_ms + a->event_pulse_ms;
        }
    } else {
        sensor_app_update_event_power(a);
    }
#else
    sensor_app_update_event_power(a);
#endif
}

void sensor_app_blank_event_input(sensor_app_t *a, uint32_t ms)
{
#if BOARD_HAS_EVENT
    uint32_t until = a->now_ms + ms;
    if (!a->event_blanked || time_before(a->event_blank_until, until)) {
        a->event_blanked = true;
        a->event_blank_until = until;
        a->in[INPUT_EVENT].seen = a->in[INPUT_EVENT].level;
        input_set_event_irq(false);
    }
#else
    (void)a;
    (void)ms;
#endif
}

void sensor_app_unblank_if_due(sensor_app_t *a)
{
#if BOARD_HAS_EVENT
    if (!a->event_blanked || !time_reached(a->now_ms, a->event_blank_until)) {
        return;
    }
    sensor_input_t *in = &a->in[INPUT_EVENT];
    if (input_present(INPUT_EVENT)) {
        bool v = input_level(INPUT_EVENT);
        if (!v || in->level) {
            in->level = v;
        } else if (!in->seen) {
            // It rose while blanked: motion, or the TX itself. Motion if it is still high after PIR_SETTLE_MS (#202).
            in->seen = true;
            a->event_blank_until = a->now_ms + PIR_SETTLE_MS;
            return;
        }  // else still high: level stays low, so sensor_app_poll_inputs() reports the rise
        in->seen = v;
        in->since = a->now_ms;
        if ((sensor_profile(a->sensor.cfg.type)->flags & SENSOR_PROF_TX_BLANK) && !v) {
            // Clear pir.pin_high if a short PIR pulse already ended while blanked after TX.
            sensor_pir(&a->sensor, false, a->now_ms);
        }
    }
    a->event_blanked = false;
    input_set_event_irq(true);
#else
    (void)a;
#endif
}

#if BOARD_HAS_EVENT
static void report_leak_state(sensor_app_t *a)
{
    sensor_app_sync_leak_fields(a);
    if (a->sensor.state == SENSOR_JOINED) {
        if (!a->sensor.low_battery) {
            sensor_app_led_blink(a, LED_BLINK_MS, 1);
        }
        sensor_leak(&a->sensor, a->sensor.leak[0] != 0, a->sensor.leak[1] != 0, a->sensor.leak[2] != 0, a->now_ms);
    }
}
#endif

static void on_input(sensor_app_t *a, int input, bool level)
{
    sensor_console_input(input, level);
#if BOARD_HAS_PROBE || BOARD_HAS_EVENT
    const sensor_profile_t *prof = sensor_profile(a->sensor.cfg.type);
#endif
#if BOARD_HAS_PROBE
    if (input == INPUT_PROBE_PRESENT) {
        sensor_app_sync_probe_input(a);
        if (prof->kind == SENSOR_KIND_LEAK) {
            report_leak_state(a);
        }
        return;
    }
    if (input == INPUT_PROBE_EVENT) {
        if (prof->kind == SENSOR_KIND_LEAK &&
            (!input_present(INPUT_PROBE_PRESENT) || a->in[INPUT_PROBE_PRESENT].level)) {
            report_leak_state(a);
        }
        return;
    }
#endif
#if BOARD_HAS_EVENT
    if (input == INPUT_EVENT) {
        if (prof->kind == SENSOR_KIND_LEAK) {
            report_leak_state(a);
        } else if (a->sensor.state == SENSOR_JOINED) {
            if (prof->kind == SENSOR_KIND_MOTION) {
                sensor_pir(&a->sensor, level, a->now_ms);
            } else {
                sensor_event(&a->sensor, level, a->now_ms);
            }
        }
        return;
    }
#endif
    if (input != INPUT_BUTTON) {
        return;
    }
    if (level) {
        if (!a->event_powered) {  // stock motion_v1 (0x18f0): power front-end on button press
            a->event_powered = true;
            input_set_event_power(true);
        }
        a->button_down_ms = a->in[INPUT_BUTTON].since;
        a->long_press_done = false;
    } else if (!a->long_press_done && a->in[INPUT_BUTTON].since - a->button_down_ms <= SHORT_PRESS_MAX_MS) {
#if BOARD_HAS_BAT_ADC
        if (a->sensor.low_battery || sensor_app_battery_mv(a) < sensor_app_eff_ota_min_mv(a) ||
            sensor_app_rail_mv_if_low()) {
#else
        if (a->sensor.low_battery || chip_battery_mv() < sensor_app_eff_ota_min_mv(a)) {
#endif
            sensor_app_led_blink(a, LED_BLINK_MS, 2);
        } else {
            sensor_app_led_blink(a, LED_BLINK_MS, 1);
        }
        sensor_console_puts("button short\r\n");
        sensor_app_ota_open_window(a);
        sensor_check_in(&a->sensor, a->now_ms);
        sensor_request_ows_info(&a->sensor, 2000, a->now_ms);
    }
}

// Button held LONG_PRESS_MS (3.04 s): blinks 3 times and starts pairing immediately while held.
uint32_t sensor_app_check_long_press(sensor_app_t *a)
{
    const sensor_input_t *b = &a->in[INPUT_BUTTON];
    if (!input_present(INPUT_BUTTON) || !b->level || a->long_press_done) {
        return UINT32_MAX;
    }
    uint32_t held = a->now_ms - a->button_down_ms;
    if (held < LONG_PRESS_MS) {
        return LONG_PRESS_MS - held;
    }
    a->long_press_done = true;
    sensor_app_led_blink(a, LED_BLINK_MS, 3);
    sensor_console_puts("button long\r\n");
    sensor_app_join(a);
    return UINT32_MAX;
}

// Reads the inputs; acts on the ones that have settled. Returns how soon to look again (ms).
uint32_t sensor_app_poll_inputs(sensor_app_t *a)
{
    uint32_t wait = UINT32_MAX;
#if BOARD_HAS_PULSE
    bool pulsed_off = a->event_pulse_ms && (!a->event_powered || (a->event_pulse_active && !a->event_pulse_settled));
#endif
    for (int i = 0; i < INPUT_COUNT; i++) {
        sensor_input_t *in = &a->in[i];
        if (!input_present(i)) {
            continue;
        }
        if (i == INPUT_EVENT && a->event_blanked) {
            continue;
        }
#if BOARD_HAS_PULSE
        if (pulsed_off && is_event_input(i)) {
            continue;
        }
#endif
#if BOARD_HAS_PROBE
        if (i == INPUT_PROBE_EVENT && input_present(INPUT_PROBE_PRESENT) && !a->in[INPUT_PROBE_PRESENT].level) {
            continue;
        }
#endif
        bool v = input_level(i);
        if (v != in->seen) {
            in->seen = v;
            in->since = a->now_ms;
        }
        if (in->seen == in->level) {
            continue;
        }
        uint32_t db = is_event_input(i) ? (a->event_debounce_ms ? a->event_debounce_ms : BOARD_INPUT_EVENT_DEBOUNCE_MS)
                                        : DEBOUNCE_MS;
        uint32_t held = a->now_ms - in->since;
        if (held >= db) {
            in->level = in->seen;
            on_input(a, i, in->level);
        } else if (db - held < wait) {
            wait = db - held;
        }
    }
    return wait;
}

bool sensor_app_climate_want_sample(const sensor_app_t *a)
{
#if BOARD_HAS_CLIMATE
    return climate_present() &&
           (a->climate_print_next || (sensor_profile(a->sensor.cfg.type)->kind == SENSOR_KIND_CLIMATE &&
                                      (a->sensor.state == SENSOR_JOINED || !a->climate_have_sample)));
#else
    (void)a;
    return false;
#endif
}

void sensor_app_climate_step(sensor_app_t *a)
{
#if BOARD_HAS_CLIMATE
    sensor_t *s = &a->sensor;
    if (!climate_present()) {
        return;
    }
    if (a->climate_sampling) {
        if (!time_reached(a->now_ms, a->climate_at)) {
            return;
        }
        a->climate_sampling = false;
        a->climate_at = a->now_ms + CLIMATE_SAMPLE_MS;
        int16_t cc = 0;
        uint8_t hum = 0;
        bool ok = climate_finish(&cc, &hum);
        if (a->climate_print_next) {
            a->climate_print_next = false;
            sensor_console_climate(ok, cc, hum);
        }
        if (!ok) {
            return;
        }
        a->climate_have_sample = true;
        if (sensor_profile(s->cfg.type)->kind == SENSOR_KIND_CLIMATE) {
            if (s->state == SENSOR_JOINED) {
                sensor_climate_sample(s, cc, hum, a->now_ms);
            } else {
                s->sent_centi_c = cc;
                s->sent_humidity = hum;
                s->climate[0] = (uint8_t)(int8_t)(cc / 100);
                s->climate[1] = (uint8_t)(int8_t)(cc % 100);
                s->climate[2] = hum;
            }
        }
        return;
    }
    if (sensor_app_climate_want_sample(a) && time_reached(a->now_ms, a->climate_at)) {
        uint32_t conv_ms = climate_start();
        if (conv_ms) {
            a->climate_sampling = true;
            a->climate_at = a->now_ms + conv_ms;
        } else {
            if (a->climate_print_next) {
                a->climate_print_next = false;
                sensor_console_climate(false, 0, 0);
            }
            a->climate_at = a->now_ms + CLIMATE_SAMPLE_MS;
        }
    }
#else
    (void)a;
#endif
}
