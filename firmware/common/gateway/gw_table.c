// Gateway sensor table, NV persistence, joining tracker, pending downlink queue, and dedup ring.
#include "gw_internal.h"

#include <string.h>

#include "endian.h"
#include "mac154.h"
#include "seclink.h"
#include "timeutil.h"
#include "wyze_app.h"

// --- NV persistence (stock item/sub-IDs in OWNV page) ---

bool gw_nv_save_count(gateway_t *gw)
{
    uint8_t c[4] = {(uint8_t)gw->n_sensors, 0, 0, 0};
    return !gw->nv || nv_write(gw->nv, NV_COUNT, 0, c, 4);
}

bool gw_nv_save_sensor(gateway_t *gw, const gw_sensor_t *s)
{
    // PAN, short, MAC, then 12 bytes as the stock records have them (meaning open)
    uint8_t r[24] = {0};
    if (!gw->nv) {
        return true;
    }
    ows_put_le16(r, gw->pan);
    ows_put_le16(r + 2, s->short_addr);
    memcpy(r + 4, s->mac, 8);
    r[17] = 0x01;
    r[18] = s->secure ? NV_SENSOR_SECURE : 0;  // ours (#28): a stock page has 0 there
    return nv_write(gw->nv, NV_SENSOR, s->nv_sub, r, sizeof r);
}

bool gw_save_network(gateway_t *gw)
{
    uint8_t r[16];
    if (!gw->nv) {
        return false;
    }
    ows_put_le16(r, gw->pan);
    ows_put_le16(r + 2, gw->short_addr);
    ows_put_le64(r + 4, gw->ext);
    r[12] = 0x17;
    r[13] = 0x00;
    r[14] = 0xBE;
    r[15] = 0xBE;  // as on the stock dongles (meaning open)
    return nv_write(gw->nv, NV_NETWORK, 0, r, sizeof r);
}

static bool load_sensor(void *arg, uint16_t item, uint16_t sub, const uint8_t *d, uint16_t len)
{
    gateway_t *gw = arg;
    if (item != NV_SENSOR || len != 24 || gw->n_sensors == GW_MAX_SENSORS) {
        return true;
    }
    gw_sensor_t *s = &gw->sensors[gw->n_sensors++];
    memset(s, 0, sizeof *s);
    memcpy(s->mac, d + 4, 8);
    s->short_addr = ows_get_le16(d + 2);
    s->nv_sub = sub;
    s->secure = (d[18] & NV_SENSOR_SECURE) != 0;
    return true;
}

bool gw_load(gateway_t *gw, nvstore_t *nv)
{
    uint16_t len;
    const uint8_t *net = nv_find(nv, NV_NETWORK, 0, &len);
    gw->nv = nv;
    gw->n_sensors = 0;
    nv_each(nv, load_sensor, gw);
    gw_sort_sensors(gw);  // nv_each goes newest first: restore sub-ID order, as the stock dongle lists it
    if (!net || len < 12) {
        return false;
    }
    gw->pan = ows_get_le16(net);
    gw->short_addr = ows_get_le16(net + 2);
    gw->ext = ows_get_le64(net + 4);
    return true;
}

// --- sensor table ---

uint16_t gw_free_sub(const gateway_t *gw)
{
    for (uint16_t sub = 0;; sub++) {
        size_t i = 0;
        while (i < gw->n_sensors && gw->sensors[i].nv_sub != sub) {
            i++;
        }
        if (i == gw->n_sensors) {
            return sub;
        }
    }
}

gw_sensor_t *gw_sensor_by_mac(gateway_t *gw, const uint8_t mac[8])
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (!memcmp(gw->sensors[i].mac, mac, 8)) {
            return &gw->sensors[i];
        }
    }
    return NULL;
}

void gw_sort_sensors(gateway_t *gw)
{
    for (size_t i = 1; i < gw->n_sensors; i++) {
        for (size_t j = i; j > 0 && gw->sensors[j - 1].nv_sub > gw->sensors[j].nv_sub; j--) {
            gw_sensor_t t = gw->sensors[j];
            gw->sensors[j] = gw->sensors[j - 1];
            gw->sensors[j - 1] = t;
        }
    }
}

