#include "hm_store.h"
#include "hm_acct.h"
#include "hm_json.h"
#include <limits.h>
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

void hm_transcript_init(hm_transcript_t *t, const char *session_id) {
    memset(t, 0, sizeof(*t));
    copy_str(t->session_id, sizeof(t->session_id), session_id ? session_id : "default");
    t->next_seq = 1;
}

static void free_msg_slot(hm_msg_t *m, const hm_hal_t *hal) {
    if (hal && hal->free) {
        if (m->content) hal->free(hal->ctx, m->content);
        if (m->tool_calls) hal->free(hal->ctx, m->tool_calls);
    }
    memset(m, 0, sizeof(*m));
}

void hm_transcript_free(hm_transcript_t *t, const hm_hal_t *hal) {
    if (!t) return;
    for (size_t i = 0; i < t->count; i++) {
        free_msg_slot(&t->msgs[i], hal);
    }
    t->count = 0;
}

static bool cstr_bounded(const char *s, size_t cap) {
    return s != NULL && cap > 0 && memchr(s, '\0', cap) != NULL;
}

static size_t cstr_len_bounded(const char *s, size_t cap) {
    if (!s || cap == 0) return 0;
    const char *z = (const char *)memchr(s, '\0', cap);
    return z ? (size_t)(z - s) : cap;
}

static bool valid_role_enum(hm_role_t r) {
    return (r == HM_ROLE_SYSTEM || r == HM_ROLE_USER ||
            r == HM_ROLE_ASSISTANT || r == HM_ROLE_TOOL);
}

static const char *role_to_str(hm_role_t r) {
    switch (r) {
    case HM_ROLE_SYSTEM:    return "system";
    case HM_ROLE_USER:      return "user";
    case HM_ROLE_ASSISTANT: return "assistant";
    case HM_ROLE_TOOL:      return "tool";
    default:                return "user";
    }
}

static bool parse_role_strict(const char *s, hm_role_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "system") == 0)    { *out = HM_ROLE_SYSTEM;    return true; }
    if (strcmp(s, "user") == 0)      { *out = HM_ROLE_USER;      return true; }
    if (strcmp(s, "assistant") == 0) { *out = HM_ROLE_ASSISTANT; return true; }
    if (strcmp(s, "tool") == 0)      { *out = HM_ROLE_TOOL;      return true; }
    return false;
}

static bool has_tool_result(const hm_transcript_t *t, size_t after_idx, const char *call_id) {
    if (!t || !cstr_bounded(call_id, HM_TOOL_ID_MAX) || !call_id[0]) return false;
    for (size_t i = after_idx + 1; i < t->count; i++) {
        const hm_msg_t *m = &t->msgs[i];
        if (m->role == HM_ROLE_TOOL &&
            cstr_bounded(m->tool_call_id, HM_TOOL_ID_MAX) &&
            strcmp(m->tool_call_id, call_id) == 0) {
            return true;
        }
    }
    return false;
}

static bool msg_has_unresolved_call(const hm_transcript_t *t, size_t idx) {
    const hm_msg_t *m = &t->msgs[idx];
    if (m->role != HM_ROLE_ASSISTANT || m->tool_call_count == 0 || !m->tool_calls) return false;
    if (m->tool_call_count > HM_MAX_TOOL_CALLS) return true;
    for (size_t j = 0; j < m->tool_call_count; j++) {
        const hm_sse_tool_call_t *tc = &m->tool_calls[j];
        if (!tc->active) continue;
        if (!cstr_bounded(tc->id, HM_TOOL_ID_MAX) || !tc->id[0]) return true;
        if (!has_tool_result(t, idx, tc->id)) return true;
    }
    return false;
}

