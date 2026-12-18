# P0 — First heavy-regime trace analysis (holda2 run, 2026-12-16/18)

Evidence source: `work/perf/holda2-trace.csv` (8,428 frames, 252.9 s wallclock, schema v1)
plus `recomp/build/full/recomp_run.log` of the same run.
Harness: `work/perf/holda2.ks`, save `work/dbgtest/save_game_data.save`, launched via
`lancer_macos.py` (LaunchServices, precise timers), 1080p virtual display 2580×1080, internal scale 85%.

## 1. Scene segmentation (passes median per 100-frame window)

| frames | scene | passes | desc_writes | interval ms | submit_call ms |
|---|---|---|---|---|---|
| f2–400 | boot | 13 | 15 | 16.5 | 0.2 |
| f400–1300 | title | 28 | ~120 | 16.5 | 0.8 |
| f1300–~6200 | intro cutscene | 46–69 | 1,000–7,600 (spikes to **21,438**) | 17–43 | **18–40 sustained** |
| f6204–7900 | post-input cutscene tail | 55–68 | ~2,000–9,000 | 31–38 | 22–35 |
| **f7902+** | **heavy gameplay-class scene** | **467–469** | ~5,800–6,500 | **52–54** | **48–50** |

Keyscript input coverage ended at t=175 s ≈ f6203. The heavy scene begins at f7902 ≈ t=224 s,
~50 s after inputs stop: it is reached by letting the cutscene finish, with no input needed.
**Input-free capture of the heaviest known content is therefore possible** — the harness can
measure the worst case deterministically by idling through the cutscene.

## 2. The heavy regime decomposition (f7900–8300, medians)

```
interval 53.2 ms = submit_call 49.5 ms + acquire 0 + present 0 + gpu_wait 0 + other 3.6 ms
gpu_ms 53.2  |  passes 468  |  desc_writes 5,783  |  desc_allocs 1,174  |  submits 2 (1 mid-frame)
submit/interval ratio = 0.93 — the main thread is inside vkQueueSubmit 93% of frame time.
submit p50 49.5 / p90 54.9 / p99 66.5 / max 1,040.6 (one compile-class outlier)
gpu_ms  p50 53.2 / p90 57.6 / max 67.8
```

## 3. Compile-storm vs congestion — VERDICT: congestion, not compiles

The pipeline cache is warm and this build already has the parallel batch compiler:
the entire run logged exactly **two** batch compiles — t=164.8 s (5 pipelines, 56 ms) and
t=185.5 s (3 pipelines, 63 ms). Against ~7,000 frames with submit_call medians of 20–50 ms
sustained across minutes, compile transients explain nothing. The cost is structural.

## 4. Why vkQueueSubmit is the whole frame — the MoltenVK deferred-encoding model

MoltenVK encodes Metal commands lazily at queue-submit time. Therefore `submit_call_ms` is not
a wait — it is the frame's entire Metal encoding cost running on the main thread inside one call:
command translation + **descriptor→argument-buffer encoding** + driver validation.
Corroborating evidence: desc_writes per frame scales with scene complexity (120 title →
5,800 heavy, spikes 21,438), and submit_call scales with it in lockstep.

## 5. GPU-side question — genuinely busy or measurement artifact?

gpu_ms ≈ interval ≈ 53 ms in heavy. A committed Metal command buffer executes densely, so the
GPU genuinely needs ~53 ms for this frame's work at 2580×1080×85% internal — OR the frame's GPU
work is inflated by serialization inside the frame itself (barrier flushes between passes,
copy passes, fog chain). The triage reference (8.6 ms at scale 100) came from much lighter content,
so no regression is implied — but the heavy scene is GPU-expensive far beyond expectation for
its art style either way. **Discriminator experiment for P1: render_scale sweep on the canonical
heavy scene — if gpu_ms scales with resolution, fragment work dominates; if it stays flat,
intra-frame serialization dominates.**

## 6. Input harness findings (fixed)

- Original `holda.ks` pressed A once at t=3 s — consumed during boot before the title exists;
  a held button never retriggers. The game sat at the title for the entire original trace.
- `holda2.ks` (A-press pairs t=6–18 + cutscene-advance pairs t=24–48 + stick wiggles t=24–175)
  verified working: passes jump to 46–69 with variance; cutscene visually confirmed.
- Wallclock-vs-frame drift is real under congestion: at t=175 s only f6203 had elapsed
  (~59 % of ideal 60 fps progress). Input timing for gameplay coverage must be planned against
  wallclock measurements of the actual scene flow, or the harness must skip the cutscene
  (skip input unknown — needs research) or use a save deeper in a mission.

## 7. Optimization targets confirmed by this evidence (feeds P1/P2)

1. **Descriptor write explosion** — 5,800 median / 21,438 spike writes per frame. Caching,
   dedup, or restructuring descriptor usage is the single largest CPU-side lever.
2. **Submission architecture** — everything encoded on the main thread inside vkQueueSubmit.
   Parallel encoding (multiple threads/command buffers) or reducing per-frame encoding volume.
3. **GPU cost structure** — 53 ms/frame at 1080p-internal is extreme for the art style;
   Metal-specific pipeline work (the owner's priority) targets exactly this.
4. The one-second submit outlier (p99 66.5, max 1,040.6) — rare catastrophic stalls worth
   their own hunt once the structural cost is down.
