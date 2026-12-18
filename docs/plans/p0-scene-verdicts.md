# P0 WS2 verdicts — T6 landmarks, T7 canonical scene, T9 bad-regime proof

**Date:** 2026-12-18 · **Evidence:** `work/perf/holda2-trace.csv` (8,428 frames, schema v1),
`docs/plans/p0-first-heavy-trace-analysis.md` (run conditions + decomposition).

## T6 — Landmark decision: signature-matched scenes

The game exposes no usable semantic mission state: no mission id / checkpoint / in-mission timer
surfaces in logs or in the host runtime's accessible state, and the guest memory layout is not
stable enough across builds to serve as a measurement contract. **Decision: workload-signature
scene matching.** The pass-count classes are sharply separated (13 / 28 / 46–69 / 467 median —
no overlap between adjacent classes), stable across minutes of runtime, and monotonic in scene
complexity, so a per-100-frame-window median-pass classifier is robust. Frame ids and wallclock
positions are never scene identity (wallclock drift under congestion measured: 8,428 frames in
252.9 s = 59 % of ideal 60 fps progress). Implemented in `work/perf/arm.py` analysis (T8).

## T7 — Canonical scene: validated, heaviness verdict INCLUDED

Per-segment statistics (medians unless noted; reg% = fraction of frames with submit_call>8 ms;
sl% = fraction with interval>25 ms):

| segment | frames | passes | desc_writes | iv p50 | iv p99 | submit p50 | submit p99 | gpu p50 | reg% | sl% |
|---|---|---|---|---|---|---|---|---|---|---|
| boot | 400 | 13 | 15 | 16.5 | 24.3 | 0.2 | 8.6 | 6.0 | 1.5 | 0.8 |
| title | 900 | 28 | 123 | 16.6 | 25.5 | 0.9 | 23.0 | 10.6 | 4.3 | 1.1 |
| cutscene | 6,600 | 58 | 2,797 | 30.5 | 51.0 | 26.6 | 48.2 | 30.8 | **96.1** | 70.9 |
| **heavy** | 500 | **467** | **5,783** | **53.1** | 82.9 | **49.4** | 66.5 | 52.9 | **98.6** | **98.2** |

**Verdicts:**
1. **Heaviness: the harness reaches the heaviest known content class.** 467-passes frames match
   the ~478-draw heavy scenes documented in DARWIN-DEFERRED.md for gameplay. No heavier candidate
   is needed; the natural flow already ends there.
2. **Canonical scene = the natural flow**: boot → title → A-press start → intro cutscene →
   heavy gameplay, all reached deterministically with the minimal keyscript (early A presses only).
   The heavy segment needs NO input — it begins when the cutscene finishes (~t=224 s wallclock
   in reference conditions). Input-covered gameplay remains desirable for realism but is not
   required for renderer-cost measurement: submission/descriptor costs are input-independent.
3. **The cutscene itself is already a bad-regime scene** (96 % regime occupancy): the program
   does not need to reach gameplay to measure pathological submission cost — but the heavy
   segment is strictly worse and is the canonical optimization target.
4. Caveat documented: the intro cutscene costs ~3.5 minutes of wallclock per run before the
   heavy segment begins. A cutscene-skip input or a post-intro save would shorten every future
   measurement; worth one timeboxed investigation, not a blocker.

## T9 — Bad-regime reachability: PROVEN

Regime marker per the fif3 analysis: submit_call_ms sustained above single-digit milliseconds.
In reference config (fif3 build, warm pipeline cache, LaunchServices launch):

- heavy segment: reg% = **98.6 %** of frames, submit p50 49.4 ms, interval p50 53.1 ms —
  the bad "tail" is the body of the distribution in real content, occupancy ≈ 1.
- Only two batch shader compiles in the whole run (t=164.8 s, t=185.5 s; 56/63 ms) — compile
  transients cannot explain minutes of sustained cost. This is structural congestion.
- Therefore tail-elimination claims ARE testable: any P1/P2 optimization that works must move
  reg% and submit p50/p99 in the heavy segment measurably; a result that only moves the title
  segment is definitionally insufficient.

## gpu_ms ≈ interval_ms in both degraded regimes — open interpretation, flagged for P1

gpu p50 tracks interval p50 almost exactly in cutscene (30.8 vs 30.5) and heavy (52.9 vs 53.1).
A committed Metal command buffer executes densely, so either the GPU truly needs that long, or
intra-frame serialization (the end_render `barrier_all` pattern — 18 call sites emitting
all-stages barriers) inflates GPU elapsed time with pipeline-drain bubbles. The discriminator
experiment (render_scale sweep isolating fragment-bound work) is part of P1. Both readings
are optimization targets; neither blocks measurement.
