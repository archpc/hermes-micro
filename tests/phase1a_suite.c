#include "phase1a_suite.h"
#include "hm_acct.h"
#include "hm_runtime.h"
#include "hm_store_file.h"
#include <stdio.h>
#include <string.h>

typedef struct p1a_ctx {
    void *plat_ctx;
    uint64_t (*now_us)(void *);
    void *(*alloc_fn)(void *, size_t);
    void  (*free_fn)(void *, void *);
    void  (*mem_stats_fn)(void *, hm_mem_stats_t *);

    hm_file_store_t   fstore;
    hm_http_tls_cfg_t tls_cfg;
    int               tool_calls_ran;
} p1a_ctx_t;

static uint64_t p_now_us(void *ctx) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    return p->now_us(p->plat_ctx);
}
static void *p_alloc(void *ctx, size_t sz) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    return p->alloc_fn(p->plat_ctx, sz);
}
static void p_free(void *ctx, void *ptr) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    p->free_fn(p->plat_ctx, ptr);
}
static void p_mem_stats(void *ctx, hm_mem_stats_t *out) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    p->mem_stats_fn(p->plat_ctx, out);
}
static int p_store_append(void *ctx, const char *sid, const char *uid,
                          hm_record_kind_t kind, const char *payload, size_t len) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    return hm_file_store_append(&p->fstore, sid, uid, kind, payload, len);
}
static int p_store_replay(void *ctx, const char *sid,
                          int (*cb)(void *, const char *, hm_record_kind_t, const char *, size_t),
                          void *cb_ctx) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    return hm_file_store_replay(&p->fstore, sid, cb, cb_ctx);
}
static int p_transport(void *ctx, const char *req, size_t len,
                       hm_sse_feed_fn feed, void *feed_ctx) {
    p1a_ctx_t *p = (p1a_ctx_t *)ctx;
    return hm_http_tls_post_sse(&p->tls_cfg, req, len, feed, feed_ctx);
}
static int p_echo_tool(void *tctx, const char *args_json, char *out, size_t cap) {
    p1a_ctx_t *p = (p1a_ctx_t *)tctx;
    p->tool_calls_ran++;
    snprintf(out, cap, "{\"echo\":%s}", args_json ? args_json : "\"\"");
    return 0;
}

