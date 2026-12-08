// Dual-mode fuzz target for gateway_t (RF ingress gw_rx + host command ingress gw_host).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gateway.h"
#include "host_proto.h"
#include "mac154.h"
#include "seclink.h"
#include "wyze_app.h"

static void noop_tx(void *ctx, const uint8_t *frame, size_t len, uint32_t gap_us)
{
    (void)ctx;
    (void)frame;
    (void)len;
    (void)gap_us;
}

static void noop_host(void *ctx, const uint8_t *pkt, size_t len)
{
    (void)ctx;
    (void)pkt;
    (void)len;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) {
        return 0;
    }
    static const gw_io_t io = {.tx = noop_tx, .host = noop_host};
    static const uint8_t net_key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    gateway_t gw;
    gw_init(&gw, 0x845B, 0x3366, 0x00124B001E9FF933ull, (const uint8_t *)"778B5F63", &io);
    gw.flags = GW_FLAG_ANNOUNCE | GW_FLAG_OTA;
    memcpy(gw.net_key, net_key, 16);
    gw.have_net_key = true;
    gw_add_sensor(&gw, (const uint8_t *)"77FUZZ01", 0x0001);

    uint32_t now = 1000;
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
                gw_rx(&gw, p, chunk, -50);
                break;
            case 1: {  // Encrypted MAC data frame addressed to gateway from paired sensor 0x0001
                size_t n = chunk > APP_MAX_PAYLOAD ? APP_MAX_PAYLOAD : chunk;
                if (n > 0) {
                    uint8_t ct[APP_MAX_PAYLOAD], frame[9 + APP_MAX_PAYLOAD];
                    size_t clen = app_encrypt(p, n, ct);
                    size_t flen = mac_build_data(frame, op, gw.pan, gw.short_addr, 0x0001, ct, clen, true);
                    gw_rx(&gw, frame, flen, -50);
                }
                break;
            }
            case 2: {  // Framed host command packet (0x53F0 OWS subcommand or raw host command)
                uint8_t pkt[HOST_MAX_PACKET];
                size_t n = chunk > HOST_MAX_PACKET - 8 ? HOST_MAX_PACKET - 8 : chunk;
                uint16_t cmd = (op & 4u) ? HOST_OWS_CMD : (uint16_t)(0x5300u | (op & 0x3Fu));
                size_t plen = host_build(pkt, cmd, p, n, false);
                if (plen) {
                    gw_host(&gw, pkt, plen);
                }
                break;
            }
            default:  // Advance clock
                now += 100u + (uint32_t)chunk * 10u;
                gw_tick(&gw, now);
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
    uint32_t seed = 0x3456789Au;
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
