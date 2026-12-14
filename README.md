# Hermes/µ (`hermes-micro`)

A minimal, portable C11 agent runtime with narrow platform boundaries, using the **Nintendo Wii (Broadway, 32-bit big-endian PowerPC 750CL at 729 MHz under stock IOS58)** as a constrained reference platform.

The core runtime assumes no POSIX processes, no virtual memory, no conventional filesystem, no Python/Node/Linux runtime, and no container runtime on the target device.

## Architecture & Constraints

- **Target reference platform:** Nintendo Wii Broadway (729 MHz PowerPC 750CL, 32-bit big-endian, 24 MiB MEM1 + 64 MiB MEM2 with ~76-80 MiB usable under stock IOS58).
- **Provisional working-memory target:** 8 MiB for the agent core (subject to measurement and revision).
- **Build environment vs target execution:** Apple `container` (`1.7.1`) with the pinned ARM64 `devkitpro/devkitppc` OCI image is strictly the **cross-compilation build environment**. Target execution is native Wii `.dol` binaries running under stock IOS58 (tested in native macOS `Dolphin 2609b` and portable to physical Wii hardware).
- **Narrow HAL (`include/hm_hal.h`):** Core logic calls only explicit platform callbacks (`now_us`, `alloc`/`free`/`mem_stats`, `store_append`/`store_replay`, `transport_stream`, `approval_prompt`, `emit_event`).

## Status: Implemented & Verified vs Planned

### Implemented & Verified
- **Phase 0 (Portable C11 Core):** Synchronous turn loop, zero-malloc streaming JSON tokenizer (`hm_json.c`), incremental chunked SSE + per-index `tool_calls` fragment assembler (`hm_sse.c`), persist-before-execute durability and interrupted-turn recovery (`hm_store.c`), 5-stage fail-closed authorization pipeline (`hm_approval.c`), independent delegation with completion-group bucketing and provenance notices (`hm_delegate.c`), and token bucket accounting + endian-independent FNV-1a usage anchor + preflight compaction threshold math (`hm_acct.c`).
- **Phase 1A (HTTPS/TLS 1.2 + Chunked SSE + Persistent SD Storage):** Minimal HTTP/1.1 + chunked SSE client over trimmed `Mbed TLS 3.6.8` (`hm_http_tls.c`) enforcing TLS 1.2+, SNI, hostname verification, certificate chain verification, and `notBefore`/`notAfter` validity periods (`MBEDTLS_HAVE_TIME_DATE`). Checksummed, newline-framed append-only JSONL file store (`hm_store_file.c`) verified across two independent processes / Dolphin boots using a pure-Python FAT32 extractor (`tests/read_fat32_file.py`).

### Planned (Not Yet Implemented)
- **Phase 1B (Live OpenRouter Inference):** Maintained trust anchors (`GTS Root R4`, `ISRG Root X1`) are prepared in `include/hm_openrouter_roots.h`, but live API inference has not been run yet.
- **Interactive UI / Input & Remote Tool Transport:** Deferred; Wii runner currently outputs to the `libogc` console and SD card.
- **Starlet / MINI Research Track:** Deferred; current runtime targets Broadway under stock IOS58.

## Security Invariants

1. **Fail-closed authorization (`hm_approval.c`):** Fixed 5-stage order: `unconditional floors -> frozen startup YOLO/off -> exact simple-command allowlist -> unattended (default deny) -> interactive prompt (silence/timeout/error -> deny)`. Unconditional floors block privilege elevation (`sudo`, `doas`, `pkexec`, `sudoedit` across wrappers/env/nested shells), hardline destructive commands, and user-deny patterns even under `mode:off` or `yolo`.
2. **Persist-before-execute durability (`hm_store.c`):** Assistant `tool_calls` are committed to the HAL store **before** any tool executes; a failed append aborts the turn rather than executing from process-only state. Interrupted turns are detected on replay and preserved with synthetic aborted tool-result rows.
3. **Independent delegation (`hm_delegate.c`):** Flat depth 1, per-task `auto|read_only|write` modes, blocked child tools, non-regressing terminal statuses, group completion buckets, and explicit child-authored self-report provenance notices.
4. **Usage accounting (`hm_acct.c`):** `input = uncached + cache_read + cache_write`, `total = input + output`, reasoning tokens tracked as a subset of output and never double-counted, unavailable fields represented as `-1` (`N/A`), never `0`.

## Known Limitations & Broadway Entropy Blocker

- **Broadway CSPRNG Blocker (Fail-Closed by Default):** Stock IOS58 does **not** expose Starlet's `IOSC_GenerateRand` syscall to Broadway PPC userland, `libogc 3.2.1` exports no `getentropy` symbol, and Broadway (PowerPC 750CL) has no hardware TRNG instruction. Timer jitter alone is cryptographically insufficient for TLS ephemeral keys. Accordingly, `src/hm_http_tls.c` **fails closed** (`MBEDTLS_ERR_ENTROPY_SOURCE_FAILED`) on Broadway by default. macOS host builds use the verified kernel CSPRNG (`arc4random_buf()`). Local-loopback Phase 1A regression builds on Broadway require an explicit `-DHM_ALLOW_UNSAFE_TEST_ENTROPY` opt-in. Live Broadway TLS requires a verified entropy source (such as a per-boot host-provisioned seed or a custom Starlet IPC service).
- **Dolphin vs Physical Wii Hardware:** Dolphin HLEs `/dev/net/ip/top` over host loopback sockets (sub-ms RTT) and approximates 750CL timing via JIT. Physical Wii hardware over BCM4318 802.11g Wi-Fi will add real network RTT (~40-150 ms per round trip) and physical bus/cache latency.
- **File Store Atomicity:** `hm_store_file.c` uses `fopen("ab")` + `fflush` + `fclose` with per-line length and 64-bit FNV-1a integrity framing so truncated trailing writes are detected and skipped on replay; it does not assume POSIX `fsync`/atomic directory rename on FAT32 SD.

