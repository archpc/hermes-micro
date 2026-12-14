#include "hm_sse.h"
#include "hm_json.h"
#include <string.h>

void hm_sse_init(hm_sse_parser_t *p, hm_sse_text_cb on_text, void *on_text_ctx) {
    memset(p, 0, sizeof(*p));
    p->usage.cached_tokens = -1;
    p->usage.cache_write_tokens = -1;
    p->usage.reasoning_tokens = -1;
    p->on_text = on_text;
    p->on_text_ctx = on_text_ctx;
}

static void append_str(char *dst, size_t *dst_len, size_t dst_cap, const char *src, size_t src_len) {
    if (*dst_len + 1 >= dst_cap) return;
    size_t avail = dst_cap - 1 - *dst_len;
    size_t n = (src_len < avail) ? src_len : avail;
    memcpy(dst + *dst_len, src, n);
    *dst_len += n;
    dst[*dst_len] = '\0';
}

static void parse_usage_obj(hm_sse_parser_t *p, const char *js,
                            const hm_jtok_t *toks, int ntoks, int u_idx) {
    int64_t v = 0;
    int k;
    p->usage.present = true;
    k = hm_json_obj_get(js, toks, ntoks, u_idx, "prompt_tokens");
    if (k >= 0 && hm_json_get_i64(js, &toks[k], &v)) p->usage.prompt_tokens = v;
    k = hm_json_obj_get(js, toks, ntoks, u_idx, "completion_tokens");
    if (k >= 0 && hm_json_get_i64(js, &toks[k], &v)) p->usage.completion_tokens = v;
    k = hm_json_obj_get(js, toks, ntoks, u_idx, "total_tokens");
    if (k >= 0 && hm_json_get_i64(js, &toks[k], &v)) p->usage.total_tokens = v;

    int pd = hm_json_obj_get(js, toks, ntoks, u_idx, "prompt_tokens_details");
    if (pd >= 0 && toks[pd].type == HM_J_OBJECT) {
        k = hm_json_obj_get(js, toks, ntoks, pd, "cached_tokens");
        if (k >= 0 && hm_json_get_i64(js, &toks[k], &v)) p->usage.cached_tokens = v;
        k = hm_json_obj_get(js, toks, ntoks, pd, "cache_write_tokens");
        if (k >= 0 && hm_json_get_i64(js, &toks[k], &v)) p->usage.cache_write_tokens = v;
    }

    int cd = hm_json_obj_get(js, toks, ntoks, u_idx, "completion_tokens_details");
    if (cd >= 0 && toks[cd].type == HM_J_OBJECT) {
        k = hm_json_obj_get(js, toks, ntoks, cd, "reasoning_tokens");
        if (k >= 0 && hm_json_get_i64(js, &toks[k], &v)) p->usage.reasoning_tokens = v;
    }
}

