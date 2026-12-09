#include "hm_runtime.h"
#include "hm_json.h"
#include "hm_sse.h"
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

static int build_request_json(const hm_runtime_t *rt, char *buf, size_t cap) {
    int n = snprintf(buf, cap, "{\"model\":\"%s\",\"stream\":true,\"messages\":[", rt->model);
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t w = (size_t)n;

    bool first = true;
    if (rt->system_prompt[0]) {
        char esc[1024];
        hm_json_escape(rt->system_prompt, strlen(rt->system_prompt), esc, sizeof(esc));
        int k = snprintf(buf + w, cap - w, "{\"role\":\"system\",\"content\":\"%s\"}", esc);
        if (k < 0 || w + (size_t)k >= cap) return -1;
        w += (size_t)k;
        first = false;
    }

    for (size_t i = 0; i < rt->transcript.count; i++) {
        const hm_msg_t *m = &rt->transcript.msgs[i];
        const char *role = (m->role == HM_ROLE_USER) ? "user" :
                           (m->role == HM_ROLE_ASSISTANT) ? "assistant" :
                           (m->role == HM_ROLE_TOOL) ? "tool" : "system";
        char esc[1024];
        hm_json_escape(m->content ? m->content : "", m->content_len, esc, sizeof(esc));
        int k = snprintf(buf + w, cap - w, "%s{\"role\":\"%s\",\"content\":\"%s\"}",
                         first ? "" : ",", role, esc);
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

        char *req_buf = (char *)rt->hal->alloc(rt->hal->ctx, 8192);
        hm_sse_parser_t *sse = (hm_sse_parser_t *)rt->hal->alloc(rt->hal->ctx, sizeof(hm_sse_parser_t));
        if (!req_buf || !sse) {
            if (req_buf) rt->hal->free(rt->hal->ctx, req_buf);
            if (sse) rt->hal->free(rt->hal->ctx, sse);
            return HM_TURN_TRANSPORT_ERR;
        }
        int req_len = build_request_json(rt, req_buf, 8192);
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
        hm_sse_finish(sse);
        if (http_status != 200 || sse->has_error) {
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
