# Class C: per-upload CPU cut (always-on) + overlap-upload opt-in toggle

Date: 2026-12-08. Host: Apple M2 Pro / stock MoltenVK. Follows async-texture-upload.md (approach A ruled out)
and the agy (Gemini 4 Neon) reviews /tmp/agy-perupload-review.md + /tmp/agy-overlap-design.md.

## 1. mem_ensure() shared-lock fast path — ALWAYS ON (the primary win)
Finding (agy, verified): the "source" step of upload_packaged swung 116x (15 -> 1749 us/tex), 20x on the same
scene. Cause: ipc.cpp:170-172 calls mem_ensure() on EVERY IPC request buffer; mem_ensure() had no
already-committed fast path — it took g_engage_lk EXCLUSIVE + an XNU mprotect() (vm_map write lock + cross-core
TLB shootdowns) every call, blocking the gpu thread's mem_valid() (shared). That contention was the 26-84 ms
source stall, not hashing.
Fix (memory.cpp): engage_couvre() helper; mem_ensure() checks coverage under a shared_lock and returns early
when already committed (no syscall, no exclusive lock); upgrades to unique_lock + re-checks before mprotect.
VB_VRAM (PROT_READ pages kept in g_engage) is Windows-only (vbv_actif() false on macOS/Linux), so this
macOS/Linux fast path needs no guard. Coverage checked at 4 KB canonical [a,b), not 16 KB host pages. (An
initial settings()-based guard broke the standalone test probes' link — settings.cpp isn't linked there;
removed since VB_VRAM is inactive on this path. Suite back to 142 OK.)
Correctness: memory subset 17 OK; full suite green; in-game RECOMP_TEX_AUDIT=10 0 stale.

## 2. overlap_upload — OPT-IN toggle (experimental, for owner testing)
UI: in-game menu (F1) > Graphics > "Texture upload (test)" / "Envoi textures (essai)" (macOS only). Persisted
to recomp.ini [performance] overlap_upload; env RECOMP_OVERLAP_UPLOAD overrides; RECOMP_OVERLAP_MB sets the
chunk threshold (default 128). Applies immediately (settings_vivants), read per upload.
Mechanism (vk_render.cpp borner_transit, between draws only): when overlap_upload && g.async and staging
>= 128 MB, submit_locked("upload overlap") (async, NO wait) + free_done_staging(), so the GPU copies earlier
chunks while the CPU deswizzles later ones, instead of one big batch submitted at frame end. Uses the existing
6-slot async partial-submission ring; never mid-draw; the 768 MB flush backstop still applies.
Why not background deswizzle: the lead-time probe proved textures are created+drawn within 0-1 frames with no
flush signal, so pre-draw background deswizzle cannot hide the bulk cost without pop-in (rejected).

### A/B (hold-A keyscript reaches mission load; ov2-off.ou3vqd vs ov2-on.KcbP6T)
- Correctness: 0 stale both; snapshots render. SAFE.
- Overlap fired sparingly (partial submissions sum ~0.1): only the rare heavy-bulk frames reach 128 MB between
  draws. GPU max 184 -> 81 ms in this pair (chunked submission hides the GPU copy tail), but upload worst-frame
  CPU 141 -> 195 ms (shared-bandwidth contention) and interval p99 109 -> 103 ms. Scene nondeterminism confounds
  aggregates; no clean net wall-clock win demonstrated.
- Verdict: experimental, inconclusive. Kept because the owner asked for a toggle to test; NOT default-on. If
  further testing shows no win, remove the toggle (agy's criterion). The mem_ensure cut (#1) is the guaranteed
  improvement and ships unconditionally.

## Verification (after final edits)
- Full macOS suite 142 OK (1 skip); memory subset 17 OK.
- In-game RECOMP_TEX_AUDIT=10: 0 stale across runs (mem_ensure + overlap).
- Overlap A/B: 0 stale, renders valid; perf inconclusive (documented above).

## Still open
Class C worst-frame upload hitch remains (~100-200 ms on heavy scene loads); CPU ceiling ~50-80 ms under heavy
concurrent 3D (agy). Below that needs GPU compute deswizzle (residency-commit caveats) — future work. The
mem_ensure fast path removes the IPC mprotect storm; the overlap toggle is an experiment for the owner.