static int find_assistant_for_tool_slot(const hm_transcript_t *t, size_t tool_idx) {
    const hm_msg_t *tm = &t->msgs[tool_idx];
    if (!cstr_bounded(tm->tool_call_id, HM_TOOL_ID_MAX) || !tm->tool_call_id[0]) return -1;
    for (size_t i = tool_idx; i > 0; i--) {
        const hm_msg_t *m = &t->msgs[i - 1];
        if (m->role != HM_ROLE_ASSISTANT || m->tool_call_count == 0 || !m->tool_calls) continue;
        if (m->tool_call_count > HM_MAX_TOOL_CALLS) continue;
        for (size_t j = 0; j < m->tool_call_count; j++) {
            const hm_sse_tool_call_t *tc = &m->tool_calls[j];
            if (tc->active && cstr_bounded(tc->id, HM_TOOL_ID_MAX) &&
                strcmp(tc->id, tm->tool_call_id) == 0) {
                return (int)(i - 1);
            }
        }
    }
    return -1;
}

static bool tool_belongs_to_assistant(const hm_msg_t *am, const hm_msg_t *tm) {
    if (tm->role != HM_ROLE_TOOL || !cstr_bounded(tm->tool_call_id, HM_TOOL_ID_MAX) ||
        !tm->tool_call_id[0]) {
        return false;
    }
    for (size_t j = 0; j < am->tool_call_count; j++) {
        const hm_sse_tool_call_t *tc = &am->tool_calls[j];
        if (tc->active && cstr_bounded(tc->id, HM_TOOL_ID_MAX) &&
            strcmp(tc->id, tm->tool_call_id) == 0) {
            return true;
        }
    }
    return false;
}

bool hm_msg_is_retained(const hm_transcript_t *t, size_t idx) {
    if (!t || idx >= t->count) return true;
    const hm_msg_t *m = &t->msgs[idx];
    if (m->role == HM_ROLE_SYSTEM) return true;
    if ((m->retain_flags & (HM_RETAIN_SYSTEM | HM_RETAIN_STATE | HM_RETAIN_AUTH)) != 0) return true;
    if (msg_has_unresolved_call(t, idx)) return true;
    if (m->role == HM_ROLE_ASSISTANT && m->tool_call_count > 0 && m->tool_calls &&
        m->tool_call_count <= HM_MAX_TOOL_CALLS) {
        for (size_t k = idx + 1; k < t->count; k++) {
            const hm_msg_t *tm = &t->msgs[k];
            if ((tm->retain_flags & (HM_RETAIN_SYSTEM | HM_RETAIN_STATE | HM_RETAIN_AUTH)) != 0 &&
                tool_belongs_to_assistant(m, tm)) {
                return true;
            }
        }
    }
    if (m->role == HM_ROLE_TOOL) {
        int aidx = find_assistant_for_tool_slot(t, idx);
        if (aidx >= 0) {
            const hm_msg_t *am = &t->msgs[aidx];
            if (am->role == HM_ROLE_SYSTEM ||
                (am->retain_flags & (HM_RETAIN_SYSTEM | HM_RETAIN_STATE | HM_RETAIN_AUTH)) != 0) {
                return true;
            }
        }
    }
    return false;
}

static int find_evictable_index(const hm_transcript_t *t) {
    for (size_t i = 0; i < t->count; i++) {
        if (hm_msg_is_retained(t, i)) continue;
        const hm_msg_t *m = &t->msgs[i];
        /* Never evict a tool result independently of its assistant message. */
        if (m->role == HM_ROLE_TOOL) continue;
        if (m->role == HM_ROLE_ASSISTANT && m->tool_call_count > 0) {
            /* Ensure none of this assistant's matching tool results are retained. */
            bool pinned_child = false;
            for (size_t k = i + 1; k < t->count; k++) {
                if (tool_belongs_to_assistant(m, &t->msgs[k]) && hm_msg_is_retained(t, k)) {
                    pinned_child = true;
                    break;
                }
            }
            if (pinned_child) continue;
        }
        return (int)i;
    }
    return -1;
}

