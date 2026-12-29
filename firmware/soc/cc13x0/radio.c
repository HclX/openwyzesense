#include "radio.h"

#include "clock.h"

#include <string.h>

#include "board.h"
#include "chip.h"
#ifdef OWS_COREDUMP
#include "coredump.h"
#endif
#include "phy_settings.h"
// clang-format off: a TI include path, not a division
#include DeviceFamily_constructPath(driverlib/rf_common_cmd.h)
#include DeviceFamily_constructPath(driverlib/rf_data_entry.h)
#if !(defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0)
#include DeviceFamily_constructPath(driverlib/aon_batmon.h)
#include DeviceFamily_constructPath(inc/hw_aon_batmon.h)
#endif
// clang-format on
#include <ti/drivers/dpl/HwiP.h>

// RX data entries: [2-byte length][PHR 2][MAC frame][RSSI 1][timestamp 4] per element (rxConf in phy_settings.c)
#define RX_ENTRIES               4
#define RX_ENTRY_DATA            (2 + 2 + RADIO_MAX_FRAME + 1 + 4)
#define RX_ENTRY_SIZE            ((sizeof(rfc_dataEntryGeneral_t) - 1 + RX_ENTRY_DATA + 3) & ~3u)
#define FRAME_FIFO               8      // frames waiting for the main loop (power of two)
#define RADIO_REOPEN_COOLDOWN_MS 5000u  // rate-limit failed radio_reopen() retries so !rf never tight-loops

static RF_Object rf_object;
static RF_Handle rf;
#if !(defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0)
static uint32_t tx_min_raw = UINT32_MAX;  // BATMON's lowest reading during the last frame (3.8 fixed-point V)
#endif
static RF_CmdHandle rx_cmd;
static bool rx_on;
static bool rx_wanted;          // caller wants RX active (radio_rx_start vs radio_rx_stop)
static volatile bool rx_ended;  // the receive command has ended (stopped, aborted, cancelled): rx_callback
static bool rx_aborted;         // rx_stop_ended() escalated to hard CMD_ABORT: RF core needs full reopen (#104)
static volatile bool rf_error;  // RF driver reported RF_EventError (e.g. ERROR_SYNTH_PROG): reopen on next check
static uint32_t tx_stuck;       // transmits the radio core never finished (#85), since the start
#ifdef OWS_RADIO_KEEP_AWAKE
static bool rf_power_mgmt_off;  // RF_PowerConstraintDisallow held on always-on gateways (#231)
#endif
static uint32_t last_rx_total;  // nRxOk + nRxNok at the last radio_rx_check()
static uint8_t quiet_checks;    // consecutive radio_rx_check() calls with zero RX activity
static bool reopen_failed;      // last radio_reopen() left rf == NULL; rate-limit retries
static uint32_t reopen_fail_at;
static uint8_t rx_buf[RX_ENTRIES * RX_ENTRY_SIZE] __attribute__((aligned(4)));
static dataQueue_t rx_queue;
static rfc_dataEntryGeneral_t *rx_current;
static rfc_propRxOutput_t rx_stats;

static radio_frame_t fifo[FRAME_FIFO];
static volatile uint32_t fifo_head, fifo_tail, overruns;

// The stock settings send and store packets MSB first (formatConf.bMsbFirst, which the PHR needs), but the
// 802.15.4g PSDU goes LSB first: every PSDU byte reaches us bit-reversed, and has to leave that way.
static void reverse_bits(uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint32_t v = b[i];
        __asm__("rbit %0, %1" : "=r"(v) : "r"(v));
        b[i] = (uint8_t)(v >> 24);
    }
}

static void rx_queue_init(void)
{
    for (int i = 0; i < RX_ENTRIES; i++) {
        rfc_dataEntryGeneral_t *e = (rfc_dataEntryGeneral_t *)(rx_buf + i * RX_ENTRY_SIZE);
        e->pNextEntry = rx_buf + ((i + 1) % RX_ENTRIES) * RX_ENTRY_SIZE;
        e->status = DATA_ENTRY_PENDING;
        e->config.type = DATA_ENTRY_TYPE_GEN;
        e->config.lenSz = 2;
        e->length = RX_ENTRY_DATA;
    }
    rx_queue.pCurrEntry = rx_buf;
    rx_queue.pLastEntry = NULL;  // circular
    rx_current = (rfc_dataEntryGeneral_t *)rx_buf;
}