bool gw_add_sensor(gateway_t *gw, const uint8_t mac[8], uint16_t short_addr)
{
    gw_sensor_t *s = gw_sensor_by_mac(gw, mac);
    bool added = !s;
    if (!s) {
        if (gw->n_sensors == GW_MAX_SENSORS) {
            return false;
        }
        s = &gw->sensors[gw->n_sensors];
        memset(s, 0, sizeof *s);
        memcpy(s->mac, mac, 8);
        s->nv_sub = gw_free_sub(gw);
        gw->n_sensors++;
    } else if (s->short_addr == short_addr) {
        return true;  // nothing changed: no flash write
    }
    s->short_addr = short_addr;
    s->has_mac_seq = false;
    s->diag_sent = false;
    s->diag_mac_dirty = false;
    s->diag_sl_dirty = false;
    s->diag_gap_delta = 0;
    gw_nv_save_sensor(gw, s);
    if (added) {
        gw_nv_save_count(gw);
    }
    return true;
}

void gw_remove_sensor(gateway_t *gw, const uint8_t mac[8])
{
    gw_forget_joining_mac(gw, mac);
    gw_sensor_t *s = gw_sensor_by_mac(gw, mac);
    if (!s) {
        return;
    }
    size_t idx = (size_t)(s - gw->sensors);
    uint16_t addr = s->short_addr;
    if (gw->nv) {
        nv_delete(gw->nv, NV_SENSOR, s->nv_sub);
    }
    // nothing queued or learned for it stays: with GW_FLAG_ROAM another gateway may own it now (a handover)
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        if (gw->pending[i].used && gw->pending[i].dst == addr) {
            gw->pending[i].used = false;
        }
    }
    gw_forget_joining_short(gw, addr);
    gw_drop_session(gw, addr);
    memmove(s, s + 1, (size_t)(gw->sensors + gw->n_sensors - (s + 1)) * sizeof *s);
    gw->n_sensors--;
    if (gw->list_active) {
        if (idx < gw->list_cursor && gw->list_cursor > 0) {
            gw->list_cursor--;
        }
        if (idx < gw->list_limit && gw->list_limit > 0) {
            gw->list_limit--;
        }
        if (gw->list_cursor >= gw->list_limit || gw->list_cursor >= gw->n_sensors) {
            gw->list_active = false;
        }
    }
    gw_nv_save_count(gw);
}

int gw_type_of(const gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == short_addr && gw->sensors[i].type != 0) {
            return gw->sensors[i].type;
        }
    }
    return -1;
}

void gw_set_type(gateway_t *gw, uint16_t short_addr, const uint8_t *mac, uint8_t type)
{
    if (mac) {
        gw_sensor_t *s = gw_sensor_by_mac(gw, mac);
        if (s) {
            s->type = type;
            return;
        }
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == short_addr) {
            gw->sensors[i].type = type;
        }
    }
}

void gw_forget_type(gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == short_addr) {
            gw->sensors[i].type = 0;
        }
    }
}

bool gw_has_info_req(const gateway_t *gw, uint16_t src)
{
    if (!(gw->flags & GW_FLAG_ANNOUNCE)) {
        return false;
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == src && gw->sensors[i].info_req) {
            return true;
        }
    }
    return false;
}

bool gw_consume_info_req(gateway_t *gw, uint16_t src)
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == src && gw->sensors[i].info_req) {
            gw->sensors[i].info_req = false;
            return true;
        }
    }
    return false;
}

// --- joining & address allocation ---

void gw_forget_joining_mac(gateway_t *gw, const uint8_t mac[8])
{
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && !memcmp(gw->joining[i].mac, mac, 8)) {
            gw->joining[i].used = false;
        }
    }
}

void gw_forget_joining_short(gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && gw->joining[i].short_addr == short_addr) {
            gw->joining[i].used = false;
        }
    }
}

void gw_expire_joining(gateway_t *gw)
{
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && gw->now_ms - gw->joining[i].at_ms >= GW_PENDING_MS) {
            gw->joining[i].used = false;
        }
    }
}

