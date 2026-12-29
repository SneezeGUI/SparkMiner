/*
 * SparkMiner - timed hardware SHA loop and software prefilter (classic ESP32)
 *
 * Both assembly routines come from NerdMiner-Modded by HenrysCat (MIT), see
 * sha256_timed_esp32.S and sha256d_prefilter_esp32.S.
 */
#ifndef SHA256_TIMED_ESP32_H
#define SHA256_TIMED_ESP32_H

#include <stdint.h>
#include <stddef.h>

// Offsets are known to sha256_timed_esp32.S
typedef struct {
    uint32_t hdr[20];       // header words, byte-swapped for the SHA engine
    uint32_t nonce;         // in: first nonce (swapped space), out: next one
    uint32_t budget;        // in: nonces to try, out: nonces not tried
    volatile uint32_t run;  // cleared by another task to stop at once
    uint32_t pad;           // 0x80000000
    uint32_t chk;           // unused here
} sha_timed_ctx_t;

static_assert(offsetof(sha_timed_ctx_t, nonce) == 80, "layout used by assembly");
static_assert(offsetof(sha_timed_ctx_t, run) == 88, "layout used by assembly");
static_assert(offsetof(sha_timed_ctx_t, pad) == 92, "layout used by assembly");

extern "C" {
// 1 = candidate at ctx->nonce - 1, 0 = budget spent or ctx->run cleared.
uint32_t sha256_timed_mine(volatile uint32_t *sha_base, sha_timed_ctx_t *ctx);
uint32_t sha256_timed_mine_margin(volatile uint32_t *sha_base, sha_timed_ctx_t *ctx);
uint32_t sha256_timed_mine_wide(volatile uint32_t *sha_base, sha_timed_ctx_t *ctx);

// True if the low 16 bits of the last digest word are zero (same condition as
// miner_sha256_header). tail: header bytes 64..79, bake: miner_sha256d_bake.
bool miner_sha256d_prefilter(const uint32_t *midstate, const uint8_t *tail, const uint32_t *bake);
}

// Per-job values the prefilter does not have to recompute for every nonce.
void miner_sha256d_bake(const uint32_t *midstate, const uint8_t *tail, uint32_t *bake);

#endif // SHA256_TIMED_ESP32_H