static void process_data_json(hm_sse_parser_t *p, const char *js, size_t len) {
    hm_jtok_t toks[256];
    int n = hm_json_parse(js, len, toks, 256);
    if (n <= 0 || toks[0].type != HM_J_OBJECT) {
        p->has_error = true;
        return;
    }

    int u_idx = hm_json_obj_get(js, toks, n, 0, "usage");
    if (u_idx >= 0 && toks[u_idx].type == HM_J_OBJECT) {
        parse_usage_obj(p, js, toks, n, u_idx);
    }

    int choices = hm_json_obj_get(js, toks, n, 0, "choices");
    if (choices < 0 || toks[choices].type != HM_J_ARRAY) return;
    int c0 = hm_json_arr_get(toks, n, choices, 0);
    if (c0 < 0 || toks[c0].type != HM_J_OBJECT) return;

    int fr = hm_json_obj_get(js, toks, n, c0, "finish_reason");
    if (fr >= 0 && toks[fr].type == HM_J_STRING) {
        hm_json_unescape(js, &toks[fr], p->finish_reason, sizeof(p->finish_reason));
    }

    int delta = hm_json_obj_get(js, toks, n, c0, "delta");
    if (delta < 0 || toks[delta].type != HM_J_OBJECT) return;

    char tmp[1024];
    int content = hm_json_obj_get(js, toks, n, delta, "content");
    if (content >= 0 && toks[content].type == HM_J_STRING) {
        int w = hm_json_unescape(js, &toks[content], tmp, sizeof(tmp));
        if (w < 0) {
            p->has_error = true;
        } else if (w > 0) {
            append_str(p->content, &p->content_len, sizeof(p->content), tmp, (size_t)w);
            if (p->on_text) p->on_text(p->on_text_ctx, tmp, (size_t)w, false);
        }
    }

    int reasoning = hm_json_obj_get(js, toks, n, delta, "reasoning");
    if (reasoning < 0) reasoning = hm_json_obj_get(js, toks, n, delta, "reasoning_content");
    if (reasoning >= 0 && toks[reasoning].type == HM_J_STRING) {
        int w = hm_json_unescape(js, &toks[reasoning], tmp, sizeof(tmp));
        if (w < 0) {
            p->has_error = true;
        } else if (w > 0) {
            append_str(p->reasoning, &p->reasoning_len, sizeof(p->reasoning), tmp, (size_t)w);
            if (p->on_text) p->on_text(p->on_text_ctx, tmp, (size_t)w, true);
        }
    }

    int tcs = hm_json_obj_get(js, toks, n, delta, "tool_calls");
    if (tcs >= 0 && toks[tcs].type == HM_J_ARRAY) {
        for (int i = 0; i < HM_MAX_TOOL_CALLS; i++) {
            int tc = hm_json_arr_get(toks, n, tcs, i);
            if (tc < 0 || toks[tc].type != HM_J_OBJECT) break;
            int64_t idx = i;
            int idx_tok = hm_json_obj_get(js, toks, n, tc, "index");
            if (idx_tok >= 0) hm_json_get_i64(js, &toks[idx_tok], &idx);
            if (idx < 0 || idx >= HM_MAX_TOOL_CALLS) continue;

            hm_sse_tool_call_t *slot = &p->tool_calls[idx];
            if (!slot->active) {
                slot->active = true;
                slot->index = (int)idx;
                if ((size_t)(idx + 1) > p->tool_call_count) {
                    p->tool_call_count = (size_t)(idx + 1);
                }
            }

            int id_tok = hm_json_obj_get(js, toks, n, tc, "id");
            if (id_tok >= 0 && toks[id_tok].type == HM_J_STRING) {
                hm_json_unescape(js, &toks[id_tok], slot->id, sizeof(slot->id));
            }

            int fn_tok = hm_json_obj_get(js, toks, n, tc, "function");
            if (fn_tok >= 0 && toks[fn_tok].type == HM_J_OBJECT) {
                int name_tok = hm_json_obj_get(js, toks, n, fn_tok, "name");
                if (name_tok >= 0 && toks[name_tok].type == HM_J_STRING) {
                    hm_json_unescape(js, &toks[name_tok], slot->name, sizeof(slot->name));
                }
                int args_tok = hm_json_obj_get(js, toks, n, fn_tok, "arguments");
                if (args_tok >= 0 && toks[args_tok].type == HM_J_STRING) {
                    int w = hm_json_unescape(js, &toks[args_tok], tmp, sizeof(tmp));
                    if (w < 0) {
                        p->has_error = true;
                    } else if (w > 0) {
                        append_str(slot->arguments, &slot->args_len, sizeof(slot->arguments),
                                   tmp, (size_t)w);
                    }
                }
            }
        }
    }
}

static void process_line(hm_sse_parser_t *p, const char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
    if (len == 0) return;
    if (line[0] == ':') return; /* SSE keep-alive comment, e.g. ": OPENROUTER PROCESSING" */

    if (len >= 5 && memcmp(line, "data:", 5) == 0) {
        const char *val = line + 5;
        size_t vlen = len - 5;
        while (vlen > 0 && *val == ' ') {
            val++;
            vlen--;
        }
        if (vlen == 6 && memcmp(val, "[DONE]", 6) == 0) {
            p->done = true;
            return;
        }
        process_data_json(p, val, vlen);
    }
}

int hm_sse_feed(hm_sse_parser_t *p, const char *chunk, size_t len) {
    if (!p || !chunk) return -1;
    for (size_t i = 0; i < len; i++) {
        char c = chunk[i];
        if (c == '\n') {
            p->line_buf[p->line_len] = '\0';
            process_line(p, p->line_buf, p->line_len);
            p->line_len = 0;
        } else {
            if (p->line_len + 1 < sizeof(p->line_buf)) {
                p->line_buf[p->line_len++] = c;
            } else {
                p->has_error = true;
            }
        }
    }
    return p->has_error ? -1 : 0;
}

int hm_sse_finish(hm_sse_parser_t *p) {
    if (!p) return -1;
    if (p->line_len > 0) {
        p->line_buf[p->line_len] = '\0';
        process_line(p, p->line_buf, p->line_len);
        p->line_len = 0;
    }
    return p->has_error ? -1 : 0;
}
