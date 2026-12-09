#ifndef HM_DELEGATE_H
#define HM_DELEGATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HM_DELEG_MAX_DEPTH     1
#define HM_DELEG_MAX_TASKS     8
#define HM_DELEG_GROUP_MAX    32
#define HM_DELEG_SUMMARY_MAX 512

typedef enum hm_deleg_mode {
    HM_DELEG_AUTO      = 0,
    HM_DELEG_READ_ONLY = 1,
    HM_DELEG_WRITE     = 2
} hm_deleg_mode_t;

typedef enum hm_deleg_status {
    HM_DSTAT_PENDING     = 0,
    HM_DSTAT_RUNNING     = 1,
    HM_DSTAT_COMPLETED   = 2,
    HM_DSTAT_FAILED      = 3,
    HM_DSTAT_INTERRUPTED = 4
} hm_deleg_status_t;

typedef struct hm_deleg_task {
    uint32_t          id;
    char              group[HM_DELEG_GROUP_MAX];
    hm_deleg_mode_t   mode;
    hm_deleg_status_t status;
    bool              delivered;
    char              summary[HM_DELEG_SUMMARY_MAX];
} hm_deleg_task_t;

typedef struct hm_deleg_manager {
    int             current_depth;
    bool            spawn_paused;
    hm_deleg_task_t tasks[HM_DELEG_MAX_TASKS];
    size_t          count;
    uint32_t        next_id;
} hm_deleg_manager_t;

void hm_deleg_init(hm_deleg_manager_t *dm, int depth);

/* Returns true if tool_name is blocked for delegated children */
bool hm_deleg_tool_blocked(const char *tool_name, hm_deleg_mode_t mode);

/* Spawn a task in a completion group; returns task id (>0) or 0 if refused */
uint32_t hm_deleg_spawn(hm_deleg_manager_t *dm,
                        const char *group,
                        hm_deleg_mode_t mode);

/*
 * Complete a task (non-regressing terminal status).
 * Returns true if the task's entire completion group is now ready for delivery.
 */
bool hm_deleg_complete(hm_deleg_manager_t *dm,
                       uint32_t task_id,
                       hm_deleg_status_t terminal_status,
                       const char *summary);

/*
 * Consume a ready completion group into `out_notice` (includes child-authored
 * self-report provenance notice). Returns bytes written, or 0 if not ready.
 */
size_t hm_deleg_consume_group(hm_deleg_manager_t *dm,
                              const char *group,
                              char *out_notice,
                              size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* HM_DELEGATE_H */
