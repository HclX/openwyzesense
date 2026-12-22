// Sensor downlink command handlers: OWS_CMD_IDENTIFY, OWS_CMD_REBOOT, OWS_CMD_ROLLBACK, and compact BE TLV OWS_CMD_CFG_*.
#include "sensor_app_internal.h"

#include <string.h>

#include "boot.h"
#include "chip.h"
#include "endian.h"
#include "input.h"

static bool valid_sensor_type(uint8_t t)
{
    return t == 0 || t == SENSOR_CONTACT_V1 || t == SENSOR_MOTION_V1 || t == SENSOR_LEAK_V2 || t == SENSOR_CLIMATE_V2 ||
           t == SENSOR_CONTACT_V2 || t == SENSOR_MOTION_V2;
}

static uint16_t clamp_u16(uint16_t v, uint16_t lo, uint16_t hi)
{
    if (v == 0) {
        return 0;
    }
    if (v < lo) {
        return lo;
    }
    return v > hi ? hi : v;
}

// Packs one compact BE TLV entry for `id` into out[*out_len..OWS_CMD_ACK_MAX_DATA].
// Unsupported IDs emit a 1-byte header with size_code = 0. Returns false if it does not fit.
static bool cfg_pack_param(const sensor_app_t *a, uint8_t id, uint8_t *out, uint8_t *out_len)
{
    uint8_t sz = OWS_TLV_SZ_0;
    uint16_t v16 = 0;
    uint8_t v8 = 0;
    switch (id) {
        case OWS_CFG_TYPE:
            sz = OWS_TLV_SZ_1;
            v8 = a->cfg_type;
            break;
        case OWS_CFG_INVERT:
            sz = OWS_TLV_SZ_1;
            v8 = a->event_invert ? 1u : 0u;
            break;
        case OWS_CFG_PULL:
            sz = OWS_TLV_SZ_1;
            v8 = (a->event_pull >= BOARD_PULL_UP && a->event_pull <= BOARD_PULL_DOWN) ? (uint8_t)a->event_pull : 0xFFu;
            break;
        case OWS_CFG_DEBOUNCE_MS:
            sz = OWS_TLV_SZ_2;
            v16 = a->event_debounce_ms;
            break;
#if BOARD_HAS_PULSE
        case OWS_CFG_PULSE_MS:
            sz = OWS_TLV_SZ_2;
            v16 = a->event_pulse_ms;
            break;
#endif
        case OWS_CFG_TX_POWER_DBM:
            sz = OWS_TLV_SZ_1;
            v8 = a->tx_power_dbm;
            break;
        case OWS_CFG_LOW_BAT_WARN_MV:
            sz = OWS_TLV_SZ_2;
            v16 = a->low_bat_warn_mv;
            break;
        case OWS_CFG_OTA_MIN_MV:
            sz = OWS_TLV_SZ_2;
            v16 = a->ota_min_mv;
            break;
        case OWS_CFG_HEARTBEAT_SEC:
            sz = OWS_TLV_SZ_2;
            v16 = a->heartbeat_sec;
            break;
        case OWS_CFG_BAT_DEBUG_SEC:
            sz = OWS_TLV_SZ_2;
            v16 = a->bat_debug_sec;
            break;
        default:
            sz = OWS_TLV_SZ_0;
            break;
    }
    uint8_t vlen = OWS_TLV_LEN(sz);
    if ((size_t)(*out_len) + 1u + vlen > OWS_CMD_ACK_MAX_DATA) {
        return false;
    }
    out[(*out_len)++] = OWS_TLV_HDR(sz, id);
    if (sz == OWS_TLV_SZ_1) {
        out[(*out_len)++] = v8;
    } else if (sz == OWS_TLV_SZ_2) {
        ows_put_be16(out + *out_len, v16);
        *out_len = (uint8_t)(*out_len + 2u);
    }
    return true;
}

