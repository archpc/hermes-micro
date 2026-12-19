#include "test_suite.h"
#include "hm_acct.h"
#include "hm_approval.h"
#include "hm_delegate.h"
#include "hm_json.h"
#include "hm_runtime.h"
#include "hm_sse.h"
#include "hm_store.h"
#include <stdio.h>
#include <string.h>

/* ---- Deterministic in-memory mock store & transport ---- */

#define MOCK_MAX_RECS 12
#define MOCK_REC_PAYLOAD 8192
#define MOCK_REQ_LOG 2
#define MOCK_REQ_SIZE 8192

typedef struct mock_rec {
    char             session_id[64];
    char             uid[48];
    hm_record_kind_t kind;
    char             payload[MOCK_REC_PAYLOAD];
    size_t           payload_len;
} mock_rec_t;

/* File-scope: the suite is single-threaded and the Wii stack is small. */
static mock_rec_t g_recs[MOCK_MAX_RECS];
static hm_jtok_t g_toks[512];

typedef struct mock_env {
    void *plat_ctx;
    uint64_t (*now_us)(void *);
    void *(*alloc_fn)(void *, size_t);
    void  (*free_fn)(void *, void *);
    void  (*mem_stats_fn)(void *, hm_mem_stats_t *);

    size_t     rec_count;
    int        fail_append_on_call; /* 1-based; 0 = never fail */
    int        append_calls;

    char       req_log[MOCK_REQ_LOG][MOCK_REQ_SIZE];
    size_t     req_log_len[MOCK_REQ_LOG];
    int        transport_calls;
    int        fail_alloc_on_call;  /* 1-based; 0 = never fail */
    int        alloc_calls;

    const char *sse_scripts[4];
    size_t      sse_script_idx;

    hm_prompt_reply_t prompt_reply;
    int               prompt_calls;
    int               tool_exec_calls;
} mock_env_t;

static uint64_t m_now_us(void *ctx) {
    mock_env_t *e = (mock_env_t *)ctx;
    return e->now_us(e->plat_ctx);
}
static void *m_alloc(void *ctx, size_t sz) {
    mock_env_t *e = (mock_env_t *)ctx;
    e->alloc_calls++;
    if (e->fail_alloc_on_call > 0 && e->alloc_calls == e->fail_alloc_on_call) return NULL;
    return e->alloc_fn(e->plat_ctx, sz);
}
static void m_free(void *ctx, void *p) {
    mock_env_t *e = (mock_env_t *)ctx;
    e->free_fn(e->plat_ctx, p);
}
static void m_mem_stats(void *ctx, hm_mem_stats_t *out) {
    mock_env_t *e = (mock_env_t *)ctx;
    e->mem_stats_fn(e->plat_ctx, out);
}

static int m_store_append(void *ctx, const char *sid, const char *uid,
                          hm_record_kind_t kind, const char *payload, size_t len) {
    mock_env_t *e = (mock_env_t *)ctx;
    e->append_calls++;
    if (e->fail_append_on_call > 0 && e->append_calls == e->fail_append_on_call) {
        return -1;
    }
    if (e->rec_count >= MOCK_MAX_RECS || len >= sizeof(g_recs[0].payload)) return -1;
    mock_rec_t *r = &g_recs[e->rec_count++];
    snprintf(r->session_id, sizeof(r->session_id), "%s", sid);
    snprintf(r->uid, sizeof(r->uid), "%s", uid);
    r->kind = kind;
    memcpy(r->payload, payload, len);
    r->payload[len] = '\0';
    r->payload_len = len;
    return 0;
}

static int m_sink_append(void *ctx, const char *sid, const char *uid,
                         hm_record_kind_t kind, const char *payload, size_t len) {
    (void)sid; (void)uid; (void)kind; (void)payload; (void)len;
    mock_env_t *e = (mock_env_t *)ctx;
    e->append_calls++;
    return 0;
}

static int m_store_replay(void *ctx, const char *sid,
                          int (*cb)(void *, const char *, hm_record_kind_t, const char *, size_t),
                          void *cb_ctx) {
    mock_env_t *e = (mock_env_t *)ctx;
    for (size_t i = 0; i < e->rec_count; i++) {
        if (strcmp(g_recs[i].session_id, sid) == 0) {
            int rc = cb(cb_ctx, g_recs[i].uid, g_recs[i].kind,
                        g_recs[i].payload, g_recs[i].payload_len);
            if (rc != 0) return rc;
        }
    }
    return 0;
}

static int m_transport_stream(void *ctx, const char *req, size_t req_len,
                              hm_sse_feed_fn feed, void *feed_ctx) {
    mock_env_t *e = (mock_env_t *)ctx;
    int slot = e->transport_calls;
    if (slot < MOCK_REQ_LOG) {
        size_t n = (req_len < MOCK_REQ_SIZE - 1) ? req_len : MOCK_REQ_SIZE - 1;
        memcpy(e->req_log[slot], req, n);
        e->req_log[slot][n] = '\0';
        e->req_log_len[slot] = n;
    }
    e->transport_calls++;
    const char *script = e->sse_scripts[e->sse_script_idx++];
    if (!script) return 500;
    /* Feed in tiny 19-byte chunks to stress incremental SSE framing */
    size_t slen = strlen(script);
    for (size_t off = 0; off < slen; off += 19) {
        size_t n = (slen - off < 19) ? (slen - off) : 19;
        if (feed(feed_ctx, script + off, n) != 0) return -1;
    }
    return 200;
}

static hm_prompt_reply_t m_prompt(void *ctx, const char *tool, const char *cmd,
                                  const char *reason, uint32_t timeout_s) {
    (void)tool; (void)cmd; (void)reason; (void)timeout_s;
    mock_env_t *e = (mock_env_t *)ctx;
    e->prompt_calls++;
    return e->prompt_reply;
}

static int mock_echo_tool(void *tctx, const char *args_json, char *out, size_t cap) {
    mock_env_t *e = (mock_env_t *)tctx;
    e->tool_exec_calls++;
    snprintf(out, cap, "{\"echo\":%s}", args_json ? args_json : "\"\"");
    return 0;
}

static void init_hal(hm_hal_t *hal, mock_env_t *env) {
    memset(hal, 0, sizeof(*hal));
    hal->ctx = env;
    hal->now_us = m_now_us;
    hal->alloc = m_alloc;
    hal->free = m_free;
    hal->mem_stats = m_mem_stats;
    hal->store_append = m_store_append;
    hal->store_replay = m_store_replay;
    hal->transport_stream = m_transport_stream;
    hal->approval_prompt = m_prompt;
}

static void record_check(hm_test_report_t *rep, bool cond, const char *name) {
    unsigned char tag = cond ? 1 : 0;
    rep->parity_hash = hm_fnv1a64_update(rep->parity_hash, name, strlen(name));
    rep->parity_hash = hm_fnv1a64_update(rep->parity_hash, &tag, 1);
    if (cond) {
        rep->passed++;
    } else {
        rep->failed++;
        printf("FAIL_CHECK=%s\n", name);
        if (rep->first_failure[0] == '\0') {
            snprintf(rep->first_failure, sizeof(rep->first_failure), "%s", name);
        }
    }
}

static void mix_u64(hm_test_report_t *rep, uint64_t v) {
    unsigned char b[8];
    for (int i = 0; i < 8; i++) b[i] = (unsigned char)((v >> (56 - i * 8)) & 0xFFu);
    rep->parity_hash = hm_fnv1a64_update(rep->parity_hash, b, 8);
}

