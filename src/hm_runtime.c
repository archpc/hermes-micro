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

static bool is_cstr_nul_bounded(const char *s, size_t cap) {
    return s != NULL && cap > 0 && memchr(s, '\0', cap) != NULL;
}

static bool is_valid_role(hm_role_t r) {
    return (r == HM_ROLE_SYSTEM || r == HM_ROLE_USER ||
            r == HM_ROLE_ASSISTANT || r == HM_ROLE_TOOL);
}

static bool assistant_declares_call(const hm_msg_t *m, const char *call_id) {
    if (!m || m->role != HM_ROLE_ASSISTANT || !call_id || !call_id[0]) return false;
    if (!is_cstr_nul_bounded(call_id, HM_TOOL_ID_MAX)) return false;
    for (size_t i = 0; i < m->tool_call_count; i++) {
        const hm_sse_tool_call_t *tc = &m->tool_calls[i];
        if (!tc->active || !is_cstr_nul_bounded(tc->id, HM_TOOL_ID_MAX)) continue;
        if (strcmp(tc->id, call_id) == 0) return true;
    }
    return false;
}

static int find_matching_assistant(const hm_transcript_t *t, size_t tool_idx) {
    const hm_msg_t *tm = &t->msgs[tool_idx];
    if (!tm->tool_call_id[0] || !is_cstr_nul_bounded(tm->tool_call_id, HM_TOOL_ID_MAX)) return -1;
    for (size_t i = tool_idx; i > 0; i--) {
        if (assistant_declares_call(&t->msgs[i - 1], tm->tool_call_id)) {
            return (int)(i - 1);
        }
    }
    return -1;
}

/*
 * Validate every field consumed by hashing, planning, compaction, and request
 * serialization. Rejects corrupted counts, invalid roles, unterminated fixed
 * strings, inconsistent pointers/lengths, invalid tool-call fields, and
 * orphaned HM_ROLE_TOOL messages.
 */
bool hm_runtime_validate_transcript(const hm_runtime_t *rt) {
    if (!rt) return false;
    if (!is_cstr_nul_bounded(rt->model, sizeof(rt->model))) return false;
    if (!is_cstr_nul_bounded(rt->system_prompt, sizeof(rt->system_prompt))) return false;
    if (rt->tool_count > HM_MAX_TOOLS) return false;
    for (size_t i = 0; i < rt->tool_count; i++) {
        if (!rt->tools[i].name || !rt->tools[i].name[0]) return false;
    }

    const hm_transcript_t *t = &rt->transcript;
    if (t->count > HM_MAX_MESSAGES) return false;
    for (size_t i = 0; i < t->count; i++) {
        const hm_msg_t *m = &t->msgs[i];
        if (!is_valid_role(m->role)) return false;
        if (!is_cstr_nul_bounded(m->uid, sizeof(m->uid))) return false;
        if (!is_cstr_nul_bounded(m->tool_call_id, HM_TOOL_ID_MAX)) return false;
        if (!is_cstr_nul_bounded(m->tool_name, HM_TOOL_NAME_MAX)) return false;
        if (m->content_len > 0 && !m->content) return false;
        if (m->content_len > (size_t)INT_MAX) return false;
        if (m->tool_call_count > HM_MAX_TOOL_CALLS) return false;
        if (m->tool_call_count > 0 && !m->tool_calls) return false;
        for (size_t k = 0; k < m->tool_call_count; k++) {
            const hm_sse_tool_call_t *tc = &m->tool_calls[k];
            if (!tc->active) continue;
            if (!is_cstr_nul_bounded(tc->id, HM_TOOL_ID_MAX) || !tc->id[0]) return false;
            if (!is_cstr_nul_bounded(tc->name, HM_TOOL_NAME_MAX) || !tc->name[0]) return false;
            if (tc->args_len >= HM_TOOL_ARGS_MAX) return false;
        }
        if (m->role == HM_ROLE_TOOL) {
            if (find_matching_assistant(t, i) < 0) return false;
        }
    }
    return true;
}

