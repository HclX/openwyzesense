// The sensor application: wires common/sensor.c to the board HAL, battery monitor, LED patterns,
// and main sleep/wakeup loop. Subsystems live in sensor_nv.c, sensor_cfg.c, sensor_ota.c,
// sensor_inputs.c, and sensor_console.c.
#include "sensor_app_internal.h"

#include <string.h>

#include "boot.h"
#include "chip.h"
#include "climate.h"
#include "clock.h"
#include "endian.h"
#include "input.h"
#include "nv_page.h"
#include "sensor_profile.h"
#include "timeutil.h"

static uint8_t mv_to_raw(uint32_t mv)  // the reports' battery byte: 1/32 V
{
    uint32_t r = mv * 32u / 1000u;
    return (uint8_t)(r > 255u ? 255u : r);
}

#if !OWS_PASSIVE
// After a frame: what the battery read under its load (#75, docs/design/low-battery.md).
static void battery_loaded(sensor_app_t *a, uint32_t mv)
{
    if (!mv) {
        return;
    }
    uint32_t now = clock_now_ms();
    bool new_exchange = !a->have_loaded || now - a->loaded_at_ms > LOADED_WINDOW_MS;
    if (new_exchange || mv < a->loaded_mv) {
        a->loaded_mv = mv;
    }
    a->have_loaded = true;
    a->loaded_at_ms = now;
    a->last_loaded_mv = mv;
    a->sensor.battery_raw = mv_to_raw(a->loaded_mv);
    if (mv < sensor_app_eff_low_bat_warn_mv(a)) {
        if (a->low_streak < LOW_BAT_STREAK) {
            a->low_streak++;
        }
        if (a->low_streak >= LOW_BAT_STREAK) {
            a->sensor.low_battery = true;
        }
    } else {
        a->low_streak = 0;
        if (mv >= sensor_app_eff_low_bat_clear_mv(a)) {
            a->sensor.low_battery = false;
        }
    }
}
#endif

static uint32_t bat_mv(void)
{
#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
    return board_battery_adc_mv();
#else
    return chip_battery_mv();
#endif
}

// The battery for decisions (the OTA/flash gate): the lower of idle and the last frame's loaded reading.
// On boards with BOARD_BATTERY_ADC_DIO, both are raw cell voltages; VDDS is checked separately as a backstop.
uint32_t sensor_app_battery_mv(const sensor_app_t *a)
{
#if OWS_SENSOR_CONSOLE
    if (a->fake_bat_mv) {
        return a->fake_bat_mv;
    }
#endif
    uint32_t idle = bat_mv();
    return a->have_loaded && a->last_loaded_mv < idle ? a->last_loaded_mv : idle;
}

bool sensor_app_ota_bat_low(sensor_app_t *a)
{
    uint32_t mv = sensor_app_battery_mv(a);
    if (mv >= sensor_app_eff_ota_min_mv(a) + (a->ota_bat_deferred ? OTA_BAT_HYSTERESIS_MV : 0u)) {
        mv = sensor_app_rail_mv_if_low();
        if (!mv) {
            return false;
        }
    }
    a->sensor.ota.detail = (uint16_t)mv;
    if (a->sensor.ota.active) {
        a->ota_bat_deferred = true;
        sensor_console_puts("ota deferred: battery low\r\n");
    }
    return true;
}

// Report bytes 10 / 11 from BATMON (or board ADC): temperature in degC, battery in 1/32 V.
static void read_batmon(sensor_app_t *a)
{
    int t = chip_temperature_c();
    a->sensor.temp_raw = (uint8_t)(t < 0 ? 0 : t > 255 ? 255 : t);
    a->idle_mv = bat_mv();
    if (!a->have_loaded) {
        a->sensor.battery_raw = mv_to_raw(a->idle_mv);
    }
}

void sensor_app_send_bat_debug(sensor_app_t *a, uint32_t delay_ms)
{
    uint8_t d[16];
    uint32_t idle = bat_mv();
    int t = chip_temperature_c();
    uint32_t fmin = chip_flash_min_mv();
    d[0] = 0x01;  // battery profiler tag
    ows_put_be16(d + 1, (uint16_t)idle);
    ows_put_be16(d + 3, a->dbg_tx_min_mv);
    ows_put_be16(d + 5, a->dbg_tx_post_mv);
    ows_put_be16(d + 7, (uint16_t)fmin);
    ows_put_be16(d + 9, a->dbg_tx_count);
    d[11] = (uint8_t)(int8_t)t;
    d[12] = (uint8_t)((a->sensor.low_battery ? 1u : 0u) | (a->have_loaded ? 2u : 0u));
    d[13] = d[14] = d[15] = 0;
    sensor_send_debug(&a->sensor, d, sizeof d, delay_ms, a->now_ms);
}