/*
 * Bounded transcript eviction: never evicts HM_ROLE_SYSTEM, HM_RETAIN_*, or
 * unresolved assistant tool_calls. Evicts resolved assistant tool_calls
 * together with their matching tool results to prevent orphans.
 * Returns 0 on success, -1 if no evictable unit exists (fail closed).
 */
static int ensure_slot(hm_transcript_t *t, const hm_hal_t *hal) {
    if (!t || t->count > HM_MAX_MESSAGES) return -1;
    if (t->count < HM_MAX_MESSAGES) return 0;

    int idx = find_evictable_index(t);
    if (idx < 0) return -1;

    size_t evict = (size_t)idx;
    if (t->msgs[evict].role == HM_ROLE_ASSISTANT && t->msgs[evict].tool_call_count > 0) {
        bool drop[HM_MAX_MESSAGES];
        memset(drop, 0, sizeof(drop));
        drop[evict] = true;
        for (size_t k = evict + 1; k < t->count; k++) {
            if (tool_belongs_to_assistant(&t->msgs[evict], &t->msgs[k])) {
                drop[k] = true;
            }
        }
        size_t w = 0;
        for (size_t r = 0; r < t->count; r++) {
            if (drop[r]) {
                free_msg_slot(&t->msgs[r], hal);
            } else {
                if (w != r) t->msgs[w] = t->msgs[r];
                w++;
            }
        }
        for (size_t z = w; z < t->count; z++) memset(&t->msgs[z], 0, sizeof(hm_msg_t));
        t->count = w;
        return 0;
    }

    free_msg_slot(&t->msgs[evict], hal);
    for (size_t i = evict; i + 1 < t->count; i++) {
        t->msgs[i] = t->msgs[i + 1];
    }
    t->count--;
    memset(&t->msgs[t->count], 0, sizeof(hm_msg_t));
    return 0;
}

static void serialize_msg_record(hm_jw_t *w,
                                hm_role_t role,
                                uint8_t retain_flags,
                                const char *content,
                                const char *tool_call_id,
                                const char *tool_name,
                                const hm_sse_tool_call_t *tool_calls,
                                size_t tool_call_count) {
    const char *c = content ? content : "";
    char ret_buf[8];
    snprintf(ret_buf, sizeof(ret_buf), "%u", (unsigned)retain_flags);
    hm_jw_lit(w, "{\"role\":\"");
    hm_jw_lit(w, role_to_str(role));
    hm_jw_lit(w, "\",\"retain\":");
    hm_jw_raw(w, ret_buf, strlen(ret_buf));
    hm_jw_lit(w, ",\"content\":\"");
    hm_jw_esc(w, c, strlen(c));
    hm_jw_lit(w, "\",\"tool_call_id\":\"");
    hm_jw_esc(w, tool_call_id ? tool_call_id : "",
              tool_call_id ? strlen(tool_call_id) : 0);
    hm_jw_lit(w, "\",\"tool_name\":\"");
    hm_jw_esc(w, tool_name ? tool_name : "",
              tool_name ? strlen(tool_name) : 0);
    hm_jw_lit(w, "\",\"tool_calls\":[");

    bool first = true;
    for (size_t i = 0; i < tool_call_count && i < HM_MAX_TOOL_CALLS; i++) {
        if (!tool_calls[i].active) continue;
        if (!first) hm_jw_lit(w, ",");
        first = false;
        hm_jw_lit(w, "{\"id\":\"");
        hm_jw_esc(w, tool_calls[i].id, strlen(tool_calls[i].id));
        hm_jw_lit(w, "\",\"name\":\"");
        hm_jw_esc(w, tool_calls[i].name, strlen(tool_calls[i].name));
        hm_jw_lit(w, "\",\"arguments\":\"");
        hm_jw_esc(w, tool_calls[i].arguments, tool_calls[i].args_len);
        hm_jw_lit(w, "\"}");
    }

    hm_jw_lit(w, "]}");
}

