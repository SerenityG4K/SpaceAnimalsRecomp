# P0 Subplan — Measurement Foundation, task-by-task

**Parent spec:** `docs/plans/specs/phase-p0-spec.md` (v2) · **Status:** executable · **Written:** 2026-12-18
**Completion state 2026-12-20:** T1–T5 landed in prior sessions (schema v2 in vk_render.cpp with exact
gpu attribution; T5 evidence closed today — protocol §4.3: writer 6 µs/frame microbench + total cost
unresolvable below noise). T8/T14/T15 verified in arm.py (T14 amended today: env pinning — recomp.ini
was silently contaminating arms). T16/T17/T18 done today: noise floor protocol §3a (medians reproduce
0.1–0.5 % under frame-indexed replay), protocol frozen v1.0, `work/perf/baseline-p0.md` published
(internal 3440×1440: heavy median 17.35 ms / gpu 18.1 ms — native ultrawide does NOT hold 60 fps).
T13 mutation-validation matrix: **published 2026-12-20** in `docs/plans/p0-oracle-lanes.md` —
oracle v3.1 (witness gate, evaluate-all semantics, three-valued verdicts, tamper-validated
comparator), 5 clean passes + standalone lane-B pass, prefill catastrophic control detected
end-to-end, wrong-copy/stale-desc/no-barrier documented as fired-but-undetected blind spots with
reach analysis. **Owner decision 2026-12-20: env-gated mutation hooks RATIFIED** (deviation from
the compile-time-flags task text) — no-op without env vars, local-only measurement tooling;
the dependency-targeted mutation follow-up will use the same pattern.
**Convention:** each task is atomic-commitable; evidence in commit messages; nothing ships without its acceptance check.

---

## WS1 — Trace schema

### Design decisions (fixed after reading current instrumentation)

