/* Fixed-address Thumb-2 jump veneer table in Page 0 (.text.page0.veneers, issue #183).
 *
 * Dual-slot OTA skips every 4 KB flash page whose hash matches the target image. Even with zone alignment
 * firewalls (0x9000 and 0xB000), a direct BL / B.W or function-pointer reference across zones embeds the
 * callee's exact address, so a 4-byte shift inside a callee zone would dirty instructions in otherwise-unchanged
 * caller zones.
 *
 * Redirecting cross-zone calls (via -Wl,--wrap=<sym>) through 4-byte B.W veneers pinned at fixed Page-0 offsets
 * right after .ows_info isolates Zone 0 (Page 0), Zone 1 (Cold/Warm), Zone 2 (Hot-Mid), and Zone 3 (Hot-Core):
 *   - Page 0 always transfers on every OTA (.ows_header + .ows_info), so veneer target updates cost zero extra pages.
 *   - B.W leaves LR and all registers untouched, so both normal BL calls, -Os B.W tail-calls, and STT_FUNC
 *     callback pointers (&sym -> &__wrap_sym | 1) work transparently.
 *   - Append new veneers ONLY into trailing VENEER_UNUSED slots; never reorder or delete existing slots.
 */

    .syntax unified
    .cpu cortex-m3
    .thumb

    .section .text.page0.veneers, "ax", %progbits
    .p2align 2
    .global __ows_veneers_start
__ows_veneers_start:

.macro VENEER sym
    .global __wrap_\sym
    .type __wrap_\sym, %function
    .thumb_func
__wrap_\sym:
    b.w __real_\sym
.endm

.macro VENEER_UNUSED
    .word 0xFFFFFFFF
.endm

    /* --- Slots 0..15: Zone 0 (Page 0: radio.c + sensor_cmd.c) entry points --- */
    VENEER radio_init
    VENEER radio_rx_start
    VENEER radio_rx_stop
    VENEER radio_poll
    VENEER radio_set_tx_power
    VENEER radio_tx
    VENEER radio_tx_min_mv
    VENEER sensor_request_ows_info
    VENEER sensor_send_ows_info
    VENEER sensor_send_debug
    VENEER sensor_send_ows_debug
    VENEER sensor_send_ows_cmd_ack
    VENEER sensor_net_mig_commit
    VENEER sensor_net_mig_rollback
    VENEER sensor_cmd_run_after_ack
    VENEER sensor_handle_ows_cmd

    /* --- Slots 16..33: Zone 3 (Hot-Core: sensor_app.c + sensor.c) entry points called from Zone 2 --- */
    VENEER sensor_app_battery_mv
    VENEER sensor_app_join
    VENEER sensor_app_led_blink
    VENEER sensor_check_in
#if defined(OWS_SENSOR_TYPE) && (OWS_SENSOR_TYPE == 0x07 || OWS_SENSOR_TYPE == 0x0E)
    VENEER sensor_climate_sample
#else
    VENEER_UNUSED
#endif
    VENEER sensor_event
    VENEER sensor_heartbeat_ms
    VENEER sensor_leak
    VENEER sensor_listening
    VENEER sensor_next_step
    VENEER sensor_on_message
    VENEER sensor_queue_report
    VENEER sensor_restore
    VENEER sensor_schedule
    VENEER sensor_send_message
    VENEER sensor_send_report_msg
    VENEER sensor_set_heartbeat_ms
    VENEER sensor_status

    /* --- Slots 34..75: Zone 2 (Hot-Mid) entry points called or pointer-referenced from Zone 3 --- */
    VENEER sensor_app_apply_event_cfg
    VENEER sensor_app_apply_tx_power
    VENEER sensor_app_blank_event_input
    VENEER sensor_app_check_long_press
    VENEER sensor_app_climate_step
    VENEER sensor_app_climate_want_sample
    VENEER sensor_app_dbm_to_tx_power
    VENEER sensor_app_eff_bat_debug_ms
    VENEER sensor_app_eff_low_bat_clear_mv
    VENEER sensor_app_eff_low_bat_warn_mv
    VENEER sensor_app_eff_ota_min_mv
    VENEER sensor_app_get_ows_info
    VENEER sensor_app_on_ows_cmd
    VENEER sensor_app_on_ows_cmd_after_ack
    VENEER sensor_app_ota_check
    VENEER sensor_app_ota_close_window
    VENEER sensor_app_ota_end
    VENEER sensor_app_ota_offer
    VENEER sensor_app_ota_open_window
    VENEER sensor_app_ota_write
    VENEER sensor_app_poll_inputs
    VENEER sensor_app_pulse_can_sleep
    VENEER sensor_app_pulse_finish
    VENEER sensor_app_pulse_prepare
    VENEER sensor_app_restore
    VENEER sensor_app_restore_cfg
    VENEER sensor_app_save
    VENEER sensor_app_save_cfg
    VENEER sensor_app_set_type
    VENEER sensor_app_sync_leak_fields
    VENEER sensor_app_sync_probe_input
    VENEER sensor_app_unblank_if_due
    VENEER sensor_app_update_event_power
    VENEER sensor_is_secured
    VENEER sensor_ota_block
    VENEER sensor_ota_ended
    VENEER sensor_ota_finish
    VENEER sensor_ota_no_block
    VENEER sensor_ota_offered
    VENEER sensor_ota_request
    VENEER sensor_ota_send_done
    VENEER sensor_pir
    VENEER sensor_pir_next_event
    VENEER sensor_pir_tick
    VENEER sensor_sl_failed
    VENEER sensor_sl_hello
    VENEER sensor_sl_message
#if defined(OWS_SENSOR_TYPE) && OWS_SENSOR_TYPE == 0x07
    VENEER climate_init
    VENEER climate_present
#else
    VENEER_UNUSED
    VENEER_UNUSED
#endif

    /* --- Slot 83: Zone 2 (Hot-Mid) entry point added in PR #186 --- */
    VENEER sensor_sl_expedite_event
    VENEER board_battery_adc_mv

    /* --- Slot 85: Zone 3 (Hot-Core) entry point called from Zone 2 (#205) --- */
    VENEER sensor_app_ota_bat_low

    /* --- Slots 86..87: Zone 3 sensor_profile table helpers (#197) --- */
    VENEER sensor_profile_find
    VENEER sensor_profile

    /* --- Slots 88..95 (8 reserved slots = 32 B, total 96 slots = 384 B): append future cross-zone veneers here --- */
    .rept 8
    VENEER_UNUSED
    .endr

    .global __ows_veneers_end
__ows_veneers_end:
