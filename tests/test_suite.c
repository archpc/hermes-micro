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

#define MOCK_MAX_RECS 16

typedef struct mock_rec {
    char             session_id[64];
    char             uid[48];
    hm_record_kind_t kind;
    char             payload[1024];
    size_t           payload_len;
} mock_rec_t;

typedef struct mock_env {
    void *plat_ctx;
    uint64_t (*now_us)(void *);
    void *(*alloc_fn)(void *, size_t);
    void  (*free_fn)(void *, void *);
    void  (*mem_stats_fn)(void *, hm_mem_stats_t *);

    mock_rec_t recs[MOCK_MAX_RECS];
    size_t     rec_count;
    int        fail_append_on_call; /* 1-based; 0 = never fail */
    int        append_calls;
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
    if (e->rec_count >= MOCK_MAX_RECS || len >= sizeof(e->recs[0].payload)) return -1;
    mock_rec_t *r = &e->recs[e->rec_count++];
    snprintf(r->session_id, sizeof(r->session_id), "%s", sid);
    snprintf(r->uid, sizeof(r->uid), "%s", uid);
    r->kind = kind;
    memcpy(r->payload, payload, len);
    r->payload[len] = '\0';
    r->payload_len = len;
    return 0;
}

static int m_store_replay(void *ctx, const char *sid,
                          int (*cb)(void *, const char *, hm_record_kind_t, const char *, size_t),
                          void *cb_ctx) {
    mock_env_t *e = (mock_env_t *)ctx;
    for (size_t i = 0; i < e->rec_count; i++) {
        if (strcmp(e->recs[i].session_id, sid) == 0) {
            int rc = cb(cb_ctx, e->recs[i].uid, e->recs[i].kind,
                        e->recs[i].payload, e->recs[i].payload_len);
            if (rc != 0) return rc;
        }
    }
    return 0;
}

static int m_transport_stream(void *ctx, const char *req, size_t req_len,
                              hm_sse_feed_fn feed, void *feed_ctx) {
    (void)req;
    (void)req_len;
    mock_env_t *e = (mock_env_t *)ctx;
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

    out->elapsed_us = now_us(plat_ctx) - t0;
    hm_mem_stats_t ms;
    mem_stats_fn(plat_ctx, &ms);
    out->peak_bytes = ms.peak_bytes;
    out->current_bytes = ms.current_bytes;
}
