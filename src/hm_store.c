#include "hm_store.h"
#include "hm_acct.h"
#include "hm_json.h"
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

static const char *role_to_str(hm_role_t r) {
    switch (r) {
    case HM_ROLE_SYSTEM:    return "system";
    case HM_ROLE_USER:      return "user";
    case HM_ROLE_ASSISTANT: return "assistant";
    case HM_ROLE_TOOL:      return "tool";
    default:                return "user";
    }
}

static hm_role_t str_to_role(const char *s) {
    if (strcmp(s, "system") == 0)    return HM_ROLE_SYSTEM;
    if (strcmp(s, "assistant") == 0) return HM_ROLE_ASSISTANT;
    if (strcmp(s, "tool") == 0)      return HM_ROLE_TOOL;
    return HM_ROLE_USER;
}

/* Bounded transcript: if full, evict oldest non-system message */
static void ensure_slot(hm_transcript_t *t, const hm_hal_t *hal) {
    if (t->count < HM_MAX_MESSAGES) return;
    size_t evict = (t->count > 0 && t->msgs[0].role == HM_ROLE_SYSTEM) ? 1 : 0;
    if (evict >= t->count) evict = 0;
    free_msg_slot(&t->msgs[evict], hal);
    for (size_t i = evict; i + 1 < t->count; i++) {
        t->msgs[i] = t->msgs[i + 1];
    }
    t->count--;
    memset(&t->msgs[t->count], 0, sizeof(hm_msg_t));
}

static int serialize_msg_record(char *buf, size_t cap,
                                hm_role_t role,
                                const char *content,
                                const char *tool_call_id,
                                const char *tool_name,
                                const hm_sse_tool_call_t *tool_calls,
                                size_t tool_call_count) {
    char esc_content[2048];
    const char *c = content ? content : "";
    if (hm_json_escape(c, strlen(c), esc_content, sizeof(esc_content)) < 0) {
        esc_content[0] = '\0';
    }

    int n = snprintf(buf, cap,
                     "{\"role\":\"%s\",\"content\":\"%s\",\"tool_call_id\":\"%s\",\"tool_name\":\"%s\",\"tool_calls\":[",
                     role_to_str(role),
                     esc_content,
                     tool_call_id ? tool_call_id : "",
                     tool_name ? tool_name : "");
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t w = (size_t)n;

    bool first = true;
    for (size_t i = 0; i < tool_call_count && i < HM_MAX_TOOL_CALLS; i++) {
        if (!tool_calls[i].active) continue;
        char esc_args[1024];
        if (hm_json_escape(tool_calls[i].arguments, tool_calls[i].args_len,
                           esc_args, sizeof(esc_args)) < 0) {
            esc_args[0] = '\0';
        }
        int k = snprintf(buf + w, cap - w,
                         "%s{\"id\":\"%s\",\"name\":\"%s\",\"arguments\":\"%s\"}",
                         first ? "" : ",",
                         tool_calls[i].id,
                         tool_calls[i].name,
                         esc_args);
        if (k < 0 || w + (size_t)k >= cap) return -1;
        w += (size_t)k;
        first = false;
    }

    if (w + 3 >= cap) return -1;
    buf[w++] = ']';
    buf[w++] = '}';
    buf[w] = '\0';
    return (int)w;
}

