# Measurement protocol — macOS Metal performance program (draft v0.9, freezes at T17)

**Status:** DRAFT accumulating evidence; frozen when T16 noise floor and T5 calibration tables are complete.
**Canonical harness:** `work/perf/canon.ks` via `work/perf/arm.py`; scene classes boot/title/cutscene/heavy
by 100-frame median-passes windows (boundaries <20 / 20–40 / 41–200 / >200).

## 1. Frozen conditions for comparable runs

- Launch through `arm.py` only (LaunchServices path; direct launches get ~30 fps pacing — never comparable).
- One game instance at a time (arm.py refuses otherwise).
- Record in every row (automatic): git rev, binary sha256, keyscript+save sha256, driver evidence
  (vkcap device line — MoltenVK driverVersion 10402 = 1.4.2), resolution, env overrides, macOS version.
- **Render scale does not confound CPU-side metrics** (proven: sweep doc — cost is resolution-independent)
  but is frozen per experiment family anyway for gpu_ms comparability.
- Thermal state is a real confound: interleave arms (A/B/A/B), never run all A then all B.
- Wallclock is NOT frame time: frame ids and wallclock positions are never scene identity.
  Keyscript replay is frame-deterministic for the boot/title/cutscene-skip prefix (proven:
  frame-identical segment boundaries across independent runs).

## 2. Metrics and regime definitions

- Primary: `submit_call_ms`, `interval_ms`, `gpu_ms` — median/p90/p99 per scene segment.
- Workload signature (scene matching only, never a perf metric): `passes`, `desc_writes`,
  `desc_allocs`, `dispatches`, `copies`.
- **Regime occupancy:** fraction of segment frames with `submit_call_ms > 8` (fast/congested boundary
  per fif3 analysis); slow-frame fraction with `interval_ms > 25`. Report per segment.
- Bad-tail metrics: entries/dwell into regime per run when comparing tail-elimination claims.
- gpu/interval ratio: pipe saturation indicator; ≈1.0 in heavy means GPU-elapsed dominates.

## 3. Experiment design

- Counterbalanced interleaved A/B arms; sample cap predeclared; minimum heavy-segment coverage
  per arm: ≥1,500 heavy frames (canon.ks duration ≥110 s yields ~2,000–2,300).
- Verdict classes: adopt / reject / **inconclusive** (when dispersion overlaps effect size).

## 4. Calibration (T5) — evidence accumulated

| config | evidence | columns shifted |
|---|---|---|
| default sync submits | rs100 arm | reference: heavy interval 33.4 / submit 31.4 / gpu 33.1 |
| `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` | sq0rs100 arm | **submit_call → 0.00 everywhere (env var proven live); interval/gpu UNCHANGED (33.4)** — encode moved to MoltenVK's GCD thread, throughput identical: frames were already pipelined via fif3, the GPU-elapsed floor is the bottleneck, NOT main-thread CPU. p99 slightly worse (55.9 vs 54.0). regime marker `submit>8ms` becomes useless under async configs — regime definitions are sync-mode-specific |
| `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` | prefillrs100 arm | **heavy interval 33.4→16.66 ms (2×), workload identical; gpu_ms reads 0.00 (timestamps don't survive prefill — hazard 5); output BROKEN — RT-level black (G0 verdict)** — the consult's no-op prediction was empirically wrong on MoltenVK 1.4.2: the env override does encode at record time |
| render scale 100 vs 67 | sweep doc | gpu/interval/submit all ×0.93 — resolution-independent cost confirmed |

(superseded — original 4a verdicts were falsified by the prefill experiment; see 4a-revised below)

## 5. Measurement hazards and exclusions (accumulated)

1. Concurrent worktree mutation: binary sha256 in the row is the exact image that ran — arms
   across a rebuild boundary are never comparable without re-baselining.
2. The skip-transition "boot" extra segment (dark frames f1402-1801) is an artifact of the skip,
   not a real boot — exclude from scene-class statistics comparisons.
3. Cutscene content is input-independent but its length varies with skip timing; only compare
   heavy segments for optimization verdicts, cutscene/title for regime characterization.
4. `RECOMP_PERF=1` pacing-distortion caveat is Linux-slow-clock-specific; macOS clock reads ~16 ns
   — documented non-issue on this platform (arm.py comment).
5. **gpu_ms attribution breaks under prefill encoding** (gpu_ms reads 0.00, gpu_frame lag mode
   -6176): GPU timestamps do not survive prefilled command buffers. gpu_ms columns are void in
   any prefill arm — compare intervals and workload columns only.
6. **Occluded-window OS screenshots capture black** even when rendering is healthy — never use
   window screenshots as a correctness oracle. Render truth comes from `RECOMP_RT_SNAPSHOT`
   readbacks only.

## 4a-revised. Calibration verdicts — CORRECTED after prefill experiment (2026-12-18)

The prefill experiment falsified verdicts 1-2 as originally written. Corrected verdicts:

1. ~~The GPU-elapsed frame time is the floor~~ → **REVISED: the 33 ms heavy-frame floor was an
   ENCODING-TIMING serialization artifact, not GPU-intrinsic.** With
   `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` (encode at record time instead of submit time),
   heavy intervals drop to **16.66 ms with identical workload** (454 passes, 3,753 desc_writes,
   2 submits). Real GPU work is plausibly ≤16 ms; the GPU was starving between encode bursts.
2. ~~CPU-side optimization cannot improve throughput~~ → **REVISED: CPU-side encode architecture
   IS the bottleneck** — but not the part sq0 tested. Moving the same encode work to a GCD thread
   (async submits) changed nothing because total encode work and its serialization are unchanged;
   eliminating the deferred-encoding pattern itself (prefill) doubles throughput. The encode cost
   is structural: 832 desc_allocs + 3,702 desc_writes + 585-966 desc_binds per frame, encoded
   synchronously inside 2 submit calls that occupy 31-33 ms of the 33 ms frame.
3. **Prefill output is BROKEN (G0 verdict)**: `UpdateAfterBind` + record-time encoding captures
   stale/incomplete argument buffers. Frame-2050 RT A/B: reference 47 valid captures, prefill
   exactly 1 black capture. The speed is real, the output is wrong — this is exactly why MoltenVK
   force-disables prefill when UpdateAfterBind is enabled. **The descriptor architecture rework
   (P2) is what makes the 2× prize collectible.**
4. Resolution-independence of the floor (scale sweep) remains VALID — but it never meant
   "GPU-bound in a fixed way"; it meant the serialization bubbles dominate at every resolution,
   consistent with the encode-timing artifact reading.
5. sq0 (async submits) is neither a win nor harmful — diagnostic value only: it proved the cost
   is not where the encode executes but WHEN it executes relative to GPU hunger.
6. Regime markers `submit>8ms` are sync-mode-specific; under async or prefill configs the
   boundary must be re-derived or regime occupancy compared within-config only.
