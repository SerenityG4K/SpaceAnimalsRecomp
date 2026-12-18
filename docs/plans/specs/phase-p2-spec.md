# Phase P2 Spec — Encode-Cost Surgery (v2, review-integrated)

**Status:** DRAFT v2 pending owner review · **Effort:** 3–5 days core + spike-dependent · **Depends on:** P0 trace schema + oracle, P1 verdicts · **Owner decision 4:** texture-streaming restructure in scope — **as redefined by WS5 below**
**v2 changes:** integrates review findings 2 (WS5 Vulkan-legality), 3 (fence generations), 16 (cache backing safety), 17 (bind-key correctness), 18 (combination safety)

## Goal

Reduce the actual CPU cost of encoding a frame — measured with the P0 trace schema, not by moving cost out of a metric. Every workstream now orders feasibility proof before commitment, because the naive versions carry correctness hazards the review verified in code.

## Findings driving this spec (accepted)

- **F2 — WS5's naive rewrite is Vulkan-illegal.** `g.texset` is a single shared set (`vk_render.cpp:858-917`), not per-frame — nothing about a frame boundary unbinds it from recorded/pending command buffers; mutating an ordinary bound set without UAB flags violates the spec. Same-frame consumption is real, not hypothetical: compact sampler slots are allocated on demand mid-frame (`vk_render.cpp:5230-5263`), and the in-repo comment at `5249-5266` documents that host-direct writes corrupted already-recorded draws, while deferring to frame-end left same-frame mipmap draws reading stale translations (crash ≈94 s into instrumented boot). Also: prefill mode 1 encodes at `vkEndCommandBuffer` — NOT spread across recording; modes 1/2/3 are distinct experiments.
- **F3 — fence coalescing can strand the worker or publish wrong completions.** Queue-level waits execute on the same GPU worker that records/submits; a deferred flush behind a blocking wait deadlocks. Sync objects get reset/reused (`nvn_gpu.cpp:122-127, 293-314`) — a stale completion can signal a recycled object. Guest `nvnQueueFlush` is currently a stub (`hle_gfx.cpp:432-446`) and must be inventoried.
- **F16 — the bank cache can corrupt backing ranges.** `ring_take` wrap overwrites bytes referenced earlier in the SAME recording (`vk_render.cpp:2024-2039`) — invalidating descriptor handles doesn't fix payload overwrite. Ring-allocated banks get fresh offsets even for recurring state, defeating naive reuse.
- **F17 — bind-once keys as written are wrong.** Persistence rules are per-command-buffer-generation, per bind point, layout-compatibility-based; helper compute pipelines use different layouts (`vk_render.cpp:7554-7559, 7623-7627`); handle equality alone doesn't prove validity after disturbances.
- **F18 — TEX_WRITE_BATCH presence-vs-value bug** means no real off-switch exists; fix before measuring.

## Scope

### WS0 — Feasibility spikes FIRST (1–2 days, gates for WS1/WS5)
Small disposable probes producing go/no-go evidence — no production behavior change:
1. **Fence behavior inventory (WS1 gate):** trace-log every sync/fence/flush/wait path in a gameplay capture: `OpType::FenceSync` frequency per frame, `sync_wait` call sites and poll-vs-block distinction, guest `nvnQueueFlush`/`Finish` usage, reset/reuse frequency. Output: the reorder-safety classification (which flushes are provably reorderable, which are hard boundaries).
2. **Same-frame texture-use spike (WS5 gate):** instrument how often streaming texture writes are consumed the SAME frame (vs next-frame) in real gameplay — e.g. mipmap generation chains, render-to-sample sequences. If same-frame consumption is pervasive, WS5's payoff shrinks to partial batching and the spec adjusts downward honestly.
3. **Prefill-modes microbenchmark:** measure encode-cost distribution under prefill modes 1/2/3 in a tiny controlled harness (not the game) or via the trace schema in a single experimental build — knowing what each mode actually does before designing around it.

### WS1 — FenceSync submit coalescing (hazard-aware redesign)
- **Generation-aware completion:** every sync object gets a generation counter + exact producer command-sequence mapping to completion serials; callbacks validate generation before signaling — a recycled object can never be falsely completed.
- **Worker-owned flush-before-wait:** queue-level waits that execute on the GPU worker must trigger any pending flush the wait depends on BEFORE blocking; CPU-poll (`timeout 0`) never blocks but must observe correctly-generationed state.
- **Bounded submission policy:** coalesce only provably-reorderable flushes per the WS0 inventory; hard boundaries (present, guest Flush/Finish, waits, shutdown, resource finalization, upload/partial-submit) always flush.
- Ship behind `RECOMP_FENCE_COALESCE` (default-off until gates pass), deterministic tests for: poll/finite/infinite wait without present, same-worker wait, reset/reuse, release/remap, completion ordering.