int hm_store_append_msg(hm_transcript_t *t,
                        const hm_hal_t *hal,
                        hm_role_t role,
                        const char *content,
                        const char *tool_call_id,
                        const char *tool_name,
                        const hm_sse_tool_call_t *tool_calls,
                        size_t tool_call_count) {
    if (!t || !hal || !hal->store_append || !hal->alloc || !hal->free) return -1;
    if (tool_call_count > 0 && !tool_calls) return -1;

    char uid[48];
    snprintf(uid, sizeof(uid), "%.32s-%u", t->session_id, (unsigned)t->next_seq);

    char rec[4096];
    int rec_len = serialize_msg_record(rec, sizeof(rec), role, content,
                                       tool_call_id, tool_name,
                                       tool_calls, tool_call_count);
    if (rec_len < 0) return -1;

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

    size_t active_tcs = 0;
    for (size_t i = 0; i < tool_call_count && i < HM_MAX_TOOL_CALLS; i++) {
        if (tool_calls[i].active) active_tcs++;
    }

    char *staged_content = (char *)hal->alloc(hal->ctx, clen + 1);
    if (!staged_content) return -1;
    memcpy(staged_content, c, clen + 1);

    hm_sse_tool_call_t *staged_tool_calls = NULL;
    if (active_tcs > 0) {
        staged_tool_calls = (hm_sse_tool_call_t *)hal->alloc(
            hal->ctx, active_tcs * sizeof(hm_sse_tool_call_t));
        if (!staged_tool_calls) {
            hal->free(hal->ctx, staged_content);
            return -1;
        }
        size_t tc_out = 0;
        for (size_t i = 0; i < tool_call_count && i < HM_MAX_TOOL_CALLS; i++) {
            if (!tool_calls[i].active) continue;
            staged_tool_calls[tc_out++] = tool_calls[i];
        }
    }

    /* DURABILITY INVARIANT: commit to store BEFORE mutating in-memory transcript */
    int rc = hal->store_append(hal->ctx, t->session_id, uid, HM_REC_MESSAGE,
                               rec, (size_t)rec_len);
    if (rc != 0) {
        hal->free(hal->ctx, staged_content);
        if (staged_tool_calls) hal->free(hal->ctx, staged_tool_calls);
        return rc;
    }

    ensure_slot(t, hal);
    hm_msg_t *m = &t->msgs[t->count];
    memset(m, 0, sizeof(*m));
    m->role = role;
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
    if (n <= 0 || toks[0].type != HM_J_OBJECT) return 0;

    ensure_slot(rc->t, rc->hal);
    hm_msg_t *m = &rc->t->msgs[rc->t->count];
    memset(m, 0, sizeof(*m));
    copy_str(m->uid, sizeof(m->uid), uid);

    char tmp[2048];
    int k = hm_json_obj_get(payload, toks, n, 0, "role");
    if (k >= 0 && hm_json_unescape(payload, &toks[k], tmp, sizeof(tmp)) >= 0) {
        m->role = str_to_role(tmp);
    }

    k = hm_json_obj_get(payload, toks, n, 0, "content");
    if (k >= 0 && hm_json_unescape(payload, &toks[k], tmp, sizeof(tmp)) >= 0) {
        size_t len = strlen(tmp);
        m->content = (char *)rc->hal->alloc(rc->hal->ctx, len + 1);
        if (m->content) {
            memcpy(m->content, tmp, len + 1);
            m->content_len = len;
        }
    }

    k = hm_json_obj_get(payload, toks, n, 0, "tool_call_id");
    if (k >= 0) hm_json_unescape(payload, &toks[k], m->tool_call_id, sizeof(m->tool_call_id));

    k = hm_json_obj_get(payload, toks, n, 0, "tool_name");
    if (k >= 0) hm_json_unescape(payload, &toks[k], m->tool_name, sizeof(m->tool_name));

    int tcs = hm_json_obj_get(payload, toks, n, 0, "tool_calls");
    if (tcs >= 0 && toks[tcs].type == HM_J_ARRAY && toks[tcs].size > 0) {
        size_t cap = (size_t)toks[tcs].size;
        if (cap > HM_MAX_TOOL_CALLS) cap = HM_MAX_TOOL_CALLS;
        m->tool_calls = (hm_sse_tool_call_t *)rc->hal->alloc(rc->hal->ctx, cap * sizeof(hm_sse_tool_call_t));
        if (m->tool_calls) {
            memset(m->tool_calls, 0, cap * sizeof(hm_sse_tool_call_t));
            for (int i = 0; i < (int)cap; i++) {
                int tc = hm_json_arr_get(toks, n, tcs, i);
                if (tc < 0 || toks[tc].type != HM_J_OBJECT) break;
                hm_sse_tool_call_t *slot = &m->tool_calls[m->tool_call_count];
                slot->active = true;
                slot->index = (int)m->tool_call_count;
                int id_k = hm_json_obj_get(payload, toks, n, tc, "id");
                if (id_k >= 0) hm_json_unescape(payload, &toks[id_k], slot->id, sizeof(slot->id));
                int nm_k = hm_json_obj_get(payload, toks, n, tc, "name");
                if (nm_k >= 0) hm_json_unescape(payload, &toks[nm_k], slot->name, sizeof(slot->name));
                int ar_k = hm_json_obj_get(payload, toks, n, tc, "arguments");
                if (ar_k >= 0) {
                    int w = hm_json_unescape(payload, &toks[ar_k], slot->arguments, sizeof(slot->arguments));
                    if (w > 0) slot->args_len = (size_t)w;
                }
                m->tool_call_count++;
            }
        }
    }

    rc->t->count++;
    rc->t->next_seq++;
    rc->replayed++;
    return 0;
}