int hm_store_append_msg_ex(hm_transcript_t *t,
                           const hm_hal_t *hal,
                           hm_role_t role,
                           const char *content,
                           const char *tool_call_id,
                           const char *tool_name,
                           const hm_sse_tool_call_t *tool_calls,
                           size_t tool_call_count,
                           uint8_t retain_flags) {
    if (!t || !hal || !hal->store_append || !hal->alloc || !hal->free) return -1;
    if (!valid_role_enum(role) || t->count > HM_MAX_MESSAGES) return -1;
    if (tool_call_count > HM_MAX_TOOL_CALLS) return -1;
    if (tool_call_count > 0 && !tool_calls) return -1;
    if (tool_call_id && !cstr_bounded(tool_call_id, HM_TOOL_ID_MAX)) return -1;
    if (tool_name && !cstr_bounded(tool_name, HM_TOOL_NAME_MAX)) return -1;

    /* Validate active tool calls before staging or durable commit. */
    size_t active_tcs = 0;
    for (size_t i = 0; i < tool_call_count; i++) {
        if (!tool_calls[i].active) continue;
        if (!cstr_bounded(tool_calls[i].id, HM_TOOL_ID_MAX) || !tool_calls[i].id[0]) return -1;
        if (!cstr_bounded(tool_calls[i].name, HM_TOOL_NAME_MAX) || !tool_calls[i].name[0]) return -1;
        if (tool_calls[i].args_len >= HM_TOOL_ARGS_MAX) return -1;
        active_tcs++;
    }

    /* Fail closed BEFORE committing to durable store if transcript is full of retained msgs. */
    if (t->count >= HM_MAX_MESSAGES && find_evictable_index(t) < 0) return -1;

    if (role == HM_ROLE_SYSTEM) retain_flags |= HM_RETAIN_SYSTEM;

    char uid[48];
    snprintf(uid, sizeof(uid), "%.32s-%u", t->session_id, (unsigned)t->next_seq);

    /* Exact-size record: size, allocate, serialize. Never truncate silently. */
    hm_jw_t w;
    hm_jw_init(&w, NULL, 0);
    serialize_msg_record(&w, role, retain_flags, content, tool_call_id, tool_name,
                         tool_calls, tool_call_count);
    if (w.overflow || w.len > (size_t)INT_MAX) return -1;

    size_t rec_len = w.len;
    char *rec = (char *)hal->alloc(hal->ctx, rec_len + 1);
    if (!rec) return -1;
    hm_jw_init(&w, rec, rec_len + 1);
    serialize_msg_record(&w, role, retain_flags, content, tool_call_id, tool_name,
                         tool_calls, tool_call_count);
    if (!hm_jw_finish(&w)) {
        hal->free(hal->ctx, rec);
        return -1;
    }

    /*
     * Stage all fallible allocations before the durable commit. Once the
     * store accepts the record, linking it into the transcript cannot fail.
     * Copy caller-owned strings now as well: the caller may point into a
     * transcript slot that ensure_slot() evicts after the commit.
     */
    const char *c = content ? content : "";
    size_t clen = strlen(c);
    char staged_tool_call_id[HM_TOOL_ID_MAX];
    char staged_tool_name[HM_TOOL_NAME_MAX];
    copy_str(staged_tool_call_id, sizeof(staged_tool_call_id), tool_call_id);
    copy_str(staged_tool_name, sizeof(staged_tool_name), tool_name);

    char *staged_content = (char *)hal->alloc(hal->ctx, clen + 1);
    if (!staged_content) {
        hal->free(hal->ctx, rec);
        return -1;
    }
    memcpy(staged_content, c, clen + 1);

    hm_sse_tool_call_t *staged_tool_calls = NULL;
    if (active_tcs > 0) {
        staged_tool_calls = (hm_sse_tool_call_t *)hal->alloc(
            hal->ctx, active_tcs * sizeof(hm_sse_tool_call_t));
        if (!staged_tool_calls) {
            hal->free(hal->ctx, staged_content);
            hal->free(hal->ctx, rec);
            return -1;
        }
        size_t tc_out = 0;
        for (size_t i = 0; i < tool_call_count; i++) {
            if (!tool_calls[i].active) continue;
            staged_tool_calls[tc_out++] = tool_calls[i];
        }
    }

    /* DURABILITY INVARIANT: commit to store BEFORE mutating in-memory transcript */
    int rc = hal->store_append(hal->ctx, t->session_id, uid, HM_REC_MESSAGE,
                               rec, rec_len);
    hal->free(hal->ctx, rec);
    if (rc != 0) {
        hal->free(hal->ctx, staged_content);
        if (staged_tool_calls) hal->free(hal->ctx, staged_tool_calls);
        return rc;
    }

    if (ensure_slot(t, hal) != 0) {
        hal->free(hal->ctx, staged_content);
        if (staged_tool_calls) hal->free(hal->ctx, staged_tool_calls);
        return -1;
    }
    hm_msg_t *m = &t->msgs[t->count];
    memset(m, 0, sizeof(*m));
    m->role = role;
    m->retain_flags = retain_flags;
    copy_str(m->uid, sizeof(m->uid), uid);
    copy_str(m->tool_call_id, sizeof(m->tool_call_id), staged_tool_call_id);
    copy_str(m->tool_name, sizeof(m->tool_name), staged_tool_name);
    m->content = staged_content;
    m->content_len = clen;
    m->tool_calls = staged_tool_calls;
    m->tool_call_count = active_tcs;

    t->count++;
    t->next_seq++;
    return 0;
}