// Non-blocking LED patterns on battery boards (matching stock Ssf_ledBlink); mains boards keep OK LED on.
void sensor_app_led_blink(sensor_app_t *a, uint16_t half_ms, uint8_t count)
{
    if (!board_battery() || !count || !half_ms) {
        return;
    }
    board_led(BOARD_LED_OK, 1);
    a->led_on = true;
    a->led_half_ms = half_ms;
    a->led_edges = (uint8_t)(2u * count - 1u);
    a->led_at = a->now_ms + half_ms;
}

static void radio_send(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
#if OWS_PASSIVE
    (void)ctx;
    (void)frame;
    (void)len;
    (void)gap_us;
#else
    sensor_app_t *a = ctx;
    if (sensor_profile(a->sensor.cfg.type)->flags & SENSOR_PROF_TX_BLANK) {
        sensor_app_blank_event_input(a, PIR_TX_BLANK_MS);
    }
#if BOARD_HAS_BAT_ADC
    bool ok = radio_tx(frame, len, gap_us);
    uint32_t tx_min = ok ? radio_tx_min_mv() : 0u;
    battery_loaded(a, tx_min);
    a->dbg_tx_count++;
    if (tx_min) {
        a->dbg_tx_min_mv = (uint16_t)tx_min;
    }
    a->dbg_tx_post_mv = (uint16_t)chip_battery_mv();
#else
    radio_tx(frame, len, gap_us);
    uint32_t tx_min = radio_tx_min_mv();
    battery_loaded(a, tx_min);
    a->dbg_tx_count++;
    a->dbg_tx_min_mv = (uint16_t)tx_min;
    a->dbg_tx_post_mv = (uint16_t)chip_battery_mv();
#endif
#endif
}

// A join, by long press or console "join". A joined sensor keeps its old network & key in `was` if re-pairing fails.
void sensor_app_join(sensor_app_t *a)
{
    sensor_t *s = &a->sensor;
    if (s->state == SENSOR_JOINED) {
        a->was.active = true;
        a->was.pan = s->pan;
        a->was.coord = s->coord;
        a->was.short_addr = s->short_addr;
        a->was.counter = s->counter;
        a->was.gw_ours = s->gw_ours;
        a->was.gw_features = s->gw_features;
        a->was.sl_have_key = s->sl.have_key;
        if (s->sl.have_key) {
            memcpy(a->was.sl_key, s->sl.key, sizeof a->was.sl_key);
        }
    } else if (s->state == SENSOR_IDLE) {
        a->was.active = false;
    }
    s->cfg.a3_extra[3] = (uint8_t)a->now_ms;  // changes on every join, like the stock sensors
    sensor_join(s, a->now_ms);
    sensor_app_update_event_power(a);
}

static void on_joined(void *ctx, bool ok)
{
    sensor_app_t *a = ctx;
    sensor_t *s = &a->sensor;
    sensor_console_joined(s, ok);
    if (ok) {
        sensor_app_led_blink(a, LED_BLINK_MS, 3);
#if BOARD_HAS_CLIMATE
        if (climate_present() && sensor_profile(s->cfg.type)->kind == SENSOR_KIND_CLIMATE && !a->climate_sampling) {
            a->climate_at = a->now_ms + CLIMATE_SAMPLE_MS;
        }
#endif
    } else {
        sensor_app_led_blink(a, LED_BLINK_MS, 4);
    }
    if (!ok && a->was.active) {  // a re-pairing nobody answered: restore previous network and secured key
        sensor_restore(s, a->was.pan, a->was.coord, a->was.short_addr, a->was.counter, a->now_ms);
        s->gw_ours = a->was.gw_ours;
        s->gw_features = a->was.gw_features;
        if (a->was.sl_have_key) {
            memcpy(s->sl.key, a->was.sl_key, sizeof s->sl.key);
            s->sl.have_key = true;
        }
        sensor_app_save(a);
        sensor_console_puts("back on the network it had\r\n");
    }
    a->was.active = false;
}