static bool has_tool_result(const hm_transcript_t *t, size_t after_idx, const char *call_id) {
    for (size_t i = after_idx + 1; i < t->count; i++) {
        if (t->msgs[i].role == HM_ROLE_TOOL &&
            strcmp(t->msgs[i].tool_call_id, call_id) == 0) {
            return true;
        }
    }
    return false;
}

int hm_store_recover(hm_transcript_t *t,
                     const hm_hal_t *hal,
                     hm_recovery_report_t *report) {
    if (!t || !hal || !hal->store_replay) return -1;
    if (report) memset(report, 0, sizeof(*report));

    replay_ctx_t rctx = { t, hal, 0 };
    int rc = hal->store_replay(hal->ctx, t->session_id, on_replay_record, &rctx);
    if (rc != 0) return rc;
    if (report) report->replayed_records = rctx.replayed;

    /* Detect persisted assistant tool_calls lacking matching tool result rows */
    size_t orig_count = t->count;
    for (size_t i = 0; i < orig_count; i++) {
        if (t->msgs[i].role != HM_ROLE_ASSISTANT || t->msgs[i].tool_call_count == 0) continue;
        for (size_t j = 0; j < t->msgs[i].tool_call_count; j++) {
            const char *cid = t->msgs[i].tool_calls[j].id;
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
                /* Preserve aborted run: record synthetic interrupted tool result */
                hm_store_append_msg(t, hal, HM_ROLE_TOOL,
                                    "{\"status\":\"interrupted\",\"error\":\"recovered aborted turn\"}",
                                    cid, t->msgs[i].tool_calls[j].name, NULL, 0);
            }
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

    for (size_t i = 0; i < t->count; i++) {
        uint64_t mh = hm_fnv1a64_init();
        unsigned char r = (unsigned char)t->msgs[i].role;
        mh = hm_fnv1a64_update(mh, &r, 1);
        if (t->msgs[i].content) {
            mh = hm_fnv1a64_update(mh, t->msgs[i].content, t->msgs[i].content_len);
            chars += t->msgs[i].content_len;
        }
        if (t->msgs[i].tool_call_id[0]) {
            mh = hm_fnv1a64_update(mh, t->msgs[i].tool_call_id, strlen(t->msgs[i].tool_call_id));
        }
        /* Mix fixed big-endian bytes of mh into ph so hash is endian-independent */
        unsigned char mb[8];
        for (int b = 0; b < 8; b++) mb[b] = (unsigned char)((mh >> (56 - b * 8)) & 0xFFu);
        ph = hm_fnv1a64_update(ph, mb, 8);
        lh = mh;
    }

    if (prefix_hash_out) *prefix_hash_out = ph;
    if (last_msg_hash_out) *last_msg_hash_out = lh;
    if (total_chars_out) *total_chars_out = chars;
}
