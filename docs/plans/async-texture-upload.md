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
- Remove the bulk-upload worst-frame hitch. No fixed ms target (owner): judge by the worst-frame upload-ms
  DISTRIBUTION across >=3 runs vs baseline on comparable scenes, and no new hitch class introduced.
- Every frame pixel-correct (no pop-in, no stale texture).
- Keep Windows/Linux paths unchanged; opt-in env on macOS first, then default if proven.

## Non-goals / anti-goals
- No change to the deswizzle kernel. Verified (owner-delegated): the default `envoi_morceau_source` path
  (~3489+) reads each GOB once, fans to 8 lines with non-temporal 64B stores, fuses the hash in L1; ~3x the
  old line-by-line, memory-bandwidth-bound ~0.15-0.23 ms/MB on 4 threads, threaded up to 8. No headroom;
  the win is scheduling only.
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
1. Async queue engine (approach C): persistent workers + per-job wait; upload_packaged uses it. Gate:
   no-game GPU fixture (recomp-exact-runtime-gpu-fixture) readback bytes match hand-derived deswizzle
   literals + fault-injection mutants fail; in-game RECOMP_TEX_AUDIT 0 stale + snapshot compare; no crash.
2. Pre-warm on flush: staging cache keyed by (addr,geometry,hash); pool_flushed enqueues; draw consumes via
   the existing validity gate. Gate: no pop-in (fixture + same-scene snapshots), worst-frame upload-ms
   distribution down on scene loads.
3. Verify + ship: same-scene A/B (distribution, not single run), fixture mutants, in-game tex-audit +
   snapshots, memory bounded; commit + push + report. Default-on only if proven; else keep opt-in.

## Risks
- Renderer invariants (tex_release/flush_recheck/staging) are subtle; a wrong ordering re-creates freeze loops.
  Mitigate: env-gated, snapshot + tex-audit (RECOMP_TEX_AUDIT) correctness checks each phase.
- Scene nondeterminism confounds A/B. Mitigate: compare worst-frame upload distribution + same-scene snapshots,
  and use RECOMP_SYNC_FROM / deterministic capture where possible; report distributions not single runs.
- Memory growth from pre-warm cache. Mitigate: bounded cache tied to g_memoire_niveau, evict like transit pool.

## Acceptance
- Correctness (primary gate, owner-agreed): no-game GPU fixture readback == hand-derived literals, fault
  mutants FAIL; in-game RECOMP_TEX_AUDIT 0 stale + snapshots match baseline; no crash. The unit suite does
  NOT exercise this runtime GPU path, so it is a regression smoke check, not the correctness oracle.
- Perf: worst-frame upload-ms distribution reduced across >=3 runs on comparable scenes; no new hitch class.
- Hygiene: no committed captures/caches; Windows/Linux untouched.

## Adversarial review (agy / Gemini 4 Neon, 2026-12-08) — VERIFIED, approach A blocked
Full review: /tmp/agy-async-upload-review.md. Verdict: DO NOT BUILD AS SPECIFIED. Load-bearing claims
checked against the code and confirmed:
- C1 crash: the source-lifetime guard targeted tex_release, which is DEAD on macOS (memory.cpp 1639
  mem_release_actif=false, 1640-1647 no-ops). Real unmap = 4 SVCs -> mem_decommit -> mmap(PROT_NONE,
  MAP_FIXED) (memory.cpp 1755); mem_decommit unlocks g_epingle_mx (1736) BEFORE g_engage_lk (1738) = pin
  race. Need mem_pin_if_valid/mem_unpin RAII across the read + mem_gen() generation check + lock-order fix.
- C2 permanent corruption: envoi_morceau_source DOUBLE-READS guest RAM (vk_render.cpp 3573-3575:
  gob_vers_lignes reads q, then H.suite(q,512) re-reads q). A write between reads => staging=old, hash=new
  => the draw-time hash gate passes forever, undetectable. The "reads each GOB once" claim was WRONG.
  Fix: copy each 512B GOB to an alignas(64) stack buffer once; run both on it. (Latent bug, sync too.)