// RF driver callback (software interrupt context): move finished entries into the FIFO.
// Always drain rx_current even when RF_EventCmdStopped / RF_EventLastCmdDone masked out RF_EventRxEntryDone (#104).
static void rx_callback(RF_Handle h, RF_CmdHandle ch, RF_EventMask e)
{
    (void)h;
    if (ch == rx_cmd && (e & (RF_EventLastCmdDone | RF_EventCmdCancelled | RF_EventCmdAborted | RF_EventCmdStopped))) {
        rx_ended = true;  // only the current receive command's end counts, not a late event of an earlier one
    }
    while (rx_current->status == DATA_ENTRY_FINISHED) {
        const uint8_t *d = &rx_current->data;
        uint16_t n = (uint16_t)(d[0] | d[1] << 8);  // element length: PHR + frame + RSSI + timestamp
        if (n >= 2 + 1 + 4 && n - 2 - 1 - 4 <= RADIO_MAX_FRAME) {
            if (fifo_head - fifo_tail < FRAME_FIFO) {
                radio_frame_t *f = &fifo[fifo_head % FRAME_FIFO];
                f->len = (uint8_t)(n - 2 - 1 - 4);
                memcpy(f->frame, d + 2 + 2, f->len);
                reverse_bits(f->frame, f->len);
                f->rssi = (int8_t)d[2 + 2 + f->len];
                memcpy(&f->rat_time, d + 2 + 2 + f->len + 1, 4);
                fifo_head++;
                clock_wake();
            } else {
                overruns++;
            }
        }
        rx_current->status = DATA_ENTRY_PENDING;
        rx_current = (rfc_dataEntryGeneral_t *)rx_current->pNextEntry;
    }
}

static void rf_err_cb(RF_Handle h, RF_CmdHandle ch, RF_EventMask e)
{
    (void)h, (void)ch;
    if (e & RF_EventError) {
        rf_error = true;
    }
}

static bool fs_run_ok(void)
{
    phy_cmd_fs.status = 0x0000;
    RF_CmdHandle h = RF_postCmd(rf, (RF_Op *)&phy_cmd_fs, RF_PriorityNormal, NULL, 0);
    if (h < 0) {
        return false;
    }
    const volatile uint16_t *status = &phy_cmd_fs.status;
    uint32_t t0 = clock_now_ms();
    while (*status < 0x0400 && (uint32_t)(clock_now_ms() - t0) <= 100u) {
    }
    if (*status < 0x0400) {
        RF_cancelCmd(rf, h, 0);
        t0 = clock_now_ms();
        while (*status < 0x0400 && (uint32_t)(clock_now_ms() - t0) <= 20u) {
        }
        if (*status < 0x0400) {
#ifdef OWS_COREDUMP
            coredump_save_and_reset(COREDUMP_REASON_FS_STUCK, NULL);
#else
            chip_reset();  // wedged CPE ignored abort: RF_pendCmd / RF_close would hang forever
#endif
        }
    }
    return (RF_pendCmd(rf, h, RF_EventLastCmdDone) & RF_EventLastCmdDone) &&
           *status == 0x0400;  // DONE_OK (RF_EventLastCmdDone is also set on ERROR_SYNTH_PROG)
}

static void radio_close(void)
{
    if (!rf) {
        return;
    }
#ifdef OWS_RADIO_KEEP_AWAKE
    if (rf_power_mgmt_off) {
        // Release RF_PowerConstraintDisallow before RF_close(), otherwise RF_ratReleaseChannels() blocks
        // power-down and RF_close() waits forever on semSync.
        uint32_t enable = 1u;
        (void)RF_control(rf, RF_CTRL_SET_POWER_MGMT, &enable);
        rf_power_mgmt_off = false;
    }
#endif
    RF_close(rf);
    rf = NULL;
}

bool radio_init(void)
{
    RF_Params params;
    radio_close();
    rx_on = false;
    rx_wanted = false;
    rx_ended = false;
    rx_aborted = false;
    rf_error = false;
    quiet_checks = 0;
    last_rx_total = (uint32_t)rx_stats.nRxOk + rx_stats.nRxNok;
    RF_Params_init(&params);
    params.nInactivityTimeout = 2000;  // µs: with nothing to do (a sensor between events), the RF core
                                       // powers down; a gateway never stops receiving, so never
    params.pErrCb = rf_err_cb;
    rf = RF_open(&rf_object, &phy_mode, (RF_RadioSetup *)&phy_cmd_setup, &params);
    if (!rf) {
        return false;
    }
#ifdef OWS_RADIO_KEEP_AWAKE
    // Always sync RAT to RTC on every RF core power-down: TI's RF_corePowerDown() truncates AON_RTC to 32-bit
    // SUBSEC (1.0 s wrap) and skips CMD_SYNC_STOP_RAT when frac(T_active) < 10.24 ms (#231). On Wyze dongles
    // running uncalibrated RCOSC_LF (~-4.6%), skipping it leaves rat0 stale by > 400 ms after ~9 s active.
    // Also keep RFCORE powered so TRIG_ABSTIME (gap_us=33500) keeps RF_getCurrentTime() on hardware 4 MHz RAT.
    uint32_t zero = 0u;
    (void)RF_control(rf, RF_CTRL_SET_RAT_RTC_ERR_TOL_VAL, &zero);
    (void)RF_control(rf, RF_CTRL_SET_POWER_MGMT, &zero);
    rf_power_mgmt_off = true;
#endif
    if (!fs_run_ok()) {
        radio_close();
        return false;
    }
    rf_error = false;  // clear any PG2.1 setup-chained CMD_FS errata flag once explicit CMD_FS succeeded
    return true;
}

