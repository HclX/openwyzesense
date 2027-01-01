// Gateway coordinator application (common/gateway.c) on the hardware interface (hal/).
#include "gateway_app.h"

#include <string.h>

#include "board.h"
#include "build_info.h"
#include "ccfg.h"
#include "chip.h"
#include "clock.h"
#ifdef OWS_COREDUMP
#include "coredump.h"
#include "endian.h"
#endif
#include "nv_page.h"
#include "radio.h"
#include "uart.h"

#define RADIO_CHECK_MS 60000u  // #85: the receiver stopped and started again, once a minute

// Identity. 0 = derive from the chip's IEEE address. Set at build time with -DOWS_PAN=... -DOWS_SHORT=...
#ifndef OWS_PAN
#define OWS_PAN 0
#endif
#ifndef OWS_SHORT
#define OWS_SHORT 0
#endif
#ifndef OWS_PASSIVE
#define OWS_PASSIVE 0
#endif

#ifndef OWS_DEBUG
#define OWS_DEBUG 0
#endif
// Debug builds only (not a stock command): a MAC frame (no FCS) handed to the gateway as if received, to make
// it transmit on demand. Payload: rssi (int8, dBm), frame.
#define HOST_DEBUG_INJECT 0x43F0
// Debug builds only: drop the next `count` frames for bench weak-link testing (#237), under HOST_OWS_CMD (0x53F0)
// sub-command OWS_SUB_DEBUG_DROP (0xF1) so the CH554 USB-HID bridge forwards it reliably.
// Payload: [0xF1[, kind(1), count(1)]] where kind: 0=off, 1=TX SL_SESSION, 2=TX ACK(FP=1), 3=RX SL_HELLO,
//          4=RX SL_FRAME.
// Reply:   0x53F1 [0xF1, kind(1), left(1)].

#if OWS_DEBUG
#include "mac154.h"
#include "seclink.h"
#include "wyze_app.h"

static uint8_t dbg_drop_kind;
static uint8_t dbg_drop_left;

static bool dbg_match_app_sub(const uint8_t *frame, size_t len, uint8_t sub)
{
    mac_frame_t m;
    if (!mac_parse(frame, len, &m) || m.type != MAC_DATA || m.payload_len < 16 || m.payload_len % 16) {
        return false;
    }
    uint8_t pt[16];
    aes128_ecb_decrypt(app_key, m.payload, pt, 16);
    return pt[0] == APP_OURS && pt[1] == sub;
}

static bool dbg_should_drop_tx(const uint8_t *frame, size_t len)
{
    if (!dbg_drop_left) {
        return false;
    }
    bool hit = (dbg_drop_kind == 1 && dbg_match_app_sub(frame, len, SL_SESSION)) ||
               (dbg_drop_kind == 2 && len == 3 && (frame[0] & 7u) == MAC_ACK && (frame[0] & (1u << 4)));
    if (hit) {
        dbg_drop_left--;
    }
    return hit;
}

static bool dbg_should_drop_rx(const uint8_t *frame, size_t len)
{
    if (!dbg_drop_left) {
        return false;
    }
    bool hit = (dbg_drop_kind == 3 && dbg_match_app_sub(frame, len, SL_HELLO)) ||
               (dbg_drop_kind == 4 && dbg_match_app_sub(frame, len, SL_FRAME));
    if (hit) {
        dbg_drop_left--;
    }
    return hit;
}
#endif

// A mains-powered gateway: frames and host bytes wake it; this is only for gw_tick's own timers
#define TICK_MS          10
#define GW_SCAN_BLINK_MS 300   // stock ledBlinkToggle period during pairing scan mode (stock_gateway.c:37)
#define GW_RX_PULSE_MS   50    // brief activity dip on valid RF frame reception
#define RADIO_RETRY_MS   1000  // a radio that failed to start is tried again this often; the host link runs meanwhile

static void radio_send(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
    const gateway_app_t *a = ctx;
#if OWS_PASSIVE
    (void)a, (void)frame, (void)len, (void)gap_us;
#else
    if (a->radio_ok) {
#if OWS_DEBUG
        if (dbg_should_drop_tx(frame, len)) {
            return;
        }
#endif
        radio_tx(frame, len, gap_us);
    }
#endif
}

