/* CC1310F128 dual-slot sections (cc1310f128_slot_{a,b}.ld): OTA-diff-friendly layout (issue #177).
 *
 * Resumable OTA skips every 4 KB flash page whose hash matches the target slot. To maximize skipped pages:
 *   - Page 0 (0x000..0xFFF): always changes per version (.ows_header + .ows_info), so we pack startup and ~2.8 KB of
 *     hot code (radio.c, sensor_cmd.c) into its remaining ~3.5 KB before aligning to Page 1 (0x1000).
 *   - Pages 1..N (Cold -> Warm): TI SDK, phy_settings, libgcc, and stable HAL/crypto/protocol primitives.
 *   - Pages N+1..end (Hot): frequently changing sensor app logic, with sensor.c (largest/hottest) placed last.
 *   - .rodata* is co-located inside each zone, and .data / .bss mirror Cold -> Warm -> Hot order in SRAM so adding a
 *     hot static variable never shifts Cold/Warm global addresses (preventing literal-pool cascades in Cold .text).
 */

SECTIONS
{
    /* --- Page 0: header, vector table, build_info, startup, and hot code riding in Page 0's free ~3.5 KB --- */
    .ows_header ORIGIN(FLASH) : { KEEP(*(.ows_header)) } > FLASH
    .resetVecs ORIGIN(FLASH) + IMAGE_OFFSET : { KEEP(*(.resetVecs)) } > FLASH
    .ows_info : ALIGN(4) { KEEP(*(.ows_info)) } > FLASH

    .text.page0 : ALIGN(4)
    {
        *startup_cc13xx_cc26xx_gcc.c.obj(.text* .rodata*)
        *main.c.obj(.text* .rodata*)
        *radio.c.obj(.text* .rodata*)
        *sensor_cmd.c.obj(.text* .rodata*)
        KEEP(*(.init))
        KEEP(*(.fini))
        . = ALIGN(4);
        __init_array_start = .;
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    } > FLASH

    /* --- Pages 1..N: Cold (TI SDK + phy_settings + libgcc) then Warm (stable HAL/crypto/protocol) --- */
    .text.cold : ALIGN(4096)
    {
        *libti_sdk.a:*(.text* .rodata*)
        *phy_settings.c.obj(.text* .rodata*)
        *libgcc.a:*(.text* .rodata*)
    } > FLASH

    .text.warm : ALIGN(4)
    {
        *aes_cc13x0.c.obj(.text* .rodata*)
        *boot_hal.c.obj(.text* .rodata*)
        *chip.c.obj(.text* .rodata*)
        *clock.c.obj(.text* .rodata*)
        *input.c.obj(.text* .rodata*)
        *nv_flash.c.obj(.text* .rodata*)
        *uart.c.obj(.text* .rodata*)
        *climate.c.obj(.text* .rodata*)
        *board.c.obj(.text* .rodata*)
        *boot_slot.c.obj(.text* .rodata*)
        *mac154.c.obj(.text* .rodata*)
        *nvstore.c.obj(.text* .rodata*)
        *seclink.c.obj(.text* .rodata*)
        *slot_hash.c.obj(.text* .rodata*)
        *wyze_app.c.obj(.text* .rodata*)
        *sensor_pir.c.obj(.text* .rodata*)
    } > FLASH

    /* --- Hot overflow: app glue and libc_nano, with sensor.c placed last --- */
    .text : ALIGN(4)
    {
        *(EXCLUDE_FILE(*sensor.c.obj) .text*)
        *(EXCLUDE_FILE(*sensor.c.obj) .rodata*)
        *sensor.c.obj(.text* .rodata*)
    } > FLASH

    .ARM.exidx : { *(.ARM.exidx* .gnu.linkonce.armexidx.*) } > FLASH

    /* RAM interrupt vector tables (VTOR needs 256-byte alignment): driverlib's IntRegister() uses
       vtable_ram, the NoRTOS startup fills .ramVecs */
    vtable_ram (NOLOAD) : ALIGN(256) { KEEP(*(vtable_ram)) } > SRAM
    .ramVecs (NOLOAD) : ALIGN(256) { KEEP(*(.ramVecs)) } > SRAM

    /* Mirror Cold -> Warm -> Hot order in SRAM (.data and .bss) so hot variable additions never shift Cold globals */
    .data : ALIGN(4)
    {
        __data_start__ = .;
        *libti_sdk.a:*(.data*)
        *phy_settings.c.obj(.data*)
        *libgcc.a:*(.data*)
        *aes_cc13x0.c.obj(.data*)
        *boot_hal.c.obj(.data*)
        *chip.c.obj(.data*)
        *clock.c.obj(.data*)
        *input.c.obj(.data*)
        *nv_flash.c.obj(.data*)
        *uart.c.obj(.data*)
        *climate.c.obj(.data*)
        *board.c.obj(.data*)
        *boot_slot.c.obj(.data*)
        *mac154.c.obj(.data*)
        *nvstore.c.obj(.data*)
        *seclink.c.obj(.data*)
        *slot_hash.c.obj(.data*)
        *wyze_app.c.obj(.data*)
        *sensor_pir.c.obj(.data*)
        *(EXCLUDE_FILE(*sensor.c.obj *radio.c.obj *sensor_cmd.c.obj) .data*)
        *radio.c.obj(.data*)
        *sensor_cmd.c.obj(.data*)
        *sensor.c.obj(.data*)
        . = ALIGN(4);
        __data_end__ = .;
    } > SRAM AT > FLASH
    __data_load__ = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(4)
    {
        __bss_start__ = .;
        *libti_sdk.a:*(.bss* COMMON)
        *phy_settings.c.obj(.bss* COMMON)
        *libgcc.a:*(.bss* COMMON)
        *aes_cc13x0.c.obj(.bss* COMMON)
        *boot_hal.c.obj(.bss* COMMON)
        *chip.c.obj(.bss* COMMON)
        *clock.c.obj(.bss* COMMON)
        *input.c.obj(.bss* COMMON)
        *nv_flash.c.obj(.bss* COMMON)
        *uart.c.obj(.bss* COMMON)
        *climate.c.obj(.bss* COMMON)
        *board.c.obj(.bss* COMMON)
        *boot_slot.c.obj(.bss* COMMON)
        *mac154.c.obj(.bss* COMMON)
        *nvstore.c.obj(.bss* COMMON)
        *seclink.c.obj(.bss* COMMON)
        *slot_hash.c.obj(.bss* COMMON)
        *wyze_app.c.obj(.bss* COMMON)
        *sensor_pir.c.obj(.bss* COMMON)
        *(EXCLUDE_FILE(*sensor.c.obj *radio.c.obj *sensor_cmd.c.obj) .bss* COMMON)
        *radio.c.obj(.bss* COMMON)
        *sensor_cmd.c.obj(.bss* COMMON)
        *sensor.c.obj(.bss* COMMON)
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
