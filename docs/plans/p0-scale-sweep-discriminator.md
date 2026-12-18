# Render-scale sweep discriminator — the heavy-scene cost is resolution-INDEPENDENT

**Date:** 2026-12-18 · **Runs:** `work/perf/runs/rs100-*` and `rs67-*` — canon.ks, 1080p output,
same build (sha256-identical), scene_match accept both, heavy segments compared frame-class-aligned
(passes 454 vs 455, desc_writes 3,753 vs 3,755 — same scene content, clean control).

## Data (heavy segment medians)

| metric | rs100 | rs67 | ratio | fragment-bound expectation |
|---|---|---|---|---|
| interval_ms | 33.36 | 31.13 | 0.93 | ≈0.5–0.6 |
| gpu_ms | 33.10 | 30.84 | 0.93 | ≈0.45–0.6 |
| submit_call_ms | 31.41 | 29.19 | 0.93 | ≈1.0 |
| passes / desc_writes / dispatches | identical | identical | 1.00 | — |

Pixel count ratio: (67/100)² = **0.449** — a 55 % pixel reduction buys **7 %** frame-time relief.

## Verdict — NOT fragment-bound; the cost is resolution-independent

If the GPU were fragment-limited, gpu_ms would track pixel count (ratio ≤0.6). It does not.
The uniform 0.93 scaling of interval+gpu+submit with identical workload signatures means the
dominant cost is fixed per-frame/per-pass work, independent of resolution. Candidate mechanisms,
in order of prior evidence:

1. **Intra-frame serialization bubbles** — the `end_render()` `barrier_all` pattern (18 call
   sites, all-stages barriers plus per-attachment image barriers) inserts full pipeline drains
   between many of the ~450 passes. The GPU idles inside its own "busy" time; gpu_ms measures
   elapsed timestamps, so drain time counts. This explains gpu≈interval≈submit lockstep.
2. **Fixed per-pass / per-draw CPU encode cost** — descriptor allocation+writes scale with pass
   count, not resolution (3,753 writes/frame here either way). Under the MoltenVK deferred-encode
   model this cost lands inside vkQueueSubmit regardless of resolution.
3. Vertex/compute/fixed-cost GPU work — possible component, but vertex cost at this scene
   complexity should be far below 30 ms on an M2 Pro.

The small (~7 %) resolution-dependent residue is consistent with some genuine fragment work
(post chain, lighting) — a minor component.

## Consequences for the program — priority evidence, not vibes

1. **Render-scale reduction is nearly useless as a player-facing perf lever** on this content.
   The game cannot be made fast by lowering resolution. (Consistent with user-facing reports
   that performance is bad regardless of settings.)
2. **Fragment-shader optimization is deprioritized** — even perfect fragment shaders could only
   touch the ~7 % residue. Tile shaders/imageblocks (consult Move #10) confirmed low-value.
3. **The levers that matter are exactly the serialization/architecture ones**: barrier scoping
   (consult Move #5), descriptor churn elimination (Move #1), submission architecture (P1 lanes),
   pass-count reduction/merging (Move #6). Every one of them attacks resolution-independent cost.
4. **The direct-Metal backend rationale sharpens** (P4): its win would come from encoding
   architecture (parallel encoding, argument tables, no descriptor emulation) — not GPU features.
   The 6–14 week cost buys nothing if P1/P2 capture the same serialization wins inside Vulkan;
   the spike ordering in the master plan (cheap moves first) is validated by this evidence.
5. **Measurement implication:** since cost scales with PASS COUNT and descriptor volume — not
   pixels — the workload-signature scene matching (passes/desc_writes) is the correct matching
   basis, and render_scale does not need to be controlled across A/B arms for CPU-side metrics
   (it still must be frozen for gpu_ms comparisons).

## Follow-up discriminator (queued): SYNC_QUEUE_SUBMITS=0

If the CPU encode cost overlaps GPU execution when MoltenVK encodes asynchronously, interval
should drop toward the GPU floor even before any code change. That A/B is part of T5 calibration
and is the cheapest potentially-player-facing win available (`<1h` per the consult).
