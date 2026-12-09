#include "hm_acct.h"
#include <string.h>

void hm_bucket_init(hm_token_bucket_t *b) {
    memset(b, 0, sizeof(*b));
    b->reasoning_subset = -1;
}

void hm_bucket_add_usage(hm_token_bucket_t *b, const hm_sse_usage_t *u) {
    if (!b) return;
    b->api_calls++;
    if (!u || !u->present) return;

    int64_t cache_r = (u->cached_tokens > 0) ? u->cached_tokens : 0;
    int64_t cache_w = (u->cache_write_tokens > 0) ? u->cache_write_tokens : 0;
    int64_t uncached = u->prompt_tokens - cache_r - cache_w;
    if (uncached < 0) uncached = 0;

    b->uncached_input += uncached;
    b->cache_read += cache_r;
    b->cache_write += cache_w;
    b->input_total = b->uncached_input + b->cache_read + b->cache_write;
    b->output_total += u->completion_tokens;

    /* Reasoning is a subset of output_total and is NEVER added to grand_total */
    if (u->reasoning_tokens >= 0) {
        if (b->reasoning_subset < 0) b->reasoning_subset = 0;
        b->reasoning_subset += u->reasoning_tokens;
    }

    b->grand_total = b->input_total + b->output_total;
}

int64_t hm_estimate_tokens_rough(size_t total_chars) {
    return (int64_t)(total_chars / 4);
}

uint64_t hm_fnv1a64_init(void) {
    return 14695981039346656037ULL;
}

uint64_t hm_fnv1a64_update(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void hm_anchor_capture(hm_usage_anchor_t *a, size_t msg_count,
                       uint64_t prefix_hash, uint64_t last_msg_hash,
                       int64_t prompt_tokens, int64_t completion_tokens) {
    if (!a) return;
    if (prompt_tokens <= 0) return;
    a->valid = true;
    a->msg_count = msg_count;
    a->prefix_hash = prefix_hash;
    a->last_msg_hash = last_msg_hash;
    a->anchored_tokens = prompt_tokens + (completion_tokens > 0 ? completion_tokens : 0);
}

bool hm_anchor_matches(hm_usage_anchor_t *a, size_t msg_count,
                       uint64_t prefix_hash, uint64_t last_msg_hash) {
    if (!a || !a->valid) return false;
    if (a->msg_count != msg_count ||
        a->prefix_hash != prefix_hash ||
        a->last_msg_hash != last_msg_hash) {
        /* Fail-closed: clear stale anchor on mismatch */
        a->valid = false;
        return false;
    }
    return true;
}

int64_t hm_anchor_effective_tokens(hm_usage_anchor_t *a, size_t msg_count,
                                   uint64_t prefix_hash, uint64_t last_msg_hash,
                                   int64_t delta_rough_tokens, int64_t fallback_rough) {
    if (hm_anchor_matches(a, msg_count, prefix_hash, last_msg_hash)) {
        return a->anchored_tokens + (delta_rough_tokens > 0 ? delta_rough_tokens : 0);
    }
    return fallback_rough;
}

void hm_compaction_init(hm_compaction_policy_t *cp, int64_t window, int64_t max_out) {
    memset(cp, 0, sizeof(*cp));
    cp->context_window = (window < HM_MIN_CONTEXT_WINDOW) ? HM_MIN_CONTEXT_WINDOW : window;
    cp->max_output_tokens = (max_out > 0) ? max_out : 4096;
    cp->threshold_percent = (cp->context_window < 524288) ? 75 : 85;
}

int64_t hm_compaction_threshold(const hm_compaction_policy_t *cp) {
    if (!cp) return 0;
    int64_t usable = cp->context_window - cp->max_output_tokens;
    if (usable < 1024) usable = 1024;
    return (usable * cp->threshold_percent) / 100;
}

bool hm_compaction_should_trigger(const hm_compaction_policy_t *cp, int64_t pressure_tokens) {
    if (!cp || cp->blocked_latch || cp->strikes >= 2) return false;
    return pressure_tokens >= hm_compaction_threshold(cp);
}
