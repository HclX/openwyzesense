/* CC1310F128 dual-slot sections (cc1310f128_slot_{a,b}.ld): build-stable, page-firewalled OTA layout (issues #177, #183).
 *
 * Four-zone flash layout designed to minimize page-by-page binary diffs across releases without adding extra pages:
 *   - Zone 0 (Page 0, 0x000..0xFFF): .ows_header, .resetVecs, .ows_info, fixed-offset cross-zone jump veneers
 *     (.text.page0.veneers, 96 x 4 B = 384 B), startup/main, and Page-0 hot modules (radio.c, sensor_cmd.c).
 *   - Zone 1 (Pages 1..8, Cold + Warm + .data LMA): TI SDK, phy_settings, libgcc, libc_nano, stable HAL/crypto/protocol,
 *     .ARM.exidx, and .data initializers (pinned before Hot firewalls so Hot edits never drag Cold .data LMA).
 *   - Zone 2 (Pages 9..10 on production boards, Hot-Mid): slot_hash, sensor_pir, sensor_seclink, sensor_nv,
 *     sensor_ota (common + app), sensor_inputs, and sensor_cfg (ending with high-churn sensor_app_on_ows_cmd).
 *   - Zone 3 (Pages 11..12 on production boards, Hot-Core): stable small helpers of sensor_app.c + sensor.c first,
 *     followed by the high-churn state machines (sensor_app_init, sensor_app_step, sensor_on_message, sensor_rx,
 *     sensor_tick), .rodata*, and wildcard fallbacks so newly added functions always append at the zone tail.
 *
 * Production battery boards align Zone 2 and Zone 3 to 4 KB page boundaries (SLOT_ZONE_ALIGN = 4096) using existing
 * sub-page tail slack (staying at 13 pages total); LaunchPad sets SLOT_ZONE_ALIGN = 4 to preserve 56 KB slot headroom.
 */

SLOT_ZONE_ALIGN = DEFINED(SLOT_ZONE_ALIGN) ? SLOT_ZONE_ALIGN : 4096;