static void check(hm_p1a_report_t *rep, bool cond, const char *name) {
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

void hm_run_phase1a_suite(int mode,
                          const hm_sock_ops_t *sock,
                          const char *store_dir,
                          const unsigned char *ca_pem,
                          size_t ca_pem_len,
                          uint64_t (*now_us)(void *ctx),
                          void *(*alloc_fn)(void *ctx, size_t size),
                          void  (*free_fn)(void *ctx, void *ptr),
                          void  (*mem_stats_fn)(void *ctx, hm_mem_stats_t *out),
                          void *plat_ctx,
                          hm_p1a_report_t *out) {
    memset(out, 0, sizeof(*out));
    out->parity_hash = hm_fnv1a64_init();
    uint64_t t0 = now_us(plat_ctx);

    p1a_ctx_t *p = (p1a_ctx_t *)alloc_fn(plat_ctx, sizeof(p1a_ctx_t));
    if (!p) {
        check(out, false, "alloc_p1a_ctx");
        return;
    }
    memset(p, 0, sizeof(*p));
    p->plat_ctx = plat_ctx;
    p->now_us = now_us;
    p->alloc_fn = alloc_fn;
    p->free_fn = free_fn;
    p->mem_stats_fn = mem_stats_fn;
    hm_file_store_init(&p->fstore, store_dir);

    hm_hal_t hal;
    memset(&hal, 0, sizeof(hal));
    hal.ctx = p;
    hal.now_us = p_now_us;
    hal.alloc = p_alloc;
    hal.free = p_free;
    hal.mem_stats = p_mem_stats;
    hal.store_append = p_store_append;
    hal.store_replay = p_store_replay;
    hal.transport_stream = p_transport;

    if (mode == 1) {
        /* 1. Valid TLS 1.2 + SNI + chunked SSE + tool-call loop + persistent file store */
        p->tls_cfg.sock = sock;
        p->tls_cfg.now_us = now_us;
        p->tls_cfg.clock_ctx = plat_ctx;
        p->tls_cfg.host = "127.0.0.1";
        p->tls_cfg.port = 18443;
        p->tls_cfg.sni_host = "localhost";
        p->tls_cfg.path = "/v1/chat/completions";
        p->tls_cfg.ca_pem = ca_pem;
        p->tls_cfg.ca_pem_len = ca_pem_len;

        hm_runtime_t *rt = (hm_runtime_t *)alloc_fn(plat_ctx, sizeof(hm_runtime_t));
        hm_runtime_init(rt, &hal, "p1a_live", "openrouter/local-test", "You are Hermes/u.");
        hm_tool_def_t td = { "echo", "echo", "{}", p_echo_tool, p, false, false };
        hm_runtime_register_tool(rt, &td);

        char final_buf[256];
        hm_turn_status_t st = hm_runtime_run_turn(rt, "hello over tls", final_buf, sizeof(final_buf));
        out->handshake_us = p->tls_cfg.last_handshake_us;
        if (st != HM_TURN_OK) {
            fprintf(stderr, "DEBUG p1a_tls: st=%d tls_err=-0x%04x verify=0x%x\n",
                    (int)st, (unsigned)(-p->tls_cfg.last_tls_err),
                    (unsigned)p->tls_cfg.last_verify_flags);
        }

        check(out, st == HM_TURN_OK, "p1a_tls_turn_ok");
        check(out, strcmp(final_buf, "Phase1A OK") == 0, "p1a_tls_final_text");
        check(out, p->tool_calls_ran == 1, "p1a_tls_tool_ran");
        check(out, rt->usage.input_total == 190 && rt->usage.cache_read == 20 &&
                   rt->usage.output_total == 23 && rt->usage.reasoning_subset == 4 &&
                   rt->usage.grand_total == 213,
              "p1a_tls_usage_accounting");
        hm_runtime_free(rt);
        free_fn(plat_ctx, rt);

        /* 2. Fail-closed hostname mismatch (port 18444 serves wrong.example.test) */
        hm_http_tls_cfg_t bad_host = p->tls_cfg;
        bad_host.port = 18444;
        bad_host.sni_host = "localhost";
        int rc_bad_host = hm_http_tls_post_sse(&bad_host, "{}", 2, NULL, NULL);
        check(out, rc_bad_host < 0 && bad_host.last_verify_flags != 0, "p1a_fail_closed_bad_hostname");

        /* 3. Fail-closed untrusted CA */
        static const unsigned char BOGUS_CA[] = "not-a-valid-ca";
        hm_http_tls_cfg_t bad_ca = p->tls_cfg;
        bad_ca.ca_pem = BOGUS_CA;
        bad_ca.ca_pem_len = sizeof(BOGUS_CA);
        int rc_bad_ca = hm_http_tls_post_sse(&bad_ca, "{}", 2, NULL, NULL);
        check(out, rc_bad_ca < 0, "p1a_fail_closed_bad_ca");

        /* 4. Write interrupted turn + truncated partial line for Run 2 cross-boot recovery */
        hm_transcript_t *tr = (hm_transcript_t *)alloc_fn(plat_ctx, sizeof(hm_transcript_t));
        hm_transcript_init(tr, "p1a_crash");
        int w1 = hm_store_append_msg(tr, &hal, HM_ROLE_USER, "before power loss", NULL, NULL, NULL, 0);
        hm_sse_tool_call_t tc;
        memset(&tc, 0, sizeof(tc));
        tc.active = true; tc.index = 0;
        snprintf(tc.id, sizeof(tc.id), "call_powerloss");
        snprintf(tc.name, sizeof(tc.name), "echo");
        snprintf(tc.arguments, sizeof(tc.arguments), "{}");
        tc.args_len = 2;
        int w2 = hm_store_append_msg(tr, &hal, HM_ROLE_ASSISTANT, "", NULL, NULL, &tc, 1);
        int w3 = hm_file_store_inject_partial_write(&p->fstore, "p1a_crash",
                                                    "p1a_crash-3\t1\t99\tdeadbeef00000000\t{\"partial");
        check(out, w1 == 0 && w2 == 0 && w3 == 0, "p1a_run1_write_crash_fixture");
        hm_transcript_free(tr, &hal);
        free_fn(plat_ctx, tr);

        /* 5. Torn-tail repair: appending after a partial frame keeps later records */
        hm_transcript_t *tr2 = (hm_transcript_t *)alloc_fn(plat_ctx, sizeof(hm_transcript_t));
        hm_transcript_init(tr2, "p1a_repair");
        int a1 = hm_store_append_msg(tr2, &hal, HM_ROLE_USER, "before tear", NULL, NULL, NULL, 0);
        int inj = hm_file_store_inject_partial_write(&p->fstore, "p1a_repair",
                      "p1a_repair-2\t1\t40\tdeadbeefdeadbeef\t{\"role\":");
        int a2 = hm_store_append_msg(tr2, &hal, HM_ROLE_ASSISTANT, "after tear", NULL, NULL, NULL, 0);
        hm_transcript_free(tr2, &hal);
        free_fn(plat_ctx, tr2);

        hm_transcript_t *tr3 = (hm_transcript_t *)alloc_fn(plat_ctx, sizeof(hm_transcript_t));
        hm_transcript_init(tr3, "p1a_repair");
        hm_recovery_report_t rep2;
        int rrc = hm_store_recover(tr3, &hal, &rep2);
        check(out, a1 == 0 && inj == 0 && a2 == 0, "p1a_run1_torn_tail_appends_ok");
        check(out, p->fstore.torn_tail_repairs == 1, "p1a_run1_torn_tail_repaired");
        check(out, rrc == 0 && rep2.replayed_records == 2 && tr3->count == 2 &&
                   strcmp(tr3->msgs[1].content, "after tear") == 0,
              "p1a_run1_torn_tail_preserves_later_record");
        hm_transcript_free(tr3, &hal);
        free_fn(plat_ctx, tr3);
    } else if (mode == 3 || mode == 4) {
        /*
         * Entropy gate. Mode 3: the operator has provisioned a seed file, so
         * TLS must complete using the seeded DRBG and consume the file.
         * Mode 4: no seed file, so the runtime must fail closed before any
         * ClientHello.
         */
        char seed_path[160];
        snprintf(seed_path, sizeof(seed_path), "%s/hm_seed%s.bin", store_dir,
                 (mode == 3) ? "" : "_absent");
        p->tls_cfg.sock = sock;
        p->tls_cfg.now_us = now_us;
        p->tls_cfg.clock_ctx = plat_ctx;
        p->tls_cfg.host = "127.0.0.1";
        p->tls_cfg.port = 18443;
        p->tls_cfg.sni_host = "localhost";
        p->tls_cfg.path = "/v1/chat/completions";
        p->tls_cfg.ca_pem = ca_pem;
        p->tls_cfg.ca_pem_len = ca_pem_len;
        p->tls_cfg.seed_path = seed_path;
        p->tls_cfg.io_timeout_ms = 5000;

        int rc = hm_http_tls_post_sse(&p->tls_cfg, "{}", 2, NULL, NULL);
        out->handshake_us = p->tls_cfg.last_handshake_us;
        if (mode == 3) {
            check(out, rc == 200, "p1a_entropy_seeded_tls_ok");
            check(out, p->tls_cfg.last_tls_err == 0 && p->tls_cfg.last_verify_flags == 0,
                  "p1a_entropy_seeded_chain_verified");
            FILE *sf = fopen(seed_path, "rb");
            bool still_there = (sf != NULL);
            if (sf) fclose(sf);
            check(out, !still_there, "p1a_entropy_seed_consumed");
            check(out, p->tls_cfg.last_handshake_us > 0, "p1a_entropy_seeded_handshake_timed");
        } else {
            check(out, rc == HM_TLS_ERR_NO_ENTROPY, "p1a_entropy_missing_fail_closed");
            check(out, p->tls_cfg.last_tls_err == HM_TLS_ERR_NO_ENTROPY,
                  "p1a_entropy_missing_error_code");
            check(out, p->tls_cfg.last_handshake_us == 0 &&
                       p->tls_cfg.last_verify_flags == 0,
                  "p1a_entropy_missing_no_handshake");
        }
    } else {
        /* Run 2: Independent process / emulator boot recovery verification */
        hm_transcript_t *tr = (hm_transcript_t *)alloc_fn(plat_ctx, sizeof(hm_transcript_t));
        hm_transcript_init(tr, "p1a_crash");
        hm_recovery_report_t rep;
        int rc = hm_store_recover(tr, &hal, &rep);

        check(out, rc == 0, "p1a_run2_recover_ok");
        check(out, p->fstore.corrupted_lines_skipped == 1, "p1a_run2_skipped_partial_write");
        check(out, rep.had_interrupted_turn && rep.missing_tool_results == 1,
              "p1a_run2_detected_interrupted_turn");
        check(out, strcmp(rep.interrupted_call_ids[0], "call_powerloss") == 0,
              "p1a_run2_call_id_match");
        check(out, tr->count == 3 && tr->msgs[2].role == HM_ROLE_TOOL,
              "p1a_run2_preserved_aborted_run");
        hm_transcript_free(tr, &hal);
        free_fn(plat_ctx, tr);
    }

    free_fn(plat_ctx, p);
    out->elapsed_us = now_us(plat_ctx) - t0;
    hm_mem_stats_t ms;
    mem_stats_fn(plat_ctx, &ms);
    out->peak_bytes = ms.peak_bytes;
    out->current_bytes = ms.current_bytes;
}