bool gw_joining(const gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && gw->joining[i].short_addr == short_addr) {
            return true;
        }
    }
    return false;
}

// GW_FLAG_ROAM: whether the sensor on short_addr is this gateway's to answer (in its table, or joining it).
bool gw_owns(const gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == short_addr) {
            return true;
        }
    }
    return gw_joining(gw, short_addr);
}

// The short address of a sensor: one that is joining, else one in the table; -1 if neither.
int32_t gw_short_of(const gateway_t *gw, const uint8_t mac[8])
{
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && !memcmp(gw->joining[i].mac, mac, 8)) {
            return gw->joining[i].short_addr;
        }
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (!memcmp(gw->sensors[i].mac, mac, 8)) {
            return gw->sensors[i].short_addr;
        }
    }
    return -1;
}

static bool short_in_use(const gateway_t *gw, uint16_t addr)
{
    if (addr == 0 || addr > 0xFFFDu || addr == gw->short_addr) {
        return true;
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == addr) {
            return true;
        }
    }
    for (size_t i = 0; i < GW_MAX_JOINING; i++) {
        if (gw->joining[i].used && gw->joining[i].short_addr == addr) {
            return true;
        }
    }
    return false;
}

// The next free address after the highest one in use, within addr_first..addr_last, wrapping round.
int32_t gw_alloc_short_addr(const gateway_t *gw)
{
    uint16_t first = gw->addr_first;
    uint16_t last = gw->addr_last;
    uint32_t max_short = 0;
    for (size_t i = 0; i < gw->n_sensors; i++) {
        uint16_t a = gw->sensors[i].short_addr;
        if (a >= first && a <= last && a > max_short) {
            max_short = a;
        }
    }
    uint16_t cand = (uint16_t)(max_short == 0 || max_short >= last ? first : max_short + 1u);
    for (uint32_t tries = 0; tries <= (uint32_t)(last - first); tries++) {
        if (!short_in_use(gw, cand)) {
            return cand;
        }
        cand = cand >= last ? first : (uint16_t)(cand + 1u);
    }
    return -1;
}

// A report's sender is a sensor in the table: its short address and the MAC in the report both match one entry.
// Anything else (unpaired sensor, stock v1 zero-MAC) is dropped silently (stock-unknowns.md D8; #31).
gw_sensor_t *gw_paired(gateway_t *gw, uint16_t src, const uint8_t mac[8])
{
    static const uint8_t zero[8];
    if (!memcmp(mac, zero, 8)) {
        return NULL;
    }
    for (size_t i = 0; i < gw->n_sensors; i++) {
        if (gw->sensors[i].short_addr == src && !memcmp(gw->sensors[i].mac, mac, 8)) {
            return &gw->sensors[i];
        }
    }
    return NULL;
}

// --- pending downlink queue & dedup ring ---

static void expire_pending(gateway_t *gw)
{
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        if (!gw->pending[i].used) {
            continue;
        }
        uint32_t ttl = gw->pending[i].kind == PEND_DOWNLINK ? GW_DOWNLINK_MS : GW_PENDING_MS;
        if (gw->now_ms - gw->pending[i].queued_ms >= ttl) {
            gw->pending[i].used = false;
        }
    }
}

// A frame for dst's next data request. One per destination and kind: a second replaces the first.
gw_pending_t *gw_queue(gateway_t *gw, uint64_t dst, uint8_t kind)
{
    gw_pending_t *p = NULL;
    expire_pending(gw);
    for (size_t i = 0; i < GW_MAX_PENDING && !p; i++) {
        if (gw->pending[i].used && gw->pending[i].dst == dst && gw->pending[i].kind == kind) {
            p = &gw->pending[i];
        }
    }
    for (size_t i = 0; i < GW_MAX_PENDING && !p; i++) {
        if (!gw->pending[i].used) {
            p = &gw->pending[i];
        }
    }
    for (size_t i = 0; i < GW_MAX_PENDING && !p; i++) {  // full: one kept only to be sent again makes room
        if (gw->pending[i].sends) {
            p = &gw->pending[i];
        }
    }
    if (!p) {
        return NULL;
    }
    memset(p, 0, sizeof *p);
    p->used = true;
    p->dst = dst;
    p->kind = kind;
    p->order = gw->pending_order++;
    p->queued_ms = gw->now_ms;
    return p;
}