static void host_send(void *ctx, const uint8_t *pkt, size_t len)
{
    (void)ctx;
    uart_write(pkt, len);
}

// OWS_SUB_CCFG (gateway.h): the chip's CCFG against the one built in (hal/ccfg.h)
static int ccfg(void *ctx, bool write)
{
    (void)ctx;
    uint8_t want[CCFG_SIZE];
    if (write) {
        return ccfg_restore();
    }
    ccfg_merge(ccfg_builtin(), ccfg_current(), want);
    if (!ccfg_is_safe(want, NULL)) {
        return CCFG_NOT_SAFE;
    }
    return memcmp(ccfg_current(), want, CCFG_SIZE) ? 0 : CCFG_ALREADY_RIGHT;
}

#ifdef OWS_COREDUMP
static void send_coredump_rsp(const uint8_t *payload, size_t len)
{
    uint8_t pkt[HOST_MAX_PACKET];
    size_t n = host_build(pkt, HOST_OWS_RSP, payload, len, true);
    if (n) {
        uart_write(pkt, n);
    }
}

static void handle_coredump_cmd(const uint8_t *p, uint16_t len, uint32_t now_ms)
{
    uint8_t ack[8];
    size_t ack_n = host_build_ack(ack, HOST_OWS_CMD, true);
    if (ack_n) {
        uart_write(ack, ack_n);
    }
    if (len < 2) {
        return;
    }
    uint8_t op = p[1];
    uint8_t rsp[OWS_MAX_PAYLOAD];
    rsp[0] = OWS_SUB_COREDUMP;
    rsp[1] = op;
    if (op == COREDUMP_OP_INFO) {
        coredump_hdr_t h;
        if (!coredump_present(&h)) {
            rsp[2] = coredump_is_erased() ? COREDUMP_INFO_EMPTY : COREDUMP_INFO_DIRTY;
            send_coredump_rsp(rsp, 3);
            return;
        }
        rsp[2] = COREDUMP_INFO_PRESENT;
        rsp[3] = h.version;
        rsp[4] = h.reason;
        rsp[5] = h.reset_source;
        ows_put_be32(rsp + 6, h.total_len);
        ows_put_be32(rsp + 10, h.sram_len);
        ows_put_be32(rsp + 14, h.sram_crc32);
        ows_put_be32(rsp + 18, h.uptime_ms);
        ows_put_be64(rsp + 22, h.build_id);
        ows_put_be32(rsp + 30, h.regs[13]);  // sp
        ows_put_be32(rsp + 34, h.regs[15]);  // pc
        ows_put_be32(rsp + 38, h.regs[14]);  // lr
        ows_put_be32(rsp + 42, h.cfsr);
        ows_put_be32(rsp + 46, h.hfsr);
        ows_put_be32(rsp + 50, h.rfc_cmdsta);
        send_coredump_rsp(rsp, 54);
    } else if (op == COREDUMP_OP_READ) {
        if (len < 7) {
            rsp[2] = COREDUMP_ST_RANGE;
            ows_put_be32(rsp + 3, 0);
            send_coredump_rsp(rsp, 7);
            return;
        }
        uint32_t off = ows_get_be32(p + 2);
        uint8_t req_len = p[6];
        ows_put_be32(rsp + 3, off);
        if (!coredump_present(NULL)) {
            rsp[2] = COREDUMP_ST_EMPTY;
            send_coredump_rsp(rsp, 7);
            return;
        }
        if (req_len == 0 || req_len > COREDUMP_MAX_READ || off >= COREDUMP_TOTAL_LEN) {
            rsp[2] = COREDUMP_ST_RANGE;
            send_coredump_rsp(rsp, 7);
            return;
        }
        size_t n = coredump_read(off, rsp + 7, req_len);
        rsp[2] = n ? COREDUMP_ST_OK : COREDUMP_ST_FAIL;
        send_coredump_rsp(rsp, 7 + n);
    } else if (op == COREDUMP_OP_CLEAR) {
        bool force = len >= 3 && p[2] != 0;
        rsp[2] = coredump_clear(force, now_ms);
        send_coredump_rsp(rsp, 3);
    }
}
#endif