void sensor_app_init(sensor_app_t *a)
{
    static const char hex[] = "0123456789ABCDEF";
    sensor_io_t io = {
        .tx = radio_send,
        .joined = on_joined,
        .join_response = NULL,
        .save = sensor_app_save,
        .ctx = a,
        .ota_offer = sensor_app_ota_offer,
        .ota_write = sensor_app_ota_write,
        .ota_check = sensor_app_ota_check,
        .ota_end = sensor_app_ota_end,
        .ows_info = sensor_app_get_ows_info,
        .ows_cmd = sensor_app_on_ows_cmd,
        .ows_cmd_after_ack = sensor_app_on_ows_cmd_after_ack,
    };
    sensor_config_t cfg = {OWS_SENSOR_TYPE, {'7', '7', 'F', 'E'}, 0, {0}, OWS_PAN, 0, 0};
    uint64_t ieee = chip_ieee();

    memset(a, 0, sizeof *a);
    a->event_pull = INPUT_PULL_DEFAULT;
    uint8_t rst = chip_reset_source();
    bool brownout = board_battery() && chip_reset_is_brownout(rst);
    bool quiet_boot = board_battery() && chip_reset_is_unattended_fault(rst);
    if (quiet_boot || (!OWS_SENSOR_CONSOLE && board_battery())) {
        // Supply brownout (#159), watchdog/clock-loss recovery, or production no-console battery build:
        // drop the 10 s console/UART window at once so the chip enters standby immediately.
        board_console_sleep();
    }
    chip_watchdog_start(SENSOR_WATCHDOG_MS);
    boot_running_take_attempt();  // a new OTA image on probation: one of its boots used up
    a->now_ms = clock_now_ms();
    a->next_bat_debug_ms = a->now_ms + 5000u;
    a->climate_at = a->now_ms;

    // The MAC: where the board keeps it (a stock sensor: in the CCFG), else from the chip's IEEE address.
    bool got_mac = board_mac(cfg.mac);
    if (!got_mac) {
        for (int i = 0; i < 4; i++) {
            cfg.mac[4 + i] = (uint8_t)hex[(ieee >> (12 - 4 * i)) & 15];
        }
    }
    sensor_init(&a->sensor, &cfg, &io);
    sensor_app_set_type(&a->sensor, OWS_SENSOR_TYPE);
    read_batmon(a);
    // Avoid a boot-time 4 KB flash erase (nv_open compaction/format) on a brownout reset, weak cell, or weak rail.
    bool nv_ro = brownout || (board_battery() && (a->idle_mv < OTA_MIN_MV || sensor_app_rail_mv_if_low()));
    a->nv_ok = nv_ro ? nv_page_open_ro(&a->nv) : nv_page_open(&a->nv);
    if (a->nv_ok) {
        sensor_app_restore_cfg(a);
        sensor_app_restore(a);
    }
    sensor_app_apply_tx_power(a);
    sensor_app_update_event_power(a);
    for (int i = 0; i < INPUT_COUNT; i++) {
        if (input_present(i)) {
            a->in[i].level = a->in[i].seen = input_level(i);  // as they are: no event at boot
        }
    }
#if BOARD_HAS_EVENT
    sensor_app_sync_probe_input(a);
    if (sensor_profile(a->sensor.cfg.type)->kind == SENSOR_KIND_LEAK) {
        sensor_app_sync_leak_fields(a);
    } else {
        // A PIR pin high at the start is no motion yet: sensor_pir() reports it, and its end, from the next edge
        a->sensor.state_byte = a->in[INPUT_EVENT].level && a->sensor.cfg.type != SENSOR_MOTION_V1 &&
                               a->sensor.cfg.type != SENSOR_MOTION_V2;
    }
#endif
    a->joined_at_boot = a->sensor.state == SENSOR_JOINED;
    if (a->joined_at_boot) {  // the state may have changed while we were off or resetting: the first heartbeat has it
        a->sensor.unsynced = 1;
        a->sensor.next_heartbeat = a->now_ms + (quiet_boot ? QUIET_BOOT_REPORT_MS : BOOT_REPORT_MS);
    }
    sensor_console_boot_banner(cfg.mac);

    if (!radio_init()) {
        sensor_console_puts("radio init FAILED\r\n");
        if (board_battery()) {
            // Never permanently halt a battery sensor on a transient boot-time synth/rail failure:
            // enter standby with rf == NULL and let radio_ensure_open() retry on the next event/heartbeat.
            board_console_sleep();
        } else {
            board_led(BOARD_LED_ERROR, 1);
            a->halted = true;
            return;
        }
    }
    a->confirmed = boot_running_confirmed();
    if (quiet_boot) {
        uint32_t bat_dbg_ms = sensor_app_eff_bat_debug_ms(a);
        if (bat_dbg_ms) {
            a->next_bat_debug_ms = a->now_ms + bat_dbg_ms;
        }
    }
    if (board_battery()) {
        bool cold_boot = (rst == CHIP_RESET_PWR_ON || rst == CHIP_RESET_PIN);
        uint32_t boot_mv = a->idle_mv;
        if (quiet_boot) {
            // Supply brownout (#159) or watchdog/clock-loss reset: do not blink the ~3.5 mA LED or immediately TX,
            // or a weak cell will collapse below BOD again and loop forever.
        } else if (board_expects_mac() && !got_mac) {
            if (cold_boot) {
                sensor_app_led_blink(a, LED_BLINK_MS, 5);
            }
        } else if (boot_mv < sensor_app_eff_ota_min_mv(a) || sensor_app_rail_mv_if_low()) {
            // Below absolute operating floor (default 1800 mV): only give a brief 2-blink
            // low-battery warning on cold power-on (human inserted a dead cell); stay dark on
            // unattended software/OTA/watchdog resets so the LED never drains the battery.
            if (cold_boot) {
                sensor_app_led_blink(a, LED_BLINK_MS, 2);
            }
        } else if (!a->confirmed) {
            // OTA first boot: skip the 3-blink LED if below low_bat_warn_mv so the rail
            // does not sag right before the confirmation RF TX.
            if (boot_mv >= sensor_app_eff_low_bat_warn_mv(a)) {
                sensor_app_led_blink(a, LED_BLINK_MS, 3);
            }
        } else if (cold_boot) {
            sensor_app_led_blink(a, LED_BLINK_MS, 1);
        }
    } else {
        board_led(BOARD_LED_OK, 1);
    }
    if (!a->confirmed && a->joined_at_boot) {
        sensor_status(&a->sensor, a->now_ms);  // an ACK to confirm on
    } else if (a->confirmed && a->joined_at_boot && a->sensor.gw_ours && !quiet_boot) {
        sensor_request_ows_info(&a->sensor, 2000, a->now_ms);
    }
}

