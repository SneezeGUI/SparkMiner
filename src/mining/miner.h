/*
 * SparkMiner - Mining Core
 * High-performance Bitcoin mining for ESP32
 *
 * Based on BitsyMiner by Justin Williams (GPL v3)
 *
 * Features:
 * - Dual-core mining (Core 0 + Core 1)
 * - Midstate optimization (75% less work per hash)
 * - Hardware SHA-256 via direct register access (300-500 KH/s)
 */

#ifndef MINER_H
#define MINER_H

#include <Arduino.h>
#include "sha256_types.h"
#include "sha256_hw.h"
#include "../stratum/stratum_types.h"

/**
 * Initialize mining subsystem
 * - Disables watchdog timer
 * - Disables power management (no sleep)
 * - Creates mining tasks on both cores
 */
void miner_init();

/**
 * Start mining with new job
 * Called when pool sends mining.notify
 *
 * @param job Stratum job from pool
 */
void miner_start_job(const stratum_job_t *job);

/**
 * Stop mining
 * Called on pool disconnect or shutdown
 */
void miner_stop();

/**
 * Pause mining and ignore new jobs (firmware update).
 * After resuming, mining starts with the next job from the pool.
 */
void miner_set_paused(bool paused);

/**
 * Check if mining is active
 */
bool miner_is_running();

/**
 * Get current mining statistics
 */
mining_stats_t* miner_get_stats();

/**
 * Per-core counters and correctness of the hardware SHA loop (classic ESP32).
 * A correct loop reports one candidate per 65536 hashes on average;
 * hwUnconfirmed counts candidates the software check rejected.
 */
typedef struct {
    uint64_t hashesCore0;
    uint64_t hashesCore1;
    uint32_t hwCandidates;
    uint32_t hwUnconfirmed;
    const char *shaLoop;    // "" where there is no loop to choose
} miner_core_stats_t;
void miner_get_core_stats(miner_core_stats_t *out);

/**
 * Mining task for Core 0 (software SHA, lower priority)
 * Yields periodically to allow WiFi/Stratum/Display tasks
 */
void miner_task_core0(void *param);

/**
 * Mining task for Core 1 (dedicated, high priority)
 * Uses pipelined SHA for maximum throughput
 */
void miner_task_core1(void *param);

/**
 * One-shot boot self-test for single-core (C3/S2) builds: verifies the
 * raw-register HW double-hash against the software reference so unproven
 * silicon falls back to the software miner instead of failing silently.
 * Only defined for single-core targets (issue #34).
 */
bool miner_c3s2_hw_sha_selftest(void);

/**
 * Set pool difficulty for share validation
 */
void miner_set_difficulty(double poolDifficulty);

/**
 * Get current pool difficulty
 */
double miner_get_difficulty();

/**
 * Set extra nonce from pool subscription
 */
void miner_set_extranonce(const char *extraNonce1, int extraNonce2Size);

#endif // MINER_H