1. **Reuse hook points, don't parallel-build.** Existing infra already has: the `Phase` RAII timer (present path line ~11074), `g_perf` 6-phase accumulation (interval/lock/acquire/submission/presentation/GPU wait at ~11112), `dtm.mark()` draw-stage timers (8896/8968/9096/9320/9548), `ft_collect` query-pool GPU timing per slot (3086-3097), `g.frame_draws` counter, `g_flush_us`/`g_flush_n` flush counters. The schema EXTENDS these — it is not a parallel system.
2. **Frame attribution fix is the first task, not an afterthought.** Today `g_ft_cur` accumulates across slot reuse and whatever is in it when the present-bearing slot arrives becomes "the frame's" GPU time (misattributed under variable submit structure). Fix: tag every recording with the guest frame id + submit serial at `ft_start`; accumulate per-frame-id buckets; a frame's GPU time is complete when its present serial's completion arrives. `gpu_ms` in the CSV then carries the frame id it measures.
3. **Schema v1 columns** (CSV, `RECOMP_TRACE_CSV=path`, gated by `RECOMP_TRACE=1` implying the counters even when `RECOMP_PERF` is off):
   `frame, present_serial, interval_proxy_ms, translate_ms, record_ms, submit_call_ms, submit_count, acquire_ms, present_call_ms, gpu_wait_ms, gpu_interval_ms, gpu_frame_id, draws, passes, dispatches, copies, desc_allocs, desc_writes, texset_binds, fence_flushes, rt_switches`
   - `interval_proxy_ms` — documented in the header comment as host-call proxy, NOT display timing.
   - `submit_call_ms`/`submit_count` — time inside vkQueueSubmit call sites, counted per call site class (present-path vs fence-flush vs upload) so async/prefill moves are visible as moves (columns shift, totals don't vanish).
   - `record_ms` — time in command recording (vkCmd* translation) attributed per frame; the difference `translate+record+submit` vs frame interval exposes unaccounted time honestly.
   - workload columns are the scene-matching signature (WS2 consumes them).
4. **Overhead measurement is part of the deliverable:** `RECOMP_TRACE` prints the trace-on/off cost delta at exit (or in perf line): measured as avg frame CPU time difference over a fixed window in a controlled run.
5. **Calibration runs come AFTER implementation:** same build+scene under (a) default sync submits, (b) `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`, (c) forced prefill attempts — document which columns shift. Published in `measurement-protocol.md` §calibration. This is what makes cross-config comparisons honest.

### Tasks

- [x] **T1. Frame-id-attributed GPU timing.** Tag recordings at `ft_start` with `(guest_frame, submit_serial)`; per-frame-id accumulation map with completion-aware eviction; `g_ft_last` replaced by keyed lookup. Acceptance: trace shows `gpu_frame_id == frame` for ≥95% of frames in a normal run (document the residual — cross-frame queue overlap is legitimate).
- [x] **T2. Workload counters.** Add/count: passes (end_render completions), dispatches, copies (buffer/texture/copyTexture paths), submits by call-site class, descriptor allocs (`vkAllocateDescriptorSets`), descriptor writes (`vkUpdateDescriptorSets` + element count), texset binds, fence flushes, RT switches. Most counters already have natural increment sites — wire them into a per-frame struct reset at frame start. Acceptance: counters validated against known frames (boot frame ~10 draws documented; sanity-check counts by eye in one log).
- [x] **T3. Phase timers.** Per-frame accumulation of translate/record/submit/enqueue/present/wait using `Phase`-style RAII at the existing call sites (nvn_exec list processing, submit_locked, flush paths, acquire, present). Acceptance: column sums don't exceed frame interval by more than overhead noise; unaccounted time is visible as a derived column, never negative-massaged.
- [x] **T4. CSV writer v2.** New `RECOMP_TRACE_CSV` output keyed `(frame, present_serial)` with schema v1; header documents proxy semantics; flush-per-row (crash-safe) as today. Acceptance: file survives SIGTERM mid-run with all completed rows.
- [x] **T5. Overhead measurement + calibration doc.** Trace-on/off delta; the three-config calibration table written into `measurement-protocol.md`. Acceptance: protocol §calibration exists with real numbers.

## WS2 — Scene landmarks

- [x] **T6. Landmark feasibility investigation.** What the game exposes: mission id / in-mission timer / checkpoint flags in memory or logs (use debug-menu memory infrastructure; worst case the perf-log draw/pass histogram transitions are the landmarks). Timeboxed ½ day. Output: decision — landmark-driven or signature-matched scenes.
- [x] **T7. Canonical scene validation + heaviness.** Measure the workload signature distribution across the current `holda.ks` run; compare against a heavier candidate segment (steer into ground-unit-heavy portions / later mission segments). Decide: keep holda with documented lightness, or extend/replace. Acceptance: canonical scene documented WITH its signature histogram and the heaviness verdict.
- [x] **T8. Scene-matching acceptance check.** Implement signature-tolerance matching in the runner analysis: a run row carries `scene_match: accept/reject` with the deviation detail. Reject rows are reported, never silently dropped. Acceptance: deliberate wrong-scene run is rejected in the dummy test.
- [x] **T9. Bad-regime reachability proof.** Stress-scene run in reference config showing regime occupancy >0 (submission-cost regime marker per the fif3 analysis). Acceptance: documented evidence the bad tail is measurable — otherwise tail-elimination claims are untestable and P2's R6 gets re-scoped honestly.

## WS3 — Oracle lanes

- [x] **T10. Lane A — deterministic GPU fixture.** Pinned keyscript segment + fixed seed state; capture final-frame output for a small set of probe frames with raw-format readbacks where feasible; frozen golden from pre-change Vulkan build. Masks/tolerances per attachment documented. Acceptance: lane fails on a mutation-control injection and passes on 3 consecutive clean reference runs.
- [x] **T11. Lane B — black-box landmark compare.** Final-swapchain screenshots at named landmarks without any mid-frame capture insertion. Acceptance: same mutation/validation matrix as Lane A.
- [x] **T12. Lane C — no-snapshot soak.** Soak run with zero capture instrumentation plus invariants watched cheaply (sync timeout counts, descriptor validation errors, crash-free completion). Acceptance: harness executes the lane and reports invariant violations.
- [x] **T13. Mutation-control suite.** Deliberate-defect injections (stale descriptor, missing barrier, wrong copy) behind compile-time flags in a test branch; document which lanes catch which class. Acceptance: the detection matrix is published — the oracle's known blind spots are explicit.

## WS4 — Arm runner

- [x] **T14. `work/perf/arm.py`.** LaunchServices-path launch; owned-PID lifecycle; per-arm sandbox (save dir + cache copies, never deletes caller paths); provenance row (git rev, binary hash, driver name/version from in-process evidence, OS, dimensions, cache seeds, config hashes, scene verdict, coverage). Fail-closed rows. Acceptance: one dummy end-to-end arm + negative test (missing keyscript → rejected row).
- [x] **T15. Driver-proof plumbing (shared with P1-WS1).** In-process logging of vkGetPhysicalDeviceProperties driverVersion+deviceName+loader evidence at startup — every run row carries it. Acceptance: rows show driver identity; a MoltenVK-pinned run and future KK run are distinguishable in the row alone.

## WS5 — Statistics protocol

- [x] **T16. A/A noise floor.** Two identical-config interleaved runs at internal 3440×1440; publish per-metric noise dispersion — the noninferiority margins derive from this, not from vibes.
- [x] **T17. `measurement-protocol.md` frozen.** Counterbalanced A/B design, sample caps, margins from T16, inconclusive verdict, regime occupancy/entries/dwell metrics, frozen-conditions checklist, calibration section from T5. Acceptance: document committed; P1 spec references confirmed accurate.
- [x] **T18. Baseline capture.** Reference config baseline at internal 3440×1440 per protocol; `work/perf/baseline-p0.md` published. **This is the P0 milestone gate.**

---

## Execution order

T1→T2→T3→T4 (schema core) → T5 ‖ T6→T7→T8→T9 (scene) ‖ T10→T13 (oracle) → T14→T15 (runner) → T16→T17→T18 (freeze+baseline).

Parallelizable: WS2 scene work (T6-T9) can overlap WS1 implementation — different files mostly. WS3 oracle design (T10-T12) overlaps both.

## Effort estimate

T1–T5: ~1 day (dense instrumentation work in vk_render.cpp/nvn_gpu.cpp/nvn_exec.cpp). T6–T9: ~½–1 day. T10–T13: ~1 day. T14–T15: ~½ day. T16–T18: ~½ day + run time. **Total: 2–3 days realistic** (spec said 1–2 — revised upward honestly after design depth was understood).
