#include "hm_runtime.h"
#include "hm_json.h"
#include "hm_sse.h"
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

void hm_runtime_init(hm_runtime_t *rt,
                     const hm_hal_t *hal,
                     const char *session_id,
                     const char *model,
                     const char *system_prompt) {
    memset(rt, 0, sizeof(*rt));
    rt->hal = hal;
    copy_str(rt->model, sizeof(rt->model), model ? model : "openrouter/auto");
    copy_str(rt->system_prompt, sizeof(rt->system_prompt), system_prompt ? system_prompt : "");
    rt->max_iterations = 8;

    hm_transcript_init(&rt->transcript, session_id);
    hm_approval_init(&rt->approval, HM_APPROVAL_MANUAL, false, false);
    hm_bucket_init(&rt->usage);
    hm_compaction_init(&rt->compaction, 131072, 4096);
    hm_deleg_init(&rt->deleg, 0);
}

void hm_runtime_free(hm_runtime_t *rt) {
    if (!rt) return;
    hm_transcript_free(&rt->transcript, rt->hal);
}

bool hm_runtime_register_tool(hm_runtime_t *rt, const hm_tool_def_t *def) {
    if (!rt || !def || !def->name || !def->handler || rt->tool_count >= HM_MAX_TOOLS) {
        return false;
    }
    rt->tools[rt->tool_count++] = *def;
    return true;
}

static const hm_tool_def_t *find_tool(const hm_runtime_t *rt, const char *name) {
    for (size_t i = 0; i < rt->tool_count; i++) {
        if (strcmp(rt->tools[i].name, name) == 0) return &rt->tools[i];
    }
    return NULL;
}

static void on_sse_text(void *ctx, const char *delta, size_t len, bool is_reasoning) {
    (void)len;
    hm_runtime_t *rt = (hm_runtime_t *)ctx;
    if (!rt->hal || !rt->hal->emit_event) return;
    hm_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = is_reasoning ? HM_EVT_REASON_DELTA : HM_EVT_TEXT_DELTA;
    ev.text = delta;
    rt->hal->emit_event(rt->hal->ctx, &ev);
}

static int on_transport_chunk(void *ctx, const char *chunk, size_t len) {
    return hm_sse_feed((hm_sse_parser_t *)ctx, chunk, len);
}

static const char *role_name(hm_role_t r) {
    switch (r) {
    case HM_ROLE_SYSTEM:    return "system";
    case HM_ROLE_USER:      return "user";
    case HM_ROLE_ASSISTANT: return "assistant";
    case HM_ROLE_TOOL:      return "tool";
    default:                return "user";
    }
}

static void jw_msg(hm_jw_t *w, const hm_msg_t *m) {
    hm_jw_lit(w, "{\"role\":\"");
    hm_jw_lit(w, role_name(m->role));
    hm_jw_lit(w, "\",\"content\":\"");
    hm_jw_esc(w, m->content ? m->content : "", m->content_len);
    hm_jw_lit(w, "\"");

    if (m->role == HM_ROLE_ASSISTANT && m->tool_call_count > 0) {
        hm_jw_lit(w, ",\"tool_calls\":[");
        bool first = true;
        for (size_t i = 0; i < m->tool_call_count; i++) {
            const hm_sse_tool_call_t *tc = &m->tool_calls[i];
            if (!tc->active) continue;
            if (!first) hm_jw_lit(w, ",");
            first = false;
            hm_jw_lit(w, "{\"id\":\"");
            hm_jw_esc(w, tc->id, strlen(tc->id));
            hm_jw_lit(w, "\",\"type\":\"function\",\"function\":{\"name\":\"");
            hm_jw_esc(w, tc->name, strlen(tc->name));
            hm_jw_lit(w, "\",\"arguments\":\"");
            hm_jw_esc(w, tc->arguments, tc->args_len);
            hm_jw_lit(w, "\"}}");
        }
        hm_jw_lit(w, "]");
    }

    if (m->role == HM_ROLE_TOOL && m->tool_call_id[0]) {
        hm_jw_lit(w, ",\"tool_call_id\":\"");
        hm_jw_esc(w, m->tool_call_id, strlen(m->tool_call_id));
        hm_jw_lit(w, "\"");
    }

    hm_jw_lit(w, "}");
}