static bool sbl(void *ctx, bool enter)
{
    gateway_app_t *a = ctx;
    if (board_usb_hid() || !chip_can_enter_sbl()) {
        return false;
    }
    if (!enter) {
        return true;
    }
    uart_flush();
    a->in_sbl = chip_enter_sbl();
    return a->in_sbl;
}

// The receiver on; on failure the error LED, and another try after RADIO_RETRY_MS (the host link runs regardless)
static void radio_start(gateway_app_t *a)
{
    a->radio_ok = radio_init() && radio_rx_start();
    a->radio_retry_ms = clock_now_ms() + RADIO_RETRY_MS;
    board_led(BOARD_LED_ERROR, !a->radio_ok);
    board_led(BOARD_LED_OK, a->radio_ok);
}

static void init_gateway(gateway_app_t *a)
{
    static const char hex[] = "0123456789ABCDEF";
    gw_io_t io = {radio_send, host_send, ccfg, a, sbl};
    uint64_t ieee = chip_ieee();
    uint8_t mac[8] = {'7', '7'};  // stock MACs start with 77
    uint16_t pan = OWS_PAN ? OWS_PAN : (uint16_t)(ieee ^ ieee >> 16);
    uint16_t addr = OWS_SHORT ? OWS_SHORT : (uint16_t)(ieee >> 32 ^ ieee >> 48);
    if (pan == 0xFFFF) {
        pan = 0x0001;  // 0xFFFF is broadcast
    }
    for (int i = 0; i < 6; i++) {
        mac[2 + i] = (uint8_t)hex[(ieee >> (20 - 4 * i)) & 15];
    }
    board_mac(mac);  // a Wyze sensor board keeps its own MAC in its CCFG: that one
    gw_init(&a->gw, pan, addr, ieee, mac, &io);
    a->gw.usb_hid = board_usb_hid();
    a->gw.build_info = &build_info;  // what OWS_SUB_BUILD_INFO answers (#76)
    a->gw.build_info_len = sizeof build_info;
    // the network and sensor table from the NV page (our format: docs/design/nv-format.md; a stock dongle's is carried over
    // by tools/nv_json.py or tools/gwsync.py); else ours, saved there.
    // A build-time identity (OWS_PAN) wins over the page in RAM without rewriting NV on every boot (#23).
    bool have = nv_page_open(&a->nv) && gw_load(&a->gw, &a->nv);
    if (!have) {
        a->gw.pan = pan, a->gw.short_addr = addr, a->gw.ext = ieee;
        gw_save_network(&a->gw);
    } else if (OWS_PAN) {
        a->gw.pan = pan, a->gw.short_addr = addr, a->gw.ext = ieee;
    }
}

void gateway_app_init(gateway_app_t *a)
{
    memset(a, 0, sizeof *a);
#if OWS_DEBUG
    dbg_drop_kind = 0;
    dbg_drop_left = 0;
#endif
#ifdef OWS_COREDUMP
    coredump_init();
#endif
    host_rx_init(&a->host_rx);
    init_gateway(a);
    board_keep_awake();  // the host link and the receiver never sleep
    a->now_ms = clock_now_ms();
    radio_start(a);
    a->radio_check_ms = a->now_ms + RADIO_CHECK_MS;
    // the time asked for from the start, as the stock dongle does (0x5332 right after its boot): a gateway restarted
    // behind its host's back (the watchdog, the radio recovery, #85) fixes its clock without a new handshake
    a->gw.time_req_armed = true;
    a->gw.next_time_req_ms = a->gw.now_ms + 300;
    uint8_t boot_p[3] = {OWS_SUB_GW_BOOT, chip_reset_source(), a->radio_ok ? 1u : 0u};
    uint8_t pkt[16];
    size_t n = host_build(pkt, HOST_OWS_RSP, boot_p, sizeof boot_p, true);
    if (n) {
        uart_write(pkt, n);
    }
}

