# ARN Core memory baseline (`arn_core_bench`)

Opt-in memory and allocation baseline. It is not a unit test and is not registered with CTest.

```bash
cmake -S . -B build -DARN_CORE_BUILD_BENCHMARKS=ON
cmake --build build --config Release --target arn_core_bench
build/bench/Release/arn_core_bench          # Windows (multi-config): every scenario, each in its own process
build/bench/arn_core_bench sse_10mb         # Linux (single-config): one scenario
build/bench/arn_core_bench --list
```

All network traffic goes to an in-process loopback mock server (127.0.0.1, random port). No API key or external service is needed.

## What is measured

| Metric | Source | Scope |
|---|---|---|
| Tracked heap: allocations, bytes allocated, peak live, live at end | Global `operator new` hook, counted only on the benchmark's client thread inside the measured window | ARN Core's own allocations; the mock server is excluded |
| WorkingSet / PeakWorkingSet / PrivateUsage / PeakCommit | Windows `GetProcessMemoryInfo` | Whole process, **including the mock server** |
| VmRSS / VmHWM / RssAnon / ru_maxrss | Linux `/proc/self/status`, `getrusage` | Whole process, **including the mock server** (verified against `wait4()`, see below) |

"Peak live" is the high-water mark of tracked live heap during the measured window. "Bytes allocated" is the total of all tracked allocations (churn), not the peak.

Scenarios:
- `idle`: build every provider, an AgentSession and a ToolRegistry; no network.
- `history_32k`: one turn over ~128 KB of history. This approximates ~32k tokens at ~4 chars/token, since no tokenizer is available.
- `history_32k_retry`: the same, but the final request first gets HTTP 503 and is retried once. Also asserts that the retried body is byte-identical to the first attempt.
- `tool_output_1mb`: a tool returns 1 MiB, which goes back to the model.
- `sse_10mb`: a 10 MiB SSE stream made of 1 KiB events.
- `soak_100`: 100 prompts with tool calls. The server validates the tool-call pairing in every request.
- `context_select_1000`: 100 `ContextBuilder::build()` calls over a 1,000-message history with a 32k-token budget (no network).
- `persist_200`: save and restore of a 200-message conversation through `JsonFileConversationStore` (temporary directory).
- `tool_pipeline_10k`: 10,000 tool calls through `execute_tool_call()` compared with direct `ToolRegistry::execute()` (no network).
- `route_plan_1k`: 1,000 `ModelRouter::plan()` calls over 50 declared models (no network).
- `resource_probe`: 10 `probe_system_resources()` calls.

## Results (measured)

Environment: MSVC 19.51 (195136260), Release, Windows 11 (10.0 build 26300), x64. One run per scenario, so treat these as indicative rather than statistically robust. Columns:
- **A**: original code (2026-11-12, before Stage 0)
- **B**: after the first Stage 0 fixes (trimming, limits, locking)
- **C**: final Stage 0, after copy reduction (2026-11-13)

| Scenario | Peak live heap A → B → C | Bytes allocated A → B → C | Allocations A → C | PeakWorkingSet A → C |
|---|---|---|---|---|
| idle | 0.01 → 0.01 → 0.01 MiB | 0.02 → 0.02 → 0.02 MiB | 169 → 169 | 9.79 → 9.77 MiB |
| history_32k | 0.66 → 0.66 → **0.52** MiB | 0.93 → 0.93 → **0.78** MiB | 659 → **203** | 10.54 → 10.55 MiB |
| history_32k_retry | n/a → 0.66 → **0.52** MiB | n/a → 1.71 → **1.17** MiB | n/a (B: 757) → **286** | n/a → 10.58 MiB |
| tool_output_1mb | 7.16 → 7.16 → **6.16** MiB | 9.47 → 9.47 → **8.47** MiB | 818 → 718 | 22.63 → 21.66 MiB |
| sse_10mb | 34.72 → 34.72 → **24.72** MiB | 210.98 → 190.04 → **180.04** MiB | 839,902 → 819,391 | 38.98 → 29.71 MiB |
| soak_100 | 0.25 → 0.25 → 0.20 MiB | 51.96 → 52.28 → **42.47** MiB | 163,521 → **74,321** | 9.64 → 9.51 MiB |