static uint8_t cfg_list_cmd(const uint8_t *data, uint8_t len, uint8_t *out, uint8_t *out_len)
{
    if (len > 1) {
        return OWS_CMD_BAD_ARG;
    }
    uint8_t start_id = len == 1 ? (data[0] & 0x3Fu) : 0u;
    static const uint8_t supported[] = {
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TYPE),          OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_INVERT),
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_PULL),          OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_DEBOUNCE_MS),
#if BOARD_HAS_PULSE
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_PULSE_MS),
#endif
        OWS_TLV_HDR(OWS_TLV_SZ_1, OWS_CFG_TX_POWER_DBM),  OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_LOW_BAT_WARN_MV),
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_OTA_MIN_MV),    OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_HEARTBEAT_SEC),
        OWS_TLV_HDR(OWS_TLV_SZ_2, OWS_CFG_BAT_DEBUG_SEC), OWS_TLV_HDR(OWS_TLV_SZ_0, OWS_CFG_RESET_ALL),
    };
    for (size_t i = 0; i < sizeof supported && *out_len < OWS_CMD_ACK_MAX_DATA; i++) {
        if (OWS_TLV_ID(supported[i]) >= start_id) {
            out[(*out_len)++] = supported[i];
        }
    }
    return OWS_CMD_OK;
}

static uint8_t cfg_get_cmd(const sensor_app_t *a, const uint8_t *data, uint8_t len, uint8_t *out, uint8_t *out_len)
{
    if (len == 0) {
        return OWS_CMD_BAD_ARG;
    }
    for (uint8_t i = 0; i < len; i++) {
        uint8_t id = OWS_TLV_ID(data[i]);
        if (!cfg_pack_param(a, id, out, out_len)) {
            break;  // reply full: host requests remaining IDs in a follow-up CFG_GET
        }
    }
    return OWS_CMD_OK;
}

typedef struct {
    uint8_t cfg_type;
    bool event_invert;
    int event_pull;
    uint16_t event_debounce_ms;
    uint8_t tx_power_dbm;
    uint16_t event_pulse_ms;
    uint16_t heartbeat_sec;
    uint16_t low_bat_warn_mv;
    uint16_t ota_min_mv;
    uint16_t bat_debug_sec;
} cfg_stage_t;

static uint8_t cfg_apply_tlv(const sensor_app_t *a, cfg_stage_t *st, uint8_t id, uint8_t sz, const uint8_t *val)
{
    switch (id) {
        case OWS_CFG_TYPE: {
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                return OWS_CMD_BAD_ARG;
            }
            uint8_t t = sz == OWS_TLV_SZ_0 ? 0u : val[0];
            if (!valid_sensor_type(t)) {
                return OWS_CMD_BAD_ARG;
            }
            uint8_t eff = t ? t : OWS_SENSOR_TYPE;
            if (eff != a->sensor.cfg.type && a->sensor.state != SENSOR_IDLE && !a->sensor.gw_ours) {
                return OWS_CMD_REFUSED;
            }
            st->cfg_type = t;
            return OWS_CMD_OK;
        }
        case OWS_CFG_INVERT:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                return OWS_CMD_BAD_ARG;
            }
            if (sz == OWS_TLV_SZ_1 && val[0] > 1u) {
                return OWS_CMD_BAD_ARG;
            }
            st->event_invert = sz == OWS_TLV_SZ_1 && val[0] == 1u;
            return OWS_CMD_OK;
        case OWS_CFG_PULL:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                return OWS_CMD_BAD_ARG;
            }
            if (sz == OWS_TLV_SZ_0 || val[0] == 0xFFu) {
                st->event_pull = INPUT_PULL_DEFAULT;
            } else if (val[0] <= BOARD_PULL_DOWN) {
                st->event_pull = (int)val[0];
            } else {
                return OWS_CMD_BAD_ARG;
            }
            return OWS_CMD_OK;
        case OWS_CFG_DEBOUNCE_MS:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                return OWS_CMD_BAD_ARG;
            }
            st->event_debounce_ms = sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(ows_get_be16(val), 1u, MAX_DEBOUNCE_MS);
            return OWS_CMD_OK;