void hm_run_phase0_suite(uint64_t (*now_us)(void *ctx),
                         void *(*alloc_fn)(void *ctx, size_t size),
                         void  (*free_fn)(void *ctx, void *ptr),
                         void  (*mem_stats_fn)(void *ctx, hm_mem_stats_t *out),
                         void *plat_ctx,
                         hm_test_report_t *out) {
    memset(out, 0, sizeof(*out));
    out->parity_hash = hm_fnv1a64_init();
    uint64_t t0 = now_us(plat_ctx);

    /* ---- Test 1: Incremental SSE + tool-call fragment assembly + turn loop ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.sse_scripts[0] =
            ": OPENROUTER PROCESSING\n\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"echo\",\"arguments\":\"{\\\"x\\\":\"}}]}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"42}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":20,\"total_tokens\":120,\"prompt_tokens_details\":{\"cached_tokens\":30},\"completion_tokens_details\":{\"reasoning_tokens\":5}}}\n\n"
            "data: [DONE]\n\n";
        env.sse_scripts[1] =
            "data: {\"choices\":[{\"delta\":{\"content\":\"Answer: \"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"42\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":140,\"completion_tokens\":10,\"total_tokens\":150}}\n\n"
            "data: [DONE]\n\n";

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess1", "openrouter/test", "You are Hermes/u.");

        hm_tool_def_t td = { "echo", "echo tool", "{}", mock_echo_tool, &env, false, false };
        hm_runtime_register_tool(&rt, &td);

        char final_buf[256];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, "compute x", final_buf, sizeof(final_buf));

        record_check(out, st == HM_TURN_OK, "t1_turn_ok");
        record_check(out, strcmp(final_buf, "Answer: 42") == 0, "t1_final_text");
        record_check(out, env.tool_exec_calls == 1, "t1_tool_exec_once");
        record_check(out, rt.transcript.count == 4, "t1_transcript_len");
        /* Usage bucket invariant: input=240 (210 uncached + 30 cached), output=30, reasoning=5 (subset, NOT added), grand_total=270 */
        record_check(out, rt.usage.uncached_input == 210 && rt.usage.cache_read == 30 &&
                          rt.usage.input_total == 240 && rt.usage.output_total == 30 &&
                          rt.usage.reasoning_subset == 5 && rt.usage.grand_total == 270,
                     "t1_usage_bucket_invariant");
        record_check(out, rt.anchor.valid && rt.anchor.anchored_tokens == 150, "t1_usage_anchor");
        mix_u64(out, (uint64_t)rt.usage.grand_total);
        mix_u64(out, rt.anchor.prefix_hash);

        hm_runtime_free(&rt);
    }

    /* ---- Test 2: Durability persist-before-execute aborts turn on store failure ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.fail_append_on_call = 2; /* 1=user msg OK, 2=assistant tool_calls FAILS */
        env.sse_scripts[0] =
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_fail\",\"function\":{\"name\":\"echo\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess2", "openrouter/test", "");
        hm_tool_def_t td = { "echo", "echo", "{}", mock_echo_tool, &env, false, false };
        hm_runtime_register_tool(&rt, &td);

        char final_buf[64];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, "trigger", final_buf, sizeof(final_buf));
        record_check(out, st == HM_TURN_STORE_ERROR, "t2_persist_before_exec_aborts");
        record_check(out, env.tool_exec_calls == 0, "t2_tool_never_executed");

        hm_runtime_free(&rt);
    }

    /* ---- Test 3: Interrupted-turn recovery preserves aborted run ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;

        hm_hal_t hal;
        init_hal(&hal, &env);

        /* Simulate crash right after persisting assistant tool_calls */
        hm_transcript_t t_before;
        hm_transcript_init(&t_before, "sess3");
        hm_store_append_msg(&t_before, &hal, HM_ROLE_USER, "run job", NULL, NULL, NULL, 0);
        hm_sse_tool_call_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.active = true; tc.index = 0;
        snprintf(tc.id, sizeof(tc.id), "call_crash_1");
        snprintf(tc.name, sizeof(tc.name), "echo");
        snprintf(tc.arguments, sizeof(tc.arguments), "{}");
        tc.args_len = 2;
        hm_store_append_msg(&t_before, &hal, HM_ROLE_ASSISTANT, "", NULL, NULL, &tc, 1);
        hm_transcript_free(&t_before, &hal);

        /* Recover into fresh transcript */
        hm_transcript_t t_after;
        hm_transcript_init(&t_after, "sess3");
        hm_recovery_report_t rep;
        int rc = hm_store_recover(&t_after, &hal, &rep);

        record_check(out, rc == 0 && rep.had_interrupted_turn && rep.missing_tool_results == 1,
                     "t3_recovery_detects_interrupted");
        record_check(out, strcmp(rep.interrupted_call_ids[0], "call_crash_1") == 0,
                     "t3_recovery_call_id");
        record_check(out, t_after.count == 3 && t_after.msgs[2].role == HM_ROLE_TOOL,
                     "t3_recovery_preserves_aborted_row");
        hm_transcript_free(&t_after, &hal);
    }

    /* ---- Test 4: Fail-closed authorization + unconditional floors ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.prompt_reply = HM_PROMPT_TIMEOUT;

        hm_hal_t hal;
        init_hal(&hal, &env);

        /* Even with mode:off + yolo, privilege & hardline floors MUST block */
        hm_approval_policy_t pol_yolo;
        hm_approval_init(&pol_yolo, HM_APPROVAL_OFF, true, false);
        hm_approval_result_t r1 = hm_approval_check(&pol_yolo, &hal, "terminal", "env FOO=1 sudo ls", true);
        hm_approval_result_t r2 = hm_approval_check(&pol_yolo, &hal, "terminal", "sh -c 'doas id'", true);
        hm_approval_result_t r3 = hm_approval_check(&pol_yolo, &hal, "terminal", "rm -rf /", true);
        record_check(out, !r1.approved && r1.floor_blocked, "t4_priv_sudo_floor_survives_yolo");
        record_check(out, !r2.approved && r2.floor_blocked, "t4_priv_doas_nested_floor");
        record_check(out, !r3.approved && r3.floor_blocked, "t4_hardline_floor");

        /* Unattended defaults to DENY */
        hm_approval_policy_t pol_unatt;
        hm_approval_init(&pol_unatt, HM_APPROVAL_MANUAL, false, true);
        hm_approval_result_t r4 = hm_approval_check(&pol_unatt, &hal, "terminal", "ls -la", true);
        record_check(out, !r4.approved && !r4.floor_blocked, "t4_unattended_default_deny");

        /* Interactive timeout -> DENY (fail-closed) */
        hm_approval_policy_t pol_man;
        hm_approval_init(&pol_man, HM_APPROVAL_MANUAL, false, false);
        hm_approval_result_t r5 = hm_approval_check(&pol_man, &hal, "terminal", "ls -la", true);
        record_check(out, !r5.approved && env.prompt_calls == 1, "t4_timeout_fail_closed");
    }

    /* ---- Test 5: Independent async delegation completions & provenance ---- */
    {
        hm_deleg_manager_t dm;
        hm_deleg_init(&dm, 0);

        record_check(out, hm_deleg_tool_blocked("delegate_task", HM_DELEG_AUTO), "t5_child_blocks_delegate");
        record_check(out, hm_deleg_tool_blocked("write_file", HM_DELEG_READ_ONLY), "t5_ro_blocks_write");
        record_check(out, !hm_deleg_tool_blocked("read_file", HM_DELEG_READ_ONLY), "t5_ro_allows_read");

        uint32_t id1 = hm_deleg_spawn(&dm, "grpA", HM_DELEG_READ_ONLY);
        uint32_t id2 = hm_deleg_spawn(&dm, "grpA", HM_DELEG_READ_ONLY);
        uint32_t id3 = hm_deleg_spawn(&dm, "grpB", HM_DELEG_AUTO);
        record_check(out, id1 == 1 && id2 == 2 && id3 == 3, "t5_spawn_ids");

        /* Completing id1 alone does NOT release grpA; completing id3 releases grpB independently */
        bool readyA1 = hm_deleg_complete(&dm, id1, HM_DSTAT_COMPLETED, "part 1");
        bool readyB  = hm_deleg_complete(&dm, id3, HM_DSTAT_COMPLETED, "solo B");
        record_check(out, !readyA1 && readyB, "t5_independent_group_release");

        char notice[1024];
        size_t nb = hm_deleg_consume_group(&dm, "grpB", notice, sizeof(notice));
        record_check(out, nb > 0 && strstr(notice, "child-authored self-report") != NULL,
                     "t5_provenance_notice");

        /* Completing id2 releases grpA; attempting to regress terminal status is ignored */
        bool readyA2 = hm_deleg_complete(&dm, id2, HM_DSTAT_COMPLETED, "part 2");
        hm_deleg_complete(&dm, id1, HM_DSTAT_FAILED, "regression attempt");
        size_t na = hm_deleg_consume_group(&dm, "grpA", notice, sizeof(notice));
        record_check(out, readyA2 && na > 0 && strstr(notice, "part 1") != NULL &&
                          strstr(notice, "part 2") != NULL &&
                          strstr(notice, "regression attempt") == NULL,
                     "t5_group_batch_and_non_regression");
    }

    /* ---- Test 6: Compaction threshold math ---- */
    {
        hm_compaction_policy_t cp;
        hm_compaction_init(&cp, 32768, 4096); /* clamped to 65536 floor, 75% of 61440 = 46080 */
        int64_t thr = hm_compaction_threshold(&cp);
        record_check(out, thr == 46080, "t6_compaction_threshold_floor");
        record_check(out, !hm_compaction_should_trigger(&cp, 46079) &&
                          hm_compaction_should_trigger(&cp, 46080),
                     "t6_compaction_trigger_boundary");
        mix_u64(out, (uint64_t)thr);
    }

    /* ---- Test 7: staged append is atomic under allocation failure ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_transcript_t t;
        hm_transcript_init(&t, "sess7a");

        env.fail_alloc_on_call = 1; /* content allocation */
        int rc = hm_store_append_msg(&t, &hal, HM_ROLE_USER,
                                     "hello", NULL, NULL, NULL, 0);
        hm_mem_stats_t ms;
        env.mem_stats_fn(env.plat_ctx, &ms);
        record_check(out, rc != 0, "t7_content_alloc_failure_aborts");
        record_check(out, env.rec_count == 0,
                     "t7_content_alloc_failure_no_durable_record");
        record_check(out, t.count == 0 && t.next_seq == 1,
                     "t7_content_alloc_failure_no_memory_mutation");
        record_check(out, ms.current_bytes == 0,
                     "t7_content_alloc_failure_no_leak");
        hm_transcript_free(&t, &hal);
    }

    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_transcript_t t;
        hm_transcript_init(&t, "sess7b");
        hm_sse_tool_call_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.active = true;
        tc.index = 0;
        snprintf(tc.id, sizeof(tc.id), "call7");
        snprintf(tc.name, sizeof(tc.name), "echo");
        snprintf(tc.arguments, sizeof(tc.arguments), "{}");
        tc.args_len = 2;

        env.fail_alloc_on_call = 2; /* tool_calls allocation */
        int rc = hm_store_append_msg(&t, &hal, HM_ROLE_ASSISTANT,
                                     "", NULL, NULL, &tc, 1);
        hm_mem_stats_t ms;
        env.mem_stats_fn(env.plat_ctx, &ms);
        record_check(out, rc != 0, "t7_tool_alloc_failure_aborts");
        record_check(out, env.rec_count == 0,
                     "t7_tool_alloc_failure_no_durable_record");
        record_check(out, t.count == 0 && t.next_seq == 1,
                     "t7_tool_alloc_failure_no_memory_mutation");
        record_check(out, ms.current_bytes == 0,
                     "t7_tool_alloc_failure_no_leak");
        hm_transcript_free(&t, &hal);
    }

    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_transcript_t t;
        hm_transcript_init(&t, "sess7c");

        env.fail_append_on_call = 1;
        int rc = hm_store_append_msg(&t, &hal, HM_ROLE_USER,
                                     "hello", NULL, NULL, NULL, 0);
        hm_mem_stats_t ms;
        env.mem_stats_fn(env.plat_ctx, &ms);
        record_check(out, rc != 0, "t7_store_failure_aborts");
        record_check(out, env.rec_count == 0 && t.count == 0 && t.next_seq == 1,
                     "t7_store_failure_no_mutation");
        record_check(out, ms.current_bytes == 0, "t7_store_failure_no_leak");
        hm_transcript_free(&t, &hal);
    }

    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_transcript_t t;
        hm_transcript_init(&t, "sess7d");
        hm_sse_tool_call_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.active = true;
        tc.index = 0;
        snprintf(tc.id, sizeof(tc.id), "call7_ok");
        snprintf(tc.name, sizeof(tc.name), "echo");
        snprintf(tc.arguments, sizeof(tc.arguments), "{}");
        tc.args_len = 2;

        int rc = hm_store_append_msg(&t, &hal, HM_ROLE_ASSISTANT,
                                     "", NULL, NULL, &tc, 1);
        record_check(out, rc == 0 && t.count == 1 && t.next_seq == 2,
                     "t7_staged_append_success");
        record_check(out, t.msgs[0].tool_call_count == 1 &&
                          strcmp(t.msgs[0].tool_calls[0].id, "call7_ok") == 0,
                     "t7_staged_tool_call_intact");
        hm_transcript_free(&t, &hal);
        hm_mem_stats_t ms;
        env.mem_stats_fn(env.plat_ctx, &ms);
        record_check(out, ms.current_bytes == 0, "t7_staged_success_no_leak");
    }

    /* ---- Test 8: delegation delivery is all-or-nothing ---- */
    {
        hm_deleg_manager_t dm;
        hm_deleg_init(&dm, 0);
        uint32_t id1 = hm_deleg_spawn(&dm, "grpC", HM_DELEG_AUTO);
        uint32_t id2 = hm_deleg_spawn(&dm, "grpC", HM_DELEG_AUTO);
        hm_deleg_complete(&dm, id1, HM_DSTAT_COMPLETED, "part 1");
        hm_deleg_complete(&dm, id2, HM_DSTAT_COMPLETED, "part 2");

        hm_deleg_manager_t probe = dm;
        char full[1024];
        size_t full_len = hm_deleg_consume_group(&probe, "grpC", full,
                                                 sizeof(full));
        record_check(out, full_len > 0, "t8_group_ready_for_probe");

        char small[1024];
        memset(small, 0x5A, sizeof(small));
        size_t short_len = hm_deleg_consume_group(&dm, "grpC", small,
                                                  full_len ? full_len - 1 : 0);
        record_check(out, short_len == 0, "t8_short_buffer_refused");
        record_check(out, !dm.tasks[0].delivered && !dm.tasks[1].delivered,
                     "t8_short_buffer_no_delivery");
        record_check(out, small[0] == 0x5A, "t8_short_buffer_untouched");

        char notice[1024];
        size_t nb = hm_deleg_consume_group(&dm, "grpC", notice, sizeof(notice));
        record_check(out, nb == full_len, "t8_retry_delivers_complete_notice");
        record_check(out, strstr(notice, "part 1") != NULL &&
                          strstr(notice, "part 2") != NULL &&
                          strstr(notice, "Provenance:") != NULL,
                     "t8_complete_notice_and_provenance");
        record_check(out, hm_deleg_consume_group(&dm, "grpC", notice,
                                                 sizeof(notice)) == 0,
                     "t8_no_double_delivery");
    }

    /* ---- Test 7: request serialization (tool catalogue, tool_calls, tool ids) ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.sse_scripts[0] =
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"echo\",\"arguments\":\"{\\\"x\\\":\"}}]}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"42}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        env.sse_scripts[1] =
            "data: {\"choices\":[{\"delta\":{\"content\":\"Answer: 42\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess7", "openrouter/test", "You are Hermes/u.");

        hm_tool_def_t td_echo = {
            "echo", "echo tool",
            "{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"string\"}}}",
            mock_echo_tool, &env, false, false
        };
        hm_tool_def_t td_read = {
            "read_file", "read a file",
            "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}",
            mock_echo_tool, &env, false, false
        };
        hm_runtime_register_tool(&rt, &td_echo);
        hm_runtime_register_tool(&rt, &td_read);

        char final_buf[128];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, "compute x", final_buf, sizeof(final_buf));

        record_check(out, st == HM_TURN_OK && env.transport_calls == 2, "t7_two_requests_ok");
        const char *r0 = env.req_log[0];
        const char *r1 = env.req_log[1];

        record_check(out,
                     strstr(r0, "\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"echo\",\"description\":\"echo tool\",\"parameters\":{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"string\"}}}}},{\"type\":\"function\",\"function\":{\"name\":\"read_file\"") != NULL,
                     "t7_tools_advertised");
        record_check(out, strstr(r0, "\"tool_calls\"") == NULL, "t7_first_request_has_no_tool_calls");
        record_check(out,
                     strstr(r1, "\"tool_calls\":[{\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"echo\",\"arguments\":\"{\\\"x\\\":42}\"}}]") != NULL,
                     "t7_assistant_tool_calls_serialized");
        record_check(out,
                     strstr(r1, "\"role\":\"tool\",\"content\":\"{\\\"echo\\\":{\\\"x\\\":42}}\",\"tool_call_id\":\"call_1\"") != NULL,
                     "t7_tool_result_ids_serialized");

        int n0 = hm_json_parse(r0, strlen(r0), g_toks, 512);
        int n1 = hm_json_parse(r1, strlen(r1), g_toks, 512);
        record_check(out, n0 > 0 && n1 > 0, "t7_requests_are_valid_json");

        /* Provider-visible shape: messages[1] is the assistant tool-call row. */
        int msgs = hm_json_obj_get(r1, g_toks, n1, 0, "messages");
        int a1 = hm_json_arr_get(g_toks, n1, msgs, 2);
        int tc1 = hm_json_obj_get(r1, g_toks, n1, a1, "tool_calls");
        record_check(out, msgs >= 0 && a1 >= 0 && tc1 >= 0 && g_toks[tc1].size == 1,
                     "t7_assistant_row_shape");

        hm_runtime_free(&rt);
    }

    /* ---- Test 8: escaping and long-content persistence/replay fidelity ---- */
    {
        static char long_content[3000];
        memset(long_content, 'k', sizeof(long_content));

        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;

        hm_hal_t hal;
        init_hal(&hal, &env);

        hm_transcript_t t_long;
        hm_transcript_init(&t_long, "sess8");
        int rc = hm_store_append_msg(&t_long, &hal, HM_ROLE_USER, long_content,
                                     NULL, NULL, NULL, 0);
        record_check(out, rc == 0, "t8_long_content_append");
        hm_transcript_free(&t_long, &hal);

        hm_transcript_t t_replay;
        hm_transcript_init(&t_replay, "sess8");
        hm_recovery_report_t rep;
        rc = hm_store_recover(&t_replay, &hal, &rep);
        record_check(out,
                     rc == 0 && t_replay.count == 1 &&
                         t_replay.msgs[0].content_len == sizeof(long_content) &&
                         memcmp(t_replay.msgs[0].content, long_content, sizeof(long_content)) == 0,
                     "t8_replay_long_content_fidelity");
        hm_transcript_free(&t_replay, &hal);

        /* Escaped request content must round-trip through the JSON parser. */
        const char *tricky = "quote \" backslash \\ newline \n tab \t end";
        env.sse_scripts[0] =
            "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";

        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess8b", "openrouter/test", "");
        char final_buf[64];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, tricky, final_buf, sizeof(final_buf));

        const char *r0 = env.req_log[0];
        int n = hm_json_parse(r0, strlen(r0), g_toks, 512);
        int msgs = hm_json_obj_get(r0, g_toks, n, 0, "messages");
        int m0 = hm_json_arr_get(g_toks, n, msgs, 0);
        int content_tok = hm_json_obj_get(r0, g_toks, n, m0, "content");
        char unescaped[128];
        int ulen = (content_tok >= 0) ? hm_json_unescape(r0, &g_toks[content_tok], unescaped, sizeof(unescaped)) : -1;

        record_check(out,
                     st == HM_TURN_OK && n > 0 && ulen == (int)strlen(tricky) &&
                         strcmp(unescaped, tricky) == 0,
                     "t8_escaped_request_round_trip");
        record_check(out, strstr(r0, "\\n") != NULL && strstr(r0, "\\\"") != NULL,
                     "t8_control_and_quote_escapes_present");
        hm_runtime_free(&rt);
    }

    /* ---- Test 9: uncompactable oversized request is rejected in preflight, nothing sent ---- */
    {
        static char fat_content[4150];
        memset(fat_content, 'z', sizeof(fat_content) - 1);
        fat_content[sizeof(fat_content) - 1] = '\0';

        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess9", "openrouter/test", "");
        /* Preserved system instructions + active user message together exceed 8 KiB. */
        hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_SYSTEM, fat_content, NULL, NULL, NULL, 0);

        char final_buf[64];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, fat_content, final_buf, sizeof(final_buf));

        record_check(out, st == HM_TURN_REQUEST_TOO_LARGE, "t9_overflow_status");
        record_check(out, env.transport_calls == 0, "t9_no_transport_on_overflow");
        record_check(out, rt.transcript.count == 2 &&
                          rt.transcript.msgs[rt.transcript.count - 1].role == HM_ROLE_USER,
                     "t9_no_assistant_row_on_overflow");
        record_check(out, rt.usage.grand_total == 0, "t9_no_usage_on_overflow");
        hm_runtime_free(&rt);
    }

    /* ---- Test 10: truncated tool-call stream is not committed or executed ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.sse_scripts[0] =
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_trunc\",\"function\":{\"name\":\"echo\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n";

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess10", "openrouter/test", "");
        hm_tool_def_t td = { "echo", "echo", "{}", mock_echo_tool, &env, false, false };
        hm_runtime_register_tool(&rt, &td);

        char final_buf[64];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, "go", final_buf, sizeof(final_buf));

        record_check(out, st == HM_TURN_TRANSPORT_ERR, "t10_truncated_stream_rejected");
        record_check(out, env.tool_exec_calls == 0, "t10_truncated_no_tool_exec");
        record_check(out, rt.transcript.count == 1 &&
                          rt.transcript.msgs[0].role == HM_ROLE_USER,
                     "t10_truncated_no_assistant_row");
        record_check(out, rt.usage.grand_total == 0, "t10_truncated_no_usage");
        hm_runtime_free(&rt);
    }

    /* ---- Test 11: terminal marker without trailing newline still completes ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.sse_scripts[0] =
            "data: {\"choices\":[{\"delta\":{\"content\":\"Tail\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]";

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess11", "openrouter/test", "");
        char final_buf[64];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, "go", final_buf, sizeof(final_buf));

        record_check(out, st == HM_TURN_OK && strcmp(final_buf, "Tail") == 0,
                     "t11_unterminated_done_flushed");
        record_check(out, rt.transcript.count == 2 &&
                          rt.transcript.msgs[1].role == HM_ROLE_ASSISTANT,
                     "t11_unterminated_done_committed");
        hm_runtime_free(&rt);
    }

    /* ---- Test 12: truncated text-only stream is not committed ---- */
    {
        mock_env_t env;
        memset(&env, 0, sizeof(env));
        env.plat_ctx = plat_ctx;
        env.now_us = now_us; env.alloc_fn = alloc_fn;
        env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
        env.sse_scripts[0] =
            "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"},\"finish_reason\":\"stop\"}]}\n\n";

        hm_hal_t hal;
        init_hal(&hal, &env);
        hm_runtime_t rt;
        hm_runtime_init(&rt, &hal, "sess12", "openrouter/test", "");
        char final_buf[64];
        hm_turn_status_t st = hm_runtime_run_turn(&rt, "go", final_buf, sizeof(final_buf));

        record_check(out, st == HM_TURN_TRANSPORT_ERR, "t12_truncated_text_rejected");
        record_check(out, rt.transcript.count == 1 && final_buf[0] == '\0',
                     "t12_truncated_text_not_committed");
        hm_runtime_free(&rt);
    }

    /* ---- Test 13: JSON \uXXXX decoding + SSE malformed-escape fail-closed ---- */
    {
        unsigned char dec[32];
        int ntoks;
        int vtok;
        int w;

        /* BMP 2-byte: \u00e9 -> C3 A9 */
        {
            const char *js = "{\"s\":\"\\u00e9\"}";
            const unsigned char expb[] = {0xC3, 0xA9};
            ntoks = hm_json_parse(js, strlen(js), g_toks, 512);
            vtok = (ntoks > 0) ? hm_json_obj_get(js, g_toks, ntoks, 0, "s") : -1;
            memset(dec, 0, sizeof(dec));
            w = (vtok >= 0) ? hm_json_unescape(js, &g_toks[vtok], (char *)dec, sizeof(dec)) : -1;
            record_check(out, w == 2 && memcmp(dec, expb, sizeof(expb)) == 0 && dec[2] == '\0',
                         "t13_bmp_eacute");
        }

        /* 3-byte: \u20ac -> E2 82 AC */
        {
            const char *js = "{\"s\":\"\\u20ac\"}";
            const unsigned char expb[] = {0xE2, 0x82, 0xAC};
            ntoks = hm_json_parse(js, strlen(js), g_toks, 512);
            vtok = (ntoks > 0) ? hm_json_obj_get(js, g_toks, ntoks, 0, "s") : -1;
            memset(dec, 0, sizeof(dec));
            w = (vtok >= 0) ? hm_json_unescape(js, &g_toks[vtok], (char *)dec, sizeof(dec)) : -1;
            record_check(out, w == 3 && memcmp(dec, expb, sizeof(expb)) == 0 && dec[3] == '\0',
                         "t13_three_byte_euro");
        }

        /* Surrogate pair: \ud83d\ude00 -> U+1F600 -> F0 9F 98 80 */
        {
            const char *js = "{\"s\":\"\\ud83d\\ude00\"}";
            const unsigned char expb[] = {0xF0, 0x9F, 0x98, 0x80};
            ntoks = hm_json_parse(js, strlen(js), g_toks, 512);
            vtok = (ntoks > 0) ? hm_json_obj_get(js, g_toks, ntoks, 0, "s") : -1;
            memset(dec, 0, sizeof(dec));
            w = (vtok >= 0) ? hm_json_unescape(js, &g_toks[vtok], (char *)dec, sizeof(dec)) : -1;
            record_check(out, w == 4 && memcmp(dec, expb, sizeof(expb)) == 0 && dec[4] == '\0',
                         "t13_surrogate_pair_emoji");
        }

        /* Mixed: a\u00e9b -> 'a', C3, A9, 'b' */
        {
            const char *js = "{\"s\":\"a\\u00e9b\"}";
            const unsigned char expb[] = {'a', 0xC3, 0xA9, 'b'};
            ntoks = hm_json_parse(js, strlen(js), g_toks, 512);
            vtok = (ntoks > 0) ? hm_json_obj_get(js, g_toks, ntoks, 0, "s") : -1;
            memset(dec, 0, sizeof(dec));
            w = (vtok >= 0) ? hm_json_unescape(js, &g_toks[vtok], (char *)dec, sizeof(dec)) : -1;
            record_check(out, w == 4 && memcmp(dec, expb, sizeof(expb)) == 0 && dec[4] == '\0',
                         "t13_mixed_ascii_bmp");
        }

        /* Malformed: each must return -1 with empty output (dec[0] pre-set to 'X'). */
        {
            static const struct { const char *js; const char *name; } bad[] = {
                {"{\"s\":\"\\ud83d\"}", "t13_malformed_lone_high"},
                {"{\"s\":\"\\ude00\"}", "t13_malformed_lone_low"},
                {"{\"s\":\"\\ud83d\\u0041\"}", "t13_malformed_high_then_bmp"},
                {"{\"s\":\"\\u12\"}", "t13_malformed_short_hex"},
                {"{\"s\":\"\\u12g4\"}", "t13_malformed_non_hex"},
                {"{\"s\":\"\\u0000\"}", "t13_malformed_nul_escape"},
            };
            for (size_t bi = 0; bi < sizeof(bad) / sizeof(bad[0]); bi++) {
                const char *js = bad[bi].js;
                ntoks = hm_json_parse(js, strlen(js), g_toks, 512);
                vtok = (ntoks > 0) ? hm_json_obj_get(js, g_toks, ntoks, 0, "s") : -1;
                memset(dec, 'X', sizeof(dec));
                w = (vtok >= 0) ? hm_json_unescape(js, &g_toks[vtok], (char *)dec, sizeof(dec)) : -1;
                record_check(out, w == -1 && dec[0] == '\0', bad[bi].name);
            }
        }

        /* SSE propagation: malformed content escape fails the stream. */
        {
            static hm_sse_parser_t sp;
            const char *chunk =
                "data: {\"choices\":[{\"delta\":{\"content\":\"\\ud800\"}}]}\n\n";
            int rc;
            hm_sse_init(&sp, NULL, NULL);
            rc = hm_sse_feed(&sp, chunk, strlen(chunk));
            record_check(out, rc == -1 && sp.has_error && sp.content_len == 0,
                         "t13_sse_malformed_content_fails");
        }
    }

    /* ---- Test 14: Bounded transcript compaction ---- */
    {
        static char big_a[4201];
        static char big_b[3901];
        static char huge_user[8201];
        static char quote_user[4201];
        static char exact_buf[8192];
        static const char *sse_ok =
            "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":5,\"total_tokens\":55}}\n\n"
            "data: [DONE]\n\n";

        memset(big_a, 'a', sizeof(big_a) - 1);
        big_a[sizeof(big_a) - 1] = '\0';
        memset(big_b, 'b', sizeof(big_b) - 1);
        big_b[sizeof(big_b) - 1] = '\0';
        memset(huge_user, 'h', sizeof(huge_user) - 1);
        huge_user[sizeof(huge_user) - 1] = '\0';
        memset(quote_user, '"', sizeof(quote_user) - 1);
        quote_user[sizeof(quote_user) - 1] = '\0';

        /* 14a: Exact boundary (8191 B payload = no-op; 8192 B payload = compacted) */
        {
            mock_env_t env;
            memset(&env, 0, sizeof(env));
            env.plat_ctx = plat_ctx;
            env.now_us = now_us; env.alloc_fn = alloc_fn;
            env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;

            hm_hal_t hal;
            init_hal(&hal, &env);
            hm_runtime_t rt;
            hm_runtime_init(&rt, &hal, "c14_bnd", "openrouter/test", "SYS_BOUND");

            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER,
                                "older historical user question exceeding notice size", NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_ASSISTANT,
                                "older historical assistant answer exceeding notice size", NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, "x", NULL, NULL, NULL, 0);

            hm_request_plan_t p0;
            int rc0 = hm_runtime_plan_request(&rt, &p0);
            size_t base_len = p0.original_len;
            size_t target_len = 1u + (HM_REQUEST_MAX_BYTES - 1u - base_len);
            memset(exact_buf, 'e', target_len);
            exact_buf[target_len] = '\0';

            /* Swap last msg content to hit exact 8191 B wire size (freeing prior "x"). */
            free_fn(plat_ctx, rt.transcript.msgs[2].content);
            rt.transcript.msgs[2].content = exact_buf;
            rt.transcript.msgs[2].content_len = target_len;
            int allocs_before = env.alloc_calls;
            hm_request_plan_t p_exact;
            int rc_exact = hm_runtime_plan_request(&rt, &p_exact);
            int allocs_after = env.alloc_calls;

            record_check(out, rc0 == 0 && rc_exact == 0 &&
                              !p_exact.compacted &&
                              p_exact.final_len == HM_REQUEST_MAX_BYTES - 1u &&
                              p_exact.omitted_count == 0,
                         "t14_exact_limit_no_compaction");
            record_check(out, allocs_after == allocs_before,
                         "t14_plan_zero_allocs");

            /* +1 byte triggers compaction */
            exact_buf[target_len] = 'e';
            exact_buf[target_len + 1] = '\0';
            rt.transcript.msgs[2].content_len = target_len + 1u;
            hm_request_plan_t p_over;
            int rc_over = hm_runtime_plan_request(&rt, &p_over);
            record_check(out, rc_over == 0 && p_over.compacted &&
                              p_over.original_len == HM_REQUEST_MAX_BYTES &&
                              p_over.final_len + 1u <= HM_REQUEST_MAX_BYTES &&
                              p_over.omitted_count == 2,
                         "t14_limit_plus_one_compacts");

            /* Idempotency: re-planning identical state produces identical plan */
            hm_request_plan_t p_over2;
            int rc_over2 = hm_runtime_plan_request(&rt, &p_over2);
            record_check(out, rc_over2 == 0 &&
                              p_over2.compact_end == p_over.compact_end &&
                              p_over2.omitted_count == p_over.omitted_count &&
                              p_over2.final_len == p_over.final_len,
                         "t14_plan_idempotent");

            /* Detach stack-owned test buffer before freeing transcript */
            rt.transcript.msgs[2].content = NULL;
            rt.transcript.msgs[2].content_len = 0;
            hm_runtime_free(&rt);
        }

        /* 14b: Preserve system prompt, mid-transcript auth HM_ROLE_SYSTEM, tools,
         * and atomic tool_calls/tool unit handling */
        {
            mock_env_t env;
            memset(&env, 0, sizeof(env));
            env.plat_ctx = plat_ctx;
            env.now_us = now_us; env.alloc_fn = alloc_fn;
            env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
            env.sse_scripts[0] = sse_ok;

            hm_hal_t hal;
            init_hal(&hal, &env);
            hm_runtime_t rt;
            hm_runtime_init(&rt, &hal, "c14_sys", "openrouter/test", "PRIMARY_SYS_RULE");
            hm_tool_def_t td = { "echo", "echo tool", "{\"type\":\"object\"}", mock_echo_tool, &env, false, true };
            hm_runtime_register_tool(&rt, &td);

            hm_sse_tool_call_t tc;
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            tc.index = 0;
            snprintf(tc.id, sizeof(tc.id), "call_hist_1");
            snprintf(tc.name, sizeof(tc.name), "echo");
            snprintf(tc.arguments, sizeof(tc.arguments), "{\"v\":1}");
            tc.args_len = strlen(tc.arguments);

            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, big_a, NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_SYSTEM, "AUTH_POLICY_PINNED", NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_ASSISTANT, "", NULL, NULL, &tc, 1);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_TOOL, big_b, "call_hist_1", "echo", NULL, 0);

            /* Response without usage must leave the invalidated anchor cleared. */
            static const char *sse_no_usage =
                "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
                "data: [DONE]\n\n";
            env.sse_scripts[0] = sse_no_usage;
            /* Pretend a valid usage anchor existed before compaction */
            rt.anchor.valid = true;
            char final_buf[64];
            hm_turn_status_t st = hm_runtime_run_turn(&rt, "short current", final_buf, sizeof(final_buf));
            const char *wire = env.req_log[0];

            record_check(out, st == HM_TURN_OK && env.transport_calls == 1,
                         "t14_compact_turn_succeeds");
            record_check(out, rt.last_req_orig_bytes > HM_REQUEST_MAX_BYTES - 1u &&
                              rt.last_req_final_bytes + 1u <= HM_REQUEST_MAX_BYTES &&
                              rt.last_req_final_bytes < rt.last_req_orig_bytes,
                         "t14_request_size_reduced");
            record_check(out, strstr(wire, "PRIMARY_SYS_RULE") != NULL &&
                              strstr(wire, "AUTH_POLICY_PINNED") != NULL &&
                              strstr(wire, "\"tools\":[") != NULL &&
                              strstr(wire, "short current") != NULL,
                         "t14_preserves_system_auth_tools_current");
            record_check(out, strstr(wire, "call_hist_1") == NULL &&
                              strstr(wire, "[earlier transcript compacted: 3 msgs omitted]") != NULL,
                         "t14_drops_historical_tool_unit_atomically");
            record_check(out, !rt.anchor.valid && rt.compaction_count >= 1,
                         "t14_invalidates_anchor_and_counts");
            /* Non-destructive: all original rows + user + assistant remain in memory/store */
            record_check(out, rt.transcript.count == 6,
                         "t14_non_destructive_transcript");
            hm_runtime_free(&rt);
        }

        /* 14c: Repeated compaction across multiple turns stays bounded with no marker stacking */
        {
            mock_env_t env;
            memset(&env, 0, sizeof(env));
            env.plat_ctx = plat_ctx;
            env.now_us = now_us; env.alloc_fn = alloc_fn;
            env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
            env.sse_scripts[0] = sse_ok;
            env.sse_scripts[1] = sse_ok;

            hm_hal_t hal;
            init_hal(&hal, &env);
            hm_runtime_t rt;
            hm_runtime_init(&rt, &hal, "c14_rep", "openrouter/test", "SYS_REPEAT");
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, big_a, NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_ASSISTANT, big_b, NULL, NULL, NULL, 0);

            char final_buf[64];
            hm_turn_status_t st1 = hm_runtime_run_turn(&rt, "turn 2", final_buf, sizeof(final_buf));
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, big_b, NULL, NULL, NULL, 0);
            hm_turn_status_t st2 = hm_runtime_run_turn(&rt, "turn 3", final_buf, sizeof(final_buf));

            const char *m1 = strstr(env.req_log[1], "[earlier transcript compacted:");
            const char *m2 = m1 ? strstr(m1 + 1, "[earlier transcript compacted:") : NULL;
            record_check(out, st1 == HM_TURN_OK && st2 == HM_TURN_OK &&
                              env.req_log_len[0] + 1u <= HM_REQUEST_MAX_BYTES &&
                              env.req_log_len[1] + 1u <= HM_REQUEST_MAX_BYTES &&
                              m1 != NULL && m2 == NULL,
                         "t14_repeated_compaction_no_stacking");
            hm_runtime_free(&rt);
        }

        /* 14d: Fail-closed when safe compaction is impossible */
        {
            mock_env_t env;
            memset(&env, 0, sizeof(env));
            env.plat_ctx = plat_ctx;
            env.now_us = now_us; env.alloc_fn = alloc_fn;
            env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;

            hm_hal_t hal;
            init_hal(&hal, &env);
            hm_runtime_t rt;
            hm_runtime_init(&rt, &hal, "c14_fail", "openrouter/test", "SYS");

            /* Oversized active user message */
            rt.transcript.count = 1;
            rt.transcript.msgs[0].role = HM_ROLE_USER;
            rt.transcript.msgs[0].content = huge_user;
            rt.transcript.msgs[0].content_len = strlen(huge_user);
            hm_request_plan_t pf;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -2,
                         "t14_fail_closed_oversized_user");

            /* Escaping expansion overflow (4200 '"' -> 8400 escaped bytes) */
            rt.transcript.msgs[0].content = quote_user;
            rt.transcript.msgs[0].content_len = strlen(quote_user);
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -2,
                         "t14_fail_closed_escape_expansion");

            /* Oversized preserved system message */
            rt.transcript.msgs[0].role = HM_ROLE_SYSTEM;
            rt.transcript.msgs[0].content = huge_user;
            rt.transcript.msgs[0].content_len = strlen(huge_user);
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -2,
                         "t14_fail_closed_oversized_system");

            rt.transcript.msgs[0].content = NULL;
            rt.transcript.msgs[0].content_len = 0;
            rt.transcript.count = 0;
            hm_runtime_free(&rt);
        }

        /* 14e: Malformed transcript inputs fail closed */
        {
            hm_runtime_t rt;
            hm_request_plan_t pf;
            hm_runtime_init(&rt, NULL, "c14_bad", "openrouter/test", "");

            record_check(out, hm_runtime_plan_request(NULL, &pf) == -1 &&
                              hm_runtime_plan_request(&rt, NULL) == -1,
                         "t14_malformed_null_args");

            rt.transcript.count = HM_MAX_MESSAGES + 1u;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_count_overflow");

            rt.transcript.count = 1;
            rt.transcript.msgs[0].role = HM_ROLE_USER;
            rt.transcript.msgs[0].content = NULL;
            rt.transcript.msgs[0].content_len = 10;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_null_content");

            rt.transcript.msgs[0].content_len = 0;
            rt.transcript.msgs[0].role = (hm_role_t)99;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_bad_role");

            rt.transcript.msgs[0].role = HM_ROLE_ASSISTANT;
            rt.transcript.msgs[0].tool_call_count = 1;
            rt.transcript.msgs[0].tool_calls = NULL;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_null_tool_calls");

            rt.transcript.msgs[0].tool_call_count = HM_MAX_TOOL_CALLS + 1u;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_too_many_tool_calls");

            rt.transcript.msgs[0].tool_call_count = 0;
            rt.transcript.msgs[0].role = HM_ROLE_TOOL;
            snprintf(rt.transcript.msgs[0].tool_call_id, HM_TOOL_ID_MAX, "orphan_call");
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_orphan_tool");

            memset(rt.transcript.msgs[0].tool_call_id, 'A', HM_TOOL_ID_MAX);
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -1,
                         "t14_malformed_unterminated_call_id");

            /* Interleaved USER between ASSISTANT(tool_calls) and TOOL must not split pair */
            hm_sse_tool_call_t tc;
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            snprintf(tc.id, sizeof(tc.id), "call_split");
            snprintf(tc.name, sizeof(tc.name), "echo");
            rt.transcript.count = 3;
            memset(rt.transcript.msgs, 0, 3 * sizeof(hm_msg_t));
            rt.transcript.msgs[0].role = HM_ROLE_ASSISTANT;
            rt.transcript.msgs[0].content = big_a;
            rt.transcript.msgs[0].content_len = strlen(big_a);
            rt.transcript.msgs[0].tool_calls = &tc;
            rt.transcript.msgs[0].tool_call_count = 1;
            rt.transcript.msgs[1].role = HM_ROLE_USER;
            rt.transcript.msgs[1].content = big_b;
            rt.transcript.msgs[1].content_len = strlen(big_b);
            rt.transcript.msgs[2].role = HM_ROLE_TOOL;
            snprintf(rt.transcript.msgs[2].tool_call_id, HM_TOOL_ID_MAX, "call_split");
            rt.transcript.msgs[2].content = "res";
            rt.transcript.msgs[2].content_len = 3;
            record_check(out, hm_runtime_plan_request(&rt, &pf) == -2,
                         "t14_fail_closed_interleaved_tool_split");
        }

        /* 14f: Recovery + subsequent compacted turn preserves full store history */
        {
            mock_env_t env;
            memset(&env, 0, sizeof(env));
            env.plat_ctx = plat_ctx;
            env.now_us = now_us; env.alloc_fn = alloc_fn;
            env.free_fn = free_fn; env.mem_stats_fn = mem_stats_fn;
            env.sse_scripts[0] = sse_ok;

            hm_hal_t hal;
            init_hal(&hal, &env);
            hm_runtime_t rt1;
            hm_runtime_init(&rt1, &hal, "c14_rec", "openrouter/test", "SYS_REC");

            hm_sse_tool_call_t tc;
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            snprintf(tc.id, sizeof(tc.id), "call_rec_1");
            snprintf(tc.name, sizeof(tc.name), "echo");
            snprintf(tc.arguments, sizeof(tc.arguments), "{}");
            tc.args_len = 2;

            hm_store_append_msg(&rt1.transcript, &hal, HM_ROLE_USER, big_a, NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt1.transcript, &hal, HM_ROLE_ASSISTANT, big_b, NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt1.transcript, &hal, HM_ROLE_USER, "run tool", NULL, NULL, NULL, 0);
            hm_store_append_msg(&rt1.transcript, &hal, HM_ROLE_ASSISTANT, "", NULL, NULL, &tc, 1);
            hm_runtime_free(&rt1);

            /* Simulate reboot & recover from durable store */
            hm_runtime_t rt2;
            hm_runtime_init(&rt2, &hal, "c14_rec", "openrouter/test", "SYS_REC");
            hm_recovery_report_t rep;
            int rrc = hm_store_recover(&rt2.transcript, &hal, &rep);
            char final_buf[64];
            hm_turn_status_t st = hm_runtime_run_turn(&rt2, "continue", final_buf, sizeof(final_buf));

            record_check(out, rrc == 0 && rep.had_interrupted_turn &&
                              rep.missing_tool_results == 1 &&
                              st == HM_TURN_OK &&
                              env.req_log_len[0] + 1u <= HM_REQUEST_MAX_BYTES &&
                              strstr(env.req_log[0], "SYS_REC") != NULL &&
                              strstr(env.req_log[0], "call_rec_1") != NULL &&
                              strstr(env.req_log[0], "interrupted") != NULL &&
                              rt2.transcript.count == 7,
                         "t14_recovery_then_compact_preserves_interrupted_turn");
            hm_runtime_free(&rt2);
        }
    }

    /* ---- Test 15: Retention invariants, lifecycle system preservation, full validation ---- */
    {
        static char r_big[4200];
        memset(r_big, 'r', sizeof(r_big) - 1);
        r_big[sizeof(r_big) - 1] = '\0';

        mock_env_t base_env;
        memset(&base_env, 0, sizeof(base_env));
        base_env.plat_ctx = plat_ctx;
        base_env.now_us = now_us; base_env.alloc_fn = alloc_fn;
        base_env.free_fn = free_fn; base_env.mem_stats_fn = mem_stats_fn;

        hm_hal_t hal;
        init_hal(&hal, &base_env);

        /* 15a: Retention invariants fail closed rather than dropping required state */
        {
            hm_runtime_t rt;
            hm_request_plan_t plan;
            hm_runtime_init(&rt, &hal, "c15_ret", "openrouter/test", "SYS");
            hm_sse_tool_call_t tc;
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            snprintf(tc.id, sizeof(tc.id), "call_unres_15");
            snprintf(tc.name, sizeof(tc.name), "echo");
            snprintf(tc.arguments, sizeof(tc.arguments), "{}");
            tc.args_len = 2;

            int a1 = hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, "start", NULL, NULL, NULL, 0);
            int a2 = hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_ASSISTANT, r_big, NULL, NULL, &tc, 1);
            int a3 = hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, r_big, NULL, NULL, NULL, 0);
            record_check(out, a1 == 0 && a2 == 0 && a3 == 0 &&
                              hm_runtime_plan_request(&rt, &plan) == -2 && !plan.compacted,
                         "t15_unresolved_tool_call_not_dropped");
            hm_runtime_free(&rt);

            base_env.rec_count = 0;
            hm_runtime_init(&rt, &hal, "c15_st", "openrouter/test", "SYS");
            a1 = hm_store_append_msg_ex(&rt.transcript, &hal, HM_ROLE_USER, r_big, NULL, NULL, NULL, 0, HM_RETAIN_STATE);
            a2 = hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, r_big, NULL, NULL, NULL, 0);
            record_check(out, a1 == 0 && a2 == 0 && hm_runtime_plan_request(&rt, &plan) == -2,
                         "t15_retained_state_not_dropped");
            hm_runtime_free(&rt);

            base_env.rec_count = 0;
            hm_runtime_init(&rt, &hal, "c15_au", "openrouter/test", "SYS");
            a1 = hm_store_append_msg_ex(&rt.transcript, &hal, HM_ROLE_ASSISTANT, r_big, NULL, NULL, &tc, 1, HM_RETAIN_AUTH);
            a2 = hm_store_append_msg_ex(&rt.transcript, &hal, HM_ROLE_TOOL, "denied", "call_unres_15", "echo", NULL, 0, HM_RETAIN_AUTH);
            a3 = hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, r_big, NULL, NULL, NULL, 0);
            record_check(out, a1 == 0 && a2 == 0 && a3 == 0 &&
                              hm_runtime_plan_request(&rt, &plan) == -2,
                         "t15_retained_auth_not_dropped");
            hm_runtime_free(&rt);

            /* Real turn with requires_approval tool tags assistant+tool HM_RETAIN_AUTH */
            base_env.rec_count = 0;
            base_env.transport_calls = 0;
            base_env.sse_script_idx = 0;
            base_env.prompt_reply = HM_PROMPT_DENY;
            base_env.sse_scripts[0] =
                "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_gate\",\"function\":{\"name\":\"gated\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
                "data: [DONE]\n\n";
            base_env.sse_scripts[1] =
                "data: {\"choices\":[{\"delta\":{\"content\":\"done\"},\"finish_reason\":\"stop\"}]}\n\n"
                "data: [DONE]\n\n";
            hm_runtime_init(&rt, &hal, "c15_gate", "openrouter/test", "SYS");
            hm_tool_def_t gdef = { "gated", "gated", "{}", mock_echo_tool, &base_env, true, true };
            hm_runtime_register_tool(&rt, &gdef);
            char fb[32];
            hm_turn_status_t st = hm_runtime_run_turn(&rt, "try", fb, sizeof(fb));
            record_check(out, st == HM_TURN_OK && rt.transcript.count == 4 &&
                              (rt.transcript.msgs[1].retain_flags & HM_RETAIN_AUTH) != 0 &&
                              (rt.transcript.msgs[2].retain_flags & HM_RETAIN_AUTH) != 0,
                         "t15_approval_decision_tagged_auth");
            hm_runtime_free(&rt);
        }

        /* 15b: Lifecycle system-message preservation across eviction & all-pinned fail-closed */
        {
            mock_env_t e2;
            memset(&e2, 0, sizeof(e2));
            e2.plat_ctx = plat_ctx;
            e2.now_us = now_us; e2.alloc_fn = alloc_fn;
            e2.free_fn = free_fn; e2.mem_stats_fn = mem_stats_fn;
            hm_hal_t hs;
            init_hal(&hs, &e2);
            hs.store_append = m_sink_append;

            /* Non-first HM_ROLE_SYSTEM survives eviction past HM_MAX_MESSAGES */
            hm_transcript_t t;
            hm_transcript_init(&t, "c15_ev");
            hm_store_append_msg(&t, &hs, HM_ROLE_SYSTEM, "SYS_0", NULL, NULL, NULL, 0);
            hm_store_append_msg(&t, &hs, HM_ROLE_SYSTEM, "SYS_1", NULL, NULL, NULL, 0);
            for (int i = 2; i < HM_MAX_MESSAGES; i++) {
                hm_store_append_msg(&t, &hs, HM_ROLE_USER, "u", NULL, NULL, NULL, 0);
            }
            int rc_ev = hm_store_append_msg(&t, &hs, HM_ROLE_USER, "last", NULL, NULL, NULL, 0);
            bool has_s0 = false, has_s1 = false;
            for (size_t i = 0; i < t.count; i++) {
                if (t.msgs[i].role == HM_ROLE_SYSTEM && t.msgs[i].content) {
                    if (strcmp(t.msgs[i].content, "SYS_0") == 0) has_s0 = true;
                    if (strcmp(t.msgs[i].content, "SYS_1") == 0) has_s1 = true;
                }
            }
            record_check(out, rc_ev == 0 && t.count == HM_MAX_MESSAGES && has_s0 && has_s1,
                         "t15_non_first_system_survives_eviction");
            hm_transcript_free(&t, &hs);

            /* Full transcript of HM_ROLE_SYSTEM fails closed BEFORE store_append */
            hm_transcript_init(&t, "c15_fullsys");
            e2.append_calls = 0;
            for (int i = 0; i < HM_MAX_MESSAGES; i++) {
                hm_store_append_msg(&t, &hs, HM_ROLE_SYSTEM, "sys", NULL, NULL, NULL, 0);
            }
            int appends_before = e2.append_calls;
            int rc_full = hm_store_append_msg(&t, &hs, HM_ROLE_USER, "blocked", NULL, NULL, NULL, 0);
            record_check(out, rc_full != 0 && t.count == HM_MAX_MESSAGES &&
                              e2.append_calls == appends_before,
                         "t15_all_system_full_fails_closed_no_persist");
            hm_transcript_free(&t, &hs);

            /* Resolved assistant(tool_calls)+tool pair evicts atomically without orphan */
            hm_transcript_init(&t, "c15_pair");
            hm_sse_tool_call_t tc;
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            snprintf(tc.id, sizeof(tc.id), "call_ev_1");
            snprintf(tc.name, sizeof(tc.name), "echo");
            snprintf(tc.arguments, sizeof(tc.arguments), "{}");
            tc.args_len = 2;
            hm_store_append_msg(&t, &hs, HM_ROLE_SYSTEM, "SYS_P", NULL, NULL, NULL, 0);
            hm_store_append_msg(&t, &hs, HM_ROLE_ASSISTANT, "", NULL, NULL, &tc, 1);
            hm_store_append_msg(&t, &hs, HM_ROLE_TOOL, "ok", "call_ev_1", "echo", NULL, 0);
            for (int i = 3; i < HM_MAX_MESSAGES; i++) {
                hm_store_append_msg(&t, &hs, HM_ROLE_USER, "u", NULL, NULL, NULL, 0);
            }
            int rc_p = hm_store_append_msg(&t, &hs, HM_ROLE_USER, "new", NULL, NULL, NULL, 0);
            bool any_orphan = false;
            for (size_t i = 0; i < t.count; i++) {
                if (t.msgs[i].role == HM_ROLE_TOOL) any_orphan = true;
            }
            record_check(out, rc_p == 0 && !any_orphan && t.msgs[0].role == HM_ROLE_SYSTEM &&
                              t.count == HM_MAX_MESSAGES - 1u,
                         "t15_evicts_resolved_tool_pair_atomically");
            hm_transcript_free(&t, &hs);
        }

        /* 15c: Full validation of consumed fields before hashing/serialization + boundaries */
        {
            hm_runtime_t rt;
            hm_request_plan_t plan;
            hm_sse_tool_call_t tc;
            char fb[32];

            /* Unterminated rt->model */
            hm_runtime_init(&rt, &hal, "c15_v1", "m", "");
            memset(rt.model, 'M', sizeof(rt.model));
            record_check(out, !hm_runtime_validate_transcript(&rt) &&
                              hm_runtime_plan_request(&rt, &plan) == -1,
                         "t15_reject_unterminated_model");

            /* Unterminated rt->system_prompt */
            hm_runtime_init(&rt, &hal, "c15_v2", "m", "");
            memset(rt.system_prompt, 'S', sizeof(rt.system_prompt));
            record_check(out, !hm_runtime_validate_transcript(&rt),
                         "t15_reject_unterminated_system_prompt");

            /* Unterminated m->uid and m->tool_name */
            hm_runtime_init(&rt, &hal, "c15_v3", "m", "");
            rt.transcript.count = 1;
            memset(&rt.transcript.msgs[0], 0, sizeof(hm_msg_t));
            rt.transcript.msgs[0].role = HM_ROLE_USER;
            memset(rt.transcript.msgs[0].uid, 'U', sizeof(rt.transcript.msgs[0].uid));
            record_check(out, !hm_runtime_validate_transcript(&rt),
                         "t15_reject_unterminated_uid");

            memset(rt.transcript.msgs[0].uid, 0, sizeof(rt.transcript.msgs[0].uid));
            memset(rt.transcript.msgs[0].tool_name, 'T', HM_TOOL_NAME_MAX);
            record_check(out, !hm_runtime_validate_transcript(&rt),
                         "t15_reject_unterminated_msg_tool_name");

            /* Active tool call: unterminated name, args_len == MAX, args_len == MAX - 1 */
            memset(&rt.transcript.msgs[0], 0, sizeof(hm_msg_t));
            rt.transcript.msgs[0].role = HM_ROLE_ASSISTANT;
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            snprintf(tc.id, sizeof(tc.id), "call_v");
            memset(tc.name, 'N', HM_TOOL_NAME_MAX);
            rt.transcript.msgs[0].tool_calls = &tc;
            rt.transcript.msgs[0].tool_call_count = 1;
            record_check(out, hm_runtime_plan_request(&rt, &plan) == -1,
                         "t15_reject_unterminated_tc_name");

            snprintf(tc.name, sizeof(tc.name), "echo");
            tc.args_len = HM_TOOL_ARGS_MAX;
            record_check(out, hm_runtime_plan_request(&rt, &plan) == -1,
                         "t15_reject_tc_args_len_eq_max");

            tc.args_len = HM_TOOL_ARGS_MAX - 1u;
            record_check(out, hm_runtime_validate_transcript(&rt),
                         "t15_accept_tc_args_len_max_minus_1");

            /* Pre-existing malformed transcript rejected by run_turn BEFORE append */
            base_env.append_calls = 0;
            base_env.transport_calls = 0;
            rt.transcript.msgs[0].role = (hm_role_t)77;
            hm_turn_status_t st = hm_runtime_run_turn(&rt, "hi", fb, sizeof(fb));
            record_check(out, st == HM_TURN_TRANSPORT_ERR &&
                              base_env.append_calls == 0 &&
                              base_env.transport_calls == 0,
                         "t15_run_turn_validates_before_append_and_hash");

            /* Store append rejects invalid role and unterminated tool_call_id */
            hm_transcript_t t;
            hm_transcript_init(&t, "c15_bad_app");
            char bad_id[HM_TOOL_ID_MAX];
            memset(bad_id, 'I', sizeof(bad_id));
            record_check(out, hm_store_append_msg(&t, &hal, (hm_role_t)99, "x", NULL, NULL, NULL, 0) != 0 &&
                              hm_store_append_msg(&t, &hal, HM_ROLE_TOOL, "x", bad_id, NULL, NULL, 0) != 0,
                         "t15_store_append_rejects_malformed");

            /* Retain flags round-trip through store persistence & recovery */
            base_env.rec_count = 0;
            hm_store_append_msg_ex(&t, &hal, HM_ROLE_USER, "key fact", NULL, NULL, NULL, 0, HM_RETAIN_STATE);
            hm_store_append_msg(&t, &hal, HM_ROLE_SYSTEM, "second sys", NULL, NULL, NULL, 0);
            hm_transcript_free(&t, &hal);

            hm_transcript_t tr;
            hm_transcript_init(&tr, "c15_bad_app");
            hm_recovery_report_t rr;
            int rrc = hm_store_recover(&tr, &hal, &rr);
            record_check(out, rrc == 0 && tr.count == 2 &&
                              (tr.msgs[0].retain_flags & HM_RETAIN_STATE) != 0 &&
                              (tr.msgs[1].retain_flags & HM_RETAIN_SYSTEM) != 0,
                         "t15_retain_flags_persist_and_recover");
            hm_transcript_free(&tr, &hal);

            /* Unknown role in replay payload fails closed */
            base_env.rec_count = 1;
            snprintf(g_recs[0].session_id, sizeof(g_recs[0].session_id), "c15_bad_rep");
            snprintf(g_recs[0].uid, sizeof(g_recs[0].uid), "u-1");
            g_recs[0].kind = HM_REC_MESSAGE;
            const char *bad_json = "{\"role\":\"bogus\",\"content\":\"x\"}";
            snprintf(g_recs[0].payload, sizeof(g_recs[0].payload), "%s", bad_json);
            g_recs[0].payload_len = strlen(bad_json);
            hm_transcript_init(&tr, "c15_bad_rep");
            record_check(out, hm_store_recover(&tr, &hal, &rr) != 0 && tr.count == 0,
                         "t15_replay_rejects_unknown_role");

            /* Legacy replay payload without "retain" stays backwards-compatible */
            const char *leg_json = "{\"role\":\"system\",\"content\":\"legacy sys\"}";
            snprintf(g_recs[0].payload, sizeof(g_recs[0].payload), "%s", leg_json);
            g_recs[0].payload_len = strlen(leg_json);
            record_check(out, hm_store_recover(&tr, &hal, &rr) == 0 && tr.count == 1 &&
                              (tr.msgs[0].retain_flags & HM_RETAIN_SYSTEM) != 0,
                         "t15_replay_legacy_system_sets_retain");
            hm_transcript_free(&tr, &hal);

            /* hm_transcript_hashes safely handles unterminated tool_call_id */
            hm_transcript_t th;
            hm_transcript_init(&th, "c15_hash");
            th.count = 1;
            th.msgs[0].role = HM_ROLE_TOOL;
            memset(th.msgs[0].tool_call_id, 'Z', HM_TOOL_ID_MAX);
            uint64_t ph = 0, lh = 0;
            size_t tc_chars = 0;
            hm_transcript_hashes(&th, &ph, &lh, &tc_chars);
            record_check(out, ph != 0 && lh != 0 && tc_chars == 0,
                         "t15_hashes_bounded_unterminated_id");

            /* Producer marks recovered interrupted turn with HM_RETAIN_STATE, pinning pair */
            base_env.rec_count = 0;
            base_env.fail_append_on_call = 0;
            base_env.append_calls = 0;
            hm_transcript_t ti;
            hm_transcript_init(&ti, "c15_int");
            memset(&tc, 0, sizeof(tc));
            tc.active = true;
            snprintf(tc.id, sizeof(tc.id), "call_int_state");
            snprintf(tc.name, sizeof(tc.name), "echo");
            snprintf(tc.arguments, sizeof(tc.arguments), "{}");
            tc.args_len = 2;
            hm_store_append_msg(&ti, &hal, HM_ROLE_USER, "go", NULL, NULL, NULL, 0);
            hm_store_append_msg(&ti, &hal, HM_ROLE_ASSISTANT, r_big, NULL, NULL, &tc, 1);
            hm_transcript_free(&ti, &hal);

            hm_runtime_init(&rt, &hal, "c15_int", "openrouter/test", "SYS");
            int rrc_int = hm_store_recover(&rt.transcript, &hal, &rr);
            hm_store_append_msg(&rt.transcript, &hal, HM_ROLE_USER, r_big, NULL, NULL, NULL, 0);
            record_check(out, rrc_int == 0 && rt.transcript.count == 4 &&
                              (rt.transcript.msgs[2].retain_flags & HM_RETAIN_STATE) != 0 &&
                              hm_msg_is_retained(&rt.transcript, 1) &&
                              hm_runtime_plan_request(&rt, &plan) == -2,
                         "t15_recovery_marks_interrupted_state");
            hm_runtime_free(&rt);

            /* Mid-stream replay failure rolls back earlier valid record atomically */
            base_env.rec_count = 2;
            snprintf(g_recs[0].session_id, sizeof(g_recs[0].session_id), "c15_mid");
            snprintf(g_recs[0].uid, sizeof(g_recs[0].uid), "u-1");
            g_recs[0].kind = HM_REC_MESSAGE;
            const char *ok_json = "{\"role\":\"user\",\"content\":\"valid first\"}";
            snprintf(g_recs[0].payload, sizeof(g_recs[0].payload), "%s", ok_json);
            g_recs[0].payload_len = strlen(ok_json);

            snprintf(g_recs[1].session_id, sizeof(g_recs[1].session_id), "c15_mid");
            snprintf(g_recs[1].uid, sizeof(g_recs[1].uid), "u-2");
            g_recs[1].kind = HM_REC_MESSAGE;
            snprintf(g_recs[1].payload, sizeof(g_recs[1].payload), "%s", bad_json);
            g_recs[1].payload_len = strlen(bad_json);

            hm_transcript_init(&tr, "c15_mid");
            record_check(out, hm_store_recover(&tr, &hal, &rr) != 0 &&
                              tr.count == 0 && tr.next_seq == 1 &&
                              rr.replayed_records == 0,
                         "t15_recovery_midstream_failure_atomic");

            /* Synthetic-append failure during recovery rolls back replayed rows atomically */
            base_env.rec_count = 0;
            base_env.fail_append_on_call = 0;
            base_env.append_calls = 0;
            hm_transcript_init(&ti, "c15_appfail");
            hm_store_append_msg(&ti, &hal, HM_ROLE_USER, "go", NULL, NULL, NULL, 0);
            hm_store_append_msg(&ti, &hal, HM_ROLE_ASSISTANT, "", NULL, NULL, &tc, 1);
            hm_transcript_free(&ti, &hal);

            base_env.append_calls = 0;
            base_env.fail_append_on_call = 1;
            hm_transcript_init(&tr, "c15_appfail");
            record_check(out, hm_store_recover(&tr, &hal, &rr) != 0 &&
                              tr.count == 0 && tr.next_seq == 1 &&
                              !rr.had_interrupted_turn,
                         "t15_recovery_append_failure_atomic");
            base_env.fail_append_on_call = 0;
        }
    }

    out->elapsed_us = now_us(plat_ctx) - t0;
    hm_mem_stats_t ms;
    mem_stats_fn(plat_ctx, &ms);
    out->peak_bytes = ms.peak_bytes;
    out->current_bytes = ms.current_bytes;
}