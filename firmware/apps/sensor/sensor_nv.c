// Sensor NV persistence (NV_SENSOR_JOIN 0x20, NV_CFG 0x21 sub 0/1, NV_SENSOR_KEY 0x22) and effective settings.
#include "sensor_app_internal.h"

#include <string.h>

#include "endian.h"
#include "input.h"
#include "seclink.h"

// Writes a record that is not in the page yet: the same one again would only bring the next erase nearer (#209)
static void save_item(nvstore_t *nv, uint16_t item, const uint8_t *data, uint16_t len)
{
    uint16_t had;
    const uint8_t *old = nv_find(nv, item, 0, &had);
    if (!old || had != len || memcmp(old, data, len) != 0) {
        nv_write(nv, item, 0, data, len);
    }
}

void sensor_app_save(void *ctx)
{
    sensor_app_t *a = ctx;
    const sensor_t *s = &a->sensor;
    if (!a->nv_ok) {
        return;
    }
    uint8_t r[12] = {0};
    r[0] = s->cfg.type;
    r[1] = s->gw_ours ? 1u : 0u;
    ows_put_le16(r + 2, s->pan);
    ows_put_le16(r + 4, s->coord);
    ows_put_le16(r + 6, s->short_addr);
    // r[8..9], the message counter, is no longer kept (RAM only, from 0 at each start: #38)
    ows_put_le16(r + 10, s->gw_features);
    save_item(&a->nv, NV_SENSOR_JOIN, r, sizeof r);

    uint16_t len;
    if (s->sl.have_key) {
        save_item(&a->nv, NV_SENSOR_KEY, s->sl.key, 16);
    } else if (nv_find(&a->nv, NV_SENSOR_KEY, 0, &len)) {
        nv_delete(&a->nv, NV_SENSOR_KEY, 0);
    }
}

uint16_t sensor_app_dbm_to_tx_power(uint8_t dbm)
{
    if (dbm == 10u) {
        return RADIO_TX_POWER_10DBM;
    }
    if (dbm == 12u) {
        return RADIO_TX_POWER_12DBM;
    }
    if (dbm == 14u && board_allows_tx_power_14dbm()) {
        return RADIO_TX_POWER_14DBM;
    }
    return board_tx_power();
}

void sensor_app_apply_tx_power(const sensor_app_t *a)
{
    radio_set_tx_power(sensor_app_dbm_to_tx_power(a->tx_power_dbm));
}

uint32_t sensor_app_eff_low_bat_warn_mv(const sensor_app_t *a)
{
    return a->low_bat_warn_mv ? (uint32_t)a->low_bat_warn_mv : (uint32_t)LOW_BAT_WARN_MV;
}

uint32_t sensor_app_eff_low_bat_clear_mv(const sensor_app_t *a)
{
    return a->low_bat_warn_mv ? (uint32_t)a->low_bat_warn_mv + OTA_BAT_HYSTERESIS_MV : (uint32_t)LOW_BAT_CLEAR_MV;
}

uint32_t sensor_app_eff_ota_min_mv(const sensor_app_t *a)
{
    return a->ota_min_mv ? (uint32_t)a->ota_min_mv : (uint32_t)OTA_MIN_MV;
}

uint32_t sensor_app_eff_bat_debug_ms(const sensor_app_t *a)
{
    if (!a->sensor.gw_ours) {
        return 0u;  // stock gateways silently drop 0xC5; don't wake or waste battery
    }
    if (a->bat_debug_sec) {
        return a->sensor.low_battery ? 0u : (uint32_t)a->bat_debug_sec * 1000u;
    }
#if OWS_BAT_DEBUG
    return OWS_BAT_DEBUG_MS;
#else
    return 0u;
#endif
}

void sensor_app_save_cfg_ext(sensor_app_t *a)
{
    if (!a->nv_ok) {
        return;
    }
    if (!a->heartbeat_sec && !a->low_bat_warn_mv && !a->ota_min_mv && !a->bat_debug_sec) {
        uint16_t len;
        if (nv_find(&a->nv, NV_CFG, 1, &len)) {
            nv_delete(&a->nv, NV_CFG, 1);
        }
        return;
    }
    uint8_t r[8];
    ows_put_le16(r, a->heartbeat_sec);
    ows_put_le16(r + 2, a->low_bat_warn_mv);
    ows_put_le16(r + 4, a->ota_min_mv);
    ows_put_le16(r + 6, a->bat_debug_sec);
    nv_write(&a->nv, NV_CFG, 1, r, sizeof r);
}

void sensor_app_save_cfg(sensor_app_t *a)
{
    if (!a->nv_ok) {
        return;
    }
    if (!a->cfg_type && !a->event_invert && a->event_pull == INPUT_PULL_DEFAULT && !a->event_debounce_ms &&
        !a->tx_power_dbm && !a->event_pulse_ms) {
        uint16_t len;
        if (nv_find(&a->nv, NV_CFG, 0, &len)) {
            nv_delete(&a->nv, NV_CFG, 0);
        }
        return;
    }
    uint8_t pull =
        (a->event_pull >= BOARD_PULL_UP && a->event_pull <= BOARD_PULL_DOWN) ? (uint8_t)a->event_pull : 0xFFu;
    uint8_t r[8];
    r[0] = a->cfg_type;
    r[1] = a->event_invert ? 1u : 0u;
    r[2] = pull;
    r[3] = a->tx_power_dbm;
    ows_put_le16(r + 4, a->event_debounce_ms);
    ows_put_le16(r + 6, a->event_pulse_ms);
    nv_write(&a->nv, NV_CFG, 0, r, sizeof r);
}