#if BOARD_HAS_PULSE
        case OWS_CFG_PULSE_MS:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                return OWS_CMD_BAD_ARG;
            }
            st->event_pulse_ms = sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(ows_get_be16(val), MIN_PULSE_MS, MAX_PULSE_MS);
            return OWS_CMD_OK;
#endif
        case OWS_CFG_TX_POWER_DBM:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_1) {
                return OWS_CMD_BAD_ARG;
            }
            if (sz == OWS_TLV_SZ_0 || val[0] == 0u) {
                st->tx_power_dbm = 0u;
            } else if (val[0] == 10u || val[0] == 12u) {
                st->tx_power_dbm = val[0];
            } else if (val[0] == 14u) {
                st->tx_power_dbm = board_allows_tx_power_14dbm() ? 14u : 12u;
            } else {
                return OWS_CMD_BAD_ARG;
            }
            return OWS_CMD_OK;
        case OWS_CFG_LOW_BAT_WARN_MV:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                return OWS_CMD_BAD_ARG;
            }
            st->low_bat_warn_mv =
                sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(ows_get_be16(val), MIN_LOW_BAT_WARN_MV, MAX_LOW_BAT_WARN_MV);
            return OWS_CMD_OK;
        case OWS_CFG_OTA_MIN_MV:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                return OWS_CMD_BAD_ARG;
            }
            st->ota_min_mv = sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(ows_get_be16(val), MIN_OTA_MIN_MV, MAX_OTA_MIN_MV);
            return OWS_CMD_OK;
        case OWS_CFG_HEARTBEAT_SEC:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                return OWS_CMD_BAD_ARG;
            }
            st->heartbeat_sec =
                sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(ows_get_be16(val), MIN_HEARTBEAT_SEC, MAX_HEARTBEAT_SEC);
            return OWS_CMD_OK;
        case OWS_CFG_BAT_DEBUG_SEC:
            if (sz != OWS_TLV_SZ_0 && sz != OWS_TLV_SZ_2) {
                return OWS_CMD_BAD_ARG;
            }
            st->bat_debug_sec =
                sz == OWS_TLV_SZ_0 ? 0u : clamp_u16(ows_get_be16(val), MIN_BAT_DEBUG_SEC, MAX_BAT_DEBUG_SEC);
            return OWS_CMD_OK;
        case OWS_CFG_RESET_ALL:
            if (sz != OWS_TLV_SZ_0) {
                return OWS_CMD_BAD_ARG;
            }
            if (a->cfg_type && a->sensor.state != SENSOR_IDLE && !a->sensor.gw_ours) {
                return OWS_CMD_REFUSED;
            }
            memset(st, 0, sizeof *st);
            st->event_pull = INPUT_PULL_DEFAULT;
            return OWS_CMD_OK;
        default:
            return OWS_CMD_OK;  // unsupported param_id: ignored, echoed with size_code = 0
    }
}