// Close and reopen the RF handle so PRCM_DOMAIN_RFCORE powers down and reloads CMD_PROP_RADIO_DIV_SETUP + patches
// (#104: a hard CMD_ABORT mid-FCS under sl_longrange can leave the demodulator deaf while CMD_FS still succeeds).
static bool radio_reopen(void)
{
    if (radio_init()) {
        reopen_failed = false;
        return true;
    }
    reopen_failed = true;
    reopen_fail_at = clock_now_ms();
    return false;
}

static bool radio_ensure_open(void)
{
    if (rf) {
        return true;
    }
    if (reopen_failed && (uint32_t)(clock_now_ms() - reopen_fail_at) < RADIO_REOPEN_COOLDOWN_MS) {
        return false;
    }
    return radio_reopen();
}

bool radio_rx_start(void)
{
    rx_wanted = true;
    if (!radio_ensure_open()) {
        return false;
    }
    if (rx_on && !rx_ended) {
        return true;
    }
    rx_queue_init();
    phy_cmd_rx.status = 0;
    phy_cmd_rx.maxPktLen = RADIO_MAX_FRAME;  // cap at 127 B at runtime so false syncs cannot hold RX for ~1.6 s (#104)
    phy_cmd_rx.pQueue = &rx_queue;
    phy_cmd_rx.pOutput = (uint8_t *)&rx_stats;
    phy_cmd_rx.pktConf.bRepeatOk = 1;  // keep receiving after each frame
    phy_cmd_rx.pktConf.bRepeatNok = 1;
    phy_cmd_rx.endTrigger.triggerType = TRIG_NEVER;
    uintptr_t key = HwiP_disable();
    rx_ended = false;
    rx_cmd = RF_postCmd(rf, (RF_Op *)&phy_cmd_rx, RF_PriorityNormal, rx_callback,
                        RF_EventRxEntryDone | RF_EventLastCmdDone | RF_EventCmdCancelled | RF_EventCmdAborted |
                            RF_EventCmdStopped);
    rx_on = rx_cmd >= 0;
    HwiP_restore(key);
    return rx_on;
}

// True once the receive command has ended, within max_ms (AON-RTC clock_now_ms: immune to stalled RFCORE RAT).
static bool rx_wait_ended(uint32_t max_ms)
{
    uint32_t t0 = clock_now_ms();
    while (!rx_ended && (uint32_t)(clock_now_ms() - t0) <= max_ms) {
    }
    return rx_ended;
}

// The receiver stopped gracefully (a frame being received is finished first) and waited for until its command has
// ended, before anything else is given to the radio. #85: a hard abort followed at once by a transmit (posted while
// the receive command had not ended yet) now and then left the transmit ACTIVE for hours without it ever going on
// the air. #104: at sl_longrange 5 kbit/s (1.6 ms/byte), a max 127 B frame takes ~225 ms post-sync, so wait 250 ms
// before escalating to hard CMD_ABORT (which can wedge the sl_longrange demodulator if it lands mid-FCS).
static bool rx_stop_ended(void)
{
    if (!rf || !rx_on) {
        rx_on = false;
        return true;
    }
    RF_cancelCmd(rf, rx_cmd, 1);  // 1: stop gracefully
    bool ended = rx_wait_ended(250u);
    if (!ended) {
        rx_aborted = true;
        RF_cancelCmd(rf, rx_cmd, 0);  // 0: abort
        ended = rx_wait_ended(10u);
    }
    rx_on = false;
    return ended;
}

