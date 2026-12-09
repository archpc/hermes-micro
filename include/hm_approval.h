#ifndef HM_APPROVAL_H
#define HM_APPROVAL_H

#include "hm_hal.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum hm_approval_mode {
    HM_APPROVAL_MANUAL = 0,
    HM_APPROVAL_SMART  = 1, /* maps to manual in MVP */
    HM_APPROVAL_OFF    = 2
} hm_approval_mode_t;

typedef enum hm_approval_verdict {
    HM_VERDICT_ALLOW   = 0,
    HM_VERDICT_DENY    = 1,
    HM_VERDICT_PENDING = 2  /* non-executable */
} hm_approval_verdict_t;

#define HM_MAX_RULES      16
#define HM_RULE_LEN      128

typedef struct hm_approval_policy {
    hm_approval_mode_t mode;
    bool               yolo_frozen;      /* captured at init; cannot be escalated later */
    bool               unattended;       /* cron/background: defaults to DENY */
    bool               unattended_allow; /* explicit opt-in; floors still win */
    uint32_t           timeout_s;        /* default 300 */

    char               user_deny[HM_MAX_RULES][HM_RULE_LEN];
    size_t             user_deny_count;

    char               allowlist[HM_MAX_RULES][HM_RULE_LEN];
    size_t             allowlist_count;

    char               session_allow[HM_MAX_RULES][HM_RULE_LEN];
    size_t             session_allow_count;
} hm_approval_policy_t;

typedef struct hm_approval_result {
    hm_approval_verdict_t verdict;
    bool                  approved;         /* true ONLY when verdict == HM_VERDICT_ALLOW */
    bool                  approval_pending; /* true when verdict == HM_VERDICT_PENDING */
    bool                  floor_blocked;    /* true if blocked by unconditional floor */
    char                  reason[128];
} hm_approval_result_t;

void hm_approval_init(hm_approval_policy_t *pol,
                      hm_approval_mode_t mode,
                      bool yolo,
                      bool unattended);

bool hm_approval_add_deny(hm_approval_policy_t *pol, const char *pattern);
bool hm_approval_add_allow(hm_approval_policy_t *pol, const char *exact_simple_cmd);

/*
 * Fixed guard pipeline order:
 *   1. Unconditional floors (privilege elevation, hardline, user-deny)
 *   2. Frozen YOLO / mode:off
 *   3. Exact simple-command allowlist / session allowlist
 *   4. Unattended mode (defaults to DENY)
 *   5. Interactive human prompt (silence/timeout/error -> DENY)
 */
hm_approval_result_t hm_approval_check(hm_approval_policy_t *pol,
                                       const hm_hal_t *hal,
                                       const char *tool_name,
                                       const char *command,
                                       bool requires_approval);

/* Exposed for unit testing privilege detection directly */
bool hm_detect_privileged_command(const char *cmd, char *reason_out, size_t reason_cap);

#ifdef __cplusplus
}
#endif

#endif /* HM_APPROVAL_H */