static uint8_t cfg_commit(sensor_app_t *a, const cfg_stage_t *st)
{
    bool dirty0 = st->cfg_type != a->cfg_type || st->event_invert != a->event_invert ||
                  st->event_pull != a->event_pull || st->event_debounce_ms != a->event_debounce_ms ||
                  st->tx_power_dbm != a->tx_power_dbm || st->event_pulse_ms != a->event_pulse_ms;
    bool dirty1 = st->heartbeat_sec != a->heartbeat_sec || st->low_bat_warn_mv != a->low_bat_warn_mv ||
                  st->ota_min_mv != a->ota_min_mv || st->bat_debug_sec != a->bat_debug_sec;
    if (!dirty0 && !dirty1) {
        return OWS_CMD_OK;
    }
    // Guard flash write using the PRE-UPDATE voltage floor so a CFG_SET can never authorize itself.
    if (sensor_app_battery_mv(a) < sensor_app_eff_ota_min_mv(a) || sensor_app_rail_mv_if_low()) {
        return OWS_CMD_REFUSED;
    }
    bool type_changed = st->cfg_type != a->cfg_type;
    bool event_changed = st->event_invert != a->event_invert || st->event_pull != a->event_pull || type_changed;
    bool tx_changed = st->tx_power_dbm != a->tx_power_dbm;
    bool pulse_changed = st->event_pulse_ms != a->event_pulse_ms;
    bool hb_changed = st->heartbeat_sec != a->heartbeat_sec;
    bool dbg_changed = st->bat_debug_sec != a->bat_debug_sec;

    a->cfg_type = st->cfg_type;
    a->event_invert = st->event_invert;
    a->event_pull = st->event_pull;
    a->event_debounce_ms = st->event_debounce_ms;
    a->tx_power_dbm = st->tx_power_dbm;
    a->event_pulse_ms = st->event_pulse_ms;
    a->heartbeat_sec = st->heartbeat_sec;
    a->low_bat_warn_mv = st->low_bat_warn_mv;
    a->ota_min_mv = st->ota_min_mv;
    a->bat_debug_sec = st->bat_debug_sec;

    if (dirty0) {
        sensor_app_save_cfg(a);
    }
    if (dirty1) {
        sensor_app_save_cfg_ext(a);
    }
    if (tx_changed) {
        sensor_app_apply_tx_power(a);
    }
    if (type_changed) {
        sensor_app_set_type(&a->sensor, a->cfg_type ? a->cfg_type : OWS_SENSOR_TYPE);
    }
    if (event_changed) {
        sensor_app_apply_event_cfg(a);
    }
    if (pulse_changed) {
        a->event_pulse_active = false;
        a->event_pulse_settled = false;
        if (!a->event_pulse_ms && !a->event_blanked) {
            input_set_event_irq(true);
        }
    }
    if (hb_changed || (type_changed && !a->heartbeat_sec)) {
        sensor_set_heartbeat_ms(&a->sensor, a->heartbeat_sec ? (uint32_t)a->heartbeat_sec * 1000u : 0u, a->now_ms);
    }
    if (dbg_changed && a->bat_debug_sec) {
        a->next_bat_debug_ms = a->now_ms + (uint32_t)a->bat_debug_sec * 1000u;
    }
    if (type_changed && a->sensor.state == SENSOR_JOINED) {
        sensor_request_ows_info(&a->sensor, 250, a->now_ms);
        sensor_status(&a->sensor, a->now_ms);
    }
    return OWS_CMD_OK;
}

static uint8_t cfg_set_cmd(sensor_app_t *a, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                           uint8_t *out_len)
{
    if (sensor_is_secured(&a->sensor) && !sealed) {
        return OWS_CMD_REFUSED;
    }
    if (len == 0) {
        return OWS_CMD_BAD_ARG;
    }
    cfg_stage_t st = {
        .cfg_type = a->cfg_type,
        .event_invert = a->event_invert,
        .event_pull = a->event_pull,
        .event_debounce_ms = a->event_debounce_ms,
        .tx_power_dbm = a->tx_power_dbm,
        .event_pulse_ms = a->event_pulse_ms,
        .heartbeat_sec = a->heartbeat_sec,
        .low_bat_warn_mv = a->low_bat_warn_mv,
        .ota_min_mv = a->ota_min_mv,
        .bat_debug_sec = a->bat_debug_sec,
    };
    uint8_t seen_ids[16];
    uint8_t n_seen = 0;
    size_t pos = 0;
    while (pos < len) {
        uint8_t hdr = data[pos++];
        if (hdr == OWS_TLV_ESCAPE) {
            if (pos + 2 > len) {
                return OWS_CMD_BAD_ARG;
            }
            uint8_t ext_len = data[pos + 1];
            pos += 2;
            if (pos + ext_len > len) {
                return OWS_CMD_BAD_ARG;
            }
            pos += ext_len;
            continue;  // unknown extended ID: skip cleanly
        }
        uint8_t sz = OWS_TLV_SIZE_CODE(hdr);
        uint8_t id = OWS_TLV_ID(hdr);
        uint8_t vlen = OWS_TLV_LEN(sz);
        if (pos + vlen > len) {
            return OWS_CMD_BAD_ARG;
        }
        const uint8_t *val = data + pos;
        pos += vlen;
        if (n_seen < sizeof seen_ids) {
            seen_ids[n_seen++] = id;
        }
        uint8_t rc = cfg_apply_tlv(a, &st, id, sz, val);
        if (rc != OWS_CMD_OK) {
            return rc;
        }
    }
    uint8_t rc = cfg_commit(a, &st);
    if (rc != OWS_CMD_OK) {
        return rc;
    }
    for (uint8_t i = 0; i < n_seen; i++) {
        if (!cfg_pack_param(a, seen_ids[i], out, out_len)) {
            break;
        }
    }
    return OWS_CMD_OK;
}