int hm_store_append_msg(hm_transcript_t *t,
                        const hm_hal_t *hal,
                        hm_role_t role,
                        const char *content,
                        const char *tool_call_id,
                        const char *tool_name,
                        const hm_sse_tool_call_t *tool_calls,
                        size_t tool_call_count) {
    uint8_t flags = (role == HM_ROLE_SYSTEM) ? HM_RETAIN_SYSTEM : HM_RETAIN_NONE;
    return hm_store_append_msg_ex(t, hal, role, content, tool_call_id, tool_name,
                                  tool_calls, tool_call_count, flags);
}

typedef struct replay_ctx {
    hm_transcript_t *t;
    const hm_hal_t  *hal;
    size_t           replayed;
} replay_ctx_t;

static int on_replay_record(void *cb_ctx,
                            const char *uid,
                            hm_record_kind_t kind,
                            const char *payload,
                            size_t payload_len) {
    replay_ctx_t *rc = (replay_ctx_t *)cb_ctx;
    if (kind != HM_REC_MESSAGE) return 0;

    hm_jtok_t toks[256];
    int n = hm_json_parse(payload, payload_len, toks, 256);
    if (n <= 0 || toks[0].type != HM_J_OBJECT) return -1;

    hm_msg_t staged;
    memset(&staged, 0, sizeof(staged));
    copy_str(staged.uid, sizeof(staged.uid), uid);

    char tmp[64];
    int k = hm_json_obj_get(payload, toks, n, 0, "role");
    if (k < 0 || hm_json_unescape(payload, &toks[k], tmp, sizeof(tmp)) < 0 ||
        !parse_role_strict(tmp, &staged.role)) {
        return -1;
    }

    k = hm_json_obj_get(payload, toks, n, 0, "retain");
    if (k >= 0) {
        int64_t rv = 0;
        if (toks[k].type != HM_J_PRIMITIVE || !hm_json_get_i64(payload, &toks[k], &rv) ||
            rv < 0 || rv > 0xFF) {
            return -1;
        }
        staged.retain_flags = (uint8_t)rv;
    }
    if (staged.role == HM_ROLE_SYSTEM) staged.retain_flags |= HM_RETAIN_SYSTEM;

    k = hm_json_obj_get(payload, toks, n, 0, "content");
    if (k >= 0 && toks[k].type == HM_J_STRING) {
        /* Size from the token span: replay must not truncate long content. */
        size_t raw = (size_t)(toks[k].end - toks[k].start);
        char *buf = (char *)rc->hal->alloc(rc->hal->ctx, raw + 1);
        if (!buf) return -1;
        int wlen = hm_json_unescape(payload, &toks[k], buf, raw + 1);
        if (wlen < 0) {
            rc->hal->free(rc->hal->ctx, buf);
            return -1;
        }
        staged.content = buf;
        staged.content_len = (size_t)wlen;
    }

    k = hm_json_obj_get(payload, toks, n, 0, "tool_call_id");
    if (k >= 0 && hm_json_unescape(payload, &toks[k], staged.tool_call_id, sizeof(staged.tool_call_id)) < 0) {
        free_msg_slot(&staged, rc->hal);
        return -1;
    }

    k = hm_json_obj_get(payload, toks, n, 0, "tool_name");
    if (k >= 0 && hm_json_unescape(payload, &toks[k], staged.tool_name, sizeof(staged.tool_name)) < 0) {
        free_msg_slot(&staged, rc->hal);
        return -1;
    }

    int tcs = hm_json_obj_get(payload, toks, n, 0, "tool_calls");
    if (tcs >= 0 && toks[tcs].type == HM_J_ARRAY && toks[tcs].size > 0) {
        size_t cap = (size_t)toks[tcs].size;
        if (cap > HM_MAX_TOOL_CALLS) {
            free_msg_slot(&staged, rc->hal);
            return -1;
        }
        staged.tool_calls = (hm_sse_tool_call_t *)rc->hal->alloc(
            rc->hal->ctx, cap * sizeof(hm_sse_tool_call_t));
        if (!staged.tool_calls) {
            free_msg_slot(&staged, rc->hal);
            return -1;
        }
        memset(staged.tool_calls, 0, cap * sizeof(hm_sse_tool_call_t));
        for (int i = 0; i < (int)cap; i++) {
            int tc = hm_json_arr_get(toks, n, tcs, i);
            if (tc < 0 || toks[tc].type != HM_J_OBJECT) {
                free_msg_slot(&staged, rc->hal);
                return -1;
            }
            hm_sse_tool_call_t *slot = &staged.tool_calls[staged.tool_call_count];
            slot->active = true;
            slot->index = (int)staged.tool_call_count;
            int id_k = hm_json_obj_get(payload, toks, n, tc, "id");
            if (id_k < 0 || hm_json_unescape(payload, &toks[id_k], slot->id, sizeof(slot->id)) <= 0) {
                free_msg_slot(&staged, rc->hal);
                return -1;
            }
            int nm_k = hm_json_obj_get(payload, toks, n, tc, "name");
            if (nm_k < 0 || hm_json_unescape(payload, &toks[nm_k], slot->name, sizeof(slot->name)) <= 0) {
                free_msg_slot(&staged, rc->hal);
                return -1;
            }
            int ar_k = hm_json_obj_get(payload, toks, n, tc, "arguments");
            if (ar_k >= 0) {
                int w = hm_json_unescape(payload, &toks[ar_k], slot->arguments, sizeof(slot->arguments));
                if (w < 0) {
                    free_msg_slot(&staged, rc->hal);
                    return -1;
                }
                slot->args_len = (size_t)w;
            }
            staged.tool_call_count++;
        }
    }

    if (ensure_slot(rc->t, rc->hal) != 0) {
        free_msg_slot(&staged, rc->hal);
        return -1;
    }
    rc->t->msgs[rc->t->count++] = staged;
    rc->t->next_seq++;
    rc->replayed++;
    return 0;
}