// What a stock sensor of the type puts in A3/A5 (FACTS.md §4.3): firmware version, A3 bytes 11-13.
void sensor_app_set_type(sensor_t *s, uint8_t type)
{
    static const uint8_t a3_contact2[3] = {0x2c, 0x01, 0x00};
    static const uint8_t a3_climate2[3] = {0x66, 0x00, 0x00};
    static const uint8_t a3_default[3] = {0x00, 0x00, 0x00};
    const uint8_t *extra = a3_default;

    s->cfg.type = type;
    switch (type) {
        case SENSOR_CONTACT_V2:
            s->cfg.fw_version = 0x21;
            extra = a3_contact2;
            break;
        case SENSOR_CLIMATE_V2:
            s->cfg.fw_version = 0x0F;
            extra = a3_climate2;
            break;
        case SENSOR_MOTION_V2:
            s->cfg.fw_version = 0x12;
            break;
        case SENSOR_MOTION_V1:
            s->cfg.fw_version = 0x19;
            break;
        case SENSOR_LEAK_V2:
            s->cfg.fw_version = 0x06;
            break;
        default:
            s->cfg.fw_version = 0x10;
            break;
    }
    memcpy(s->cfg.a3_extra, extra, 3);
}

void sensor_app_restore_cfg(sensor_app_t *a)
{
    uint16_t len;
    const uint8_t *r = nv_find(&a->nv, NV_CFG, 0, &len);
    if (r && len == 8) {
        a->cfg_type = r[0];
        a->event_invert = (r[1] & 1u) != 0;
        a->event_pull = r[2] <= BOARD_PULL_DOWN ? (int)r[2] : INPUT_PULL_DEFAULT;
        a->tx_power_dbm = (r[3] == 10 || r[3] == 12 || (r[3] == 14 && board_allows_tx_power_14dbm())) ? r[3] : 0;
        uint16_t db = ows_get_le16(r + 4);
        a->event_debounce_ms = db <= MAX_DEBOUNCE_MS ? db : 0;
        uint16_t pulse = ows_get_le16(r + 6);
        a->event_pulse_ms = (pulse >= MIN_PULSE_MS && pulse <= MAX_PULSE_MS) ? pulse : 0;
        input_configure_event(a->event_invert, a->event_pull);
        if (a->cfg_type) {
            sensor_app_set_type(&a->sensor, a->cfg_type);
        }
    }
    const uint8_t *e = nv_find(&a->nv, NV_CFG, 1, &len);
    if (e && len == 8) {
        uint16_t hb = ows_get_le16(e);
        uint16_t lb = ows_get_le16(e + 2);
        uint16_t om = ows_get_le16(e + 4);
        uint16_t bd = ows_get_le16(e + 6);
        a->heartbeat_sec = (hb >= MIN_HEARTBEAT_SEC && hb <= MAX_HEARTBEAT_SEC) ? hb : 0;
        a->low_bat_warn_mv = lb < MIN_LOW_BAT_WARN_MV ? 0 : lb > MAX_LOW_BAT_WARN_MV ? MAX_LOW_BAT_WARN_MV : lb;
        a->ota_min_mv = (om >= MIN_OTA_MIN_MV && om <= MAX_OTA_MIN_MV) ? om : 0;
        a->bat_debug_sec = (bd >= MIN_BAT_DEBUG_SEC && bd <= MAX_BAT_DEBUG_SEC) ? bd : 0;
        a->sensor.cfg.heartbeat_ms = a->heartbeat_sec ? (uint32_t)a->heartbeat_sec * 1000u : 0u;
    }
}

void sensor_app_restore(sensor_app_t *a)
{
    uint16_t len;
    const uint8_t *r = nv_find(&a->nv, NV_SENSOR_JOIN, 0, &len);
    if (!r || len != 12) {
        return;
    }
    uint16_t pan = ows_get_le16(r + 2);
    if (pan == a->sensor.cfg.never_pan || (a->sensor.cfg.only_pan && pan != a->sensor.cfg.only_pan)) {
        return;  // not a PAN this build refuses, nor another PAN when pinned by only_pan
    }
    sensor_app_set_type(&a->sensor, a->cfg_type ? a->cfg_type : r[0]);
    // r[8..9], the counter of older images, is ignored: it starts from 0 at each start (#38)
    sensor_restore(&a->sensor, pan, ows_get_le16(r + 4), ows_get_le16(r + 6), 0, a->now_ms);
    a->sensor.gw_ours = (r[1] & 1u) != 0;
    a->sensor.gw_features = ows_get_le16(r + 10);
    const uint8_t *k = nv_find(&a->nv, NV_SENSOR_KEY, 0, &len);
    if (k && len == 16) {  // the secured link: a new session at its first report (seclink.h)
        memcpy(a->sensor.sl.key, k, 16);
        a->sensor.sl.have_key = true;
    }
#ifdef OWS_MIGRATE_NET_KEY
    // Transient migration build only: derive K_sensor once from the compile-time K_net, persist to NV,
    // and enable A6_OURS_SECURE so an already-paired pre-seclink sensor upgrades without pressing its button.
    if (!a->sensor.sl.have_key && a->sensor.state == SENSOR_JOINED) {
        static const uint8_t mk[16] = OWS_MIGRATE_NET_KEY;
        sl_sensor_key(mk, a->sensor.cfg.mac, a->sensor.sl.key);
        a->sensor.sl.have_key = true;
        a->sensor.gw_ours = true;
        a->sensor.gw_features |= A6_OURS_INFO | A6_OURS_CMD | A6_OURS_SECURE;
        sensor_app_save(a);
    }
#endif
}
