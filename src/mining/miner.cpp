/*
 * SparkMiner - Mining Core Implementation
 * Based on BitsyMiner by Justin Williams (GPL v3)
 *
 * Optimized Bitcoin mining for ESP32 with:
 * - Midstate caching (75% less work per hash)
 * - Early 16-bit reject optimization
 * - Dual-core support
 */

#include <Arduino.h>
#include <esp_task_wdt.h>
#include <ArduinoJson.h>

#if defined(CONFIG_IDF_TARGET_ESP32)
#include <soc/dport_reg.h>
#include <soc/hwcrypto_reg.h>
#endif

#include "miner.h"
#include "sha256_types.h"
#include "sha256_hw.h"  // Hardware SHA-256 wrapper
#include "sha256_ll.h"  // Low-level hardware SHA register access
#include "sha256_s3.h"  // S3-specific SHA (proven working with self-test)
#include "sha256_s3_dma.h"  // DMA-based SHA test
#include "sha256_asm.h"  // Pipelined assembly mining (Core 1) - ESP32
#include "sha256_pipelined_s3.h"  // Pipelined assembly mining (Core 1) - ESP32-S3
#include "miner_sha256.h"  // BitsyMiner software SHA-256 (verification + Core 0)
#if defined(CONFIG_IDF_TARGET_ESP32)
#include "sha256_timed_esp32.h"  // Timed assembly mining (Core 1) + prefilter (Core 0)
#include <sha/sha_parallel_engine.h>
#include <driver/periph_ctrl.h>
#endif
#include "../stratum/stratum.h"
#include "../api/web_api.h"
#include "board_config.h"

// ============================================================
// Constants
// ============================================================
#define MAX_DIFFICULTY 0x1d00ffff

// ============================================================
// Globals
// ============================================================

// Mining state
static volatile bool s_miningActive = false;
static volatile bool s_miningPaused = false;    // Firmware update in progress
static volatile bool s_core0Mining = false;
static volatile bool s_core1Mining = false;

// Current job
static block_header_t s_pendingBlock;
static char s_currentJobId[MAX_JOB_ID_LEN];
static SemaphoreHandle_t s_jobMutex = NULL;

// Extra nonce
static char s_extraNonce1[32] = {0};
static int s_extraNonce2Size = 4;
static unsigned long s_extraNonce2 = 1;

// Targets
static uint8_t s_blockTarget[32];
static uint8_t s_poolTarget[32];
static double s_poolDifficulty = 1.0;

// Statistics
static mining_stats_t s_stats = {0};

// DEBUG: Per-core hash counters to verify counting (non-static for extern access)
volatile uint64_t s_core0Hashes = 0;
volatile uint64_t s_core1Hashes = 0;
static portMUX_TYPE s_hashMux = portMUX_INITIALIZER_UNLOCKED;

// Both cores add to the same 64-bit total, so it needs a lock; callers batch.
static void addHashes(volatile uint64_t *coreCounter, uint32_t count) {
    portENTER_CRITICAL(&s_hashMux);
    s_stats.hashes += count;
    *coreCounter += count;
    portEXIT_CRITICAL(&s_hashMux);
}

#if defined(CONFIG_IDF_TARGET_ESP32)
static sha_timed_ctx_t s_shaCtx;
#endif

static void stopHashing() {
    s_miningActive = false;
#if defined(CONFIG_IDF_TARGET_ESP32)
    s_shaCtx.run = 0;  // the assembly loop checks this for every nonce
#endif
}

// Nonce ranges for dual-core
static unsigned long s_startNonce[2] = {0, 0x80000000};

// ============================================================
// Utility Functions
// ============================================================

static uint8_t decodeHexChar(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static void hexToBytes(uint8_t *out, const char *in, size_t len) {
    for (size_t i = 0; i < len; i += 2) {
        out[i/2] = (decodeHexChar(in[i]) << 4) | decodeHexChar(in[i + 1]);
    }
}

static void encodeExtraNonce(char *dest, size_t len, unsigned long en) {
    static const char *tbl = "0123456789ABCDEF";
    dest += len * 2;
    *dest-- = '\0';
    while (len--) {
        *dest-- = tbl[en & 0x0f];
        *dest-- = tbl[(en >> 4) & 0x0f];
        en >>= 8;
    }
}

static void swapBytesInWords(uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i += 4) {
        uint8_t temp = buf[i];
        buf[i] = buf[i + 3];
        buf[i + 3] = temp;
        temp = buf[i + 1];
        buf[i + 1] = buf[i + 2];
        buf[i + 2] = temp;
    }
}

// ============================================================
// Target Functions
// ============================================================

static void bits_to_target(uint32_t nBits, uint8_t *target) {
    uint32_t exponent = nBits >> 24;
    uint32_t mantissa = nBits & 0x007fffff;
    if (nBits & 0x00800000) {
        mantissa |= 0x00800000;
    }
    memset(target, 0, 32);
    if (exponent <= 3) {
        mantissa >>= 8 * (3 - exponent);
        memcpy(target, &mantissa, 4);
    } else {
        int shift = (exponent - 3);
        uint32_t *target_ptr = (uint32_t *)(target + shift);
        *target_ptr = mantissa;
    }
}