## Cross-Platform Assertion Repetition & Measured Resource Consumption

### Phase 0 (46 Deterministic Offline Checks)

| Platform | Result | Assertion Repetition Digest (FNV-1a 64) | Time | Peak Heap | Leaked | Binary Footprint |
|---|---|---|---|---:|---:|---|
| Host (macOS arm64) | `46 / 46` | `0xdb830c01256b0777` | `58 µs` | `48,573 B` | `0 B` | `__TEXT 49,152 B` |
| Wii Broadway (IOS58, Dolphin) | `46 / 46` | `0xdb830c01256b0777` | `814 µs` | `48,513 B` | `0 B` | `.dol 364,704 B` (ELF section sum `.text 285,754 + .data 78,650 + .bss 179,936 = 544,340 B` incl. `libogc`/`libfat`/`newlib`) |

### Phase 1A (TLS 1.2 + SNI + Chunked SSE + Bad-Hostname/CA Rejection + Cross-Boot SD Recovery)

| Platform | Run 1 (TLS/SSE/SD) | Run 2 (Cross-Boot Recovery) | TLS Handshake | Peak Heap (incl. mbedTLS) | Static ELF Footprint |
|---|---|---|---|---:|---|
| Host (macOS arm64) | `7 / 7` (`0x2ef05dac2001b47d`) | `5 / 5` (`0x3d243249fe41cb45`) | `8.31 ms` | `102,969 B` | `__TEXT 212,992 B` |
| Wii Broadway (IOS58, Dolphin) | `7 / 7` (`0x2ef05dac2001b47d`) | `5 / 5` (`0x3d243249fe41cb45`) | `548.69 ms` | `99,541 B` | `.dol 552,032 B` (`.text 426,738 + .data 125,558 + .bss 180,032 = 732,328 B`) |

Assertion-repetition digest: FNV-1a over check names and pass/fail tags only. It does not hash outputs, prove invariant coverage, or make bundled predicates independent. Matching host/Wii values mean the same suite produced the same outcomes on both platforms. Timings are single-run samples and vary with host/JIT load.

Phase 1A host was rerun after the Phase 0 fixes and passes `7 / 7` + `5 / 5` with unchanged digests. The Wii Phase 1A row is the surviving earlier receipt; that binary was not rebuilt in this change.

Total Wii working memory (static + ~128 KiB `libogc` stack + ~97 KiB peak heap) is **~940 KiB** (~11.5% of the provisional 8 MiB target).

## Reproducible Build & Test Commands

```sh
# Phase 0 on host
make host-test

# Phase 0 on Broadway (pinned ARM64 devkitPPC container + native Dolphin)
make wii-dolphin
python3 tests/read_fat32_file.py dolphin-user/Load/WiiSD.raw hm_phase0_result.txt

# Phase 1A (fetches and SHA-256-verifies Mbed TLS 3.6.8 automatically)
make p1a-host-build
make p1a-wii-build        # fail-closed entropy (production semantics)
make p1a-wii-test-build   # loopback-only build with -DHM_ALLOW_UNSAFE_TEST_ENTROPY

# Phase 1A under Dolphin, twice (run 1 writes the crash fixture, run 2 recovers it)
make p1a-dolphin
make p1a-dolphin
```

Pinned build container (source-built, local):
`devkitppc-void@sha256:535c7a4402ac22978a136e12e6d38d751a8a6abe4dafacf73478db7a0ebcdd32`
- Void Linux glibc arm64 image built from upstream devkitPro sources: `powerpc-eabi-gcc 16.2.0`, devkitPPC r51, `libogc 3.2.1`, `libfat-ogc 2.1.0`, `elf2dol`.
- Reference/rollback target remains `docker.io/devkitpro/devkitppc@sha256:04bab308c032848c1ca5a09c02b4aaa4d505efd7996aab05b9a4eb15231b2868`.
- `WII_IMAGE=<image>` overrides the default.

Dolphin notes: `p1a-dolphin` pins the emulated RTC to UTC (`EnableCustomRTC`), because the local cert fixtures are issued in UTC and newlib reports RTC time without a timezone offset. Without it, certificate validity fails with `BADCERT_FUTURE` on a UTC-scheduled machine. `p1a-wii-test-build` exists only to make the loopback TLS fixture reachable; it must not be used for a live transport claim.

## Acknowledgments

- **Nous Research's Hermes Agent** served as the architectural and behavioral inspiration for this minimal native runtime.
- **Hermes cIOS** is recognized as a nostalgic nod to the Nintendo Wii homebrew community.

The collision of the name *Hermes* between a modern AI agent runtime and a classic piece of Wii homebrew history is an amusing historical convergence; this project is an independent effort and is not affiliated with or endorsed by either project.

## License

MIT License. See `LICENSE` and `THIRD_PARTY_NOTICES.md`.
