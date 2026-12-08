// Dual-mode fuzz target for stateless protocol parsers (mac154, wyze_app, seclink, shtc3).
// Build with Clang -DOWS_LIBFUZZER -fsanitize=fuzzer,address,undefined for coverage-guided fuzzing,
// or as a standalone ctest smoke runner with GCC + ASan/UBSan.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mac154.h"
#include "seclink.h"
#include "shtc3.h"
#include "wyze_app.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    mac_frame_t m;
    (void)mac_parse(data, size, &m);
    (void)crc32_ieee(data, size);
    (void)shtc3_crc8(data, size);

    app_report_t r;
    (void)app_parse_report(data, size, &r);
    uint16_t feats = 0;
    (void)app_is_ours(data, size, &feats);

    static const uint8_t key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    uint8_t pt[APP_MAX_PAYLOAD];
    size_t len = 0;
    uint32_t ctr = 0;
    (void)sl_open(key, SL_UP, data, size, pt, &len, &ctr);
    (void)sl_open(key, SL_DOWN, data, size, pt, &len, &ctr);

    if (size <= APP_MAX_PAYLOAD - SL_OVERHEAD) {
        uint8_t sealed[APP_MAX_PAYLOAD];
        size_t slen = sl_seal(key, SL_UP, 42, data, size, sealed);
        if (slen) {
            (void)sl_open(key, SL_UP, sealed, slen, pt, &len, &ctr);
        }
    }
    return 0;
}

#include "fuzz_main.h"
#ifndef OWS_LIBFUZZER
int main(int argc, char **argv)
{
    return fuzz_run_standalone(argc, argv, 0x12345678u, 10000, 160);
}
#endif
