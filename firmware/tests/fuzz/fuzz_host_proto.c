// Dual-mode fuzz target for host_proto (USB/UART packet framing and stream reassembly).
#include <stddef.h>
#include <stdint.h>

#include "host_proto.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    host_pkt_t pkt;
    (void)host_parse(data, size, &pkt);

    host_rx_t rx;
    host_rx_init(&rx);
    for (size_t i = 0; i < size; i++) {
        (void)host_rx_feed(&rx, data[i], &pkt);
    }

    uint8_t alarm[HOST_MAX_PACKET];
    (void)host_alarm_payload(alarm, data, size, 1700000000000ull, 60);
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
    uint32_t seed = 0x23456789u;
    uint8_t buf[160] = {0};
    LLVMFuzzerTestOneInput(buf, 0);
    for (int i = 0; i < 10000; i++) {
        size_t n = xorshift32(&seed) % sizeof buf;
        for (size_t j = 0; j < n; j++) {
            buf[j] = (uint8_t)xorshift32(&seed);
        }
        if (n >= 4 && (i & 3) == 0) {
            buf[0] = 0xAA;
            buf[1] = 0x55;
            buf[2] = 0x53;
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    return 0;
}
#endif
