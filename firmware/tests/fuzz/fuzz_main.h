// Shared standalone runner for dual-mode fuzz targets when built without Clang libFuzzer.
// Replays all seed files in argv[1] (if provided) and then runs a deterministic PRNG smoke loop.
#pragma once

#ifndef OWS_LIBFUZZER
#include <dirent.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static uint32_t fuzz_xorshift32(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void fuzz_replay_dir(const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent *ent;
    uint8_t buf[512];
    char path[512];
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        int n = snprintf(path, sizeof path, "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof path) {
            continue;
        }
        FILE *f = fopen(path, "rb");
        if (!f) {
            continue;
        }
        size_t len = fread(buf, 1, sizeof buf, f);
        fclose(f);
        LLVMFuzzerTestOneInput(buf, len);
    }
    closedir(d);
}

static int fuzz_run_standalone(int argc, char **argv, uint32_t seed, int iters, size_t max_len)
{
    uint8_t buf[512] = {0};
    if (max_len > sizeof buf) {
        max_len = sizeof buf;
    }
    LLVMFuzzerTestOneInput(buf, 0);
    for (int a = 1; a < argc; a++) {
        fuzz_replay_dir(argv[a]);
    }
    for (int i = 0; i < iters; i++) {
        size_t n = fuzz_xorshift32(&seed) % max_len;
        for (size_t j = 0; j < n; j++) {
            buf[j] = (uint8_t)fuzz_xorshift32(&seed);
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    return 0;
}
#endif