uint8_t sensor_app_on_ows_cmd(void *ctx, uint8_t op, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                              uint8_t *out_len, bool *after_ack)
{
    sensor_app_t *a = ctx;
    switch (op) {
        case OWS_CMD_IDENTIFY: {
            if (len > 1) {
                return OWS_CMD_BAD_ARG;
            }
            uint8_t sec = len == 1 && data[0] ? data[0] : 5u;
            if (sec > 30u) {
                sec = 30u;
            }
            // Blink BOARD_LED_OK at 2 Hz; odd edge count turns LED off on battery boards, even keeps it on for mains.
            board_led(BOARD_LED_OK, 1);
            a->led_on = true;
            a->led_half_ms = 250;
            a->led_edges = (uint8_t)(board_battery() ? (4u * sec - 1u) : (4u * sec));
            a->led_at = a->now_ms + 250u;
            sensor_console_puts("cmd identify\r\n");
            return OWS_CMD_OK;
        }
        case OWS_CMD_REBOOT:
            if (len != 0) {
                return OWS_CMD_BAD_ARG;
            }
            *after_ack = true;
            return OWS_CMD_OK;
        case OWS_CMD_ROLLBACK: {
            if (len != 0) {
                return OWS_CMD_BAD_ARG;
            }
            if (sensor_is_secured(&a->sensor) && !sealed) {
                return OWS_CMD_REFUSED;
            }
            if (sensor_app_battery_mv(a) < sensor_app_eff_ota_min_mv(a) || sensor_app_rail_mv_if_low()) {
                return OWS_CMD_REFUSED;
            }
            uint32_t target_ver = 0;
            if (!boot_can_rollback(&target_ver)) {
                return OWS_CMD_REFUSED;
            }
            out[0] = (uint8_t)(1 - boot_running_slot());
            ows_put_be32(out + 1, target_ver);
            *out_len = 5;
            *after_ack = true;
            return OWS_CMD_OK;
        }
        case OWS_CMD_CFG_LIST:
            return cfg_list_cmd(data, len, out, out_len);
        case OWS_CMD_CFG_GET:
            return cfg_get_cmd(a, data, len, out, out_len);
        case OWS_CMD_CFG_SET:
            return cfg_set_cmd(a, data, len, sealed, out, out_len);
        default:
            return OWS_CMD_UNSUPPORTED;
    }
}

void sensor_app_on_ows_cmd_after_ack(void *ctx, uint8_t op)
{
    (void)ctx;
    if (op == OWS_CMD_REBOOT) {
        sensor_console_puts("cmd reboot\r\n");
        sensor_console_flush();
        chip_reset();
    } else if (op == OWS_CMD_ROLLBACK) {
        sensor_console_puts("cmd rollback\r\n");
        sensor_console_flush();
        if (boot_rollback()) {
            chip_reset();
        }
    }
}