void radio_rx_stop(void)
{
    rx_wanted = false;
    if (!rx_stop_ended()) {
        // A wedged RX command ignored even hard CMD_ABORT (nSeqPost != nSeqDone), so RF_close() would hang
        // forever in RF_pendCmd(WAIT_FOREVER) with RFCORE drawing ~6 mA: restart via boot selector instead.
#ifdef OWS_COREDUMP
        coredump_save_and_reset(COREDUMP_REASON_RX_STOP_RX, NULL);
#else
        chip_reset();
#endif
    }
    if (rx_aborted || rf_error) {
        // Close the RF handle so PRCM_DOMAIN_RFCORE powers off immediately (0 uA in standby) without running
        // a ~12 mA CMD_FS reopen right before sleep; radio_ensure_open() reopens lazily on the next TX/RX.
        radio_close();
        rx_aborted = false;
        rf_error = false;
        reopen_failed = false;
    }
}

// #85 / #104: verify the receiver is alive without disrupting an actively receiving radio. When quiet, run a graceful
// stop + CMD_FS; if a hard CMD_ABORT or RF_EventError occurred, or RX has been silent for 5 consecutive checks, power-
// cycle PRCM_DOMAIN_RFCORE via radio_reopen() so patches and radio setup reload cleanly.
bool radio_rx_check(void)
{
    if (!rf) {
        return radio_ensure_open() && radio_rx_start();
    }
    uint32_t cur_total = (uint32_t)rx_stats.nRxOk + rx_stats.nRxNok;
    if (rx_on && !rx_ended && !rx_aborted && !rf_error && cur_total != last_rx_total) {
        last_rx_total = cur_total;
        quiet_checks = 0;
        return true;
    }
    if (!rx_stop_ended()) {
        return false;
    }
    bool need_reopen = rx_aborted || rf_error;
    if (cur_total != last_rx_total) {
        last_rx_total = cur_total;
        quiet_checks = 0;
    } else if (++quiet_checks >= 5u) {
        quiet_checks = 0;
        need_reopen = true;
    }
    if (need_reopen) {
        if (!radio_reopen()) {
            return false;
        }
    } else if (!fs_run_ok()) {
        if (!radio_reopen()) {
            return false;
        }
    }
    return radio_rx_start();
}


bool radio_poll(radio_frame_t *out)
{
    if (rf && rx_wanted &&
        (!rx_on || rx_ended)) {  // the receive command ended by itself or failed to restart: receiving again
        rx_on = false;
        (void)radio_rx_start();
    }
    if (fifo_tail == fifo_head) {
        return false;
    }
    *out = fifo[fifo_tail % FRAME_FIFO];
    fifo_tail++;
    return true;
}

uint32_t radio_overruns(void)
{
    return overruns;
}

uint32_t radio_tx_stuck(void)
{
    return tx_stuck;
}

void radio_set_tx_power(uint16_t tx_power)
{
    uint16_t p = tx_power ? tx_power : RADIO_TX_POWER_14DBM;
    phy_cmd_setup.txPower = p;
    if (rf) {
        rfc_CMD_SET_TX_POWER_t cmd = {
            .commandNo = CMD_SET_TX_POWER,
            .txPower = p,
        };
        (void)RF_runImmediateCmd(rf, (uint32_t *)&cmd);
    }
}