static size_t format_compaction_notice(char *buf, size_t cap, size_t omitted_count) {
    int n = snprintf(buf, cap,
                     "[earlier transcript compacted: %u msgs omitted]",
                     (unsigned)omitted_count);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

/*
 * Serialize the request according to `plan`. With buf == NULL this is an exact
 * sizing pass. When compact_end > 0, rt->system_prompt and all HM_ROLE_SYSTEM
 * messages in [0, compact_end) are preserved in order, followed by a single
 * deterministic notice, followed by messages [compact_end, count) unchanged.
 * Returns the byte length excluding NUL, or -1 on overflow or error.
 */
static int build_request_json_plan(const hm_runtime_t *rt,
                                   const hm_request_plan_t *plan,
                                   char *buf,
                                   size_t cap) {
    hm_jw_t w;
    hm_jw_init(&w, buf, cap);

    size_t compact_end = (plan && plan->compacted) ? plan->compact_end : 0;
    size_t omitted = (plan && plan->compacted) ? plan->omitted_count : 0;
    if (compact_end > rt->transcript.count) return -1;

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

    /* Preserve any HM_ROLE_SYSTEM messages that resided inside the compacted prefix */
    for (size_t i = 0; i < compact_end; i++) {
        if (rt->transcript.msgs[i].role != HM_ROLE_SYSTEM) continue;
        if (!first) hm_jw_lit(&w, ",");
        jw_msg(&w, &rt->transcript.msgs[i]);
        first = false;
    }

    /* Emit a single deterministic omission notice when earlier messages are dropped */
    if (omitted > 0) {
        char notice[80];
        size_t nlen = format_compaction_notice(notice, sizeof(notice), omitted);
        if (nlen == 0) return -1;
        hm_msg_t note;
        memset(&note, 0, sizeof(note));
        note.role = HM_ROLE_SYSTEM;
        note.content = notice;
        note.content_len = nlen;
        if (!first) hm_jw_lit(&w, ",");
        jw_msg(&w, &note);
        first = false;
    }

    for (size_t i = compact_end; i < rt->transcript.count; i++) {
        if (!first) hm_jw_lit(&w, ",");
        jw_msg(&w, &rt->transcript.msgs[i]);
        first = false;
    }
    hm_jw_lit(&w, "]");
    jw_tools(&w, rt);
    hm_jw_lit(&w, "}");

    if (w.overflow || w.len > (size_t)INT_MAX) return -1;
    if (buf && !hm_jw_finish(&w)) return -1;
    return (int)w.len;
}

static bool has_orphaned_tool_after(const hm_transcript_t *t, size_t compact_end) {
    for (size_t i = compact_end; i < t->count; i++) {
        if (t->msgs[i].role == HM_ROLE_TOOL) {
            int aidx = find_matching_assistant(t, i);
            if (aidx < 0 || (size_t)aidx < compact_end) return true;
        }
    }
    return false;
}

int hm_runtime_plan_request(const hm_runtime_t *rt, hm_request_plan_t *plan) {
    if (!rt || !plan) return -1;
    memset(plan, 0, sizeof(*plan));
    if (!hm_runtime_validate_transcript(rt)) return -1;

    /* Uncompacted exact sizing pass */
    int orig = build_request_json_plan(rt, NULL, NULL, 0);
    if (orig < 0) return -1;

    plan->original_len = (size_t)orig;
    plan->final_len = (size_t)orig;
    if ((size_t)orig + 1u <= HM_REQUEST_MAX_BYTES) {
        plan->valid = true;
        return 0;
    }

    /* Protect the active user turn (from the last HM_ROLE_USER through count-1). */
    size_t count = rt->transcript.count;
    size_t protect_from = count;
    for (size_t i = count; i > 0; i--) {
        if (rt->transcript.msgs[i - 1].role == HM_ROLE_USER) {
            protect_from = i - 1;
            break;
        }
    }

    /* Advance past oldest evictable historical turn units until request fits. */
    size_t cursor = 0;
    size_t omitted = 0;
    size_t preserved_sys = 0;

    while (cursor < protect_from) {
        /* Skip leading pinned HM_ROLE_SYSTEM messages cleanly without counting them dropped. */
        if (rt->transcript.msgs[cursor].role == HM_ROLE_SYSTEM) {
            preserved_sys++;
            cursor++;
            continue;
        }

        size_t unit_end = cursor + 1;
        if (rt->transcript.msgs[cursor].role == HM_ROLE_USER) {
            /* Drop a full prior user turn (USER + its following non-USER/non-SYSTEM msgs). */
            while (unit_end < protect_from &&
                   rt->transcript.msgs[unit_end].role != HM_ROLE_USER) {
                unit_end++;
            }
        } else if (rt->transcript.msgs[cursor].role == HM_ROLE_ASSISTANT &&
                   rt->transcript.msgs[cursor].tool_call_count > 0) {
            /* Keep an assistant tool_calls row grouped with its following tool results. */
            while (unit_end < protect_from &&
                   rt->transcript.msgs[unit_end].role == HM_ROLE_TOOL) {
                unit_end++;
            }
        }

        /*
         * Explicit retention invariant: never silently discard essential
         * conversational state, authorization decisions, or unresolved tool
         * calls. HM_ROLE_SYSTEM messages inside the unit are preserved
         * out-of-band verbatim; any other retained message fails closed.
         */
        size_t unit_omitted = 0;
        size_t unit_sys = 0;
        for (size_t k = cursor; k < unit_end; k++) {
            if (rt->transcript.msgs[k].role == HM_ROLE_SYSTEM) {
                unit_sys++;
            } else if (hm_msg_is_retained(&rt->transcript, k)) {
                return -2;
            } else {
                unit_omitted++;
            }
        }

        /* Never split an assistant(tool_calls) away from a tool result past unit_end. */
        if (has_orphaned_tool_after(&rt->transcript, unit_end)) {
            return -2;
        }

        omitted += unit_omitted;
        preserved_sys += unit_sys;
        cursor = unit_end;

        hm_request_plan_t cand;
        memset(&cand, 0, sizeof(cand));
        cand.compacted = (omitted > 0);
        cand.compact_end = cursor;
        cand.omitted_count = omitted;
        cand.preserved_sys = preserved_sys;

        int need = build_request_json_plan(rt, &cand, NULL, 0);
        if (need < 0) return -1;
        if ((size_t)need + 1u <= HM_REQUEST_MAX_BYTES) {
            cand.valid = true;
            cand.original_len = (size_t)orig;
            cand.final_len = (size_t)need;
            *plan = cand;
            return 0;
        }
    }

    /* Even omitting every compactable historical turn could not fit safely: fail closed. */
    return -2;
}

hm_turn_status_t hm_runtime_run_turn(hm_runtime_t *rt,
                                     const char *user_input,
                                     char *final_out,
                                     size_t final_cap) {
    if (!rt || !rt->hal || !user_input) return HM_TURN_TRANSPORT_ERR;
    if (final_out && final_cap > 0) final_out[0] = '\0';

    /* Validate existing runtime and transcript BEFORE appending, hashing, or serializing. */
    if (!hm_runtime_validate_transcript(rt)) return HM_TURN_TRANSPORT_ERR;

    /* Persist user message before starting loop */
    if (hm_store_append_msg(&rt->transcript, rt->hal, HM_ROLE_USER,
                            user_input, NULL, NULL, NULL, 0) != 0) {
        return HM_TURN_STORE_ERROR;
    }

    for (int iter = 0; iter < rt->max_iterations; iter++) {
        if (rt->interrupt_requested) return HM_TURN_INTERRUPTED;

        /* Validate and compute exact preflight compaction plan BEFORE hashing. */
        hm_request_plan_t plan;
        int plan_rc = hm_runtime_plan_request(rt, &plan);
        if (plan_rc == -2) return HM_TURN_REQUEST_TOO_LARGE;
        if (plan_rc != 0) return HM_TURN_TRANSPORT_ERR;

        /* Preflight compaction check using usage anchor or rough estimate */
        uint64_t ph = 0, lh = 0;
        size_t total_chars = 0;
        hm_transcript_hashes(&rt->transcript, &ph, &lh, &total_chars);
        int64_t rough = hm_estimate_tokens_rough(total_chars);
        int64_t pressure = hm_anchor_effective_tokens(&rt->anchor, rt->transcript.count,
                                                      ph, lh, 0, rough);
        bool token_pressure = hm_compaction_should_trigger(&rt->compaction, pressure);

        rt->last_req_orig_bytes = plan.original_len;
        rt->last_req_final_bytes = plan.final_len;
        rt->last_omitted_msgs = (uint32_t)plan.omitted_count;

        if (token_pressure || plan.compacted) {
            rt->compaction_count++;
            rt->anchor.valid = false;
            if (plan.compacted && rt->hal->emit_event) {
                char notice[80];
                snprintf(notice, sizeof(notice),
                         "compacted %u earlier messages (%u -> %u B)",
                         (unsigned)plan.omitted_count,
                         (unsigned)plan.original_len,
                         (unsigned)plan.final_len);
                hm_event_t ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = HM_EVT_NOTICE;
                ev.text = notice;
                ev.ok = true;
                rt->hal->emit_event(rt->hal->ctx, &ev);
            }
        }

        size_t req_need = plan.final_len;
        if (req_need + 1u > HM_REQUEST_MAX_BYTES) return HM_TURN_REQUEST_TOO_LARGE;

        char *req_buf = (char *)rt->hal->alloc(rt->hal->ctx, req_need + 1u);
        hm_sse_parser_t *sse = (hm_sse_parser_t *)rt->hal->alloc(rt->hal->ctx, sizeof(hm_sse_parser_t));
        if (!req_buf || !sse) {
            if (req_buf) rt->hal->free(rt->hal->ctx, req_buf);
            if (sse) rt->hal->free(rt->hal->ctx, sse);
            return HM_TURN_TRANSPORT_ERR;
        }
        int req_len = build_request_json_plan(rt, &plan, req_buf, req_need + 1u);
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
            /* Mark assistant row HM_RETAIN_AUTH when any requested tool is approval-gated. */
            uint8_t assist_flags = HM_RETAIN_NONE;
            for (size_t i = 0; i < sse->tool_call_count; i++) {
                const hm_sse_tool_call_t *tc = &sse->tool_calls[i];
                if (!tc->active) continue;
                const hm_tool_def_t *def = find_tool(rt, tc->name);
                if (!def || def->requires_approval) {
                    assist_flags |= HM_RETAIN_AUTH;
                    break;
                }
            }
            /*
             * DURABILITY INVARIANT: persist assistant tool_calls row BEFORE
             * executing any tool. A failed append aborts the turn.
             */
            if (hm_store_append_msg_ex(&rt->transcript, rt->hal, HM_ROLE_ASSISTANT,
                                       sse->content, NULL, NULL,
                                       sse->tool_calls, sse->tool_call_count,
                                       assist_flags) != 0) {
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
                uint8_t tool_flags = HM_RETAIN_NONE;

                if (!def) {
                    snprintf(tool_out, sizeof(tool_out),
                             "{\"error\":\"unknown tool\",\"tool\":\"%s\"}", tc->name);
                    tool_flags |= HM_RETAIN_AUTH;
                } else {
                    if (def->requires_approval) tool_flags |= HM_RETAIN_AUTH;
                    hm_approval_result_t ap = hm_approval_check(&rt->approval, rt->hal,
                                                                tc->name, tc->arguments,
                                                                def->requires_approval);
                    if (!ap.approved) {
                        snprintf(tool_out, sizeof(tool_out),
                                 "{\"error\":\"denied\",\"reason\":\"%s\"}", ap.reason);
                        tool_flags |= HM_RETAIN_AUTH;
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

                if (hm_store_append_msg_ex(&rt->transcript, rt->hal, HM_ROLE_TOOL,
                                           tool_out, tc->id, tc->name, NULL, 0,
                                           tool_flags) != 0) {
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