static void divide_256bit_by_double(uint64_t *target, double divisor) {
    uint64_t result[4] = {0};
    double remainder = 0.0;
    
    // Iterate from MSB (target[3]) to LSB (target[0])
    for (int i = 3; i >= 0; i--) {
        // Add carried remainder from upper word (scaled by 2^64)
        double val = (double)target[i] + remainder * 18446744073709551616.0;
        
        double res = val / divisor;
        
        // Clamp to prevent overflow (shouldn't happen with diff >= 1)
        if (res >= 18446744073709551615.0) {
            result[i] = 0xFFFFFFFFFFFFFFFFULL;
        } else {
            result[i] = (uint64_t)res;
        }
        
        remainder = val - ((double)result[i] * divisor);
    }
    
    memcpy(target, result, sizeof(result));
}

static void adjust_target_for_difficulty(uint8_t *pt, uint8_t *bt, double difficulty) {
    uint64_t target_parts[4];
    for (int i = 0; i < 4; i++) {
        target_parts[i] = ((uint64_t)bt[i * 8 + 0]) |
                          ((uint64_t)bt[i * 8 + 1] << 8) |
                          ((uint64_t)bt[i * 8 + 2] << 16) |
                          ((uint64_t)bt[i * 8 + 3] << 24) |
                          ((uint64_t)bt[i * 8 + 4] << 32) |
                          ((uint64_t)bt[i * 8 + 5] << 40) |
                          ((uint64_t)bt[i * 8 + 6] << 48) |
                          ((uint64_t)bt[i * 8 + 7] << 56);
    }
    divide_256bit_by_double(target_parts, difficulty);
    for (int i = 0; i < 4; i++) {
        pt[i * 8 + 0] = target_parts[i] & 0xff;
        pt[i * 8 + 1] = (target_parts[i] >> 8) & 0xff;
        pt[i * 8 + 2] = (target_parts[i] >> 16) & 0xff;
        pt[i * 8 + 3] = (target_parts[i] >> 24) & 0xff;
        pt[i * 8 + 4] = (target_parts[i] >> 32) & 0xff;
        pt[i * 8 + 5] = (target_parts[i] >> 40) & 0xff;
        pt[i * 8 + 6] = (target_parts[i] >> 48) & 0xff;
        pt[i * 8 + 7] = (target_parts[i] >> 56) & 0xff;
    }
}

static void setPoolTarget() {
    uint8_t maxDifficulty[32];
    bits_to_target(MAX_DIFFICULTY, maxDifficulty);
    adjust_target_for_difficulty(s_poolTarget, maxDifficulty, s_poolDifficulty);
}

// Check if hash meets target (little-endian comparison from high bytes)
static int check_target(const uint8_t *hash, const uint8_t *target) {
    for (int i = 31; i >= 0; i--) {
        if (hash[i] < target[i]) return 1;  // Valid
        if (hash[i] > target[i]) return 0;  // Invalid
    }
    return 1;  // Equal is valid
}

// ============================================================
// Merkle Root Calculation
// ============================================================

static void double_sha256_merkle(uint8_t *dest, uint8_t *buf64) {
    sha256_hash_t ctx, ctx1;
    sha256(&ctx, buf64, 64);
    sha256(&ctx1, ctx.bytes, 32);
    memcpy(dest, ctx1.bytes, 32);
}

static void calculateMerkleRoot(uint8_t *root, uint8_t *coinbaseHash, const stratum_job_t *job) {
    uint8_t merklePair[64];
    memcpy(merklePair, coinbaseHash, 32);

    for (int i = 0; i < job->merkleBranchCount; i++) {
        hexToBytes(&merklePair[32], job->merkleBranches[i], 64);
        // NerdMiner does NOT reverse merkle branches

        double_sha256_merkle(merklePair, merklePair);
        // NerdMiner does NOT reverse intermediate merkle results
    }
    memcpy(root, merklePair, 32);
}

static void createCoinbaseHash(uint8_t *hash, const stratum_job_t *job) {
    uint8_t coinbase[1024];
    size_t cbLen = 0;

    // Coinbase1 (now char array)
    size_t cb1Len = strlen(job->coinBase1);
    hexToBytes(coinbase, job->coinBase1, cb1Len);
    cbLen += cb1Len / 2;

    // ExtraNonce1 (from job struct now)
    size_t en1Len = strlen(job->extraNonce1);
    hexToBytes(&coinbase[cbLen], job->extraNonce1, en1Len);
    cbLen += en1Len / 2;

    // ExtraNonce2
    char en2Hex[17];
    encodeExtraNonce(en2Hex, s_extraNonce2Size, s_extraNonce2);
    hexToBytes(&coinbase[cbLen], en2Hex, s_extraNonce2Size * 2);
    cbLen += s_extraNonce2Size;

    // Coinbase2 (now char array)
    size_t cb2Len = strlen(job->coinBase2);
    if (cbLen + cb2Len / 2 > sizeof(coinbase)) {
        Serial.printf("[MINER] ERROR: Coinbase exceeds buffer (%d bytes)\n", cbLen + cb2Len / 2);
        return;
    }
    hexToBytes(&coinbase[cbLen], job->coinBase2, cb2Len);
    cbLen += cb2Len / 2;

    // Double SHA256
    sha256_hash_t ctx, ctx1;
    sha256(&ctx, coinbase, cbLen);
    sha256(&ctx1, ctx.bytes, 32);
    memcpy(hash, ctx1.bytes, 32);
    // NerdMiner does NOT reverse coinbase hash
}

