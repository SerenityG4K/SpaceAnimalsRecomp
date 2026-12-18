# Phase P0 Spec — Measurement Foundation (v2, review-integrated)

**Status:** DRAFT v2 pending owner review · **Effort:** 1–2 days · **Blocks:** all perf claims in P1–P4
**v2 changes:** integrates contrarian review findings 1, 6, 7, 20 (scene validity, trace schema, oracle perturbation, runner safety)

## Goal

A measurement system that can actually tell an optimization from a lucky run — under a bistable performance regime, wall-clock-indexed input, and instrumentation that today measures the wrong thing. Nothing in P1–P4 may claim a win without this foundation.

## Findings driving this spec (accepted)

- **F1:** `holda.ks` is wall-clock driven; frames 8200–12500 are not a scene identity. A slowdown shifts input phase vs game progression; two runs' "same frames" can be different work. Frames within a sticky run are not independent trials.
- **F6:** No current metric is encode CPU time: `commands` is elapsed time containing nested flushes/texture work/waits; `submission` wraps only the present-path submit; CSV `interval_ms` is a host-call proxy measured before `vkQueuePresentKHR`, not display timing; `gpu_ms` is keyed to a different completed frame. Async-submit and prefill configs move work OUT of the measured quantities — a config can "win" by hiding cost, not cutting it.
- **F7:** `RECOMP_RT_SNAPSHOT` is a perturbing oracle: `capture()` ends rendering, adds copies/barriers, silently skips some targets (giant depths, stencil-only, compressed, nonblittable), downsamples color to RGBA8, and matches host frame+op label rather than simulation state. It can mask the exact regressions the program creates — and pass vacuously.
- **F20:** A runner that "kills leftovers, wipes save dir" can destroy unrelated state; fresh save doesn't reset `pipelines.cache`/`pipelines.pso`/driver caches; direct-spawn launches behave differently from LaunchServices launches (proven); a dummy row proves nothing about cleanup or provenance.
- **Scene-heaviness doubt (found during triage):** the `holda.ks` gameplay segment shows a CONSTANT ~44 draws/frame in perf logs — far below the 500–3,000 of heavy scenes. The canonical scene may be measuring a light workload.

## Scope

### WS1 — Trace schema (code instrumentation, the core deliverable)
Implement a unified per-frame trace in the runtime, behind `RECOMP_TRACE=1` + `RECOMP_TRACE_CSV=<path>`:
- **Per-frame row keyed by guest frame id AND present serial**, with thread-attributed non-overlapping phases:
  - `translate_ms` — NVN command interpretation (nvn_exec) CPU time
  - `encode_submit_ms` — time inside `vkQueueSubmit`/`vkEndCommandBuffer` call sites, counted per call site with the config recorded (sync/async/prefill mode) so cross-config comparisons are honest about what moves where
  - `enqueue_wait_ms` — acquire/fence/vblank-wait decomposition
  - `gpu_interval_ms` — GPU completion interval keyed to the SAME frame id (fix the miskeyed `g_ft_last` attribution), with query validity/coverage flags
  - `present_proxy_ms` — labeled host-call interval proxy (NOT display timing — documented as proxy), plus drawable-queue latency as a separate observable
  - workload signature columns: draws, passes, dispatches, copies, submits, descriptor allocs, descriptor writes, texset binds, fence flushes (counters already exist or are cheap — this feeds scene matching)
- **Calibration requirement:** matched synchronous vs async vs prefill traces of the SAME build on the SAME scene, documenting exactly which phases shift where — published in the protocol doc before any optimization arm uses the schema.
- Instrumentation overhead measured and printed (trace-on vs trace-off frame cost delta).

### WS2 — Scene definition by landmark, not wall clock
- Identify the canonical scene by **mission + checkpoint/gamestate landmarks** observable in memory or logs (investigate what the game exposes: mission id, in-mission timer, checkpoint flags — the debug build menu infrastructure may help).
- Input script driven off those landmarks where feasible (event-indexed); where not feasible, define **workload signatures** (per-frame draws/passes/copies histograms) that a run must match within tolerance to be accepted, plus explicit reject reporting (no silent discarding of slow runs).
- **Heaviness validation:** the canonical scene must show heavy-scene workload numbers (hundreds of draws or the documented reason a lighter count still carries the pass/copy/dispatch structure — pass transitions and dispatches cost encode independent of draw count). If `holda.ks` gameplay is genuinely light, build a keyscript reaching a heavier segment (investigate: Corneria ground units / boss fights / transitions).
- **Bad-regime reachability:** prove the reference configuration actually enters the congested regime in at least one stress scenario (regime occupancy > 0), otherwise tail-elimination claims are untestable.