bool radio_tx(const uint8_t *frame, size_t len, uint32_t gap_us)
{
    static uint32_t last_start;  // radio timer (4 MHz) at the start of the previous frame
    // PHR (FACTS.md §2): 4-byte FCS, whitening on, length incl. FCS; the radio appends the FCS. The radio
    // sends the 16-bit header low byte first, so it goes in little-endian (found with the SDR, test_hw_tx.py).
    static uint8_t tx_buf[2 + RADIO_MAX_FRAME];
    uint16_t phr = (uint16_t)(1u << 11 | (len + 4));
    bool ok;
    if (len > RADIO_MAX_FRAME) {
        return false;
    }
    if (!radio_ensure_open()) {
        return false;
    }
    tx_buf[0] = (uint8_t)phr;
    tx_buf[1] = (uint8_t)(phr >> 8);
    memcpy(tx_buf + 2, frame, len);
    reverse_bits(tx_buf + 2, len);
    phy_cmd_tx.pktLen = (uint16_t)(2 + len);
    phy_cmd_tx.pPkt = tx_buf;
    rx_wanted = false;
    if (!rx_stop_ended()) {  // the receiver: stopped for the frame, on again after it
#ifdef OWS_COREDUMP
        coredump_save_and_reset(COREDUMP_REASON_RX_STOP_TX, NULL);
#else
        chip_reset();  // wedged CPE ignored CMD_ABORT: RF_close() would hang in RF_pendCmd
#endif
    }
    if (gap_us) {
        last_start += gap_us * 4;
        phy_cmd_tx.startTrigger.triggerType = TRIG_ABSTIME;
        phy_cmd_tx.startTrigger.pastTrig = 1;  // already late: start now
        phy_cmd_tx.startTime = last_start;
    } else {
        phy_cmd_tx.startTrigger.triggerType = TRIG_NOW;
        last_start = RF_getCurrentTime();
    }
#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
    // Boosted boards measure the raw cell via AUXADC while the PA is active (VDDS stays regulated at ~3.56 V).
    (void)board_battery_adc_tx(0);
    phy_cmd_tx.status = 0x0000;
    RF_CmdHandle h = RF_postCmd(rf, (RF_Op *)&phy_cmd_tx, RF_PriorityNormal, NULL, 0);
    if (h >= 0) {
        const volatile uint16_t *status = &phy_cmd_tx.status;
        uint32_t t0 = clock_now_ms();
        while (*status < 0x0400 && (uint32_t)(clock_now_ms() - t0) <= 400u) {  // < DONE_OK; at most 400 ms
            if (*status == 0x0002) {                                           // ACTIVE
                (void)board_battery_adc_tx(1);
            }
        }
        (void)board_battery_adc_tx(2);
#else
    // the battery under load (#75): BATMON measures continuously while the frame is on the air (status ACTIVE: the
    // PA on; a report is ~86 ms), and the lowest reading is kept. The CPU stays busy meanwhile (~1-2 mA beside the
    // radio's 13-20 mA); BATMON goes back to its usual 32-cycle period after
    (void)chip_battery_mv();  // BATMON on
    tx_min_raw = UINT32_MAX;
    phy_cmd_tx.status = 0x0000;  // IDLE: the RF driver dispatches it after RF_postCmd returns; until then the field
                                 // still held the last frame's result (DONE), and the loop below saw it as done
    RF_CmdHandle h = RF_postCmd(rf, (RF_Op *)&phy_cmd_tx, RF_PriorityNormal, NULL, 0);
    if (h >= 0) {
        uint32_t meascfg = HWREG(AON_BATMON_BASE + AON_BATMON_O_MEASCFG);
        HWREG(AON_BATMON_BASE + AON_BATMON_O_MEASCFG) = AON_BATMON_MEASCFG_PER_CONT;
        // BAT always holds the latest measurement: read it all along (BATUPD, AONBatMonNewBatteryMeasureReady(), flags
        // only a reading that differs from the last, so a frame right after another, at the same level, read nothing)
        const volatile uint16_t *status = &phy_cmd_tx.status;
        uint32_t t0 = clock_now_ms();
        while (*status < 0x0400 && (uint32_t)(clock_now_ms() - t0) <= 400u) {  // < DONE_OK; at most 400 ms
            if (*status == 0x0002) {                                           // ACTIVE
                uint32_t v = AONBatMonBatteryVoltageGet();
                if (v < tx_min_raw) {
                    tx_min_raw = v;
                }
            }
        }
        HWREG(AON_BATMON_BASE + AON_BATMON_O_MEASCFG) = meascfg;
#endif
        if (*status < 0x0400) {
            // the radio core never finished it (#85: a beacon stuck ACTIVE for hours, RF_pendCmd waiting with it):
            // aborted; if the core does not answer even that, a restart, whose start-up resets the RF core (board.c)
            tx_stuck++;
            RF_cancelCmd(rf, h, 0);
            t0 = clock_now_ms();
            while (*status < 0x0400 && (uint32_t)(clock_now_ms() - t0) <= 20u) {
            }
            if (*status < 0x0400) {
#ifdef OWS_COREDUMP
                coredump_save_and_reset(COREDUMP_REASON_TX_STUCK, NULL);
#else
                chip_reset();
#endif
            }
        }
        ok = RF_pendCmd(rf, h, RF_EventLastCmdDone) & RF_EventLastCmdDone;  // the command has ended: no wait
    } else {
        ok = false;
    }
    if (rx_aborted) {
        (void)radio_reopen();
    } else if (rf_error) {
        rf_error = false;
        if (!fs_run_ok()) {
            (void)radio_reopen();
        }
    }
    return radio_rx_start() && ok;
}

uint32_t radio_tx_min_mv(void)
{
#if defined(BOARD_BATTERY_ADC_DIO) && BOARD_BATTERY_ADC_DIO >= 0
    return board_battery_adc_tx(2);
#else
    return tx_min_raw == UINT32_MAX ? 0 : (tx_min_raw * 1000u) >> 8;  // 3.8 fixed-point volts
#endif
}