uint32_t gateway_app_step(gateway_app_t *a)
{
    radio_frame_t f;
    host_pkt_t pkt;
    uint8_t c;

    if (a->in_sbl) {
        return UINT32_MAX;
    }
    // the host link always runs (#70): a radio that failed to start only leaves the gateway deaf and mute
    uint32_t now = clock_now_ms();
    if (!a->radio_ok && (int32_t)(now - a->radio_retry_ms) >= 0) {
        radio_start(a);
    }
    if (a->radio_ok && (int32_t)(now - a->radio_check_ms) >= 0) {
        a->radio_check_ms = now + RADIO_CHECK_MS;
        if (!radio_rx_check()) {
#ifdef OWS_COREDUMP
            coredump_save_and_reset(COREDUMP_REASON_RX_CHECK, NULL);
#else
            chip_reset();  // a frozen radio core (#85): the restart resets it (board.c)
#endif
        }
    }
    bool got_rf = false;
    while (a->radio_ok && radio_poll(&f)) {
#if OWS_DEBUG
        if (dbg_should_drop_rx(f.frame, f.len)) {
            got_rf = true;
            continue;
        }
#endif
        gw_rx(&a->gw, f.frame, f.len, f.rssi);
        got_rf = true;
    }
    while (!a->in_sbl && uart_getc(&c)) {
        if (!host_rx_feed(&a->host_rx, c, &pkt)) {
            continue;
        }
        if (OWS_DEBUG && pkt.cmd == HOST_DEBUG_INJECT && pkt.len > 1) {
            uint8_t frame[RADIO_MAX_FRAME];
            size_t n = (size_t)(pkt.len - 1) < sizeof frame ? (size_t)(pkt.len - 1) : sizeof frame;
            int8_t rssi = (int8_t)pkt.payload[0];
            memcpy(frame, pkt.payload + 1, n);  // pkt points into host_rx, which gw_rx may not touch
            gw_rx(&a->gw, frame, n, rssi);
            continue;
        }
#if OWS_DEBUG
        if (pkt.cmd == HOST_OWS_CMD && pkt.len >= 1 && pkt.payload[0] == OWS_SUB_DEBUG_DROP) {
            uint8_t ack[8];
            size_t ack_n = host_build_ack(ack, HOST_OWS_CMD, true);
            if (ack_n) {
                uart_write(ack, ack_n);
            }
            if (pkt.len >= 3) {
                dbg_drop_kind = pkt.payload[1];
                dbg_drop_left = dbg_drop_kind ? pkt.payload[2] : 0;
            }
            uint8_t rsp[3] = {OWS_SUB_DEBUG_DROP, dbg_drop_kind, dbg_drop_left};
            uint8_t out[16];
            size_t rsp_n = host_build(out, HOST_OWS_RSP, rsp, sizeof rsp, true);
            if (rsp_n) {
                uart_write(out, rsp_n);
            }
            continue;
        }
#endif
#ifdef OWS_COREDUMP
        if (pkt.cmd == HOST_OWS_CMD && pkt.len >= 1 && pkt.payload[0] == OWS_SUB_COREDUMP) {
            handle_coredump_cmd(pkt.payload, pkt.len, now);
            continue;
        }
#endif
        // the packet where it starts: host_rx_feed finds it after stray bytes too (#39); header 5 + checksum 2
        gw_host(&a->gw, pkt.payload - 5, pkt.len + 7);
    }
    if (a->in_sbl) {
        return UINT32_MAX;
    }
    // the dongle clock runs on from the host's last time sync (0 until then, like the stock dongle)
    if (a->gw.clock_ms) {
        a->gw.clock_ms += now - a->now_ms;
    }
    a->now_ms = now;
    gw_tick(&a->gw, now);
    if (got_rf) {
        a->rx_pulsing = true;
        a->rx_pulse_until = now + GW_RX_PULSE_MS;
    }
    if (a->rx_pulsing && (int32_t)(now - a->rx_pulse_until) >= 0) {
        a->rx_pulsing = false;
    }
    if (!a->radio_ok) {
        return TICK_MS;  // the error LED stays on
    }
    if (a->gw.permit) {
        if (!a->scan_was_on) {
            a->scan_was_on = true;
            a->scan_led_on = false;
            a->scan_next_ms = now + GW_SCAN_BLINK_MS;
        } else {
            while ((int32_t)(now - a->scan_next_ms) >= 0) {
                a->scan_led_on = !a->scan_led_on;
                a->scan_next_ms += GW_SCAN_BLINK_MS;
            }
        }
        board_led(BOARD_LED_OK, a->rx_pulsing ? !a->scan_led_on : a->scan_led_on);
    } else {
        a->scan_was_on = false;
        board_led(BOARD_LED_OK, !a->rx_pulsing);
    }
    return TICK_MS;
}