- C3 ~0% hit rate: g.by_addr is populated only at first draw (get_image 4835, called 5006); scene loads are
  100% first-time uploads (logs: 0 re-uploads). pool_flushed->by_addr cannot pre-warm them. Trigger must be
  nvnTextureInitialize / nvnTexturePoolRegisterTexture / flush matching nvn::g_tex, not by_addr.
- H1 thread safety: pool_flushed runs on guest threads without g_vk_lk; g.images/g_arene/g_transit_libres
  not thread-safe; Image is moved by drop_images (atomic non-movable, Image* dangles). Use a lock-protected
  queue of value-copied shared_ptr<PrewarmJob> + dedicated g_transit_mx (never g_vk_lk).
- H2 gate holes: eparse must be computed strictly PRE-read (not in-job); use per-range flush_last(addr,
  addr+src) not global g_flush_serial; on macOS cause-3 periodic full recheck runs only for refs==0 (4307),
  so live textures get NO periodic full hash — the "safety parity with sync" claim was WRONG.
- M: arena 512MB vs scene 397-535MB (starvation, cap pre-warm <=192-256MB + LRU); key by full geometry tuple
  + target filter (hash unknown at draw); in-flight eviction UAF; the GPU fixture must be BUILT (not in repo);
  RECOMP_TEX_AUDIT=0 DISABLES (use =1/10, assert 0 stale).
- Q3: Phase 1 alone = ZERO gain (gpu_thread binds textures synchronously one at a time; bandwidth already
  saturated). Do not land Phase 1 for perf. Q4: keep Ouvriers::lancer untouched; separate low-priority
  pre-warm pool (2 threads, below-normal QoS, cooperative cancel).
- Calibration: upload CPU is ~44% source(eparse/mem_valid) + deswizzle; even 100% upload elimination cuts a
  902ms interval only to ~744ms (rest = game-thread load, shader variants, MoltenVK residency commits).

## Viability gate (must pass BEFORE any approach-A implementation)
A cheap lead-time probe: instrument timestamps from nvnTextureInitialize / nvnTexturePoolRegisterTexture /
nvnMemoryPoolFlushMappedRange to first upload_packaged per texture, on a scene load. If textures are created
and drawn in the same frame burst (no lead time), pre-warm CANNOT help and approach A is dead for scene loads.
This probe decides whether approach A is worth pursuing at all. Two latent bugs (C2 GOB double-read, C1
mem_decommit lock gap) are worth fixing as independent hardening regardless of the async decision.

## Probe RESULT (2026-12-08, RECOMP_LEAD_PROBE, flight run /tmp/spaceanimals-lead-probe.av8ytT)
APPROACH A NOT VIABLE for scene loads. First-upload textures: 100% have init_lead <= 1 frame (74% zero;
73% of uploaded BYTES zero lead; max 1 frame ~16.7 ms). The heaviest 44 MB texture had init_lead 0.
flush_lead matched 0 of 23: the game never calls FlushMappedRange for these textures (early tex audit:
"flushes: 0"), so the pool_flushed trigger never fires for them either. Textures are created
(nvnTextureInitialize) and drawn just-in-time within 0-1 frames -> no lead time to pre-deswizzle, and no
flush signal to trigger on. Both pillars of approach A fail empirically, confirming agy C3/Q3.
Decision: do NOT implement approach A. The Class C upload hitch is structural (just-in-time creation);
mitigations must instead reduce per-upload cost or overlap upload with OTHER work, not pre-warm ahead of draw.
Hardening landed regardless (independent latent bugs): GOB single-read (C2) + mem_decommit lock order (C1).
The RECOMP_LEAD_PROBE diagnostic is kept (gated, off by default) to re-check on other scenes/titles.