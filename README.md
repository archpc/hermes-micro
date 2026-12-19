# Hermes/µ (`hermes-micro`)

A minimal, portable C11 agent runtime with narrow platform boundaries, using the **Nintendo Wii (Broadway, 32-bit big-endian PowerPC 750CL at 729 MHz under stock IOS58)** as a constrained reference platform.

The core runtime assumes no POSIX processes, no virtual memory, no conventional filesystem, no Python/Node/Linux runtime, and no container runtime on the target device.

## Architecture & Constraints

- **Target reference platform:** Nintendo Wii Broadway (729 MHz PowerPC 750CL, 32-bit big-endian, 24 MiB MEM1 + 64 MiB MEM2 with ~76-80 MiB usable under stock IOS58).
- **Provisional working-memory target:** 8 MiB for the agent core (subject to measurement and revision).
- **Build environment vs target execution:** Apple `container` with the pinned ARM64 `devkitppc-void:baseline` OCI image is strictly the **cross-compilation build environment**. The target is a Wii `.dol` binary for stock IOS58. Execution has been tested in native macOS Dolphin, not on a physical Wii.
- **Narrow HAL (`include/hm_hal.h`):** Core logic calls only explicit platform callbacks (`now_us`, `alloc`/`free`/`mem_stats`, `store_append`/`store_replay`, `transport_stream`, `approval_prompt`, `emit_event`).

## Status: Implemented & Verified vs Planned

### Implemented & Verified
- **Phase 0 (Portable C11 Core):** Synchronous turn loop, zero-malloc streaming JSON tokenizer (`hm_json.c`), incremental chunked SSE + per-index `tool_calls` fragment assembler (`hm_sse.c`), persist-before-execute durability and interrupted-turn recovery (`hm_store.c`), 5-stage fail-closed authorization pipeline (`hm_approval.c`), independent delegation with completion-group bucketing and provenance notices (`hm_delegate.c`), and token bucket accounting + endian-independent FNV-1a usage anchor + preflight compaction threshold math (`hm_acct.c`).
- **Phase 1A (HTTPS/TLS 1.2 + Chunked SSE + Persistent SD Storage):** Minimal HTTP/1.1 + chunked SSE client over trimmed `Mbed TLS 3.6.8` (`hm_http_tls.c`) enforcing TLS 1.2+, SNI, hostname verification, certificate chain verification, and `notBefore`/`notAfter` validity periods (`MBEDTLS_HAVE_TIME_DATE`). Checksummed, newline-framed append-only JSONL file store (`hm_store_file.c`) verified across two independent processes / Dolphin boots using a pure-Python FAT32 extractor (`tests/read_fat32_file.py`).

- **Core hardening (P0 completion):**
  - Request serialization advertises the registered tool catalogue and emits assistant `tool_calls` plus `tool_call_id` on tool rows, so a provider can reconstruct a tool exchange. Every JSON document is produced by an exact-size writer; content is never silently truncated to an escape buffer.
  - Oversized requests are rejected in preflight (`HM_TURN_REQUEST_TOO_LARGE`, 8 KiB cap) before any bytes leave the device.
  - `hm_json_unescape()` decodes `\uXXXX` to UTF-8, including surrogate pairs. Lone or mismatched surrogates, short/non-hex escapes, and `\u0000` (embedded NUL unsupported by a NUL-terminated API) are hard errors, and a malformed escape in a streamed delta fails the turn closed.
  - A turn commits only after a terminal SSE event (`[DONE]`); a truncated stream is rejected, and its tool calls are neither executed nor persisted.
  - The FAT JSONL store terminates a torn tail before appending, so a power loss cannot swallow later records.
  - Live HAL: one-shot per-boot seed provisioning (exactly 32 or 48 bytes), HMAC-DRBG-seeded TLS, an RTC sanity window, an optional socket receive timeout, credential loading with zeroization, and host-side DNS resolution.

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

