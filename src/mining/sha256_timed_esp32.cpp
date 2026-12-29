/*
 * SparkMiner - per-job precomputation for miner_sha256d_prefilter()
 *
 * Same values as nerd_sha256_bake() in NerdMiner_v2 (MIT, Copyright (c) 2023
 * Bitmaker): rounds 0-2, the constant part of round 3, W16 and W17.
 */
#include "sdkconfig.h"

#if defined(CONFIG_IDF_TARGET_ESP32)

#include "sha256_timed_esp32.h"

static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static inline uint32_t sig0(uint32_t x) { return rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3); }
static inline uint32_t sig1(uint32_t x) { return rotr(x, 17) ^ rotr(x, 19) ^ (x >> 10); }
static inline uint32_t sum0(uint32_t x) { return rotr(x, 2) ^ rotr(x, 13) ^ rotr(x, 22); }
static inline uint32_t sum1(uint32_t x) { return rotr(x, 6) ^ rotr(x, 11) ^ rotr(x, 25); }
static inline uint32_t maj(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (z & (x | y)); }
static inline uint32_t ch(uint32_t x, uint32_t y, uint32_t z) { return z ^ (x & (y ^ z)); }

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

void miner_sha256d_bake(const uint32_t *midstate, const uint8_t *tail, uint32_t *bake) {
    static const uint32_t K[4] = {0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5};

    for (int i = 0; i < 3; i++) bake[i] = be32(tail + 4 * i);
    bake[3] = sig0(bake[1]) + bake[0];                  // W16 (W9 = W14 = 0)
    bake[4] = sig1(640) + sig0(bake[2]) + bake[1];      // W17 (W10 = 0, W15 = 640)

    uint32_t *a = bake + 5;
    for (int i = 0; i < 8; i++) a[i] = midstate[i];
    for (int r = 0; r < 3; r++) {
        // Registers rotate instead of the values: round r works on a[(i - r) & 7]
        #define REG(i) a[((i) - r) & 7]
        uint32_t t1 = REG(7) + sum1(REG(4)) + ch(REG(4), REG(5), REG(6)) + K[r] + bake[r];
        uint32_t t2 = sum0(REG(0)) + maj(REG(0), REG(1), REG(2));
        REG(3) += t1;
        REG(7) = t1 + t2;
        #undef REG
    }
    bake[13] = a[4] + sum1(a[1]) + ch(a[1], a[2], a[3]) + K[3];
    bake[14] = sum0(a[5]) + maj(a[5], a[6], a[7]);
}

#endif // CONFIG_IDF_TARGET_ESP32
