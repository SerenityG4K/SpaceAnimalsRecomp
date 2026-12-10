# Class C scoped-upload-barrier A/B — result (negative) + async path forward

Date: 2026-12-08. Host: Apple M2 Pro, 32 GB, MoltenVK (homebrew), 1080p/60, borderless.

> **Correction 2026-12-10 (spawn path):** absolute fps / interval ms below were measured via **direct
> spawn**, which macOS timer-coalesces to ~half fps with inflated intervals. Via LaunchServices the
> same scenes run ~60 fps. The baseline-vs-fast **relative** A/B (same spawn mode both arms) remains
> valid; absolute figures are throttled-spawn lower bounds. See recomp/DARWIN-DEFERRED.md §9.
Change under test: commit 95c5bfa, opt-in `RECOMP_FAST_UPLOAD_BARRIER=1` → `barrier_upload()`
(TRANSFER→shader scoped barrier) instead of `barrier_all()` after `vkCmdCopyBufferToImage`
in `upload_packaged` (vk_render.cpp ~3361, ~4527).

## Method
`/tmp/spaceanimals-g4-classc-ab.sh baseline|fast`: flight keyscript (reaches flight gameplay),
RECOMP_PERF + snapshots every 600 frames + frame CSV, ~120 s each, run sequentially.
Analyzer `/tmp/spaceanimals-classc-analyze.py` extracts the perf line
`texture uploads: N (X MB) … worst frame Y ms` (CPU upload cost), interval/GPU distributions,
hitch counts. Evidence dirs: baseline.CiDhbP, fast.Iud6Km (under /tmp).

## Numbers
| metric | baseline | fast |
|---|---|---|
| frames | 5781 | 5032 |
| upload worst-frame ms (max) | 154.5 | 194.0 |
| upload worst-frame p90 | 132.1 | 67.6 |
| interval ms max | 940.7 | 969.7 |
| interval p99 / p95 | 53.4 / 35.2 | 94.2 / 59.1 |
| frames >100 ms / >50 ms | 6 / 72 | 31 / 353 |
| GPU ms max | 78.3 | 51.5 |
| GPU >16.67 ms frames | 728/5757 | 320/4917 |
| stale textures / re-uploads / missing shaders | 0 / 0 / 0 | 0 / 0 / 0 |

## Why this is NOT a win (and not a fair single-run comparison)
1. **The hitch is CPU deswizzle, not GPU barrier scope.** `worst frame upload ms` measures the
   CPU-side `upload_packaged` (source/deswizzle/copy/hash). The deswizzle runs synchronously on the
   GPU-translation thread via the worker pool and blocks submission. A scoped GPU barrier changes
   only encoder-break behavior; it cannot reduce that CPU cost. The Barrier op itself is ~0.005 ms/frame.
2. **Scene nondeterminism dominates the aggregates.** The two runs reached different scenes at the
   same frame index (frame 600: baseline=title menu, fast=Lylat cinematic; fast entered the heavy
   tutorial cutscene ~579 draws/frame earlier). The higher fast hitch counts reflect a heavier scene
   mix, not the barrier. In comparable early windows GPU busy/syncs are near-identical
   (frame 600: 11.84/10.84 vs 11.74/10.94 ms/frame).
3. **Correctness preserved:** 0 stale, 0 re-uploads, 0 missing shaders; scenes render valid. The scoped
   barrier does not corrupt texture visibility.

## Decision
- Keep 95c5bfa as **opt-in** (harmless; may reduce encoder breaks on drivers where a full barrier
  flushes). Do **not** default it on or claim a perf win on this M2 Pro/MoltenVK setup — unproven.
- The real Class C remedy is **async deswizzle + flush pre-warm (approach A)**, designed in
  `docs/plans/async-texture-upload.md`: take the deswizzle off the draw's critical path (pre-deswizzle
  on `pool_flushed` into a staging cache keyed by (addr, content hash); async queue engine; no pop-in).
  That targets the actual CPU bottleneck this A/B exposed.

## Gameplay reach (honest)
Blind keyscripts did not reach shooting: the gameplay run's late snapshots (frames 7800/10200) are the
CONTROLS menu (PLUS pulses toggled options). The flight keyscript reaches flight gameplay and was used
for the perf A/B. Alternate routes/credits remain not-reached (see g4/g5 reports).