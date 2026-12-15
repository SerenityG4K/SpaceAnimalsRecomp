# Class C async-upload: viability verdict + hardening landed

Date: 2026-12-08. Host: Apple M2 Pro / stock MoltenVK. Companion: async-texture-upload.md (design + agy review).

## Verdict: approach A (pre-deswizzle on flush) is NOT viable — do not implement
A lead-time probe (RECOMP_LEAD_PROBE, kept gated/off) measured, per first-time texture upload, the frames
between nvnTextureInitialize / pool_flushed and the first upload_packaged. Flight run
(/tmp/spaceanimals-lead-probe.av8ytT):
- 100% of first-upload textures have init_lead <= 1 frame; 74% zero; 73% of uploaded BYTES zero lead; max 1
  frame (~16.7 ms). The heaviest 44 MB texture: init_lead 0.
- flush_lead matched 0 of 23: the game never calls FlushMappedRange for these textures (tex audit "flushes: 0").
Textures are created and drawn just-in-time (0-1 frames). There is no lead time to pre-deswizzle and no flush
signal to trigger on. Both pillars of approach A fail empirically (confirms agy findings C3/Q3). The Class C
upload hitch is structural; any future mitigation must cut per-upload cost or overlap upload with other work,
not pre-warm ahead of the draw.

## agy adversarial review (Gemini 4 Neon) — verified against code, drove the decision
Full: /tmp/agy-async-upload-review.md. "Do not build as specified." Load-bearing claims confirmed:
GOB double-read (vk_render.cpp 3573-3575), tex_release dead on macOS (memory.cpp 1639), mem_decommit pin
lock gap (1736/1738), by_addr populated only at first draw (4835/5006), cause-3 recheck only for refs==0 (4307).

## Hardening landed (independent latent bugs, valid regardless of the async decision)
1. GOB single-read (C2, permanent-corruption fix): envoi_morceau_source now copies each 512 B GOB once into an
   alignas(64) stack buffer; deswizzle and hash both read the copy. Before, a guest write between the deswizzle
   read and the hash read put stale bytes in staging but hashed new bytes -> the draw-time hash gate passed
   forever (undetectable corruption). Output bytes unchanged in the absence of a concurrent write.
2. mem_decommit lock order (C1, crash fix): g_engage_lk is now taken EXCLUSIVE before snapshotting pins, and
   mem_epingler/mem_desepingler take g_engage_lk shared before g_epingle_mx (consistent order, no deadlock).
   Closes the gap where a concurrent pin landed after the snapshot and the page was remapped PROT_NONE under a
   reader (SIGSEGV). Also keeps the pin set stable across the mmap.

## Verification (after the final edit)
- macOS unittest suite: 142 OK (skipped=1) after GOB fix; memory subset 17 OK after lock fix.
- In-game RECOMP_TEX_AUDIT=10 flight run: 0 stale across 25 audit windows; 8 snapshots render; 4957 frames.
- Lock-fix flight run (/tmp/spaceanimals-g4-classc-baseline.KWRrwY): 4245 frames advancing through scene loads
  (1545 MB uploads); no crash / DEVICE_LOST / panic / deadlock. Perf deltas vs other runs are scene
  nondeterminism (this run reached heavier gameplay), not a lock-fix regression.

## Still open (owner)
Class C remains a real ~100-150 ms worst-frame upload hitch with no viable pre-warm path. Options if pursued:
reduce per-upload CPU (the source eparse/mem_valid is ~44% of upload CPU), or overlap upload with game-thread
load. The barrier micro-opt (95c5bfa) stays opt-in (no measured win). Approach A design retained for reference.