// ============================================================
// Difficulty Calculation
// ============================================================

static double getDifficulty(sha256_hash_t *ctx) {
    static const double maxTarget = 26959535291011309493156476344723991336010898738574164086137773096960.0;
    double hashValue = 0.0;
    for (int i = 0, j = 31; i < 32; i++, j--) {
        hashValue = hashValue * 256 + ctx->bytes[j];
    }
    double difficulty = maxTarget / hashValue;
    if (isnan(difficulty) || isinf(difficulty)) {
        difficulty = 0.0;
    }
    return difficulty;
}

static void compareBestDifficulty(sha256_hash_t *ctx) {
    double difficulty = getDifficulty(ctx);
    if (!isnan(difficulty) && !isinf(difficulty) &&
        (isnan(s_stats.bestDifficulty) || isinf(s_stats.bestDifficulty) ||
         difficulty >= s_stats.bestDifficulty)) {
        s_stats.bestDifficulty = difficulty;
    }
}

// ============================================================
// Share Validation & Submission
// ============================================================

static void hashCheck(const char *jobId, sha256_hash_t *ctx, uint32_t timestamp, uint32_t nonce) {
    // Compare against pool target
    if (check_target(ctx->bytes, s_poolTarget)) {
        uint32_t flags = 0;

        // Check for 32-bit difficulty
        if (!ctx->hash[7]) {
            dbg("32-bit match\n");
            flags |= SUBMIT_FLAG_32BIT;
            s_stats.matches32++;
        }

        // Check against block target (lottery win!)
        if (check_target(ctx->bytes, s_blockTarget)) {
            Serial.println("[MINER] *** BLOCK SOLUTION FOUND! ***");
            flags |= SUBMIT_FLAG_BLOCK;
            s_stats.blocks++;
        }

        double shareDiff = getDifficulty(ctx);
        Serial.printf("[MINER] Share found! Diff: %.4f (pool: %.4f) Nonce: %08x\n", shareDiff, s_poolDifficulty, nonce);
        web_api_log("MINER share found diff=%.6g pool=%.6g nonce=%08x", shareDiff, s_poolDifficulty, (unsigned)nonce);

        // Debug logging for share validation (Issue #5 investigation)
        #if defined(CONFIG_IDF_TARGET_ESP32S3) || defined(DEBUG_SHARE_VALIDATION)
        Serial.printf("[SHARE] job=%s time=%08x nonce=%08x\n", jobId, timestamp, nonce);
        Serial.printf("[SHARE] hash[28-31]=%02x%02x%02x%02x (should have leading zeros)\n",
                      ctx->bytes[28], ctx->bytes[29], ctx->bytes[30], ctx->bytes[31]);
        char en2Hex[17];
        encodeExtraNonce(en2Hex, s_extraNonce2Size, s_extraNonce2);
        Serial.printf("[SHARE] extraNonce2=%s\n", en2Hex);
        #endif

        // Submit share
        submit_entry_t submission;
        memset(&submission, 0, sizeof(submission));
        strncpy(submission.jobId, jobId, MAX_JOB_ID_LEN - 1);
        encodeExtraNonce(submission.extraNonce2, s_extraNonce2Size, s_extraNonce2);
        submission.timestamp = timestamp;
        submission.nonce = nonce;
        submission.flags = flags;
        submission.difficulty = shareDiff;

        stratum_submit_share(&submission);
        s_stats.shares++;
    }

    // Always track best difficulty for stats
    compareBestDifficulty(ctx);
}

// ============================================================
// Hardware SHA loops (classic ESP32)
// ============================================================

#if defined(CONFIG_IDF_TARGET_ESP32)
#define SHA_TEXT_REGS ((volatile uint32_t *)0x3FF03000)
#define SHA_CHUNK_NONCES 16384u         // ~17 ms; also the counter resolution
#define SHA_YIELD_NONCES (1024u * 1024u)

// The previous BUSY-polling loop behind the same interface. It stops only on a
// candidate or when mining stops, so it can overrun the budget.
static uint32_t shaMinePolled(volatile uint32_t *sha_base, sha_timed_ctx_t *ctx) {
    volatile uint64_t counted = 0;
    bool candidate = sha256_pipelined_mine_v3(sha_base, ctx->hdr, &ctx->nonce, &counted, &s_miningActive);
    ctx->budget -= (uint32_t)counted;   // may wrap; the caller subtracts it again
    periph_module_reset(PERIPH_SHA_MODULE);
    return candidate;
}

typedef uint32_t (*sha_mine_fn)(volatile uint32_t *sha_base, sha_timed_ctx_t *ctx);
static const struct { sha_mine_fn fn; const char *name; } s_shaLoops[] = {
    { sha256_timed_mine,        "timed" },
    { sha256_timed_mine_margin, "timed+2" },
    { sha256_timed_mine_wide,   "timed+14" },
    { shaMinePolled,            "polled" },
};
#define SHA_LOOP_POLLED 3
#ifndef SHA_LOOP_FIRST
    #define SHA_LOOP_FIRST 0    // 0-3: loop to start with, for A/B measurements
