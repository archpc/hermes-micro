#ifndef HM_TEST_SUITE_H
#define HM_TEST_SUITE_H

#include "hm_hal.h"
#include <stddef.h>
#include <stdint.h>

typedef struct hm_test_report {
    uint32_t passed;
    uint32_t failed;
    uint64_t parity_hash;  /* FNV-1a over check names + pass/fail tags only.
                            * Repetition digest, not output or coverage proof. */
    uint64_t elapsed_us;
    size_t   peak_bytes;
    size_t   current_bytes;
    char     first_failure[128];
} hm_test_report_t;

/*
 * Run the complete deterministic offline Phase 0 test suite using the supplied
 * platform clock and tracked allocator. Identical code runs on host & Broadway.
 */
void hm_run_phase0_suite(uint64_t (*now_us)(void *ctx),
                         void *(*alloc_fn)(void *ctx, size_t size),
                         void  (*free_fn)(void *ctx, void *ptr),
                         void  (*mem_stats_fn)(void *ctx, hm_mem_stats_t *out),
                         void *plat_ctx,
                         hm_test_report_t *out);

#endif /* HM_TEST_SUITE_H */