- **Broadway Entropy (Manual Provisioning Milestone):** Stock IOS58 does **not** expose Starlet's `IOSC_GenerateRand` syscall to Broadway PPC userland, `libogc 3.2.1` exports no `getentropy` symbol, and Broadway (PowerPC 750CL) has no hardware TRNG instruction. Timer jitter alone is cryptographically insufficient for TLS ephemeral keys. The runtime therefore consumes a **one-shot per-boot seed file** (`hm_seed.c`): exactly 32 or 48 bytes of operator-supplied CSPRNG material, validated, copied, and removed; the TLS DRBG is an HMAC-DRBG seeded from those bytes. Missing, empty, oversized, short, or already-consumed input fails closed with `HM_TLS_ERR_NO_ENTROPY` before any ClientHello. macOS host builds without a seed use the kernel CSPRNG (`arc4random_buf()`). The loopback regression build (`-DHM_ALLOW_UNSAFE_TEST_ENTROPY`) is test-only and is not a live-transport claim. Seed reuse, restored SD images, and whole-device rollback are outside this milestone's security claim. A clock outside 2026-01-01..2099-12-31 fails closed with `HM_TLS_ERR_BAD_CLOCK`.
- **Dolphin vs Physical Wii Hardware:** Dolphin HLEs `/dev/net/ip/top` over host loopback sockets (sub-ms RTT) and approximates 750CL timing via JIT. Physical Wii hardware over BCM4318 802.11g Wi-Fi will add real network RTT (~40-150 ms per round trip) and physical bus/cache latency.
- **Request cap and compaction:** the runtime preflights the request against an 8 KiB cap and fails closed with `HM_TURN_REQUEST_TOO_LARGE`; compaction currently does not construct a smaller request, so a long transcript ends the turn instead of being compacted. Growing the cap or implementing compaction is separate work.
- **File Store Atomicity:** `hm_store_file.c` uses `fopen("ab")` + `fflush` + `fclose` with per-line length and 64-bit FNV-1a integrity framing so truncated trailing writes are detected and skipped on replay; it does not assume POSIX `fsync`/atomic directory rename on FAT32 SD.

## Cross-Platform Assertion Repetition & Measured Resource Consumption

### Phase 0 (136 Deterministic Offline Checks)

Includes the core suite (80, of which 11 are `\uXXXX` decoding checks), one-shot seed provisioning (49 executed; the suite declares 50 names and skips its NULL-tmp_dir guard), and live-HAL credential handling (7).

| Platform | Result | Assertion Repetition Digest (FNV-1a 64) | Time | Peak Heap | Leaked | Binary Footprint |
|---|---|---|---|---:|---:|---|
| Host (macOS arm64) | `136 / 136` | `0x26311146a6390ec8` | `~2-3 ms` | `41,033 B` | `0 B` | `__TEXT 65,536 B` |
| Wii Broadway (IOS58, Dolphin) | `136 / 136` | `0x26311146a6390ec8` | `~22 ms` | `40,973 B` | `0 B` | `.dol 390,880 B` (`.text 305,298 + .data 85,284 + .bss 301,984 = 692,566 B` incl. `libogc`/`libfat`/`newlib`) |

The Wii `.bss` includes file-scope test fixtures (mock store records, request log, JSON token scratch) sized for the long-content and overflow regressions; it is not part of a production image.

### Phase 1A (TLS 1.2 + SNI + Chunked SSE + Bad-Hostname/CA Rejection + Torn-Tail Repair + Cross-Boot SD Recovery)

| Platform | Run 1 (TLS/SSE/SD/repair) | Run 2 (Cross-Boot Recovery) | TLS Handshake | Peak Heap (incl. mbedTLS) | Static ELF Footprint |
|---|---|---|---|---|---|
| Host (macOS arm64) | `10 / 10` (`0x5a8f8aeda900986d`) | `5 / 5` (`0x3d243249fe41cb45`) | `8.3 ms` | `95,258 B` | `__TEXT 212,992 B` |
| Wii Broadway (IOS58, Dolphin) | `10 / 10` (`0x5a8f8aeda900986d`) | `5 / 5` (`0x3d243249fe41cb45`) | `554 ms` | `91,826 B` | `.dol 566,656 B` (`.text 437,898 + .data 128,440 + .bss 180,032 = 746,370 B`) |

### Entropy gate (production policy, no unsafe test opt-in)

| Platform | Seeded TLS (mode 3) | Missing seed (mode 4) | Seeded handshake | Note |
|---|---|---|---|---|
| Host (macOS arm64) | `4 / 4` (`0xbf71cf7bbd635641`) | `3 / 3` (`0x1cf4bc1cefbaa6fa`) | `9.4 ms` | seed file consumed, chain verified |
| Wii Broadway (IOS58, Dolphin) | `4 / 4` (`0xbf71cf7bbd635641`) | `3 / 3` (`0x1cf4bc1cefbaa6fa`) | `519 ms` | `HM_TLS_ERR_NO_ENTROPY` with no handshake when absent |

Assertion-repetition digest: FNV-1a over check names and pass/fail tags only. It does not hash outputs, prove invariant coverage, or make bundled predicates independent. Matching host/Wii values mean the same suite produced the same outcomes on both platforms. Timings are single-run samples and vary with host/JIT load.

Total Wii working memory for the Phase 1A image (static + ~128 KiB `libogc` stack + ~92 KiB peak heap) is ~1.0 MiB (~13% of the provisional 8 MiB target).

## Fresh-workspace regression harness