### WS2 — texset bind tracking (correct keys)
- Per-command-buffer-generation, per-bind-point trackers keyed on layout-compatible state — per Vulkan disturbance rules, not just handle equality.
- Handle helper-compute pipelines' distinct layouts explicitly; graphics↔compute interleaving doesn't blindly invalidate.
- Acceptance metric restated: count actual bind calls vs command buffers/bind-point uses and real disturbance events — no "~pass-count" pseudo-invariant. Mutation tests for both retained and invalidated slots.

### WS3 — bank-set descriptor cache with backing safety
- **Backing safety first:** `ring_take` wrap must never overwrite bytes still referenced in the same recording — implement spill/rotation strategy; instrument ring high-water and bank-reuse rates BEFORE mandating any cache-hit target (the ≥80% target is suspended until instrumentation says what's achievable).
- Separate the two concerns: immutable-descriptor-set caching (keyed on full layout/binding/type/debug-resource/pool/pipeline identity) vs immutable ring-payload dedup (bank 2/0x18/viewport/FOV-fog content identity). Different keys, different lifetimes.
- Dynamic-offset UBO migration only after querying exact per-device limits/alignment; non-dynamic fallback preserved.
- Validation fixtures: guest contents changing at same address, remap, wrap, compute path — all must pass.

### WS4 — TEX_WRITE_BATCH proper adoption
- Fix presence-vs-value parsing first. Then same-slot-collapse/retirement interaction tests. Default-on only via P1's combined-acceptance path.

### WS5 — UpdateAfterBind elimination, redesigned as epoch/snapshot architecture
- The naive frame-boundary rewrite is dead (F2). What remains — honestly scoped:
  1. **Where legal:** batch texset writes to points where the set is not yet referenced by any recording/pending command buffer — validated against the WS0 same-frame-use findings. For strictly-next-frame-consumed streaming (the common level-load case), this is legal and valuable.
  2. **Epoch/snapshot design for the rest:** new slots for late writes (never reuse until last completion serial), live resource-version tracking, sampler-map coherence, keeping a correct same-frame slow path.
  3. **Limit validation:** exact descriptor limits for the actual layout/pool flags — not the max of two limit classes (`vk_render.cpp:1178-1211` preflight currently can't prove an ordinary layout fits 131k+81k entries).
  4. **Payoff measurement:** prefill mode comparison per WS0 spike 3, with prefill activation proven in-process (not assumed).
- Explicit fallback: if even partial elimination proves unprofitable/impossible, document with evidence and shift the payoff expectation to P4 — no shame, that's what the spike ordering is for.

### Out of scope
- GPU-side barrier scope narrowing — **owned by P3** (single-owner rule, review finding 12). P2 owns submission-count reduction only; coordinate, don't duplicate.

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Spikes before commitment | WS0 evidence documents exist before WS1/WS5 implementation begins; no-go outcomes adjust scope honestly |
| R2 | Fence correctness tests | generation/reuse/worker-wait test matrix green before coalesce ships; fallback verified functional |
| R3 | Encode cost reduction | P0-trace-schema `encode_submit_ms`+`translate_ms` measurably down at internal 3440×1440 in the canonical scene — target −30% in heavy frames, judged per protocol incl. inconclusive |
| R4 | Cache correctness | no backing-overwrite possible by construction; fixture matrix green; hit-rate instrumentation published |
| R5 | Zero oracle regression | all three oracle lanes green (incl. no-snapshot soak catching nonvisual sync corruption) |
| R6 | Robustness verdict | bad-regime occupancy/entries/dwell improves or is proven noise-bound — the tail is the point, not the mean |
| R7 | WS5 verdict | landed-and-measured or documented-impossible, either way with evidence |

## Interfaces produced for later phases

- Fence/sync generation machinery → P4's completion model (MTLSharedEvent serials map directly).
- Binding-model truth (what banks/sets really need, disturbance reality) → P4a's argument-table ABI contract.
- Write-before-bind epoch discipline (whatever of WS5 survives) → P4's argument-table update timing.
- Descriptor cache machinery → reusable in the RHI either way.

## Risks

1. **WS1 payoff smaller than cost** — if the inventory shows most FenceSyncs are hard boundaries, coalescing buys little. Mitigation: WS0 gate exists precisely to learn this cheaply.
2. **Backing-safety redesign grows** — ring spill/rotation can become an allocator project. Mitigation: timebox; simplest correct spill first.
3. **WS5 near-total failure** — same-frame use pervasive → little legal batching exists. Mitigation: explicit fallback path; partial wins still count; P4 carries the ceiling.
4. **Cross-platform regression** — unchanged from v1: correctness logic cross-platform, mac-gating only where semantically mac-specific.

## Open questions

*None at spec time — spike outcomes are execution findings.*