`history_32k_retry` was added during the copy-reduction step, so it has no column-A value.

What changed in C:
- Providers serialize each request once, outside the retry loop. Each retry sends the same bytes, which the benchmark checks.
- While serializing, the history is moved into the payload and back instead of deep-copied.
- The assistant reply is pushed into history by move: one copy of the reply text instead of three.

Observations:
- With no model loaded, the framework baseline is about 10 MiB peak working set.
- **tool_output_1mb:** the remaining ~6× peak for a 1 MiB tool output comes from these copies, none of which can be removed in Stage 0:
  - the tool's own `ToolResult`;
  - the string copy in `continue_turn` (the responses are `const&`);
  - the serialized body;
  - the `request.body` copy that cpp-httplib needs;
  - transient string growth during `dump()`.
- **sse_10mb:** the remaining ~25 MiB peak is the accumulated answer text, plus its single history copy, plus string-growth transients.
- **soak_100:** `invalid_history_requests = 0` in every run. With the default limit of 40 entries and 4 entries per turn, the old trimming happened not to orphan tool results. The old bug is reproduced by `tests/history_trim_test.cpp`: 36 broken requests at limit 7.

### HTTP-only build (`ARN_CORE_WITH_TLS=OFF`, Stage 1, measured)

Same Windows machine, MSVC Release, 2026-11-15. The tracked heap is unchanged; only the process footprint differs, because OpenSSL is not loaded.

| Scenario | PeakWorkingSet, TLS on | PeakWorkingSet, TLS off |
|---|---|---|
| idle | 9.74 MiB | **5.21 MiB** |
| history_32k | 10.34 MiB | 7.23 MiB |
| sse_10mb | 29.30 MiB | 25.96 MiB |

Stage 1 itself (credential handling, generation settings, local provider) left every allocation count and peak-live figure identical to the final Stage 0 run above.

### Stage 3: stateless providers, session-owned history (measured)

Same Windows machine, MSVC Release, TLS on, 2026-11-15. The wire JSON is now built from the provider-neutral history for every request, instead of keeping a persistent JSON history inside the provider.

| Scenario | Peak live heap, Stage 2 → 3 | Bytes allocated, Stage 2 → 3 | Allocations, Stage 2 → 3 |
|---|---|---|---|
| idle | 0.01 → 0.01 MiB | 0.02 → 0.02 MiB | 169 → 165 |
| history_32k | 0.52 → 0.52 MiB | 0.78 → 0.93 MiB | 203 → 626 |
| history_32k_retry | 0.52 → 0.52 MiB | 1.17 → 1.32 MiB | 287 → 710 |
| tool_output_1mb | 6.16 → **5.16** MiB | 8.47 → 8.47 MiB | 718 → 660 |
| sse_10mb | 24.72 → 24.72 MiB | 180.04 → 180.04 MiB | 819,391 → 819,364 |
| soak_100 | 0.20 → 0.16 MiB | 42.47 → 46.91 MiB | 74,321 → 198,474 |

Peak memory is unchanged or lower. The 1 MiB tool output no longer exists twice in long-lived JSON form. The extra allocations come from building the request's JSON tree from the neutral messages: about 6 small allocations per history message per request. That is the known cost of the stateless design. Avoiding it would need a hand-written JSON writer, which was not justified by the measurements.

### Stage 4: context selection and persistence (measured)

Same Windows machine, MSVC Release, TLS on, 2026-11-16. Every request now goes through `ContextBuilder`, which splits the history into units and estimates its tokens; the soak scenario has no window, so it still selects the whole history.

| Scenario | Peak live heap, Stage 3 → 4 | Bytes allocated, Stage 3 → 4 | Allocations, Stage 3 → 4 |
|---|---|---|---|
| idle | 0.01 → 0.01 MiB | 0.02 → 0.02 MiB | 165 → 166 |
| history_32k | 0.52 → 0.52 MiB | 0.93 → 0.93 MiB | 626 → 626 |
| history_32k_retry | 0.52 → 0.52 MiB | 1.32 → 1.32 MiB | 710 → 710 |
| tool_output_1mb | 5.16 → 5.16 MiB | 8.47 → 8.47 MiB | 660 → 668 |
| sse_10mb | 24.72 → 24.72 MiB | 180.04 → 180.04 MiB | 819,364 → 819,364 |
| soak_100 | 0.16 → 0.19 MiB | 46.91 → 53.36 MiB | 198,474 → 210,299 |
| soak_100 with `max_history_entries = 39` | 0.16 → 0.16 MiB | 46.91 → 46.78 MiB | 198,474 → 196,619 |