/* Advertise the registered tool catalogue (name, description, raw JSON schema). */
static void jw_tools(hm_jw_t *w, const hm_runtime_t *rt) {
    if (rt->tool_count == 0) return;
    hm_jw_lit(w, ",\"tools\":[");
    for (size_t i = 0; i < rt->tool_count; i++) {
        const hm_tool_def_t *t = &rt->tools[i];
        if (i > 0) hm_jw_lit(w, ",");
        hm_jw_lit(w, "{\"type\":\"function\",\"function\":{\"name\":\"");
        hm_jw_esc(w, t->name, strlen(t->name));
        hm_jw_lit(w, "\",\"description\":\"");
        hm_jw_esc(w, t->description ? t->description : "",
               t->description ? strlen(t->description) : 0);
        hm_jw_lit(w, "\",\"parameters\":");
        const char *schema = (t->params_schema_json && t->params_schema_json[0])
                                 ? t->params_schema_json : "{}";
        hm_jw_raw(w, schema, strlen(schema));
        hm_jw_lit(w, "}}");
    }
    hm_jw_lit(w, "]");
}

/*
 * Serialize the request. With buf == NULL this is an exact sizing pass.
 * Returns the byte length excluding the NUL, or -1 if the buffer is too small
 * (or the size does not fit in int). No content is ever silently truncated.
 */
static int build_request_json(const hm_runtime_t *rt, char *buf, size_t cap) {
    hm_jw_t w;
    hm_jw_init(&w, buf, cap);

    hm_jw_lit(&w, "{\"model\":\"");
    hm_jw_esc(&w, rt->model, strlen(rt->model));
    hm_jw_lit(&w, "\",\"stream\":true,\"messages\":[");

    bool first = true;
    if (rt->system_prompt[0]) {
        hm_msg_t sys;
        memset(&sys, 0, sizeof(sys));
        sys.role = HM_ROLE_SYSTEM;
        sys.content = (char *)rt->system_prompt;
        sys.content_len = strlen(rt->system_prompt);
        jw_msg(&w, &sys);
        first = false;
    }
    for (size_t i = 0; i < rt->transcript.count; i++) {
        if (!first) hm_jw_lit(&w, ",");
        jw_msg(&w, &rt->transcript.msgs[i]);
        first = false;
    }
    hm_jw_lit(&w, "]");
    jw_tools(&w, rt);
    hm_jw_lit(&w, "}");

    if (w.len > (size_t)INT_MAX) return -1;
    if (buf && !hm_jw_finish(&w)) return -1;
    return (int)w.len;
}