#endif
static volatile uint32_t s_shaLoop = SHA_LOOP_FIRST;
static volatile uint32_t s_hwCandidates = 0;
static volatile uint32_t s_hwUnconfirmed = 0;

// Known-answer test from NerdMiner-Modded: with hdr[i] = 0x9E3779B9 * (i + 1)
// these are the only candidates among 262144 nonces from 0x1000 up.
static const uint32_t s_katExpected[] = {0xa94c, 0xe496, 0x1f476, 0x302f0, 0x35af9, 0x3cf5c};
#define KAT_COUNT (sizeof(s_katExpected) / sizeof(s_katExpected[0]))
#define KAT_FIRST_NONCE 0x1000u

static bool shaLoopSelfTest(sha_mine_fn fn) {
    static sha_timed_ctx_t c;

    for (uint32_t i = 0; i < 20; i++) c.hdr[i] = 0x9E3779B9u * (i + 1);
    c.nonce = KAT_FIRST_NONCE;
    c.budget = 262144;
    c.pad = 0x80000000u;
    c.run = 1;
    size_t found = 0;
    while (c.budget > 0 && fn(SHA_TEXT_REGS, &c)) {
        if (found >= KAT_COUNT || c.nonce - 1 - KAT_FIRST_NONCE != s_katExpected[found]) return false;
        found++;
    }
    return found == KAT_COUNT && c.budget == 0;
}

// Same test for the software prefilter: it must accept the known candidates
// and agree with miner_sha256_header() on their neighbours.
static bool shaPrefilterSelfTest() {
    block_header_t hb;
    sha256_hash_t midstate, out;
    uint32_t bake[15];
    uint32_t *words = (uint32_t *)&hb;

    for (uint32_t i = 0; i < 20; i++) words[i] = __builtin_bswap32(0x9E3779B9u * (i + 1));
    miner_sha256_midstate(&midstate, &hb);
    miner_sha256d_bake(midstate.hash, (const uint8_t *)&hb + 64, bake);
    for (size_t k = 0; k < KAT_COUNT; k++) {
        const uint32_t nonce = KAT_FIRST_NONCE + s_katExpected[k];
        for (uint32_t n = nonce - 16; n <= nonce + 16; n++) {
            hb.nonce = __builtin_bswap32(n);
            const bool pass = miner_sha256d_prefilter(midstate.hash, (const uint8_t *)&hb + 64, bake);
            if (pass != (n == nonce)) return false;
            if (pass != miner_sha256_header(&midstate, &out, &hb)) return false;
        }
    }
    return true;
}

static void shaSelectLoop() {
    uint32_t n = SHA_LOOP_FIRST;
    // Before revision 3, raw DPORT reads on one core can corrupt peripheral
    // reads on the other; the self-test cannot see that.
    if (ESP.getChipRevision() < 3) n = SHA_LOOP_POLLED;
    while (n < SHA_LOOP_POLLED) {
        bool ok = false;
        for (int i = 0; i < 3 && !ok; i++) ok = shaLoopSelfTest(s_shaLoops[n].fn);
        if (ok) break;
        Serial.printf("[MINER1] SHA loop '%s' failed its self-test\n", s_shaLoops[n].name);
        web_api_log("MINER SHA loop %s failed its self-test", s_shaLoops[n].name);
        n++;
    }
    s_shaLoop = n;
    Serial.printf("[MINER1] SHA loop: %s\n", s_shaLoops[n].name);
    web_api_log("MINER SHA loop: %s", s_shaLoops[n].name);
}

// The share of candidates that software does not confirm estimates how many
// hashes the loop gets wrong. If it is ever significant, use the next loop.
static void shaLoopHealth(bool confirmed) {
    static uint32_t hits = 0, bad = 0;
    s_hwCandidates++;
    hits++;
    if (!confirmed) {
        s_hwUnconfirmed++;
        bad++;
    }
    if (hits < 256) return;
    if (bad >= 8 && s_shaLoop < SHA_LOOP_POLLED) {
        s_shaLoop++;
        Serial.printf("[MINER1] %u of %u candidates wrong, SHA loop now: %s\n",
                      (unsigned)bad, (unsigned)hits, s_shaLoops[s_shaLoop].name);
        web_api_log("MINER %u of %u candidates wrong, SHA loop now %s",
                    (unsigned)bad, (unsigned)hits, s_shaLoops[s_shaLoop].name);
    }
    hits = bad = 0;
}

#endif // CONFIG_IDF_TARGET_ESP32

// ============================================================
// Public API
// ============================================================