// The oldest pending frame for dst (protocol replies before generic PEND_DOWNLINK commands).
gw_pending_t *gw_next_pending(gateway_t *gw, uint64_t dst)
{
    gw_pending_t *oldest = NULL;
    expire_pending(gw);  // a stale frame is never delivered
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        gw_pending_t *p = &gw->pending[i];
        if (!p->used || p->dst != dst) {
            continue;
        }
        bool p_dl = p->kind == PEND_DOWNLINK;
        bool o_dl = oldest && oldest->kind == PEND_DOWNLINK;
        if (!oldest || (!p_dl && o_dl) || (p_dl == o_dl && time_before(p->order, oldest->order))) {
            oldest = p;
        }
    }
    return oldest;
}

bool gw_queue_downlink(gateway_t *gw, uint16_t short_addr, const uint8_t *pt, size_t len)
{
    if (!pt || !len || len > sizeof gw->pending[0].data) {
        return false;
    }
    expire_pending(gw);
    gw_pending_t *p = NULL;
    size_t n_downlink = 0;
    // Idempotent host retry: if an APP_OWS_CMD with the same seq is already queued for this sensor, replace it.
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        gw_pending_t *q = &gw->pending[i];
        if (!q->used || q->kind != PEND_DOWNLINK) {
            continue;
        }
        n_downlink++;
        if (!p && len >= 2 && q->dst == short_addr && q->len >= 2 &&
            ((pt[0] == APP_OWS_CMD && q->data[0] == APP_OWS_CMD && q->data[1] == pt[1]) ||
             (pt[0] == APP_OURS && pt[1] == SL_KEY && q->data[0] == APP_OURS && q->data[1] == SL_KEY))) {
            p = q;
        }
    }
    if (!p) {
        // Reserve 4 slots in gw->pending[] so 6 h sleepy-sensor downlinks cannot starve pairing or keypad replies.
        if (n_downlink >= GW_MAX_PENDING - 4) {
            return false;
        }
        for (size_t i = 0; i < GW_MAX_PENDING; i++) {
            if (!gw->pending[i].used) {
                p = &gw->pending[i];
                break;
            }
        }
    }
    if (!p) {
        return false;
    }
    memset(p, 0, sizeof *p);
    p->used = true;
    p->dst = short_addr;
    p->kind = PEND_DOWNLINK;
    p->order = gw->pending_order++;
    p->queued_ms = gw->now_ms;
    p->len = (uint8_t)len;
    memcpy(p->data, pt, len);
    return true;
}

void gw_cancel_downlinks(gateway_t *gw, uint16_t short_addr)
{
    for (size_t i = 0; i < GW_MAX_PENDING; i++) {
        if (gw->pending[i].used && gw->pending[i].kind == PEND_DOWNLINK && gw->pending[i].dst == short_addr) {
            gw->pending[i].used = false;
        }
    }
}

// GW_FLAG_DEDUP: whether this report (same sensor, same plaintext) went to the host lately; remembers it if not.
bool gw_seen_lately(gateway_t *gw, uint16_t src, const uint8_t *pt, size_t n)
{
    uint32_t crc = crc32_ieee(pt, n);
    size_t slot = 0;
    for (size_t i = 0; i < GW_DEDUP_ENTRIES; i++) {
        if (gw->seen[i].used && gw->seen[i].short_addr == src && gw->seen[i].crc == crc &&
            gw->now_ms - gw->seen[i].at_ms < GW_DEDUP_MS) {
            return true;
        }
    }
    for (size_t i = 0; i < GW_DEDUP_ENTRIES; i++) {  // a free entry, else the oldest
        if (!gw->seen[i].used) {
            slot = i;
            break;
        }
        if (time_before(gw->seen[i].at_ms, gw->seen[slot].at_ms)) {
            slot = i;
        }
    }
    gw->seen[slot].used = true;
    gw->seen[slot].short_addr = src;
    gw->seen[slot].crc = crc;
    gw->seen[slot].at_ms = gw->now_ms;
    return false;
}
