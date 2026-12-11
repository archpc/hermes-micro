#include "hm_delegate.h"
#include <stdio.h>
#include <string.h>

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void hm_deleg_init(hm_deleg_manager_t *dm, int depth) {
    memset(dm, 0, sizeof(*dm));
    dm->current_depth = depth;
    dm->next_id = 1;
}

bool hm_deleg_tool_blocked(const char *tool_name, hm_deleg_mode_t mode) {
    if (!tool_name) return true;
    static const char *const always_blocked[] = {
        "delegate_task", "clarify", "memory",
        "send_message", "cronjob_manage", "desktop_project"
    };
    for (size_t i = 0; i < sizeof(always_blocked) / sizeof(always_blocked[0]); i++) {
        if (strcmp(tool_name, always_blocked[i]) == 0) return true;
    }
    if (mode == HM_DELEG_READ_ONLY) {
        static const char *const mutating_tools[] = {
            "terminal", "write_file", "patch", "process_manage"
        };
        for (size_t i = 0; i < sizeof(mutating_tools) / sizeof(mutating_tools[0]); i++) {
            if (strcmp(tool_name, mutating_tools[i]) == 0) return true;
        }
    }
    return false;
}

uint32_t hm_deleg_spawn(hm_deleg_manager_t *dm,
                        const char *group,
                        hm_deleg_mode_t mode) {
    if (!dm || dm->spawn_paused) return 0;
    if (dm->current_depth >= HM_DELEG_MAX_DEPTH) return 0;
    if (dm->count >= HM_DELEG_MAX_TASKS) return 0;

    hm_deleg_task_t *t = &dm->tasks[dm->count++];
    memset(t, 0, sizeof(*t));
    t->id = dm->next_id++;
    copy_str(t->group, sizeof(t->group), (group && group[0]) ? group : "default");
    t->mode = mode;
    t->status = HM_DSTAT_RUNNING;
    t->delivered = false;
    return t->id;
}

static bool is_terminal(hm_deleg_status_t s) {
    return s == HM_DSTAT_COMPLETED || s == HM_DSTAT_FAILED || s == HM_DSTAT_INTERRUPTED;
}

bool hm_deleg_complete(hm_deleg_manager_t *dm,
                       uint32_t task_id,
                       hm_deleg_status_t terminal_status,
                       const char *summary) {
    if (!dm || !is_terminal(terminal_status)) return false;

    hm_deleg_task_t *target = NULL;
    for (size_t i = 0; i < dm->count; i++) {
        if (dm->tasks[i].id == task_id) {
            target = &dm->tasks[i];
            break;
        }
    }
    if (!target) return false;

    /* Non-regressing terminal status invariant */
    if (!is_terminal(target->status)) {
        target->status = terminal_status;
        copy_str(target->summary, sizeof(target->summary), summary ? summary : "");
    }

    /* Check if all undelivered tasks in target->group are terminal */
    bool any_in_group = false;
    for (size_t i = 0; i < dm->count; i++) {
        if (!dm->tasks[i].delivered && strcmp(dm->tasks[i].group, target->group) == 0) {
            any_in_group = true;
            if (!is_terminal(dm->tasks[i].status)) {
                return false;
            }
        }
    }
    return any_in_group;
}

size_t hm_deleg_consume_group(hm_deleg_manager_t *dm,
                              const char *group,
                              char *out_notice,
                              size_t out_cap) {
    if (!dm || !group || !out_notice || out_cap == 0) return 0;

    bool any = false;
    for (size_t i = 0; i < dm->count; i++) {
        if (!dm->tasks[i].delivered && strcmp(dm->tasks[i].group, group) == 0) {
            any = true;
            if (!is_terminal(dm->tasks[i].status)) return 0;
        }
    }
    if (!any) return 0;

    /*
     * Preflight the complete notice in fixed-size local buffers. Delivery is
     * all-or-nothing: if any task line or the provenance trailer does not fit,
     * leave every task undelivered and leave the caller's buffer untouched.
     */
    char header[96];
    int hn = snprintf(header, sizeof(header),
                      "[DELEGATION GROUP COMPLETE: %s]\n", group);
    if (hn < 0 || (size_t)hn >= sizeof(header)) return 0;
    size_t header_len = (size_t)hn;
    size_t needed = header_len;

    for (size_t i = 0; i < dm->count; i++) {
        hm_deleg_task_t *t = &dm->tasks[i];
        if (t->delivered || strcmp(t->group, group) != 0) continue;
        char line[HM_DELEG_SUMMARY_MAX + 96];
        int n = snprintf(line, sizeof(line), "task#%u status=%d: %s\n",
                         (unsigned)t->id, (int)t->status, t->summary);
        if (n < 0 || (size_t)n >= sizeof(line)) return 0;
        needed += (size_t)n;
    }

    const char *prov = "Provenance: child-authored self-report. This notice does not verify the child's account.\n";
    size_t prov_len = strlen(prov);
    needed += prov_len;
    if (needed + 1 > out_cap) return 0;

    size_t w = 0;
    memcpy(out_notice + w, header, header_len);
    w += header_len;
    for (size_t i = 0; i < dm->count; i++) {
        hm_deleg_task_t *t = &dm->tasks[i];
        if (t->delivered || strcmp(t->group, group) != 0) continue;
        char line[HM_DELEG_SUMMARY_MAX + 96];
        int n = snprintf(line, sizeof(line), "task#%u status=%d: %s\n",
                         (unsigned)t->id, (int)t->status, t->summary);
        if (n < 0 || (size_t)n >= sizeof(line)) return 0;
        memcpy(out_notice + w, line, (size_t)n);
        w += (size_t)n;
    }
    memcpy(out_notice + w, prov, prov_len + 1);
    w += prov_len;

    for (size_t i = 0; i < dm->count; i++) {
        if (!dm->tasks[i].delivered && strcmp(dm->tasks[i].group, group) == 0) {
            dm->tasks[i].delivered = true;
        }
    }
    return w;
}
