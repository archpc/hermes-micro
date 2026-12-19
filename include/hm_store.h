#ifndef HM_STORE_H
#define HM_STORE_H

#include "hm_hal.h"
#include "hm_sse.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum hm_role {
    HM_ROLE_SYSTEM    = 0,
    HM_ROLE_USER      = 1,
    HM_ROLE_ASSISTANT = 2,
    HM_ROLE_TOOL      = 3
} hm_role_t;

/* Explicit lifecycle retention flags persisted with every message record. */
#define HM_RETAIN_NONE       0x00u
#define HM_RETAIN_SYSTEM     0x01u /* system instructions (always set for HM_ROLE_SYSTEM) */
#define HM_RETAIN_STATE      0x02u /* essential conversational state */
#define HM_RETAIN_AUTH       0x04u /* authorization policy or approval decision */
#define HM_RETAIN_UNRESOLVED 0x08u /* derived at runtime: unresolved assistant tool_calls */

typedef struct hm_msg {
    hm_role_t           role;
    uint8_t             retain_flags;
    char                uid[48];
    char                tool_call_id[HM_TOOL_ID_MAX];
    char                tool_name[HM_TOOL_NAME_MAX];
    char               *content;      /* heap-allocated via HAL */
    size_t              content_len;
    hm_sse_tool_call_t *tool_calls;   /* heap-allocated via HAL only when tool_call_count > 0 */
    size_t              tool_call_count;
    bool                interrupted;  /* true if recovered as incomplete/aborted */
} hm_msg_t;

#define HM_MAX_MESSAGES 64

typedef struct hm_transcript {
    char     session_id[64];
    hm_msg_t msgs[HM_MAX_MESSAGES];
    size_t   count;
    uint32_t next_seq;
} hm_transcript_t;

typedef struct hm_recovery_report {
    size_t replayed_records;
    size_t missing_tool_results;
    bool   had_interrupted_turn;
    char   interrupted_call_ids[HM_MAX_TOOL_CALLS][HM_TOOL_ID_MAX];
} hm_recovery_report_t;

void hm_transcript_init(hm_transcript_t *t, const char *session_id);
void hm_transcript_free(hm_transcript_t *t, const hm_hal_t *hal);

/*
 * Durable append: writes to HAL store FIRST (persist-before-execute).
 * Returns 0 on durable commit, non-zero if store failed (caller MUST abort turn).
 */
int hm_store_append_msg(hm_transcript_t *t,
                        const hm_hal_t *hal,
                        hm_role_t role,
                        const char *content,
                        const char *tool_call_id,
                        const char *tool_name,
                        const hm_sse_tool_call_t *tool_calls,
                        size_t tool_call_count);

/*
 * Durable append with explicit retention flags. Automatically sets
 * HM_RETAIN_SYSTEM when role == HM_ROLE_SYSTEM. Fails closed before mutating
 * the durable store or transcript if no evictable slot exists when full.
 */
int hm_store_append_msg_ex(hm_transcript_t *t,
                           const hm_hal_t *hal,
                           hm_role_t role,
                           const char *content,
                           const char *tool_call_id,
                           const char *tool_name,
                           const hm_sse_tool_call_t *tool_calls,
                           size_t tool_call_count,
                           uint8_t retain_flags);

/* True when msg[idx] must be retained across eviction and compaction. */
bool hm_msg_is_retained(const hm_transcript_t *t, size_t idx);

/*
 * Replay session from HAL store and detect interrupted turns
 * (assistant tool_calls persisted without matching role:tool results).
 * Preserves aborted/error run by recording synthetic aborted tool results
 * rather than silently dropping or re-executing them.
 */
int hm_store_recover(hm_transcript_t *t,
                     const hm_hal_t *hal,
                     hm_recovery_report_t *report);

/* Canonical hash of current transcript for usage anchoring */
void hm_transcript_hashes(const hm_transcript_t *t,
                          uint64_t *prefix_hash_out,
                          uint64_t *last_msg_hash_out,
                          size_t *total_chars_out);

#ifdef __cplusplus
}
#endif

#endif /* HM_STORE_H */
