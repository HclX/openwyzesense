// Interactive UART text console & diagnostics for development, DIY repurposing, and host/HIL tests.
// Compiled out cleanly when OWS_SENSOR_CONSOLE == 0 (production battery sensor builds).
#include "sensor_app_internal.h"

#if OWS_SENSOR_CONSOLE

#include <stdlib.h>
#include <string.h>

#include "boot.h"
#include "chip.h"
#include "climate.h"
#include "input.h"
#include "ota.h"
#include "timeutil.h"
#include "uart.h"

#define DIO_BIT(d) ((d) >= 0 && (d) < 32 ? (1u << ((d) & 31)) : 0u)
#define WATCH_DIOS                                                                                                  \
    (0x7FFFu &                                                                                                      \
     ~(DIO_BIT(BOARD_UART_RX) | DIO_BIT(BOARD_UART_TX) | DIO_BIT(BOARD_LED_OK_DIO) | DIO_BIT(BOARD_LED_ERROR_DIO) | \
       DIO_BIT(BOARD_INPUT_EVENT_ENABLE_DIO) | DIO_BIT(BOARD_CLIMATE_PWR_DIO)))

static int fmt_u32(char *out, uint32_t v)
{
    char tmp[10];
    int k = 0;
    do {
        tmp[k++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);
    for (int i = 0; i < k; i++) {
        out[i] = tmp[k - 1 - i];
    }
    return k;
}

static int fmt_i32(char *out, int32_t v)
{
    if (v < 0) {
        out[0] = '-';
        return 1 + fmt_u32(out + 1, 0u - (uint32_t)v);
    }
    return fmt_u32(out, (uint32_t)v);
}

static void put_u32(uint32_t v)
{
    char b[12];
    int n = fmt_u32(b, v);
    uart_write((const uint8_t *)b, (size_t)n);
}

static void put_i32(int32_t v)
{
    char b[12];
    int n = fmt_i32(b, v);
    uart_write((const uint8_t *)b, (size_t)n);
}

static void put_hex(uint32_t v, int min_digits)
{
    static const char H[] = "0123456789ABCDEF";
    char b[8];
    int n = 8;
    while (n > min_digits && ((v >> (4 * (n - 1))) & 0xFu) == 0u) {
        n--;
    }
    for (int i = 0; i < n; i++) {
        b[i] = H[(v >> (4 * (n - 1 - i))) & 0xFu];
    }
    uart_write((const uint8_t *)b, (size_t)n);
}

void sensor_console_puts(const char *s)
{
    uart_puts(s);
}

void sensor_console_flush(void)
{
    uart_flush();
}

void sensor_console_boot_banner(const uint8_t mac[8])
{
    uart_puts("\r\nOpenWyzeSense sensor " OWS_VERSION " on " BOARD_NAME ", MAC ");
    uart_write(mac, 8);
    uart_puts(OWS_PASSIVE ? ", RX only" : ", TX path built in");
    int slot = boot_running_slot();
    if (slot >= 0) {
        char sc = "AB"[slot];
        uart_puts(", slot ");
        uart_write((const uint8_t *)&sc, 1);
        uart_puts(" v");
        put_u32(boot_running_version());
    }
    uart_puts("\r\n");
}

void sensor_console_joined(const sensor_t *s, bool ok)
{
    if (!ok) {
        uart_puts("join failed\r\n");
        return;
    }
    uart_puts("joined ");
    put_hex(s->pan, 4);
    uart_puts(" ");
    put_hex(s->coord, 4);
    uart_puts(" ");
    put_hex(s->short_addr, 4);
    if (s->gw_ours) {
        uart_puts(", gateway ours");
    }
    uart_puts("\r\n");
}

void sensor_console_ota_offer(const sensor_ota_offer_t *o, const char *why)
{
    char sc = "AB"[o->slot & 1u];
    uart_puts("ota offer ");
    put_u32(o->version);
    uart_puts(", slot ");
    uart_write((const uint8_t *)&sc, 1);
    uart_puts(", ");
    put_u32(o->size[o->slot & 1u]);
    uart_puts(" bytes: ");
    if (!why && o->start_offset) {
        uint32_t disp = ota_is_delta_offset(o->start_offset)
                            ? OTA_PAGE_BYTES
                            : (o->start_offset >= OTA_RELOC_BASE
                                   ? ((o->start_offset - OTA_RELOC_BASE) / OTA_RELOC_BMAP_LEN) * OTA_PAGE_BYTES
                                   : o->start_offset);
        uart_puts("resume at ");
        put_u32(disp);
    } else {
        uart_puts(why ? why : "taken");
    }
    uart_puts("\r\n");
}

void sensor_console_ota_end(uint8_t status)
{
    const char *msg = "failed: flash";
    switch (status) {
        case OTA_DONE_OK:
            msg = "done, restarting";
            break;
        case OTA_DONE_BAD_CRC:
            msg = "failed: bad CRC";
            break;
        case OTA_DONE_REFUSED:
            msg = "refused";
            break;
        case OTA_DONE_GAVE_UP:
            msg = "failed: no blocks";
            break;
        case OTA_DEFERRED_BATTERY:
            msg = "deferred: battery low";
            break;
        default:
            break;
    }
    uart_puts("ota ");
    uart_puts(msg);
    uart_puts("\r\n");
}

void sensor_console_input(int input, bool level)
{
    static const char *const names[INPUT_COUNT] = {"event", "button", "probe", "probe_present"};
    uart_puts("input ");
    uart_puts(names[input]);
    uart_puts(level ? " 1\r\n" : " 0\r\n");
}

void sensor_console_climate(bool ok, int16_t cc, uint8_t hum)
{
    if (!ok) {
        uart_puts("climate error\r\n");
        return;
    }
    int16_t frac = cc < 0 ? (int16_t)(-(cc % 100)) : (int16_t)(cc % 100);
    uart_puts("climate ");
    if (cc < 0 && cc > -100) {
        uart_puts("-");
    }
    put_i32(cc / 100);
    uart_puts(frac < 10 ? ".0" : ".");
    put_u32((uint32_t)frac);
    uart_puts(" C ");
    put_u32(hum);
    uart_puts("%\r\n");
}

void sensor_console_frame(const radio_frame_t *f)
{
    static const char hex[] = "0123456789abcdef";
    char line[16 + 2 * RADIO_MAX_FRAME + 2];
    line[0] = 'R';
    line[1] = 'X';
    line[2] = ' ';
    int n = 3 + fmt_i32(line + 3, f->rssi);
    line[n++] = ' ';
    for (int i = 0; i < f->len; i++) {
        line[n++] = hex[f->frame[i] >> 4];
        line[n++] = hex[f->frame[i] & 15];
    }
    line[n++] = '\r';
    line[n++] = '\n';
    uart_write((const uint8_t *)line, (size_t)n);
}

static uint8_t tx_power_to_dbm(uint16_t p)
{
    if (p == RADIO_TX_POWER_10DBM) {
        return 10;
    }
    if (p == RADIO_TX_POWER_12DBM) {
        return 12;
    }
    return 14;
}

static bool parse_type_arg(const char *arg, uint8_t *out)
{
    if (!strcmp(arg, "default")) {
        *out = 0;
        return true;
    }
    if (!strcmp(arg, "contact")) {
        *out = SENSOR_CONTACT_V1;
        return true;
    }
    if (!strcmp(arg, "contact2")) {
        *out = SENSOR_CONTACT_V2;
        return true;
    }
    if (!strcmp(arg, "motion")) {
        *out = SENSOR_MOTION_V1;
        return true;
    }
    if (!strcmp(arg, "motion2")) {
        *out = SENSOR_MOTION_V2;
        return true;
    }
    if (!strcmp(arg, "leak")) {
        *out = SENSOR_LEAK_V2;
        return true;
    }
    if (!strcmp(arg, "climate")) {
        *out = SENSOR_CLIMATE_V2;
        return true;
    }
    char *end = NULL;
    unsigned long v = strtoul(arg, &end, 16);
    if (end == arg || *end != 0 || v < 1 || v > 0xFF) {
        return false;
    }
    *out = (uint8_t)v;
    return true;
}

static const char *pull_name(int pull)
{
    if (pull == BOARD_PULL_UP) {
        return "up";
    }
    if (pull == BOARD_PULL_NONE) {
        return "none";
    }
    if (pull == BOARD_PULL_DOWN) {
        return "down";
    }
    return "default";
}

static void print_cfg(const sensor_app_t *a)
{
    uint16_t db = a->event_debounce_ms ? a->event_debounce_ms : BOARD_INPUT_EVENT_DEBOUNCE_MS;
    uart_puts("cfg type ");
    if (a->cfg_type) {
        put_hex(a->cfg_type, 2);
    } else {
        uart_puts("default(");
        put_hex(a->sensor.cfg.type, 2);
        uart_puts(")");
    }
    uart_puts(a->event_invert ? " invert 1 pull " : " invert 0 pull ");
    uart_puts(pull_name(a->event_pull));
    uart_puts(" debounce ");
    put_u32(db);
    if (a->tx_power_dbm) {
        uart_puts(" txpower ");
        put_u32(a->tx_power_dbm);
    }
    if (a->event_pulse_ms) {
        uart_puts(" pulse ");
        put_u32(a->event_pulse_ms);
    }
    uart_puts("\r\n");
}

static bool set_profile(sensor_app_t *a, const char *name)
{
    uint8_t t = 0;
    bool inv = false;
    int pull = INPUT_PULL_DEFAULT;
    uint16_t db = 0;
    bool reset_power = false;
    if (!strcmp(name, "default") || !strcmp(name, "reset")) {
        reset_power = true;
    } else if (!strcmp(name, "contact")) {
        t = SENSOR_CONTACT_V1;
        inv = false;
        pull = BOARD_PULL_UP;
        db = DEBOUNCE_MS;
    } else if (!strcmp(name, "contact-no")) {
        t = SENSOR_CONTACT_V1;
        inv = true;
        pull = BOARD_PULL_UP;
        db = DEBOUNCE_MS;
    } else if (!strcmp(name, "leak")) {
        t = SENSOR_LEAK_V2;
        inv = true;
        pull = BOARD_PULL_UP;
        db = 100;
    } else if (!strcmp(name, "motion")) {
        t = SENSOR_MOTION_V1;
        inv = false;
        pull = BOARD_PULL_NONE;
        db = 50;
    } else {
        return false;
    }
    uint8_t eff = t ? t : OWS_SENSOR_TYPE;
    if (a->sensor.state != SENSOR_IDLE && eff != a->sensor.cfg.type) {
        return false;
    }
    a->cfg_type = t;
    a->event_invert = inv;
    a->event_pull = pull;
    a->event_debounce_ms = db;
    if (reset_power) {
        a->tx_power_dbm = 0;
        a->event_pulse_ms = 0;
        a->event_pulse_active = false;
        a->event_pulse_settled = false;
        sensor_app_apply_tx_power(a);
    }
    sensor_app_set_type(&a->sensor, eff);
    sensor_app_apply_event_cfg(a);
    sensor_app_save_cfg(a);
    return true;
}

static void print_info(const sensor_app_t *a)
{
    const sensor_t *s = &a->sensor;
    size_t mac_len = 0;
    while (mac_len < 8 && s->cfg.mac[mac_len]) {
        mac_len++;
    }
    uart_puts("info ");
    uart_write(s->cfg.mac, mac_len);
    uart_puts(" type ");
    put_hex(s->cfg.type, 2);
    uart_puts(" state ");
    put_i32((int32_t)s->state);
    uart_puts(" pan ");
    put_hex(s->pan, 4);
    uart_puts(" coord ");
    put_hex(s->coord, 4);
    uart_puts(" short ");
    put_hex(s->short_addr, 4);
    uart_puts(" counter ");
    put_u32(s->counter);
    if (s->gw_ours) {
        uart_puts(" gw ours ");
        put_hex(s->gw_features, 4);
    }
    if (s->sl.have_key) {
        uart_puts(" secure ");
        uart_puts(s->sl.session ? "session" : "key");
    }
    int slot = boot_running_slot();
    if (slot >= 0) {
        char sc = "AB"[slot];
        uart_puts(" slot ");
        uart_write((const uint8_t *)&sc, 1);
        uart_puts(" v");
        put_u32(boot_running_version());
    }
    if (a->event_invert) {
        uart_puts(" invert 1");
    }
    if (a->event_pull != INPUT_PULL_DEFAULT) {
        uart_puts(" pull ");
        uart_puts(pull_name(a->event_pull));
    }
    if (a->event_debounce_ms) {
        uart_puts(" debounce ");
        put_u32(a->event_debounce_ms);
    }
    if (a->tx_power_dbm) {
        uart_puts(" txpower ");
        put_u32(a->tx_power_dbm);
    }
    if (a->event_pulse_ms) {
        uart_puts(" pulse ");
        put_u32(a->event_pulse_ms);
    }
    uart_puts("\r\n");
}

static bool command(sensor_app_t *a, char *line)
{
    sensor_t *s = &a->sensor;
    uint32_t now = a->now_ms;
    char *arg = strchr(line, ' ');
    if (arg) {
        *arg++ = 0;
    }
    if (!strcmp(line, "type") && arg && s->state == SENSOR_IDLE) {
        uint8_t t = 0;
        if (!parse_type_arg(arg, &t)) {
            uart_puts("error\r\n");
            return true;
        }
        a->cfg_type = t;
        sensor_app_set_type(s, t ? t : OWS_SENSOR_TYPE);
        sensor_app_save_cfg(a);
    } else if (!strcmp(line, "invert") && arg) {
        if (strcmp(arg, "0") != 0 && strcmp(arg, "1") != 0) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_invert = arg[0] == '1';
        sensor_app_apply_event_cfg(a);
        sensor_app_save_cfg(a);
    } else if (!strcmp(line, "pull") && arg) {
        int p = -2;
        if (!strcmp(arg, "up")) {
            p = BOARD_PULL_UP;
        } else if (!strcmp(arg, "none")) {
            p = BOARD_PULL_NONE;
        } else if (!strcmp(arg, "down")) {
            p = BOARD_PULL_DOWN;
        } else if (!strcmp(arg, "default")) {
            p = INPUT_PULL_DEFAULT;
        }
        if (p == -2) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_pull = p;
        sensor_app_apply_event_cfg(a);
        sensor_app_save_cfg(a);
    } else if (!strcmp(line, "debounce") && arg) {
        char *end = NULL;
        long db = strtol(arg, &end, 10);
        if (end == arg || *end != 0 || db < 0 || db > (long)MAX_DEBOUNCE_MS) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_debounce_ms = (uint16_t)db;
        sensor_app_save_cfg(a);
    } else if (!strcmp(line, "txpower")) {
        if (!arg) {
            uint8_t eff = tx_power_to_dbm(sensor_app_dbm_to_tx_power(a->tx_power_dbm));
            uart_puts("txpower ");
            put_u32(eff);
            uart_puts(a->tx_power_dbm ? "\r\n" : " (default)\r\n");
            return true;
        }
        if (!strcmp(arg, "default")) {
            a->tx_power_dbm = 0;
        } else if (!strcmp(arg, "10")) {
            a->tx_power_dbm = 10;
        } else if (!strcmp(arg, "12")) {
            a->tx_power_dbm = 12;
        } else if (!strcmp(arg, "14")) {
            if (!board_allows_tx_power_14dbm()) {
                uart_puts("error\r\n");
                return true;
            }
            a->tx_power_dbm = 14;
        } else {
            uart_puts("error\r\n");
            return true;
        }
        sensor_app_apply_tx_power(a);
        sensor_app_save_cfg(a);
#if BOARD_HAS_PULSE
    } else if (!strcmp(line, "pulse")) {
        if (!arg) {
            uart_puts("pulse ");
            put_u32(a->event_pulse_ms);
            uart_puts("\r\n");
            return true;
        }
        char *end = NULL;
        long p = strtol(arg, &end, 10);
        if (end == arg || *end != 0 || (p != 0 && (p < (long)MIN_PULSE_MS || p > (long)MAX_PULSE_MS))) {
            uart_puts("error\r\n");
            return true;
        }
        a->event_pulse_ms = (uint16_t)p;
        a->event_pulse_active = false;
        a->event_pulse_settled = false;
        if (!a->event_pulse_ms && !a->event_blanked) {
            input_set_event_irq(true);
        }
        sensor_app_save_cfg(a);
#endif
    } else if (!strcmp(line, "cfg") && !arg) {
        print_cfg(a);
        return true;
    } else if (!strcmp(line, "profile")) {
        if (!arg) {
            print_cfg(a);
            return true;
        }
        if (!set_profile(a, arg)) {
            uart_puts("error\r\n");
            return true;
        }
    } else if (!strcmp(line, "leave")) {
        a->was.active = false;
        sensor_leave(s);
        if (a->nv_ok) {
            nv_delete(&a->nv, NV_SENSOR_JOIN, 0);
            nv_delete(&a->nv, NV_SENSOR_KEY, 0);
        }
    } else if (!strcmp(line, "join")) {
        sensor_app_join(a);
    } else if (!strcmp(line, "event") && arg) {
        sensor_event(s, (int)strtol(arg, NULL, 10) != 0, now);
    } else if (!strcmp(line, "pir") && arg) {
        sensor_pir(s, (int)strtol(arg, NULL, 10) != 0, now);
    } else if (!strcmp(line, "leak") && arg) {
        char *p1 = strchr(arg, ' ');
        char *p2 = p1 ? strchr(p1 + 1, ' ') : NULL;
        bool wet = (int)strtol(arg, NULL, 10) != 0;
        bool probe_wet = p1 && (int)strtol(p1 + 1, NULL, 10) != 0;
        bool probe_avail = p2 ? ((int)strtol(p2 + 1, NULL, 10) != 0) : (p1 != NULL);
        sensor_leak(s, wet, probe_wet, probe_avail, now);
#if BOARD_HAS_CLIMATE
    } else if (!strcmp(line, "climate") && !arg) {
        if (!climate_present()) {
            uart_puts("error\r\n");
            return true;
        }
        a->climate_print_next = true;
        if (!a->climate_sampling) {
            a->climate_at = now;
        }
        return true;
#endif
    } else if ((!strcmp(line, "climate") || !strcmp(line, "sample")) && arg) {
        char *hum = strchr(arg, ' ');
        if (!hum) {
            uart_puts("error\r\n");
            return true;
        }
        if (line[0] == 'c') {
            sensor_climate(s, (int16_t)strtol(arg, NULL, 10), (uint8_t)strtol(hum + 1, NULL, 10), now);
        } else {
            sensor_climate_sample(s, (int16_t)strtol(arg, NULL, 10), (uint8_t)strtol(hum + 1, NULL, 10), now);
        }
    } else if (!strcmp(line, "status")) {
        sensor_status(s, now);
    } else if (!strcmp(line, "watch") && arg) {
        char *mask = strchr(arg, ' ');
        char *pull = mask ? strchr(mask + 1, ' ') : NULL;
        a->watch_mask = mask ? (uint32_t)strtoul(mask + 1, NULL, 16) & WATCH_DIOS : WATCH_DIOS;
        a->watch_pull = BOARD_PULL_UP;
        if (pull && !strcmp(pull + 1, "none")) {
            a->watch_pull = BOARD_PULL_NONE;
        } else if (pull && !strcmp(pull + 1, "down")) {
            a->watch_pull = BOARD_PULL_DOWN;
        }
        a->watch_until = now + 1000u * (uint32_t)strtol(arg, NULL, 10);
        a->watch_last = ~0u;
    } else if (!strcmp(line, "ota")) {
        sensor_app_ota_open_window(a);
        sensor_check_in(s, now);
        sensor_request_ows_info(s, 2000, now);
    } else if (!strcmp(line, "debug")) {
        sensor_app_send_bat_debug(a, 0);
    } else if (!strcmp(line, "bat")) {  // the battery at rest and under load (#75), and the low-battery flag
        if (arg) {
            if (!strncmp(arg, "fake ", 5)) {
                const char *v = arg + 5;
                if (!strcmp(v, "off") || !strcmp(v, "0")) {
                    a->fake_bat_mv = 0;
                } else {
                    char *end = NULL;
                    long mv = strtol(v, &end, 10);
                    if (end == v || *end != 0 || mv < 500 || mv > 4000) {
                        uart_puts("error\r\n");
                        return true;
                    }
                    a->fake_bat_mv = (uint16_t)mv;
                }
                uart_puts("ok\r\n");
                return true;
            }
            uart_puts("error\r\n");
            return true;
        }
        uart_puts("bat idle ");
        put_u32(chip_battery_mv());
        uart_puts(" loaded ");
        put_u32(a->have_loaded ? a->loaded_mv : 0);
        uart_puts(a->sensor.low_battery ? " low 1 last " : " low 0 last ");
        put_u32(radio_tx_min_mv());
        uart_puts(" flash ");
        put_u32(chip_flash_mv());
        uart_puts(" min ");
        put_u32(chip_flash_min_mv());
        uart_puts(a->fake_bat_mv ? " (fake)\r\n" : "\r\n");
        return true;
    } else if (!strcmp(line, "sleep")) {
        uart_puts("ok\r\n");
        uart_flush();
        board_console_sleep();
        return true;
    } else if (!strcmp(line, "sbl")) {
        if (board_usb_hid() || !chip_can_enter_sbl()) {
            uart_puts("error\r\n");
            return true;
        }
        uart_puts("ok\r\n");
        uart_flush();
        chip_enter_sbl();
        return false;
    } else if (!strcmp(line, "rf") && arg && !strcmp(arg, "reopen")) {
        radio_rx_stop();
        bool ok = radio_init() && (!sensor_listening(s) || radio_rx_start());
        uart_puts(ok ? "ok\r\n" : "error\r\n");
        return true;
    } else if (!strcmp(line, "wdt")) {
        if (!arg) {
            uart_puts("wdt rst ");
            put_u32(chip_reset_source());
            uart_puts(" tx ");
            put_u32(a->dbg_tx_count);
            uart_puts("\r\n");
            return true;
        }
        if (!strcmp(arg, "test")) {
            uart_puts("wdt armed\r\n");
            uart_flush();
            chip_watchdog_start(150u);
            for (volatile uint32_t i = 0; i < 20000000u; i++) {
            }
            a->halted = true;  // host sim: stop feeding so the 2 x 150 ms WDT reset triggers
            return true;
        }
        uart_puts("error\r\n");
        return true;
    } else if (!strcmp(line, "reset")) {
        uart_puts("ok\r\n");
        uart_flush();
        chip_reset();
        return false;
    } else if (!strcmp(line, "info")) {
        print_info(a);
        return true;
    } else {
        uart_puts("error\r\n");
        return true;
    }
    uart_puts("ok\r\n");
    return true;
}

bool sensor_console_poll(sensor_app_t *a)
{
    uint8_t c;
    while (uart_getc(&c)) {
        if (c == '\r' || c == '\n' || (c >= 0x20 && c <= 0x7E)) {
            board_console_touch();
        }
        if (c == '\r' || c == '\n') {
            a->line[a->n_line] = 0;
            a->n_line = 0;
            if (a->line[0] && !command(a, a->line)) {
                return false;
            }
        } else if (c >= 0x20 && c <= 0x7E && a->n_line < sizeof a->line - 1) {
            a->line[a->n_line++] = (char)c;
        }
    }
    return true;
}

void sensor_console_watch_step(sensor_app_t *a, uint32_t *input_wait)
{
    if (!a->watch_until) {
        return;
    }
    if (time_before(a->now_ms, a->watch_until)) {
        uint32_t v = board_pin_levels(a->watch_mask, a->watch_pull);
        if (v != a->watch_last) {
            uart_puts("dio ");
            put_hex(v, 4);
            uart_puts("\r\n");
            a->watch_last = v;
        }
        uint32_t rem = a->watch_until - a->now_ms;
        uint32_t w = rem < 20u ? rem : 20u;
        if (w < *input_wait) {
            *input_wait = w;
        }
    } else {
        a->watch_until = 0;
        uart_puts("watch done\r\n");
    }
}

#endif