hm_turn_status_t hm_runtime_run_turn(hm_runtime_t *rt,
                                     const char *user_input,
                                     char *final_out,
                                     size_t final_cap) {
    if (!rt || !rt->hal || !user_input) return HM_TURN_TRANSPORT_ERR;
    if (final_out && final_cap > 0) final_out[0] = '\0';

    /* Persist user message before starting loop */
    if (hm_store_append_msg(&rt->transcript, rt->hal, HM_ROLE_USER,
                            user_input, NULL, NULL, NULL, 0) != 0) {
        return HM_TURN_STORE_ERROR;
    }

    for (int iter = 0; iter < rt->max_iterations; iter++) {
        if (rt->interrupt_requested) return HM_TURN_INTERRUPTED;

        /* Preflight compaction check using usage anchor or rough estimate */
        uint64_t ph = 0, lh = 0;
        size_t total_chars = 0;
        hm_transcript_hashes(&rt->transcript, &ph, &lh, &total_chars);
        int64_t rough = hm_estimate_tokens_rough(total_chars);
        int64_t pressure = hm_anchor_effective_tokens(&rt->anchor, rt->transcript.count,
                                                      ph, lh, 0, rough);
        if (hm_compaction_should_trigger(&rt->compaction, pressure)) {
            rt->compaction_count++;
            rt->anchor.valid = false;
        }

        /* Exact preflight: reject an oversized request before sending anything. */
        int req_need = build_request_json(rt, NULL, 0);
        if (req_need < 0) return HM_TURN_TRANSPORT_ERR;
        if ((size_t)req_need + 1 > HM_REQUEST_MAX_BYTES) return HM_TURN_REQUEST_TOO_LARGE;

        char *req_buf = (char *)rt->hal->alloc(rt->hal->ctx, (size_t)req_need + 1);
        hm_sse_parser_t *sse = (hm_sse_parser_t *)rt->hal->alloc(rt->hal->ctx, sizeof(hm_sse_parser_t));
        if (!req_buf || !sse) {
            if (req_buf) rt->hal->free(rt->hal->ctx, req_buf);
            if (sse) rt->hal->free(rt->hal->ctx, sse);
            return HM_TURN_TRANSPORT_ERR;
        }
        int req_len = build_request_json(rt, req_buf, (size_t)req_need + 1);
        if (req_len < 0) {
            rt->hal->free(rt->hal->ctx, req_buf);
            rt->hal->free(rt->hal->ctx, sse);
            return HM_TURN_TRANSPORT_ERR;
        }

        hm_sse_init(sse, on_sse_text, rt);

        int http_status = rt->hal->transport_stream(rt->hal->ctx,
                                                    req_buf, (size_t)req_len,
                                                    on_transport_chunk, sse);
        rt->hal->free(rt->hal->ctx, req_buf);

        /*
         * A stream is committable only after a terminal event. hm_sse_finish()
         * flushes a final unterminated line, and [DONE] (or an equivalent
         * terminal marker) must have been observed; a truncated stream would
         * otherwise persist or execute an incomplete tool call.
         */
        int finish_rc = hm_sse_finish(sse);
        if (http_status != 200 || finish_rc != 0 || sse->has_error || !sse->done) {
            rt->hal->free(rt->hal->ctx, sse);
            return HM_TURN_TRANSPORT_ERR;
        }

        /* Record provider usage */
        hm_bucket_add_usage(&rt->usage, &sse->usage);

        if (sse->tool_call_count > 0) {
            /*
             * DURABILITY INVARIANT: persist assistant tool_calls row BEFORE
             * executing any tool. A failed append aborts the turn.
             */
            if (hm_store_append_msg(&rt->transcript, rt->hal, HM_ROLE_ASSISTANT,
                                    sse->content, NULL, NULL,
                                    sse->tool_calls, sse->tool_call_count) != 0) {
                rt->hal->free(rt->hal->ctx, sse);
                return HM_TURN_STORE_ERROR;
            }

            /* Execute each tool call through fail-closed approval gate */
            for (size_t i = 0; i < sse->tool_call_count; i++) {
                const hm_sse_tool_call_t *tc = &sse->tool_calls[i];
                if (!tc->active) continue;

                const hm_tool_def_t *def = find_tool(rt, tc->name);
                char tool_out[1024];
                bool ok = false;

                if (!def) {
                    snprintf(tool_out, sizeof(tool_out),
                             "{\"error\":\"unknown tool\",\"tool\":\"%s\"}", tc->name);
                } else {
                    hm_approval_result_t ap = hm_approval_check(&rt->approval, rt->hal,
                                                                tc->name, tc->arguments,
                                                                def->requires_approval);
                    if (!ap.approved) {
                        snprintf(tool_out, sizeof(tool_out),
                                 "{\"error\":\"denied\",\"reason\":\"%s\"}", ap.reason);
                    } else {
                        int rc = def->handler(def->tool_ctx, tc->arguments,
                                              tool_out, sizeof(tool_out));
                        ok = (rc == 0);
                    }
                }

                if (rt->hal->emit_event) {
                    hm_event_t ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.kind = HM_EVT_TOOL_FINISH;
                    ev.tool_name = tc->name;
                    ev.index = tc->index;
                    ev.ok = ok;
                    rt->hal->emit_event(rt->hal->ctx, &ev);
                }

                if (hm_store_append_msg(&rt->transcript, rt->hal, HM_ROLE_TOOL,
                                        tool_out, tc->id, tc->name, NULL, 0) != 0) {
                    rt->hal->free(rt->hal->ctx, sse);
                    return HM_TURN_STORE_ERROR;
                }
            }
            rt->hal->free(rt->hal->ctx, sse);
            continue;
        }

        /* Text-only assistant response: persist and finish */
        if (hm_store_append_msg(&rt->transcript, rt->hal, HM_ROLE_ASSISTANT,
                                sse->content, NULL, NULL, NULL, 0) != 0) {
            rt->hal->free(rt->hal->ctx, sse);
            return HM_TURN_STORE_ERROR;
        }

        /* Capture usage anchor on finalized transcript */
        if (sse->usage.present && sse->usage.prompt_tokens > 0) {
            hm_transcript_hashes(&rt->transcript, &ph, &lh, &total_chars);
            hm_anchor_capture(&rt->anchor, rt->transcript.count, ph, lh,
                              sse->usage.prompt_tokens, sse->usage.completion_tokens);
        }

        if (final_out && final_cap > 0) {
            copy_str(final_out, final_cap, sse->content);
        }

        if (rt->hal->emit_event) {
            hm_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = HM_EVT_TURN_STOP;
            ev.text = sse->content;
            ev.ok = true;
            rt->hal->emit_event(rt->hal->ctx, &ev);
        }
        rt->hal->free(rt->hal->ctx, sse);
        return HM_TURN_OK;
    }

    return HM_TURN_BUDGET_LIMIT;
}