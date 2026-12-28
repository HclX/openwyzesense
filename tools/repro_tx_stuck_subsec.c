// Opt-in hardware regression soak for HclX/openwyzesense#231 (Wyze USB dongle WHSB1, test PAN only).
//
// Root cause:
//   1. Wyze dongle AON_RTC ticks on uncalibrated RCOSC_LF (~31.25 kHz, ~-4.6% vs wall / 4 MHz RAT).
//   2. TI RF_corePowerDown() truncates AON_RTC to low 32-bit SUBSEC (1.0 s RTC = ~1.0485 s wall) and skips
//      CMD_SYNC_STOP_RAT when frac(T_active_rtc) falls in [0, 10.24 ms) (~10.74 ms wall).
//   3. For T_active >= ~8.6 s, (T_active * 0.0463) > 400 ms, so RF_clkPowerUpObj schedules the post-ACK
//      B0 / SL_SESSION > 400 ms in the future and radio_tx() trips TX_STUCK -> chip_reset().
//
// Usage (LaunchPad sensor joined with seclink key to a test Wyze dongle, NOT a LaunchPad gateway):
//   Build linked against sensor-launchpad objects (with TX power clamped to -10 dBm) and flash to the
//   LaunchPad. Passively re-anchors on every >= 25 B frame from coord, then triggers SL_HELLO -> 30 ms ->
//   DATA_REQ -> 41 B SL_SESSION across [10500, 11550) ms in 10 ms wall steps (~21 min for a full 105-step sweep).
//   Unfixed dongle: trips GW_BOOT (TX_STUCK) within one sweep.
//   Fixed dongle:   completes all 105+ trials with 0 GW_BOOT resets.
#include <stdio.h>
#include <string.h>

#include "board.h"
#include "chip.h"
#include "clock.h"
#include "radio.h"
#include "sensor_app.h"
#include "uart.h"

#define WATCHDOG_MS    10000u
#define BASE_ACTIVE_MS 10500u
#define SWEEP_SPAN_MS  1050u
#define SWEEP_STEP_MS  10u

#ifndef REPRO_TEST_PAN
#define REPRO_TEST_PAN 0x65FEu
#endif

int main(void)
{
    char buf[192];
    static sensor_app_t app;

    board_init();
    board_keep_awake();
    chip_watchdog_start(WATCHDOG_MS);
    sensor_app_init(&app);
    app.sensor.cfg.type = 0x01u;

    snprintf(buf, sizeof buf,
             "\r\n[LP-SUBSEC] boot state=%u pan=0x%04x coord=0x%04x short=0x%04x sec=%u\r\n",
             (unsigned)app.sensor.state, (unsigned)app.sensor.pan, (unsigned)app.sensor.coord,
             (unsigned)app.sensor.short_addr, (unsigned)app.sensor.sl.have_key);
    uart_puts(buf);

    if (app.sensor.state != SENSOR_JOINED || app.sensor.pan != REPRO_TEST_PAN || !app.sensor.sl.have_key) {
        snprintf(buf, sizeof buf, "[LP-SUBSEC] ABORT: not joined with seclink key on test PAN 0x%04x!\r\n",
                 (unsigned)REPRO_TEST_PAN);
        uart_puts(buf);
        for (;;) {
            chip_watchdog_feed();
            clock_wait(500);
        }
    }

    uint32_t phase_ms = 0;
    uint32_t trial = 0, hits = 0, oks = 0;
    uint32_t t_anchor = clock_now_ms();
    const uint32_t exchange_lead_ms = 60u;

    for (;;) {
        uint32_t target_ms = BASE_ACTIVE_MS + phase_ms;
        (void)radio_rx_start();

        while ((uint32_t)(clock_now_ms() - t_anchor) + exchange_lead_ms < target_ms) {
            chip_watchdog_feed();
            radio_frame_t f;
            while (radio_poll(&f)) {
                if (f.len >= 25u && f.frame[3] == (uint8_t)(REPRO_TEST_PAN & 0xFFu) &&
                    f.frame[4] == (uint8_t)(REPRO_TEST_PAN >> 8)) {
                    uint16_t src_short = (uint16_t)f.frame[7] | ((uint16_t)f.frame[8] << 8);
                    if (src_short == app.sensor.coord) {
                        uint32_t prev_q = (uint32_t)(clock_now_ms() - t_anchor);
                        t_anchor = clock_now_ms();
                        snprintf(buf, sizeof buf,
                                 "[LP-SUBSEC] re-anchor on gw frame len=%u (prev_q=%lu ms, keeping phase=%lu)\r\n",
                                 (unsigned)f.len, (unsigned long)prev_q, (unsigned long)phase_ms);
                        uart_puts(buf);
                    }
                }
            }
            uint32_t elapsed = (uint32_t)(clock_now_ms() - t_anchor) + exchange_lead_ms;
            if (elapsed + 5u < target_ms) {
                clock_wait(5);
            }
        }

        radio_rx_stop();
        uint32_t wait_actual = (uint32_t)(clock_now_ms() - t_anchor);
        trial++;

        app.sensor.sl.session = false;
        app.sensor.sl.hello_sent = false;
        app.sensor.sl.fails = 0;
        app.sensor.sl.retry_at = 0;

        uint32_t t_poll = clock_now_ms();
        sensor_status(&app.sensor, t_poll);
        bool got_session = false;
        while ((uint32_t)(clock_now_ms() - t_poll) < 900u) {
            uint32_t w = sensor_app_step(&app);
            chip_watchdog_feed();
            if (app.sensor.sl.session) {
                got_session = true;
                t_anchor = clock_now_ms();
                break;
            }
            if (w > 5u) {
                w = 5u;
            }
            if (w > 0u) {
                clock_wait(w);
            }
        }
        app.sensor.n_queued = 0;
        app.sensor.radio_phase = SENSOR_RADIO_IDLE;
        app.sensor.sl.hello_sent = false;
        radio_rx_stop();

        uint32_t dur_ms = (uint32_t)(clock_now_ms() - t_poll);
        if (got_session) {
            oks++;
            snprintf(buf, sizeof buf,
                     "[LP-SUBSEC] trial=%lu phase=%lu ms wait=%lu ms dur=%lu ms ok=%lu hit=%lu\r\n",
                     (unsigned long)trial, (unsigned long)phase_ms, (unsigned long)wait_actual,
                     (unsigned long)dur_ms, (unsigned long)oks, (unsigned long)hits);
            uart_puts(buf);
        } else {
            hits++;
            snprintf(buf, sizeof buf,
                     "[LP-SUBSEC] *** POSSIBLE HIT #%lu *** trial=%lu phase=%lu ms wait=%lu ms dur=%lu ms\r\n",
                     (unsigned long)hits, (unsigned long)trial, (unsigned long)phase_ms,
                     (unsigned long)wait_actual, (unsigned long)dur_ms);
            uart_puts(buf);
            clock_wait(1800);
            t_anchor = clock_now_ms();
        }

        phase_ms += SWEEP_STEP_MS;
        if (phase_ms >= SWEEP_SPAN_MS) {
            phase_ms = 0;
        }
    }
}