#ifdef BENCHMARK_SHA_VERSIONS
void run_sha_benchmark() {
    Serial.println("[BENCHMARK] Starting SHA-256 version benchmark...");
    volatile uint32_t *sha_base = (volatile uint32_t *)0x3FF03000;
    uint32_t header[20] = {0}; // Dummy header
    uint32_t midstate[8] = {0};
    uint32_t tail[3] = {0};
    uint32_t nonce = 0;
    uint64_t hashes = 0;
    bool active = true;

    // Prep v4 data
    sha256_compute_midstate_v4(midstate, header);
    tail[0] = header[16]; tail[1] = header[17]; tail[2] = header[18];

    Serial.println("[BENCHMARK] Running v3 (100k hashes)...");
    uint32_t t0 = micros();
    hashes = 0;
    active = true;
    while(hashes < 100000) {
        sha256_pipelined_mine_v3(sha_base, header, &nonce, &hashes, &active);
    }
    uint32_t t1 = micros();
    Serial.printf("[BENCHMARK] v3: %u us for %llu hashes (%.2f kH/s)\n", 
        t1-t0, hashes, (double)hashes*1000.0/(t1-t0));

    Serial.println("[BENCHMARK] Running v4 (100k hashes)...");
    hashes = 0;
    active = true;
    t0 = micros();
    while(hashes < 100000) {
         sha256_pipelined_mine_v4(sha_base, midstate, tail, &nonce, &hashes, &active);
    }
    t1 = micros();
    Serial.printf("[BENCHMARK] v4: %u us for %llu hashes (%.2f kH/s)\n", 
        t1-t0, hashes, (double)hashes*1000.0/(t1-t0));
}
#endif

void miner_init() {
    s_jobMutex = xSemaphoreCreateMutex();
    s_stats.startTime = millis();

    // Initialize hardware SHA-256 peripheral
    sha256_hw_init();

    // Run DMA-based SHA test at startup
    sha256_s3_dma_test();

    Serial.println("[MINER] Initialized (Hardware SHA-256 via direct register access)");

#ifdef BENCHMARK_SHA_VERSIONS
    run_sha_benchmark();
#endif
}

void miner_start_job(const stratum_job_t *job) {
    if (!job || s_miningPaused) return;

    // Wait for any active mining to stop
    stopHashing();
    while (s_core0Mining || s_core1Mining) {
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }

    xSemaphoreTake(s_jobMutex, portMAX_DELAY);

    // Random ExtraNonce2
    s_extraNonce2 = esp_random();

    // Build block header (using char arrays now - no heap allocation)
    s_pendingBlock.version = strtoul(job->version, NULL, 16);
    hexToBytes(s_pendingBlock.prev_hash, job->prevHash, 64);
    swapBytesInWords(s_pendingBlock.prev_hash, 32); // Swap bytes within each 4-byte word (NerdMiner does this)

    // Create coinbase hash and merkle root
    uint8_t coinbaseHash[32];
    createCoinbaseHash(coinbaseHash, job);

    calculateMerkleRoot(s_pendingBlock.merkle_root, coinbaseHash, job);

    s_pendingBlock.timestamp = strtoul(job->ntime, NULL, 16);
    s_pendingBlock.difficulty = strtoul(job->nbits, NULL, 16);
    s_pendingBlock.nonce = 0;

    strncpy(s_currentJobId, job->jobId, MAX_JOB_ID_LEN - 1);

    // Debug: print header bytes
    char en2Hex[17];
    encodeExtraNonce(en2Hex, s_extraNonce2Size, s_extraNonce2);
    Serial.printf("[MINER] New job: %s, diff=%08x\n", s_currentJobId, s_pendingBlock.difficulty);
    Serial.printf("[MINER] en2=%s, ntime=%s, version=%s\n", en2Hex, job->ntime, job->version);
    Serial.printf("[MINER] Header bytes 0-7: %02x%02x%02x%02x %02x%02x%02x%02x\n",
        ((uint8_t*)&s_pendingBlock)[0], ((uint8_t*)&s_pendingBlock)[1],
        ((uint8_t*)&s_pendingBlock)[2], ((uint8_t*)&s_pendingBlock)[3],
        ((uint8_t*)&s_pendingBlock)[4], ((uint8_t*)&s_pendingBlock)[5],
        ((uint8_t*)&s_pendingBlock)[6], ((uint8_t*)&s_pendingBlock)[7]);

    // Set block target
    bits_to_target(s_pendingBlock.difficulty, s_blockTarget);
    setPoolTarget();

    // Random nonce start points for each core
    s_startNonce[0] = esp_random();
    s_startNonce[1] = s_startNonce[0] + 0x80000000;

    s_stats.templates++;

    xSemaphoreGive(s_jobMutex);

    s_miningActive = !s_miningPaused;
}

void miner_stop() {
    stopHashing();
}

void miner_set_paused(bool paused) {
    s_miningPaused = paused;
    if (paused) stopHashing();
}

bool miner_is_running() {
    return s_miningActive;
}

mining_stats_t *miner_get_stats() {
    return &s_stats;
}

void miner_get_core_stats(miner_core_stats_t *out) {
    portENTER_CRITICAL(&s_hashMux);
    out->hashesCore0 = s_core0Hashes;
    out->hashesCore1 = s_core1Hashes;
    portEXIT_CRITICAL(&s_hashMux);
#if defined(CONFIG_IDF_TARGET_ESP32)
    out->hwCandidates = s_hwCandidates;
    out->hwUnconfirmed = s_hwUnconfirmed;
    out->shaLoop = s_shaLoops[s_shaLoop].name;
#else
    out->hwCandidates = 0;
    out->hwUnconfirmed = 0;
    out->shaLoop = "";
#endif
}

void miner_set_difficulty(double diff) {
    if (!isnan(diff) && !isinf(diff) && diff > 0) {
        s_poolDifficulty = diff;
        setPoolTarget();
        Serial.printf("[MINER] Pool difficulty set to: %.6f\n", diff);
        web_api_log("MINER pool difficulty set to %.8g", diff);
    }
}

