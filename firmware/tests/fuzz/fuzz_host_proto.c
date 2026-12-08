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

#include "fuzz_main.h"
#ifndef OWS_LIBFUZZER
int main(int argc, char **argv)
{
    return fuzz_run_standalone(argc, argv, 0x23456789u, 10000, 160);
}
#endif