For the full host and Dolphin regression, run from a committed checkout. The harness archives the chosen Git commit, refuses to use uncommitted harness code, creates a new workspace and virtual FAT32 SD cards, and leaves the checkout and real Dolphin profile untouched. It records the commands, wall times, identities, digests, emulator logs, SD results and suite measurements in `report.json` and `SUMMARY.md`.

Prerequisites: macOS with `git`, `bash`, `ar`, `tar` (with bzip2 support), Python 3.9+, a C compiler, OpenSSL-compatible CLI, Apple `container` with the pinned `devkitppc-void:baseline` image already loaded, and Dolphin 2609b at `/Applications/Dolphin.app/Contents/MacOS/Dolphin` (`curl` is only needed for `--fetch-mbedtls`). Ports `127.0.0.1:18443` and `:18444` must be free. The output directory must not already exist. Each run generates short-lived fixture certificates and must complete while they are valid.

```sh
# Download only the pinned upstream source archive once, or supply an existing copy.
curl -fL -o /path/to/mbedtls-3.6.8.tar.bz2 \
  https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
python3 tests/run_regression.py \
  --mbedtls-tarball /path/to/mbedtls-3.6.8.tar.bz2 \
  --verify-rebuild-kit --out-dir /path/to/new-run-directory
```

The harness checks the archive SHA-256 `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`; `--fetch-mbedtls` is an explicit online alternative. `--mbedtls-dir` accepts an existing source tree but cannot verify the original archive, so the report marks that provenance gap. No Wii cross-build container has network access. The server is a run-specific loopback fixture, not live inference.

Phase 1A uses a separately named **test-only** Wii binary with `HM_ALLOW_UNSAFE_TEST_ENTROPY`. Never use it for live traffic. The entropy-policy binary is compiled without that flag and uses a deliberately non-secret, deterministic fixture seed for the test. It exercises production fail-closed policy, not production-quality seed provisioning. Boot 2 uses a fresh Dolphin user directory with only boot 1's SD image carried over. Assertion-parity digests cover check names and pass/fail tags, not all output. The overall test result does not imply physical-hardware or clean-host toolchain-rebuild verification.

Toolchain provenance is also retained inside the local `devkitppc-void:rebuild-kit` image: `/opt/rebuild-kit/{manifest.json,files.sha256,provenance,context,reference}`. `--verify-rebuild-kit` checks its pinned image digests and all 799 listed files. The former host artifact directory `~/.hermes/artifacts/devkitppc-void-20261213/` was absent when checked; this does not establish where its exported archives went. The original clean-host base-image-load test remains unperformed.

## Reproducible Build & Test Commands

The lower-level commands below operate in the checkout and reuse their named directories; prefer the fresh-workspace harness above for regression evidence.

```sh
# Phase 0 on host
make host-test

# Phase 0 on Broadway (pinned ARM64 devkitPPC container + native Dolphin)
make wii-dolphin
python3 tests/read_fat32_file.py dolphin-user/Load/WiiSD.raw hm_phase0_result.txt

# Phase 1A and entropy targets need the loopback fixture server running with the
# same CA the binary embedded (build/certs/test_ca_pem.h). Certs are generated
# once by p1a-certs and reused; restart the server after p1a-certs-refresh.
python3 tests/local_https_server.py --reuse-certs &

# Phase 1A (fetches and SHA-256-verifies Mbed TLS 3.6.8 automatically)
make p1a-host-build
make p1a-wii-build        # fail-closed entropy (production semantics)
make p1a-wii-test-build   # loopback-only build with -DHM_ALLOW_UNSAFE_TEST_ENTROPY

# Phase 1A under Dolphin, twice (run 1 writes the crash fixture, run 2 recovers it)
make p1a-dolphin
make p1a-dolphin

# Entropy gate, production policy: seeded TLS must pass, absent seed must fail closed
make entropy-host-build && ./build/hm_entropy_host build/entropy_run
make entropy-wii-build && make entropy-dolphin
```

Pinned build container (source-built, local), two digest levels:

- Local image id / OCI **index** digest: `sha256:535c7a4402ac22978a136e12e6d38d751a8a6abe4dafacf73478db7a0ebcdd32`
  (375-byte `application/vnd.oci.image.index.v1+json`; what `container image inspect` reports as `id`).
- Linux/arm64 **manifest** digest: `sha256:16e8a4c1410b066224033664317c1363c0ab23f26a2d5835929c319501477a05`
  (1,051-byte `application/vnd.oci.image.manifest.v1+json`; the digest cited by the toolchain artifact README).

Both objects are present in the exported OCI archive and in the local image `provenance/final-image.json`; they are different levels of the same image, not a drift. The artifact README cites the manifest digest; `devkitppc-void:baseline` resolves to the index digest.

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