double miner_get_difficulty() {
    return s_poolDifficulty;
}

void miner_set_extranonce(const char *extraNonce1, int extraNonce2Size) {
    strncpy(s_extraNonce1, extraNonce1, sizeof(s_extraNonce1) - 1);
    s_extraNonce2Size = extraNonce2Size > 8 ? 8 : extraNonce2Size;
}

// ============================================================
// Mining Task - Core 0 (software SHA)
// ============================================================

void miner_task_core0(void *param) {
    block_header_t hb;
    sha256_hash_t ctx;
    sha256_hash_t sw_midstate;  // Software midstate for fallback
    char jobId[MAX_JOB_ID_LEN];
    uint32_t minerId = 0;
    uint32_t yieldCounter = 0;

    Serial.printf("[MINER0] Started on core %d (software SHA, priority %d)\n",
                  xPortGetCoreID(), uxTaskPriorityGet(NULL));

#if defined(CONFIG_IDF_TARGET_ESP32)
    const bool usePrefilter = shaPrefilterSelfTest();
    Serial.printf("[MINER0] Assembly prefilter: %s\n", usePrefilter ? "ok" : "self-test failed, not used");
    web_api_log("MINER software prefilter: %s", usePrefilter ? "ok" : "self-test failed");
#endif

    // Wait for first job
    while (!s_miningActive) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
    Serial.println("[MINER0] Got first job, starting software mining");

    while (true) {
        if (!s_miningActive) {
            s_core0Mining = false;
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        s_core0Mining = true;

        // Copy job data under mutex
        xSemaphoreTake(s_jobMutex, portMAX_DELAY);
        memcpy(&hb, &s_pendingBlock, sizeof(block_header_t));
        strncpy(jobId, s_currentJobId, MAX_JOB_ID_LEN);
        hb.nonce = s_startNonce[minerId];
        xSemaphoreGive(s_jobMutex);

        miner_sha256_midstate(&sw_midstate, &hb);

#if defined(CONFIG_IDF_TARGET_ESP32)
        uint32_t bake[15];
        miner_sha256d_bake(sw_midstate.hash, (const uint8_t *)&hb + 64, bake);
#endif

        while (s_miningActive) {
            // Pure software SHA - no hardware contention with Core 1
#if defined(CONFIG_IDF_TARGET_ESP32)
            // The assembly prefilter rejects all but 1 in 65536 nonces
            if ((!usePrefilter || miner_sha256d_prefilter(sw_midstate.hash, (const uint8_t *)&hb + 64, bake)) &&
                miner_sha256_header(&sw_midstate, &ctx, &hb)) {
#else
            if (miner_sha256_header(&sw_midstate, &ctx, &hb)) {
#endif
                hashCheck(jobId, &ctx, hb.timestamp, hb.nonce);
            }
            hb.nonce++;
            yieldCounter++;

            // Yield every 256 hashes to let monitor/WiFi tasks run
            if (yieldCounter >= CORE_0_YIELD_COUNT) {
                addHashes(&s_core0Hashes, yieldCounter);
                yieldCounter = 0;
                vTaskDelay(1);  // Must use vTaskDelay(1), not taskYIELD()
            }
        }

        addHashes(&s_core0Hashes, yieldCounter);
        yieldCounter = 0;
        s_core0Mining = false;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

// ============================================================
// Mining Task - Core 1 (Dedicated, high priority, pipelined ASM)
// ============================================================

#if defined(CONFIG_IDF_TARGET_ESP32)
// Pipelined assembly mining for standard ESP32 (Xtensa LX6)


void miner_task_core1(void *param) {
    block_header_t hb;          // unswapped, for software verification
    sha256_hash_t ctx;
    sha256_hash_t midstate;
    char jobId[MAX_JOB_ID_LEN];
    const uint32_t minerId = 1;
    uint32_t sinceYield = 0;

    Serial.printf("[MINER1] Started on core %d (hardware SHA, priority %d)\n",
                  xPortGetCoreID(), uxTaskPriorityGet(NULL));

    // This task owns the SHA peripheral from here on. All three engines share
    // its text registers; mbedTLS finds them locked and hashes in software.
    esp_sha_lock_engine(SHA1);
    esp_sha_lock_engine(SHA2_256);
    esp_sha_lock_engine(SHA2_512);
    periph_module_reset(PERIPH_SHA_MODULE);
    shaSelectLoop();

    while (true) {
        if (!s_miningActive) {
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        s_core1Mining = true;

        xSemaphoreTake(s_jobMutex, portMAX_DELAY);
        memcpy(&hb, &s_pendingBlock, sizeof(block_header_t));
        strncpy(jobId, s_currentJobId, MAX_JOB_ID_LEN);
        xSemaphoreGive(s_jobMutex);

        miner_sha256_midstate(&midstate, &hb);

        const uint32_t *header_words = (const uint32_t *)&hb;
        for (int i = 0; i < 20; i++) {
            s_shaCtx.hdr[i] = __builtin_bswap32(header_words[i]);
        }
        s_shaCtx.nonce = __builtin_bswap32(s_startNonce[minerId]);
        s_shaCtx.pad = 0x80000000u;
        s_shaCtx.run = 1;
        // stopHashing() clears s_miningActive first and run second, so either
        // the loop sees run == 0 or the check below sees the flag.
        if (!s_miningActive) s_shaCtx.run = 0;

        while (s_miningActive) {
            s_shaCtx.budget = SHA_CHUNK_NONCES;
            const uint32_t firstNonce = s_shaCtx.nonce;
            const bool candidate = s_shaLoops[s_shaLoop].fn(SHA_TEXT_REGS, &s_shaCtx);
            const uint32_t done = s_shaCtx.nonce - firstNonce;
            addHashes(&s_core1Hashes, done);

            // done == 0: stopped and restarted in between, load the new job
            if (!s_miningActive || done == 0) break;

            if (candidate) {
                // The loop only looks at 16 bits; the software hash decides
                hb.nonce = __builtin_bswap32(s_shaCtx.nonce - 1);
                const bool confirmed = miner_sha256_header(&midstate, &ctx, &hb);
                shaLoopHealth(confirmed);
                if (confirmed) hashCheck(jobId, &ctx, hb.timestamp, hb.nonce);
            }

            // Let the idle task run about once per second
            sinceYield += done;
            if (sinceYield >= SHA_YIELD_NONCES) {
                sinceYield = 0;
                vTaskDelay(1);
            }
        }

        s_core1Mining = false;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

#elif defined(CONFIG_IDF_TARGET_ESP32S3)
// ESP32-S3: software-midstate dual-core mining.
// The S3 SHA accelerator cannot resume from an externally-written midstate
// (SHA_H write + SHA_CONTINUE is ignored), so the hardware "midstate restore"
// hot loop produced wrong hashes and zero valid shares (issues #28, #10, #5).
// Both cores now run the correct BitsyMiner software double-SHA256 over split
// nonce ranges. The unused sha256_pipelined_s3*/sha256_s3 helpers are retained
// for reference but no longer on the mining hot path.

void miner_task_core1(void *param) {
    block_header_t hb;
    sha256_hash_t ctx;
    sha256_hash_t sw_midstate;  // SOFTWARE midstate (BitsyMiner path)
    char jobId[MAX_JOB_ID_LEN];
    uint32_t minerId = 1;

    Serial.printf("[MINER1] Started on core %d (S3 SOFTWARE-MIDSTATE, nonce-hi, priority %d)\n",
                  xPortGetCoreID(), uxTaskPriorityGet(NULL));

    // Wait for first job
    while (!s_miningActive) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
    Serial.println("[MINER1] Got first job, starting S3 software-midstate mining (nonce-hi)");

    while (true) {
        if (!s_miningActive) {
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        s_core1Mining = true;

        // Copy job data
        xSemaphoreTake(s_jobMutex, portMAX_DELAY);
        memcpy(&hb, &s_pendingBlock, sizeof(block_header_t));
        strncpy(jobId, s_currentJobId, MAX_JOB_ID_LEN);
        xSemaphoreGive(s_jobMutex);

        // The ESP32-S3 SHA peripheral cannot resume hashing from an externally
        // written midstate: writing the SHA_H registers and issuing SHA_CONTINUE is
        // ignored by the engine, so the old pipelined-assembly hot loop computed the
        // wrong first-SHA digest. Every "candidate" then failed the software
        // re-verification and the device submitted ZERO shares while still reporting
        // a high (but fake) hashrate. See issues #28, #10, #5.
        //
        // Fix: mine in software using the BitsyMiner midstate path, exactly like
        // Core 0. Correct and pool-valid; throughput is roughly half the old fake
        // rate but the shares are real. (A correct HW path would have to re-hash
        // block 1 every nonce -- no midstate caching -- a possible future optimization.)
        miner_sha256_midstate(&sw_midstate, &hb);

        // Core 1 scans the upper half of the nonce range; Core 0 takes the lower half.
        hb.nonce = s_startNonce[minerId];

        uint32_t yieldCounter = 0;
        while (s_miningActive) {
            // Pure software double-SHA256 from the cached midstate (no HW contention)
            if (miner_sha256_header(&sw_midstate, &ctx, &hb)) {
                hashCheck(jobId, &ctx, hb.timestamp, hb.nonce);
            }
            hb.nonce++;
            s_stats.hashes++;
            s_core1Hashes++;

            // Yield periodically so WiFi/Stratum/monitor tasks run (prevents WDT)
            if (++yieldCounter >= CORE_0_YIELD_COUNT) {
                yieldCounter = 0;
                vTaskDelay(1);
            }
        }

        s_core1Mining = false;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

#else
// Fallback for ESP32-C3/S2: Use sequential HAL-based mining with Midstate Optimization

// One-shot boot check for the raw-register HW path below: run a fixed header
// + nonce through sha256_ll_double_hash_full and byte-compare against the
// software reference (the pool-proven path). On untested silicon a wrong
// register sequence would otherwise fail silently -- fast hashrate counter,
// zero shares, no logs (#34) -- so main.cpp runs this before spawning the
// miner and falls back to the software task on mismatch.
// Vector: all-zero 80-byte header, nonce 0x0000C4E6. Its true double-SHA256
// starts with 0x000025EE, so both 16-bit early-reject gates pass and the
// full digests are actually written out for comparison.
bool miner_c3s2_hw_sha_selftest(void) {
    block_header_t hb = {};
    hb.nonce = 0x0000C4E6;

    uint32_t header_swapped[20];
    uint32_t *header_words = (uint32_t *)&hb;
    for (int i = 0; i < 20; i++) {
        header_swapped[i] = __builtin_bswap32(header_words[i]);
    }

    sha256_hash_t sw_midstate, swHash, hwHash;
    miner_sha256_midstate(&sw_midstate, &hb);
    bool swOk = miner_sha256_header(&sw_midstate, &swHash, &hb);

    sha256_ll_acquire();
    bool hwOk = sha256_ll_double_hash_full((const uint8_t *)header_swapped, hb.nonce, hwHash.bytes);
    sha256_ll_release();

    bool pass = swOk && hwOk && (memcmp(swHash.bytes, hwHash.bytes, sizeof(sha256_hash_t)) == 0);
    if (pass) {
        Serial.println("[SHA-SELFTEST] HW full double-hash PASS - using hardware SHA miner");
    } else {
        Serial.println("[SHA-SELFTEST] HW full double-hash FAIL - falling back to software miner");
        Serial.printf("[SHA-SELFTEST] swOk=%d hwOk=%d\n", swOk, hwOk);
        Serial.printf("[SHA-SELFTEST] SW hash[28-31]=%02x%02x%02x%02x\n",
                      swHash.bytes[28], swHash.bytes[29], swHash.bytes[30], swHash.bytes[31]);
        Serial.printf("[SHA-SELFTEST] HW hash[28-31]=%02x%02x%02x%02x (000025ee on PASS)\n",
                      hwHash.bytes[28], hwHash.bytes[29], hwHash.bytes[30], hwHash.bytes[31]);
    }
    return pass;
}

void miner_task_core1(void *param) {
    block_header_t hb;          // unswapped header (nonce source + software verify)
    sha256_hash_t hwHash;       // hardware double-SHA result
    sha256_hash_t swHash;       // software re-hash for verification
    sha256_hash_t sw_midstate;  // software midstate for verification
    char jobId[MAX_JOB_ID_LEN];
    uint32_t minerId = 1;

    Serial.printf("[MINER1] Started on core %d (HW SHA full double-hash, priority %d)\n",
                  xPortGetCoreID(), uxTaskPriorityGet(NULL));

    // Wait for first job
    while (!s_miningActive) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
    Serial.println("[MINER1] Got first job, starting HW SHA mining loop");

    while (true) {
        if (!s_miningActive) {
            s_core1Mining = false;
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        s_core1Mining = true;

        // Copy job data
        xSemaphoreTake(s_jobMutex, portMAX_DELAY);
        memcpy(&hb, &s_pendingBlock, sizeof(block_header_t));
        strncpy(jobId, s_currentJobId, MAX_JOB_ID_LEN);
        xSemaphoreGive(s_jobMutex);

        // Byte-swapped header (big-endian words) for the hardware SHA engine
        uint32_t header_swapped[20];
        uint32_t *header_words = (uint32_t *)&hb;
        for (int i = 0; i < 20; i++) {
            header_swapped[i] = __builtin_bswap32(header_words[i]);
        }
        const uint8_t *header_bytes = (const uint8_t *)header_swapped;

        // Software midstate on the UNSWAPPED header, used to re-verify candidates
        miner_sha256_midstate(&sw_midstate, &hb);

        hb.nonce = s_startNonce[minerId];

        sha256_ll_acquire();

        uint32_t yieldCounter = 0;
        while (s_miningActive) {
            // Full hardware double-SHA256. Re-hashes block 1 every nonce (no midstate
            // restore -- seeded SHA_H state must be big-endian here, see #34 and
            // espressif/esp-idf#12440 -- and re-hashing block 1 avoids it entirely).
            if (sha256_ll_double_hash_full(header_bytes, hb.nonce, hwHash.bytes)) {
                // The raw-register HW path is not yet hardware-verified on these chips,
                // so re-hash in software (the proven BitsyMiner path) before submitting.
                // This gate guarantees a wrong HW hash can never become a bad share.
                bool swVerified = miner_sha256_header(&sw_midstate, &swHash, &hb);
                #if defined(DEBUG_SHARE_VALIDATION)
                Serial.printf("[HW-DBG] candidate nonce=%08lx SW verify=%s hash[28-31]=%02x%02x%02x%02x\n",
                              (unsigned long)hb.nonce, swVerified ? "PASS" : "FAIL",
                              swHash.bytes[28], swHash.bytes[29], swHash.bytes[30], swHash.bytes[31]);
                #endif
                if (swVerified) {
                    hashCheck(jobId, &swHash, hb.timestamp, hb.nonce);
                }
            }

            hb.nonce++;
            s_stats.hashes++;
            s_core1Hashes++;

            // Single shared core: yield often so WiFi/Stratum/Monitor stay responsive.
            if ((++yieldCounter & 0x7FF) == 0) {
                sha256_ll_release();
                vTaskDelay(1);
                sha256_ll_acquire();
            }
        }

        sha256_ll_release();
        s_core1Mining = false;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

#endif // CONFIG_IDF_TARGET_ESP32