int hm_store_recover(hm_transcript_t *t,
                     const hm_hal_t *hal,
                     hm_recovery_report_t *report) {
    if (!t || !hal || !hal->store_replay) return -1;
    if (report) memset(report, 0, sizeof(*report));

    replay_ctx_t rctx = { t, hal, 0 };
    int rc = hal->store_replay(hal->ctx, t->session_id, on_replay_record, &rctx);
    if (rc != 0) {
        /* Fail atomically: discard any partially replayed records on error. */
        hm_transcript_free(t, hal);
        t->next_seq = 1;
        if (report) memset(report, 0, sizeof(*report));
        return rc;
    }
    if (report) report->replayed_records = rctx.replayed;

    /* Detect persisted assistant tool_calls lacking matching tool result rows */
    bool progress = true;
    while (progress) {
        progress = false;
        for (size_t i = 0; i < t->count; i++) {
            if (t->msgs[i].role != HM_ROLE_ASSISTANT || t->msgs[i].tool_call_count == 0) continue;
            for (size_t j = 0; j < t->msgs[i].tool_call_count; j++) {
                const char *cid = t->msgs[i].tool_calls[j].id;
                const char *cname = t->msgs[i].tool_calls[j].name;
                if (!has_tool_result(t, i, cid)) {
                    t->msgs[i].interrupted = true;
                    if (report) {
                        report->had_interrupted_turn = true;
                        if (report->missing_tool_results < HM_MAX_TOOL_CALLS) {
                            copy_str(report->interrupted_call_ids[report->missing_tool_results],
                                     HM_TOOL_ID_MAX, cid);
                        }
                        report->missing_tool_results++;
                    }
                    /* Preserve aborted run as essential state (HM_RETAIN_STATE). */
                    uint8_t syn_flags = (uint8_t)(t->msgs[i].retain_flags | HM_RETAIN_STATE);
                    int arc = hm_store_append_msg_ex(
                        t, hal, HM_ROLE_TOOL,
                        "{\"status\":\"interrupted\",\"error\":\"recovered aborted turn\"}",
                        cid, cname, NULL, 0, syn_flags);
                    if (arc != 0) {
                        hm_transcript_free(t, hal);
                        t->next_seq = 1;
                        if (report) memset(report, 0, sizeof(*report));
                        return arc;
                    }
                    progress = true;
                    break;
                }
            }
            if (progress) break;
        }
    }
    return 0;
}

