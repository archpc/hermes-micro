#ifndef HM_SSE_H
#define HM_SSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HM_MAX_TOOL_CALLS    8
#define HM_TOOL_ID_MAX      64
#define HM_TOOL_NAME_MAX    64
#define HM_TOOL_ARGS_MAX  2048
#define HM_TEXT_BUF_MAX   8192
#define HM_LINE_BUF_MAX   4096

typedef struct hm_sse_tool_call {
    bool   active;
    int    index;
    char   id[HM_TOOL_ID_MAX];
    char   name[HM_TOOL_NAME_MAX];
    char   arguments[HM_TOOL_ARGS_MAX];
    size_t args_len;
} hm_sse_tool_call_t;

typedef struct hm_sse_usage {
    bool    present;
    int64_t prompt_tokens;
    int64_t completion_tokens;
    int64_t total_tokens;
    int64_t cached_tokens;     /* -1 if unavailable */
    int64_t cache_write_tokens;/* -1 if unavailable */
    int64_t reasoning_tokens;  /* -1 if unavailable (subset of completion, never added) */
} hm_sse_usage_t;

typedef void (*hm_sse_text_cb)(void *ctx, const char *delta, size_t len, bool is_reasoning);

typedef struct hm_sse_parser {
    char               line_buf[HM_LINE_BUF_MAX];
    size_t             line_len;
    bool               done;
    bool               has_error;
    char               finish_reason[32];

    char               content[HM_TEXT_BUF_MAX];
    size_t             content_len;
    char               reasoning[HM_TEXT_BUF_MAX];
    size_t             reasoning_len;

    hm_sse_tool_call_t tool_calls[HM_MAX_TOOL_CALLS];
    size_t             tool_call_count;

    hm_sse_usage_t     usage;

    hm_sse_text_cb     on_text;
    void              *on_text_ctx;
} hm_sse_parser_t;

void hm_sse_init(hm_sse_parser_t *p, hm_sse_text_cb on_text, void *on_text_ctx);
int  hm_sse_feed(hm_sse_parser_t *p, const char *chunk, size_t len);
int  hm_sse_finish(hm_sse_parser_t *p);

#ifdef __cplusplus
}
#endif

#endif /* HM_SSE_H */