Notes:
- **soak_100:** the default retention now counts conversation messages only; Stage 3 reserved one of the 40 places for the system instruction. So one more turn is kept (`session_entries_end` 44) and sent with each request, which explains the whole difference. With equal retention (the last row) Stage 4 allocates slightly less than Stage 3, because unit splitting no longer allocates a `std::multiset` per tool-call message.
- **tool_output_1mb:** the 8 extra allocations are the unit list and the estimator's work list for the 1 MiB result. The estimator measures JSON without serializing it.

New scenarios:

| Scenario | What | Allocations | Bytes allocated | Peak live | Time |
|---|---|---|---|---|---|
| `context_select_1000` | 100 × `ContextBuilder::build()` over 1,000 messages (250 tool turns, 2 KiB results), 32k-token budget; 116 messages selected | 300 (3 per build) | 2.29 MiB | 0.02 MiB | ~9–12 µs per build |
| `persist_200` | `save_conversation()` + `restore_conversation()` of 200 messages (153 KB file) | 6,209 | 1.59 MiB | 0.71 MiB | ~25 ms (includes `fsync`) |

Selection cost is linear in the history length: one unit list (32 bytes per unit), and one estimator call per message. During development, a first version allocated a `std::multiset` per tool-call unit: 51,900 allocations and 64 µs per build in `context_select_1000`. It was replaced before measuring the numbers above.

### Stage 5: tool safety pipeline (measured)

Same Windows machine, MSVC Release, TLS on, 2026-11-16. Every tool call now goes through `execute_tool_call()`: malformed-argument check, lookup, schema validation, policy, optional confirmation, execution with a full `ToolContext`.

| Scenario | Peak live heap, Stage 4 → 5 | Bytes allocated, Stage 4 → 5 | Allocations, Stage 4 → 5 |
|---|---|---|---|
| idle | 0.01 → 0.01 MiB | 0.02 → 0.02 MiB | 166 → 180 |
| history_32k | 0.52 → 0.52 MiB | 0.93 → 0.93 MiB | 626 → 626 |
| history_32k_retry | 0.52 → 0.52 MiB | 1.32 → 1.32 MiB | 710 → 710 |
| tool_output_1mb | 5.16 → 5.15 MiB | 8.47 → 8.47 MiB | 668 → 660 |
| sse_10mb | 24.72 → 24.72 MiB | 180.04 → 180.04 MiB | 819,364 → 819,364 |
| soak_100 | 0.19 → 0.19 MiB | 53.36 → 53.30 MiB | 210,299 → 209,103 |
| context_select_1000 | 0.02 → 0.02 MiB | 2.29 → 2.29 MiB | 300 → 300 |
| persist_200 | 0.71 → 0.71 MiB | 1.59 → 1.59 MiB | 6,209 → 6,209 |

Notes:
- **idle (+14 allocations):** `ToolRegistry::register_tool()` now stores a copy of the tool's definition, so that `AgentSession` no longer copies every tool schema on each prompt.
- **tool_output_1mb and soak_100:** slightly fewer allocations. The per-prompt copy of the tool definitions is gone, which outweighs the pipeline's own small allocations.

New scenario `tool_pipeline_10k`: 10,000 calls of a read-only tool with a three-property schema.

| Path | Time per call | Allocations per call |
|---|---|---|
| `ToolRegistry::execute()` (old direct dispatch, no checks) | ~0.11 µs | — |
| `execute_tool_call()` (validation, schema, policy, context) | ~2.7 µs | 5 |

The pipeline costs a few microseconds per tool call, negligible next to a model request (milliseconds to seconds). The allocations are the result JSON, the tool's own result and the `ConfirmationFn` wrapper; schema validation allocates only when it reports an error.

### Stage 5.1 + 6: fail-closed schemas, routing, resource probe (measured)

