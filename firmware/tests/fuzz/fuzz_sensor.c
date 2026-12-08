// Dual-mode fuzz target for sensor_t (RF downlink parsing, SL_FRAME decryption, OWS_CMD & OTA handling).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mac154.h"
#include "seclink.h"
#include "sensor.h"
#include "wyze_app.h"

static void noop_tx(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
    (void)ctx;
    (void)frame;
    (void)len;
    (void)gap_us;
}

static uint8_t fuzz_ows_cmd(void *ctx, uint8_t op, const uint8_t *data, uint8_t len, bool sealed, uint8_t *out,
                            uint8_t *out_len, bool *after_ack)
{
    (void)ctx;
    (void)op;
    (void)data;
    (void)len;
    (void)sealed;
    (void)out;
    *out_len = 0;
    *after_ack = false;
    return OWS_CMD_OK;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) {
        return 0;
    }
    static const sensor_io_t io = {.tx = noop_tx, .ows_cmd = fuzz_ows_cmd};
    sensor_config_t cfg = {SENSOR_LEAK_V2, {'7', '7', 'F', 'U', 'Z', 'Z', '0', '1'}, 0, {0}, 0x845B, 0, 0};
    sensor_t s;
    sensor_init(&s, &cfg, &io);
    s.state = SENSOR_JOINED;
    s.pan = 0x845B;
    s.coord = 0x3366;
    s.short_addr = 0x0001;
    s.gw_ours = true;
    s.gw_features = A6_OURS_INFO | A6_OURS_OTA | A6_OURS_CMD | A6_OURS_SECURE;
    for (int i = 0; i < 16; i++) {
        s.sl.key[i] = (uint8_t)(0x10 + i);
        s.sl.sess[i] = (uint8_t)(0x20 + i);
    }
    s.sl.have_key = true;
    s.sl.session = true;

    uint32_t now = 1000;
    uint32_t dl_ctr = 0;
    size_t pos = 0;
    while (pos + 2 <= size) {
        uint8_t op = data[pos++];
        size_t chunk = data[pos++];
        if (chunk > size - pos) {
            chunk = size - pos;
        }
        const uint8_t *p = data + pos;
        pos += chunk;

        switch (op & 3u) {
            case 0:  // Raw IEEE 802.15.4 frame
                sensor_rx(&s, p, chunk, now);
                break;
            case 1: {  // Plaintext-encrypted MAC frame from coordinator
                size_t n = chunk > APP_MAX_PAYLOAD ? APP_MAX_PAYLOAD : chunk;
                if (n > 0) {
                    uint8_t ct[APP_MAX_PAYLOAD], frame[9 + APP_MAX_PAYLOAD];
                    size_t clen = app_encrypt(p, n, ct);
                    size_t flen = mac_build_data(frame, op, s.pan, s.short_addr, s.coord, ct, clen, false);
                    sensor_rx(&s, frame, flen, now);
                }
                break;
            }
            case 2: {  // Authenticated SL_FRAME downlink carrying fuzz inner payload (OWS_CMD, OTA, SL_KEY, B0)
                size_t n = chunk > APP_MAX_PAYLOAD - SL_OVERHEAD ? APP_MAX_PAYLOAD - SL_OVERHEAD : chunk;
                if (n > 0) {
                    uint8_t sealed[APP_MAX_PAYLOAD], ct[APP_MAX_PAYLOAD], frame[9 + APP_MAX_PAYLOAD];
                    size_t slen = sl_seal(s.sl.sess, SL_DOWN, ++dl_ctr, p, n, sealed);
                    if (slen) {
                        size_t clen = app_encrypt(sealed, slen, ct);
                        size_t flen = mac_build_data(frame, op, s.pan, s.short_addr, s.coord, ct, clen, false);
                        sensor_rx(&s, frame, flen, now);
                    }
                }
                break;
            }
            default:
                now += 50u + (uint32_t)chunk * 10u;
                sensor_tick(&s, now);
                break;
        }
    }
    return 0;
}

#ifndef OWS_LIBFUZZER
static uint32_t xorshift32(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

int main(void)
{
    uint32_t seed = 0x456789ABu;
    uint8_t buf[256] = {0};
    for (int i = 0; i < 4000; i++) {
        size_t n = xorshift32(&seed) % sizeof buf;
        for (size_t j = 0; j < n; j++) {
            buf[j] = (uint8_t)xorshift32(&seed);
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    return 0;
}
#endif
