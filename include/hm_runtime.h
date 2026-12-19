#ifndef HM_RUNTIME_H
#define HM_RUNTIME_H

#include "hm_acct.h"
#include "hm_approval.h"
#include "hm_delegate.h"
#include "hm_hal.h"
#include "hm_store.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HM_MAX_TOOLS 16
#define HM_REQUEST_MAX_BYTES 8192u

typedef int (*hm_tool_fn)(void *tool_ctx,
                          const char *args_json,
                          char *out_buf,
                          size_t out_cap);

typedef struct hm_tool_def {
    const char *name;
    const char *description;
    const char *params_schema_json;
    hm_tool_fn  handler;
    void       *tool_ctx;
    bool        mutating;          /* stripped in HM_DELEG_READ_ONLY */
    bool        requires_approval; /* routed through hm_approval_check */
} hm_tool_def_t;

typedef struct hm_request_plan {
    bool   valid;
    bool   compacted;
    size_t original_len;    /* serialized JSON length before compaction (excl. NUL) */
    size_t final_len;       /* serialized JSON length after compaction (excl. NUL) */
    size_t compact_end;     /* non-system messages at indices < compact_end omitted */
    size_t omitted_count;   /* number of non-system messages omitted */
    size_t preserved_sys;   /* number of HM_ROLE_SYSTEM messages preserved < compact_end */
} hm_request_plan_t;

typedef struct hm_runtime {
    const hm_hal_t        *hal;
    char                   model[64];
    char                   system_prompt[512];
    int                    max_iterations;

    hm_transcript_t        transcript;
    hm_approval_policy_t   approval;
    hm_token_bucket_t      usage;
    hm_usage_anchor_t      anchor;
    hm_compaction_policy_t compaction;
    hm_deleg_manager_t     deleg;

    hm_tool_def_t          tools[HM_MAX_TOOLS];
    size_t                 tool_count;

    bool                   interrupt_requested;
    uint32_t               compaction_count;
    uint32_t               last_omitted_msgs;
    size_t                 last_req_orig_bytes;
    size_t                 last_req_final_bytes;
} hm_runtime_t;

typedef enum hm_turn_status {
    HM_TURN_OK            = 0,
    HM_TURN_STORE_ERROR   = 1, /* persist-before-execute failure aborted turn */
    HM_TURN_TRANSPORT_ERR = 2,
    HM_TURN_BUDGET_LIMIT  = 3,
    HM_TURN_INTERRUPTED   = 4,
    HM_TURN_REQUEST_TOO_LARGE = 5 /* preflight rejected an oversized request */
} hm_turn_status_t;

void hm_runtime_init(hm_runtime_t *rt,
                     const hm_hal_t *hal,
                     const char *session_id,
                     const char *model,
                     const char *system_prompt);

void hm_runtime_free(hm_runtime_t *rt);

bool hm_runtime_register_tool(hm_runtime_t *rt, const hm_tool_def_t *def);

/*
 * Validate all runtime and transcript fields consumed by hashing, planning,
 * compaction, and request serialization (bounds, enums, NUL termination,
 * tool-call fields, and tool_call/tool pairing). Zero heap allocations.
 */
bool hm_runtime_validate_transcript(const hm_runtime_t *rt);

/*
 * Validate the transcript and compute a bounded, non-destructive request plan
 * fitting within HM_REQUEST_MAX_BYTES (including trailing NUL). Performs zero
 * heap allocations. Retention invariants:
 *   - rt->system_prompt and all HM_ROLE_SYSTEM messages are always retained.
 *   - Registered tool schemas (rt->tools[]) are always retained.
 *   - Active user turn (last HM_ROLE_USER through count-1) is always retained.
 *   - Unresolved assistant tool_calls and messages flagged HM_RETAIN_STATE or
 *     HM_RETAIN_AUTH are never silently discarded.
 *
 * Returns:
 *   0  -> valid plan written to *plan
 *  -1  -> malformed runtime/transcript/overflow (fail closed)
 *  -2  -> cannot safely compact within HM_REQUEST_MAX_BYTES (fail closed)
 */
int hm_runtime_plan_request(const hm_runtime_t *rt, hm_request_plan_t *plan);

/*
 * Run one synchronous user turn:
 *   persist user msg -> loop (preflight compaction -> transport SSE ->
 *   record usage -> if tool_calls: persist-before-execute -> approval ->
 *   execute -> persist tool results; else persist assistant text -> done).
 */
hm_turn_status_t hm_runtime_run_turn(hm_runtime_t *rt,
                                     const char *user_input,
                                     char *final_out,
                                     size_t final_cap);

#ifdef __cplusplus
}
#endif

#endif /* HM_RUNTIME_H */