static void bat_debug_step(sensor_app_t *a, uint32_t bat_dbg_ms)
{
    sensor_t *s = &a->sensor;
    if (!bat_dbg_ms || s->state != SENSOR_JOINED) {
        return;
    }
    bool secured = sensor_is_secured(s);
    bool acked = s->acks != a->dbg_last_acks && (!secured || s->sl.session);
    if (!time_reached(a->now_ms, a->next_bat_debug_ms)) {
        if (a->dbg_no_ack_streak && acked) {
            a->dbg_no_ack_streak = 0;
            a->dbg_last_acks = s->acks;
            a->next_bat_debug_ms = a->now_ms + bat_dbg_ms;
        }
        return;
    }
    uint32_t next_delay = bat_dbg_ms;
    if (!a->dbg_sent || acked) {
        a->dbg_no_ack_streak = 0;
        a->dbg_last_acks = s->acks;
    } else {
        // Ignore unkeyed SL_HELLO / DATA_REQ MAC ACKs while !s->sl.session so bat_debug backs off during K_net outages.
        a->dbg_last_acks = s->acks;
        if (a->dbg_no_ack_streak < 5u) {
            a->dbg_no_ack_streak++;
        }
        uint32_t shifted = bat_dbg_ms << a->dbg_no_ack_streak;
        next_delay = (shifted < bat_dbg_ms || shifted > MAX_BAT_DEBUG_BACK_MS) ? MAX_BAT_DEBUG_BACK_MS : shifted;
    }
    a->dbg_sent = true;
    a->next_bat_debug_ms = a->now_ms + next_delay;
    if (secured && !s->sl.session && time_before(a->next_bat_debug_ms, s->sl.retry_at)) {
        a->next_bat_debug_ms = s->sl.retry_at;
    }
    sensor_app_send_bat_debug(a, 0);
}

static void rx_watchdog_and_radio_power(sensor_app_t *a)
{
    sensor_t *s = &a->sensor;
    bool listening = sensor_listening(s);
    if (listening) {
        if (!a->rx_active) {
            a->rx_active = true;
            a->rx_on_since_ms = a->now_ms;
        } else if (board_battery() && (uint32_t)(a->now_ms - a->rx_on_since_ms) >= MAX_RX_ON_MS) {
            sensor_abort_rx(s, a->now_ms);
            listening = false;
        }
    }
    a->rx_active = listening;
    if (listening) {
        radio_rx_start();
    } else {
        radio_rx_stop();
    }
}

