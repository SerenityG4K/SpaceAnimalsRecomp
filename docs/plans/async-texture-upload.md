# Async texture upload (Class C hitch) — design + master plan

Status: approach A approved by owner (pre-deswizzle on flush signal, async queue engine, no pop-in).
Scope: `recomp/runtime/os/vk_render.cpp` (macOS/MoltenVK path; keep Windows/Linux behavior intact).
Companion: MACOS-PORT-PLAN.md gate 5; skill recomp-macos-perf-freeze-triage (Class C).

## Intent / why
Scene transitions upload 1000+ MB of packaged textures; `upload_packaged` deswizzles synchronously on the
GPU-translation thread (Ouvriers batch `lancer()` blocks), stacking into a ~150 ms worst-frame hitch.
Take the deswizzle off the draw's critical path so bulk loads spread across frames/background workers,
without ever showing a placeholder (fidelity-first).

## Goals
- Remove the bulk-upload worst-frame hitch (target: worst-frame upload ms down materially on scene loads).
- Every frame pixel-correct (no pop-in, no stale texture).
- Keep Windows/Linux paths unchanged; opt-in env on macOS first, then default if proven.

## Non-goals / anti-goals
- No change to the deswizzle algorithm itself (already source-order optimized, threaded).
- No placeholder/deferred-visible upload (approach B rejected: fidelity regression).
- No regression of tex_release / flush_recheck / staging-lifetime invariants (these caused past 100-240 ms
  freeze loops; see vk_render.cpp comments at tex_release_pending / flush_recheck).

## Current path (recon)
- Draw binds texture → `flush_recheck(im)` (detect game rewrite via flush serial) → `image_to_general(im)`
  → if !initialized: transition + `upload_packaged(im)`.
- `upload_packaged`: build level/region table → `transit_prendre` staging → deswizzle via `ouvriers().lancer`
  (BLOCKS) → `vkCmdCopyBufferToImage` + barrier → `tex_release_later`.
- `pool_flushed(addr,size)` → `flush_note` records serial only. `g.by_addr` maps guest addr → image keys.
- `Image`: addr, src_bytes, content_hash, initialized, rel_* (tex_release), chk_serial (flush).

## Approach A design
Engine (Phase 1): a persistent async deswizzle queue. A job = (image key, addr, src snapshot hash, level
table, staging buffer). Workers deswizzle into staging continuously. `upload_packaged` submits a job and,
if already complete, records the copy immediately; otherwise waits only for THAT job (fast path when warm).
Pre-warm (Phase 2): on `pool_flushed`, locate covering images via `g.by_addr`; if a texture is live and its
source changed, enqueue a pre-deswizzle into a staging cache keyed by (addr, new content hash). At draw,
`upload_packaged` finds the matching pre-deswizzled staging and skips the synchronous deswizzle.
Rewrite safety: a job carries the source hash at enqueue; if the game flushes again (serial advances) or the
hash differs at draw, discard the stale staging and re-deswizzle (correct, just not pre-warmed). Staging
lifetime: pre-warmed buffers held in a bounded cache (reuse transit arena/pool), freed on use/evict; never
free a buffer the GPU has not finished reading (existing slot/serial mechanism).

## Phases (each a testable gate)
1. Async queue engine (approach C): persistent workers + per-job wait; upload_packaged uses it. Gate: renders
   identical (snapshot compare), no crash, suite green; measure worst-frame upload (expect modest gain alone).
2. Pre-warm on flush: staging cache keyed by (addr,hash); pool_flushed enqueues; draw consumes. Gate: no
   pop-in (snapshot compare vs baseline same scene), worst-frame upload materially down on scene loads.
3. Verify + ship: same-scene A/B (deterministic capture), correctness snapshots, full suite, memory bounded;
   commit + push + report. Default-on only if proven; else keep opt-in.

## Risks
- Renderer invariants (tex_release/flush_recheck/staging) are subtle; a wrong ordering re-creates freeze loops.
  Mitigate: env-gated, snapshot + tex-audit (RECOMP_TEX_AUDIT) correctness checks each phase.
- Scene nondeterminism confounds A/B. Mitigate: compare worst-frame upload distribution + same-scene snapshots,
  and use RECOMP_SYNC_FROM / deterministic capture where possible; report distributions not single runs.
- Memory growth from pre-warm cache. Mitigate: bounded cache tied to g_memoire_niveau, evict like transit pool.

## Acceptance
- Correctness: RECOMP_TEX_AUDIT reports 0 stale; snapshots match baseline; no crash; suite 142 green.
- Perf: worst-frame upload ms on scene loads reduced (distribution across ≥3 runs), no new >100 ms hitches.
- Hygiene: no committed captures/caches; Windows/Linux untouched.