Same Windows machine, MSVC Release, TLS on, 2026-11-16. One run per scenario. Timings are noisy: the machine had about 1 GB of free RAM during the runs. Allocation counts are deterministic.

**Existing scenarios:** unchanged from Stage 5.

| Scenario | Allocations, Stage 5 → 6 | Peak live heap |
|---|---|---|
| idle | 180 → 180 | 0.01 MiB |
| history_32k | 626 → 626 | 0.52 MiB |
| tool_output_1mb | 660 → 660 | 5.15 MiB |
| sse_10mb | 819,364 → 819,364 | 24.72 MiB |
| soak_100 | 209,103 → 209,103 | 0.19 MiB |
| context_select_1000 | 300 → 300 | 0.02 MiB |
| persist_200 | 6,209 → 6,209 | 0.71 MiB |

**Tool pipeline (`tool_pipeline_10k`):**
- Stage 5: 5 allocations per call.
- First Stage 5.1 version: 13 per call, because the validator built path strings for every visited schema node.
- Now: **2** per call. Paths are a chain of stack frames that becomes text only when an error is reported. About 3–4 µs per call; the timing is noisy.

**New scenarios:**

| Scenario | What | Result |
|---|---|---|
| `route_plan_1k` | `ModelRouter::plan()` over 5 providers × 10 models, with preferred and fallback models, tools and context-window requirements, provider priority and automatic candidates; 30 eligible | ~45–52 µs and 115 allocations per plan |
| `resource_probe` | `probe_system_resources()` on Windows: memory, CPUs, DXGI GPU enumeration | ~15 ms per probe, 2 allocations, no threads left behind (also checked by `resource_probe_test`) |

`plan()` reads the registry's shared, immutable model snapshot, so no model list is copied; it copies only the candidates it returns. A first version copied all 50 `ModelInfo` entries on every plan: 271 allocations and 88 µs per plan.

## Linux results (measured)

Environment: GCC 13.3.0, Release, Ubuntu 24.04 container (official `ubuntu:24.04` image) on Docker Desktop. Kernel 6.18.58.1-microsoft-standard-WSL2, x86_64, 2 vCPUs, ~2.9 GB RAM. Measured 2026-11-13 on the final Stage 0 code, one run per scenario.

| Scenario | Allocs | Bytes allocated | Peak live heap | VmRSS (end) | VmHWM (peak) | ru_maxrss |
|---|---|---|---|---|---|---|
| idle | 2,048 | 0.02 MiB | 0.01 MiB | 8.79 MiB | 8.79 MiB | 8.78 MiB |
| history_32k | 160 | 0.66 MiB | 0.52 MiB | 9.29 MiB | 9.43 MiB | 9.43 MiB |
| history_32k_retry | 232 | 1.04 MiB | 0.52 MiB | 9.46 MiB | 9.85 MiB | 9.85 MiB |
| tool_output_1mb | 575 | 7.81 MiB | 6.40 MiB | 12.53 MiB | 20.61 MiB | 20.61 MiB |
| sse_10mb | 492,689 | 159.55 MiB | 26.01 MiB | 18.54 MiB | 28.37 MiB | 28.37 MiB |
| soak_100 | 59,034 | 32.89 MiB | 0.18 MiB | 9.35 MiB | 9.35 MiB | 9.20 MiB |

`retried_body_identical` was true, and `soak_100` had 0 failed prompts and 0 invalid-history requests.

Probe verification: a separate launcher ran the benchmark as a child process and read the child's peak RSS from `wait4()`. That reading shares no code with the probe. It matched the probe's `VmHWM` exactly for `sse_10mb` (28.31 MiB) and `tool_output_1mb` (20.74 MiB). For `idle` it was 0.4 MiB higher, because the probe samples before the process prints its report and exits.

The peak live heap matches Windows within about 5%. Allocation counts differ because libstdc++ and the MSVC STL allocate differently; idle's 2,048 tracked allocations were not investigated further.

**Linux request latency.** `soak_100` took 17.3 s on Linux versus 0.16 s on Windows, about 86 ms per loopback request. See the TCP_NODELAY note in the main Stage 0 report and the "Known gaps" section of `docs/streaming-and-cancellation.md`.

## Not measured
- No repeated runs or variance analysis.
- macOS was not tested.