SECTIONS
{
    /* --- Zone 0 (Page 0): header, vectors, build_info, fixed cross-zone veneers, startup, radio.c, sensor_cmd.c --- */
    .ows_header ORIGIN(FLASH) : { KEEP(*(.ows_header)) } > FLASH
    .resetVecs ORIGIN(FLASH) + IMAGE_OFFSET : { KEEP(*(.resetVecs)) } > FLASH
    .ows_info : ALIGN(4) { KEEP(*(.ows_info)) } > FLASH
    .text.page0.veneers : ALIGN(4) { KEEP(*(.text.page0.veneers)) } > FLASH

    .text.page0 : ALIGN(4)
    {
        *startup_cc13xx_cc26xx_gcc.c.obj(.text* .rodata*)
        *main.c.obj(.text* .rodata*)

        /* Anchored function order for radio.c & sensor_cmd.c; new functions fall to the per-file wildcards below */
        *radio.c.obj(.text.rf_err_cb .text.fs_run_ok .text.rx_callback .text.rx_wait_ended .text.rx_stop_ended)
        *radio.c.obj(.text.radio_init .text.radio_reopen .text.radio_ensure_open)
        *radio.c.obj(.text.radio_rx_start .text.radio_rx_stop .text.radio_poll)
        *radio.c.obj(.text.radio_set_tx_power .text.radio_tx .text.radio_tx_min_mv)
        *sensor_cmd.c.obj(.text.sensor_request_ows_info .text.sensor_send_ows_info)
        *sensor_cmd.c.obj(.text.sensor_send_debug .text.sensor_send_ows_debug .text.sensor_send_ows_cmd_ack)
        *sensor_cmd.c.obj(.text.sensor_net_mig_commit .text.sensor_net_mig_rollback)
        *sensor_cmd.c.obj(.text.sensor_cmd_run_after_ack .text.sensor_handle_ows_cmd)

        *radio.c.obj(.text* .rodata*)
        *sensor_cmd.c.obj(.text* .rodata*)
        *sensor_ota.c.obj(.text.sensor_app_ota_open_window .text.sensor_app_ota_close_window .text.sensor_app_get_ows_info .text.sensor_app_ota_check)

        KEEP(*(.init))
        KEEP(*(.fini))
        . = ALIGN(4);
        __init_array_start = .;
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    } > FLASH

    /* --- Zone 1 (Pages 1..8): Cold (TI SDK + phy + compiler/libc runtime) + Warm + .ARM.exidx + .data Flash LMA --- */
    .text.cold : ALIGN(4096)
    {
        *libti_sdk.a:*(.text* .rodata*)
        /* Pin TI SDK hardware config structs here so Warm board.c code edits never shift Cold SDK literal pools */
        *board.c.obj(.rodata.RFCC26XX_hwAttrs .rodata.PowerCC26XX_config .rodata.PINCC26XX_hwAttrs)
        *phy_settings.c.obj(.text* .rodata*)
        *libgcc.a:*(.text* .rodata*)
        *libc_nano.a:*(.text* .rodata*)
        *libc.a:*(.text* .rodata*)
        *libnosys.a:*(.text* .rodata*)
    } > FLASH

    .text.warm : ALIGN(4)
    {
        *aes_cc13x0.c.obj(.text* .rodata*)
        *boot_hal.c.obj(EXCLUDE_FILE(*) .none)
        *boot_hal.c.obj(.text.flash_op .text.program_word .text.boot_running_slot .text.in_other_slot)
        *boot_hal.c.obj(.text.program .text.erase_page .text.boot_running_take_attempt .text.boot_running_confirmed)
        *boot_hal.c.obj(.text.boot_running_confirm .text.boot_running_version .text.boot_update_write)
        *boot_hal.c.obj(.text.boot_update_flash .text.boot_update_ok .text.boot_can_rollback .text.boot_rollback)
        *boot_hal.c.obj(.rodata*)
        *chip.c.obj(.text* .rodata*)
        *clock.c.obj(.text* .rodata*)
        *input.c.obj(.text* .rodata*)
        *nv_flash.c.obj(.text* .rodata*)
        *uart.c.obj(.text* .rodata*)
        *boot_slot.c.obj(.text* .rodata*)
        *mac154.c.obj(.text* .rodata*)
        *nvstore.c.obj(.text* .rodata*)
        *libows_common.a:seclink.c.obj(.text* .rodata*)
        *wyze_app.c.obj(.text* .rodata*)

        /* Place board.c at the tail of Warm (Page 8), stable 1-line getters first and mutable init/sleep last */
        *board.c.obj(.text.boot_board .text.board_battery .text.board_expects_mac .text.board_tx_power)
        *board.c.obj(.text.board_allows_tx_power_14dbm .text.board_usb_hid .text.board_led .text.board_mac)
        *board.c.obj(.text.board_console_awake .text.board_keep_awake .text.board_pin_levels)
        *board.c.obj(.rodata*)
        *board.c.obj(.text.board_init .text.board_console_touch .text.board_console_sleep)
        *board.c.obj(.text.ms_to_ticks .text.debug_window_over .text.undo_cpu_only_reset)
        *slot_hash.c.obj(.text* .rodata*)
        *boot_hal.c.obj(.text*)
        *shtc3.c.obj(.text* .rodata*)
        *climate.c.obj(.text.climate_present)
        *sensor_ota.c.obj(.text.ota_reloc_words .text.ota_patch_put)
    } > FLASH

    .ARM.exidx : ALIGN(4) { *(.ARM.exidx* .gnu.linkonce.armexidx.*) } > FLASH

    /* RAM interrupt vector tables (VTOR needs 256-byte alignment): driverlib's IntRegister() uses
       vtable_ram, the NoRTOS startup fills .ramVecs */
    vtable_ram (NOLOAD) : ALIGN(256) { KEEP(*(vtable_ram)) } > SRAM
    .ramVecs (NOLOAD) : ALIGN(256) { KEEP(*(.ramVecs)) } > SRAM

    /* Pin .data Flash LMA at the tail of Zone 1 (ahead of the Hot firewalls) so Hot code edits never shift
       612+ B of invariant TI SDK / PHY .data initializers, without modifying startup_cc13xx_cc26xx_gcc.c.
       Anchor existing .data symbols first so newly added initialized globals append at __data_end__. */
    .data : ALIGN(4)
    {
        __data_start__ = .;
        *libti_sdk.a:*(.data*)
        *phy_settings.c.obj(.data*)
        *libgcc.a:*(.data*)
        *libc_nano.a:*(.data*)
        *libc.a:*(.data*)
        *chip.c.obj(.data.flash_min_raw .data.flash_raw)
        *input.c.obj(.data.probe_enabled .data.event_irq_on .data.event_power_on)
        *input.c.obj(.data.enable_dio .data.alt_dio .data.dios)
        *uart.c.obj(.data.uart_tx_dio .data.uart_rx_dio)
        *shtc3.c.obj(.data.pwr_pin .data.scl_pin .data.sda_pin)
        *radio.c.obj(.data.tx_min_raw)
        *(.data*)
        . = ALIGN(4);
        __data_end__ = .;
    } > SRAM AT > FLASH
    __data_load__ = LOADADDR(.data);

    /* --- Zone 2 (Pages 9..10 on production sensors): Hot-Mid behind 4 KB firewall --- */
    .text.hot_mid (ALIGN(LOADADDR(.data) + SIZEOF(.data), SLOT_ZONE_ALIGN)) :
    {
        /* Cooler protocol/NV helpers first, high-churn inputs/config/OTA at the bottom of Zone 2 */
        *climate.c.obj(.text* .rodata*)
        *board.c.obj(.text.board_battery_adc_mv .text.adc_enable_common .text.adc_disable_common .text.adc_read_sample_mv .text.board_battery_adc_tx)
        *sensor_seclink.c.obj(.text.sensor_is_secured .text.sensor_sl_hello .text.sensor_sl_failed .text.sensor_sl_message)
        *sensor_nv.c.obj(.text.sensor_app_save .text.sensor_app_dbm_to_tx_power .text.sensor_app_apply_tx_power)
        *sensor_nv.c.obj(.text.sensor_app_eff_low_bat_warn_mv .text.sensor_app_eff_low_bat_clear_mv)
        *sensor_nv.c.obj(.text.sensor_app_eff_ota_min_mv .text.sensor_app_eff_bat_debug_ms)
        *sensor_nv.c.obj(.text.sensor_app_save_cfg_ext .text.sensor_app_save_cfg .text.sensor_app_set_type)
        *sensor_nv.c.obj(.text.sensor_app_restore_cfg .text.sensor_app_restore)
        *libows_common.a:sensor_ota.c.obj(.text.sensor_ota_request .text.sensor_ota_send_done .text.sensor_ota_finish)
        *libows_common.a:sensor_ota.c.obj(.text.sensor_ota_ended .text.sensor_ota_no_block)
        *libows_common.a:sensor_ota.c.obj(.text.sensor_ota_offered .text.sensor_ota_block)
        *sensor_ota.c.obj(.text.sensor_app_ota_offer .text.sensor_app_ota_write)
        *sensor_inputs.c.obj(.text.sensor_app_sync_leak_fields .text.sensor_app_sync_probe_input)
        *sensor_inputs.c.obj(.text.sensor_app_apply_event_cfg .text.sensor_app_update_event_power)
        *sensor_inputs.c.obj(.text.sensor_app_pulse_can_sleep .text.sensor_app_pulse_prepare .text.sensor_app_pulse_finish)
        *sensor_inputs.c.obj(.text.sensor_app_blank_event_input .text.sensor_app_unblank_if_due)
        *sensor_inputs.c.obj(.text.sensor_app_check_long_press .text.sensor_app_climate_want_sample)
        *sensor_inputs.c.obj(.text.sensor_app_climate_step .text.report_leak_state .text.sensor_app_poll_inputs)
        *sensor_seclink.c.obj(.rodata*)
        *sensor_nv.c.obj(.rodata*)
        *libows_common.a:sensor_ota.c.obj(.rodata*)
        *sensor_ota.c.obj(.rodata*)
        *sensor_inputs.c.obj(.rodata*)
        *sensor_cfg.c.obj(.rodata* .text.cfg_pack_param .text.sensor_app_on_ows_cmd_after_ack)

        *sensor_pir.c.obj(.text.sensor_pir_tick .text.sensor_pir_next_event .text.sensor_pir .text* .rodata*)

        /* Wildcards for helper/new functions in cooler Zone 2 files, followed by high-churn sensor_cfg tail */
        *sensor_seclink.c.obj(.text*)
        *sensor_nv.c.obj(.text*)
        *libows_common.a:sensor_ota.c.obj(.text*)
        *sensor_ota.c.obj(.text.ota_try_reloc_page .text.ota_write_delta .text.ota_next_work)
        *sensor_inputs.c.obj(.text*)
        *sensor_cfg.c.obj(.text.sensor_app_on_ows_cmd)
        *sensor_cfg.c.obj(.text*)
    } > FLASH

    /* --- Zone 3 (Pages 11..12 on production sensors): Hot-Core (sensor_app.c + sensor.c) behind 4 KB firewall --- */
    .text : ALIGN(SLOT_ZONE_ALIGN)
    {
        /* Optional board glue (e.g. sensor_console.c on LaunchPad; 0 B on production sensors) */
        *sensor_profile.c.obj(.text* .rodata*)
        *(EXCLUDE_FILE(*sensor_app.c.obj *sensor.c.obj) .text*)
        *(EXCLUDE_FILE(*sensor_app.c.obj *sensor.c.obj) .rodata*)

        /* Stable small helpers & .rodata of sensor_app.c and sensor.c anchored first (survives moving functions across files) */
        *sensor_app.c.obj(.text.time_min_wait .text.radio_send .text.read_batmon)
        *sensor.c.obj(.text.time_min_wait .text.aux_ready .text.send_ack .text.dispatch_aux .text.send)
        *sensor.c.obj(.text.data_request* .text.beacon_request*)
        *(.text.sensor_leave .text.sensor_climate .text.sensor_climate_sample)
        *(.text.sensor_app_battery_mv .text.sensor_app_ota_bat_low .text.sensor_app_send_bat_debug .text.sensor_app_led_blink)
        *sensor_app.c.obj(.text.on_joined)
        *(.text.sensor_app_join)
        *(.text.sensor_heartbeat_ms .text.sensor_init .text.sensor_restore)
        *(.text.sensor_schedule .text.sensor_next_step .text.sensor_send_message .text.sensor_send_report_msg)
        *(.text.sensor_queue_report)
        *sensor.c.obj(.text.join_done)
        *(.text.sensor_join .text.sensor_event .text.sensor_leak .text.sensor_set_heartbeat_ms)
        *(.text.sensor_status .text.sensor_check_in .text.sensor_poll)
        *(.text.sensor_listening .text.sensor_abort_rx .text.sensor_next_event)
        *sensor_app.c.obj(.rodata*)
        *sensor.c.obj(.rodata*)

        /* Highest-churn large state-machine functions placed last, followed by new-function fallback */
        *(.text.sensor_app_init .text.sensor_app_step)
        *(.text.sensor_on_message .text.sensor_rx .text.sensor_tick)
        *sensor_app.c.obj(.text*)
        *sensor.c.obj(.text*)
    } > FLASH

    /* Anchor all existing .bss symbols first so any new static/global .bss variable in ANY file appends at
       __bss_end__ without shifting existing SRAM addresses (and literal pools) across zones. */
    .bss (NOLOAD) : ALIGN(4)
    {
        __bss_start__ = .;
        *libti_sdk.a:*(.bss* COMMON)
        *phy_settings.c.obj(.bss* COMMON)
        *libgcc.a:*(.bss* COMMON)
        *libc_nano.a:*(.bss* COMMON)
        *libc.a:*(.bss* COMMON)
        *chip.c.obj(.bss.on.* .bss.flash_meascfg)
        *clock.c.obj(.bss.now_ms .bss.ticks_left .bss.last_ticks .bss.ticks_per_ms .bss.wake .bss.wake_obj)
        *input.c.obj(.bss.pulls .bss.base_pulls .bss.lows .bss.base_lows .bss.pin_handle .bss.pin_state)
        *uart.c.obj(.bss.tx_stalled .bss.uart_on .bss.uart_hwi .bss.rx_tail .bss.rx_head .bss.rx_ring)
        *climate.c.obj(.bss.measuring)
        *board.c.obj(.bss.permanently_awake .bss.console_awake .bss.debug_window_ready .bss.debug_window)
        *main.c.obj(.bss.app .bss.app.*)
        *radio.c.obj(.bss.overruns .bss.fifo_tail .bss.fifo_head .bss.fifo .bss.rx_stats .bss.rx_current)
        *radio.c.obj(.bss.rx_queue .bss.rx_buf .bss.reopen_fail_at .bss.reopen_failed .bss.quiet_checks)
        *radio.c.obj(.bss.last_rx_total .bss.tx_stuck .bss.rf_error .bss.rx_aborted .bss.rx_ended)
        *radio.c.obj(.bss.rx_wanted .bss.rx_on .bss.rx_cmd .bss.rf .bss.rf_object)
        *sensor.c.obj(.bss.last_start.* .bss.tx_buf.*)
        *(.bss* COMMON)
        . = ALIGN(4);
        __bss_end__ = .;
    } > SRAM

    .heap (NOLOAD) : ALIGN(8)
    {
        end = .;
        _end = .;
        . = ORIGIN(SRAM) + LENGTH(SRAM) - STACK_SIZE;
    } > SRAM

    .stack (NOLOAD) : ALIGN(8)
    {
        _stack = .;
        . += STACK_SIZE;
        _stack_end = .;
    } > SRAM

    .ccfg : { KEEP(*(.ccfg)) } > FLASH_CCFG
}
