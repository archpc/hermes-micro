#ifndef HM_HAL_H
#define HM_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tracked allocator statistics for exact peak-memory measurement */
typedef struct hm_mem_stats {
    size_t current_bytes;
    size_t peak_bytes;
    size_t alloc_count;
    size_t free_count;
} hm_mem_stats_t;

/* Durable store record kinds */
typedef enum hm_record_kind {
    HM_REC_MESSAGE = 1,
    HM_REC_USAGE   = 2,
    HM_REC_ANCHOR  = 3,
    HM_REC_DELEG   = 4
} hm_record_kind_t;

/* Outbound stream/runtime events */
typedef enum hm_event_kind {
    HM_EVT_TEXT_DELTA   = 1,
    HM_EVT_REASON_DELTA = 2,
    HM_EVT_TOOL_START   = 3,
    HM_EVT_TOOL_FINISH  = 4,
    HM_EVT_TURN_STOP    = 5,
    HM_EVT_NOTICE       = 6
} hm_event_kind_t;

typedef struct hm_event {
    hm_event_kind_t kind;
    const char     *text;
    const char     *tool_name;
    int             index;
    bool            ok;
} hm_event_t;

/* Approval prompt response from platform UI/operator */
typedef enum hm_prompt_reply {
    HM_PROMPT_DENY    = 0,
    HM_PROMPT_ONCE    = 1,
    HM_PROMPT_SESSION = 2,
    HM_PROMPT_ALWAYS  = 3,
    HM_PROMPT_TIMEOUT = 4,
    HM_PROMPT_ERROR   = 5
} hm_prompt_reply_t;

/* Streaming SSE chunk callback supplied by runtime to transport */
typedef int (*hm_sse_feed_fn)(void *ctx, const char *chunk, size_t len);

/* Narrow platform Hardware Abstraction Layer (HAL) */
typedef struct hm_hal {
    void *ctx;

    /* Monotonic clock in microseconds */
    uint64_t (*now_us)(void *ctx);

    /* Tracked heap allocation (portable peak-memory measurement) */
    void *(*alloc)(void *ctx, size_t size);
    void  (*free)(void *ctx, void *ptr);
    void  (*mem_stats)(void *ctx, hm_mem_stats_t *out);

    /*
     * Durable append-only record store.
     * Must fsync/commit before returning 0; non-zero aborts the turn.
     */
    int (*store_append)(void *ctx,
                        const char *session_id,
                        const char *uid,
                        hm_record_kind_t kind,
                        const char *payload,
                        size_t payload_len);

    /*
     * Replay stored records for a session in append order.
     * Callback returns 0 to continue, non-zero to stop.
     */
    int (*store_replay)(void *ctx,
                        const char *session_id,
                        int (*cb)(void *cb_ctx,
                                  const char *uid,
                                  hm_record_kind_t kind,
                                  const char *payload,
                                  size_t payload_len),
                        void *cb_ctx);

    /*
     * Transport: send Chat Completions request JSON and stream SSE chunks
     * into `feed(feed_ctx, chunk, len)`. Returns HTTP status (200 on OK) or <0 on error.
     */
    int (*transport_stream)(void *ctx,
                            const char *request_json,
                            size_t request_len,
                            hm_sse_feed_fn feed,
                            void *feed_ctx);

    /* Interactive approval prompt (NULL if unattended/non-interactive) */
    hm_prompt_reply_t (*approval_prompt)(void *ctx,
                                         const char *tool_name,
                                         const char *command_or_args,
                                         const char *reason,
                                         uint32_t timeout_s);

    /* Optional outbound event sink */
    void (*emit_event)(void *ctx, const hm_event_t *evt);
} hm_hal_t;

#ifdef __cplusplus
}
#endif

#endif /* HM_HAL_H */