uint32_t sensor_app_step(sensor_app_t *a)
{
    sensor_t *s = &a->sensor;
    radio_frame_t f;

    if (a->halted) {
        return UINT32_MAX;
    }
    chip_watchdog_feed();
    uint32_t before = a->now_ms;
    a->now_ms = clock_now_ms();
    if (before / 1000 != a->now_ms / 1000) {
        read_batmon(a);
    }
    if (!sensor_console_poll(a)) {
        return 0;
    }
    if (a->ota_window && time_reached(a->now_ms, a->ota_window_until)) {
        sensor_app_ota_close_window(a);
    }
    while (a->led_edges && time_reached(a->now_ms, a->led_at)) {
        a->led_on = !a->led_on;
        board_led(BOARD_LED_OK, a->led_on);
        a->led_edges--;
        a->led_at += a->led_half_ms;
    }
    if (a->ota_window && time_reached(a->now_ms, a->next_ota_poll)) {
        a->next_ota_poll = a->now_ms + OTA_POLL_EVERY_MS;
        sensor_poll(s, a->now_ms);
    }
    while (radio_poll(&f)) {
        sensor_rx(s, f.frame, f.len, a->now_ms);
        sensor_console_frame(&f);
    }

    sensor_app_unblank_if_due(a);
#if BOARD_HAS_PULSE || BOARD_INPUT_EVENT_ENABLE_DIO >= 0
    sensor_app_pulse_prepare(a);
#endif
    uint32_t input_wait = sensor_app_poll_inputs(a);
    uint32_t long_wait = sensor_app_check_long_press(a);
    sensor_console_watch_step(a, &input_wait);
    if (long_wait < input_wait) {
        input_wait = long_wait;
    }
#if BOARD_HAS_CLIMATE
    sensor_app_climate_step(a);
#endif

    uint32_t bat_dbg_ms = sensor_app_eff_bat_debug_ms(a);
    bat_debug_step(a, bat_dbg_ms);
    sensor_tick(s, a->now_ms);
#if BOARD_HAS_PULSE || BOARD_INPUT_EVENT_ENABLE_DIO >= 0
    sensor_app_pulse_finish(a);
#endif

    // Refresh now_ms after blocking radio_tx()/flash ops so sleep calculations and RX ceilings stay accurate.
    a->now_ms = clock_now_ms();
    if (!a->confirmed && a->now_ms >= CONFIRM_MS && (!a->joined_at_boot || s->acks)) {
        a->confirmed = boot_running_confirm();
        if (a->confirmed) {
            sensor_console_puts("image confirmed\r\n");
            sensor_request_ows_info(s, 1500, a->now_ms);
        }
    }
    rx_watchdog_and_radio_power(a);

    uint32_t wait = sensor_next_event(s, a->now_ms) - a->now_ms;
    if (a->rx_active && board_battery()) {
        time_min_wait(&wait, a->now_ms, a->rx_on_since_ms + MAX_RX_ON_MS);
    }
    if (!a->confirmed && a->now_ms < CONFIRM_MS) {
        time_min_wait(&wait, a->now_ms, CONFIRM_MS);
    }
    if (a->ota_window) {
        time_min_wait(&wait, a->now_ms, a->ota_window_until);
        time_min_wait(&wait, a->now_ms, a->next_ota_poll);
    }
    if (a->led_edges) {
        time_min_wait(&wait, a->now_ms, a->led_at);
    }
    if (a->event_blanked) {
        time_min_wait(&wait, a->now_ms, a->event_blank_until);
    }
#if BOARD_HAS_PULSE
    if (sensor_app_pulse_can_sleep(a) && (!a->event_powered || (a->event_pulse_active && !a->event_pulse_settled))) {
        time_min_wait(&wait, a->now_ms, a->event_pulse_at);
    }
#endif
#if BOARD_HAS_CLIMATE
    if (a->climate_sampling || sensor_app_climate_want_sample(a)) {
        time_min_wait(&wait, a->now_ms, a->climate_at);
    }
#endif
    if (bat_dbg_ms && s->state == SENSOR_JOINED) {
        time_min_wait(&wait, a->now_ms, a->next_bat_debug_ms);
    }
    uint32_t res = input_wait < wait ? input_wait : wait;
    if (board_console_awake() && res > SENSOR_WATCHDOG_MS / 2u) {
        // While DISALLOW_STANDBY is held (mains/LaunchPad board or active UART debug window), the WDT stays on
        // the 1.5 MHz HF clock instead of 32 kHz Standby: wake periodically to feed it. In normal Standby on a
        // battery board (!board_console_awake()), zero extra wakeups are added.
        res = SENSOR_WATCHDOG_MS / 2u;
    }
    return res;
}
