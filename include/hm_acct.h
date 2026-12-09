#ifndef HM_ACCT_H
#define HM_ACCT_H

#include "hm_sse.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HM_MIN_CONTEXT_WINDOW 65536

/*
 * Token bucket invariant:
 *   input = uncached + cache_read + cache_write
 *   total = input + output
 *   reasoning is a SUBSET of output and is NEVER added again.
 *   Unavailable fields are -1 (NULL/N/A), never 0.
 */
typedef struct hm_token_bucket {
    int64_t uncached_input;
    int64_t cache_read;
    int64_t cache_write;
    int64_t input_total;
    int64_t output_total;
    int64_t reasoning_subset; /* -1 if unavailable */
    int64_t grand_total;
    uint32_t api_calls;
} hm_token_bucket_t;

typedef struct hm_usage_anchor {
    bool     valid;
    size_t   msg_count;
    uint64_t prefix_hash;    /* FNV-1a 64-bit over canonical messages[0..n-1] */
    uint64_t last_msg_hash;  /* FNV-1a 64-bit over messages[n-1] */
    int64_t  anchored_tokens;/* prompt + completion at capture */
} hm_usage_anchor_t;

typedef struct hm_compaction_policy {
    int64_t  context_window;     /* clamped to >= HM_MIN_CONTEXT_WINDOW */
    int64_t  max_output_tokens;
    int      threshold_percent;  /* default 85 (cap) or 75 for <512K */
    bool     blocked_latch;
    int      strikes;            /* breaker at 2 strikes */
} hm_compaction_policy_t;

void hm_bucket_init(hm_token_bucket_t *b);
void hm_bucket_add_usage(hm_token_bucket_t *b, const hm_sse_usage_t *u);

/* Rough preflight estimate: chars / 4 */
int64_t hm_estimate_tokens_rough(size_t total_chars);

/* Canonical FNV-1a 64-bit hash helper */
uint64_t hm_fnv1a64_init(void);
uint64_t hm_fnv1a64_update(uint64_t h, const void *data, size_t len);

/* Usage anchor: fail-closed match; clears on mismatch */
void    hm_anchor_capture(hm_usage_anchor_t *a, size_t msg_count,
                          uint64_t prefix_hash, uint64_t last_msg_hash,
                          int64_t prompt_tokens, int64_t completion_tokens);
bool    hm_anchor_matches(hm_usage_anchor_t *a, size_t msg_count,
                          uint64_t prefix_hash, uint64_t last_msg_hash);
int64_t hm_anchor_effective_tokens(hm_usage_anchor_t *a, size_t msg_count,
                                   uint64_t prefix_hash, uint64_t last_msg_hash,
                                   int64_t delta_rough_tokens, int64_t fallback_rough);

/* Preflight compaction threshold math: (max(window, 64K) - max_output) * pct / 100 */
void    hm_compaction_init(hm_compaction_policy_t *cp, int64_t window, int64_t max_out);
int64_t hm_compaction_threshold(const hm_compaction_policy_t *cp);
bool    hm_compaction_should_trigger(const hm_compaction_policy_t *cp, int64_t pressure_tokens);

#ifdef __cplusplus
}
#endif

#endif /* HM_ACCT_H */