### WS3 — Oracle redesign (correctness, non-perturbing)
- **Lane A — deterministic GPU fixture:** exact-runtime fixture in the Gate-3 pattern: pinned input sequence, fixed seed, raw-format/mip/layer/aspect readbacks with per-attachment masks/tolerances, nonempty and path-fired assertions, explicit missing-capture failure. Pre-change Vulkan reference frozen as golden.
- **Lane B — black-box landmark comparison:** final-swapchain-image comparison at named scene landmarks, no mid-frame captures inserted. Tolerances documented for legitimate driver FP/TAA differences.
- **Lane C — no-snapshot soak:** gameplay runs with zero capture instrumentation — catches regressions the perturbing oracle hides, including nonvisual guest-sync corruption (timeouts, staging reuse).
- **Mutation controls:** prove the oracle detects deliberately injected defects (stale descriptor, wrong depth/copy, missing barrier) — a lane that can't fail on demand is theatre.

### WS4 — Arm runner (safety + provenance)
`work/perf/arm.py` — one command per arm:
- LaunchServices launch path matching how the owner actually plays; record launch method.
- Unique run sandbox per arm (save dir, cache copies); NEVER delete caller-selected paths; terminate only owned child PIDs/app instances — no name-based pkill.
- Provenance row per run: git commit/build id, binary hash, driver+version (proof-of-active-driver — see P1), OS/device, internal+output dimensions, refresh, cache seeds (pipelines.cache/pso copied or fresh — declared), input/config hashes, scene acceptance verdict, coverage sufficiency.
- **Fail closed:** missing/empty CSV/log, too-short coverage, or scene-signature mismatch → row rejected with reason, never silently compared.
- Dummy negative test: a deliberately broken config (missing keyscript) must produce a rejected row, not a pass.

### WS5 — Statistics protocol
`docs/plans/measurement-protocol.md` frozen:
- Interleaved A/A validation runs first (same config twice — quantifies pure noise); then counterbalanced randomized A/B blocks per arm at **internal 3440×1440** (the actual target).
- Predeclared: sample cap, minimum effective coverage, noninferiority margins per metric, and an explicit `inconclusive` verdict (not everything resolves).
- Report run-level effects + dispersion, **bad-regime occupancy/entries/dwell**, goodwin up, spike rates down. Frame-level data within a run is one trial, not thousands.
- Frozen conditions during comparisons: renderer settings, display/refresh, power/thermal state (no throttling transitions mid-compare), cache seeds, scene acceptance.

### Out of scope
- Any optimization itself (P1+). The schema/oracle/runner code is measurement infrastructure, not renderer behavior change.

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Trace schema landed | `RECOMP_TRACE` rows with all phase columns; calibration document showing what moves where under sync/async/prefill; overhead measured |
| R2 | Scene validation | canonical scene workload signature documented with heaviness evidence (or the heavier replacement script); bad-regime occupancy >0 proven in reference config stress run |
| R3 | Oracle lanes | A/B/C lanes operational; mutation-control tests show each lane fails on injected defects and passes on clean reference |
| R4 | Runner | `arm.py` end-to-end on one dummy arm producing a complete provenance row; negative test rejects; no unowned processes/deletions possible |
| R5 | Protocol frozen | measurement-protocol.md committed incl. A/A noise floor numbers; every P1–P4 acceptance criterion references it |
| R6 | Baseline | reference-config baseline table at internal 3440×1440, A/A-validated, published as `work/perf/baseline-p0.md` |

## Interfaces produced for later phases

- Trace schema + calibration — the ONLY valid encode-cost evidence for P2/P4 claims.
- Oracle lanes — the correctness gate for every behavior change.
- `arm.py` + protocol — the experiment infrastructure.
- Workload-signature matching — reused by P4's lane comparisons.
- **Handoff to P2:** the fence/descriptor counters needed in the trace overlap the ones P2 needs for its own validation — coordinate the schema once.

## Risks

1. **Landmark identification impossible** — the game may not expose clean mission/checkpoint state. Mitigation: workload-signature matching is the fallback and is built either way.
2. **Trace schema disturbs timing** — instrumentation overhead shifts the measured system. Mitigation: overhead measurement mandatory; keep schema lightweight (counters + existing timer sites); compare trace-off arms for final verdicts where overhead is non-negligible.
3. **Heavier scene unreachable by script** — on-rails sections may cap workload. Mitigation: document actual ceiling; use pass/copy/dispatch structure as the cost proxy, not draws alone.
4. **A/A noise too large for noninferiority** — if identical configs differ beyond margins, no optimization can ever be proven. Mitigation: that's a finding in itself — then the program must target effects larger than the noise floor, stated honestly in the protocol.

## Open questions

*None at spec time — landmark feasibility and noise floor are execution-time findings.*