void hm_transcript_hashes(const hm_transcript_t *t,
                          uint64_t *prefix_hash_out,
                          uint64_t *last_msg_hash_out,
                          size_t *total_chars_out) {
    uint64_t ph = hm_fnv1a64_init();
    uint64_t lh = hm_fnv1a64_init();
    size_t chars = 0;

    if (t && t->count <= HM_MAX_MESSAGES) {
        for (size_t i = 0; i < t->count; i++) {
            uint64_t mh = hm_fnv1a64_init();
            unsigned char r = (unsigned char)t->msgs[i].role;
            mh = hm_fnv1a64_update(mh, &r, 1);
            if (t->msgs[i].content && t->msgs[i].content_len <= (size_t)INT_MAX) {
                mh = hm_fnv1a64_update(mh, t->msgs[i].content, t->msgs[i].content_len);
                chars += t->msgs[i].content_len;
            }
            if (t->msgs[i].tool_call_id[0]) {
                size_t idlen = cstr_len_bounded(t->msgs[i].tool_call_id, HM_TOOL_ID_MAX);
                mh = hm_fnv1a64_update(mh, t->msgs[i].tool_call_id, idlen);
            }
            /* Mix fixed big-endian bytes of mh into ph so hash is endian-independent */
            unsigned char mb[8];
            for (int b = 0; b < 8; b++) mb[b] = (unsigned char)((mh >> (56 - b * 8)) & 0xFFu);
            ph = hm_fnv1a64_update(ph, mb, 8);
            lh = mh;
        }
    }

    if (prefix_hash_out) *prefix_hash_out = ph;
    if (last_msg_hash_out) *last_msg_hash_out = lh;
    if (total_chars_out) *total_chars_out = chars;
}