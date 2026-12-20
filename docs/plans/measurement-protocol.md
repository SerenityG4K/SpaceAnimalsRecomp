# Measurement protocol — macOS Metal performance program (v1.0, FROZEN 2026-12-20, T17)

**Status:** FROZEN. Noise floor measured (T16), instrumentation overhead bounded (T5), calibration
complete. Every optimization verdict in P1–P4 references this document; changing it requires the
same rigor as changing an oracle lane.
**Canonical harness:** `work/perf/canon.ks` (wallclock) or `canon-frame.ks` (frame-indexed) via
`work/perf/arm.py`; scene classes boot/title/cutscene/heavy by 100-frame-window median `desc_writes`
(band boundaries in arm.py `CANONICAL` — the retired passes-based classifier mis-filed merged
gameplay; desc_writes is renderer-structure-independent).

## 1. Frozen conditions for comparable runs

- Launch through `arm.py` only (LaunchServices path; direct launches get ~30 fps pacing — never comparable).
- One game instance at a time (arm.py refuses otherwise).
- Recorded in every row (automatic): git rev, binary sha256, keyscript+save sha256, driver evidence
  (vkcap device line), resolution, env pins+overrides, macOS version, save/cache sandbox provenance.
- **Env pins (arm.py `PINNED_CONFIG`, T14 amendment 2026-12-20):** render_scale=100, native_res=true,
  fast_rendering=true, frame_pacing=true, fp16=true, overlap_upload=true, optimal_layouts=true,
  volumetric_fog=true. Before pinning, the shared `recomp.ini` silently contaminated every arm
  (render_scale was found at 85 mid-program). `--env` overrides still win for deliberate arms;
  an arm varying a pin must say so in its label/notes.
- **Render scale does not confound CPU-side metrics** (proven: sweep doc — cost is
  resolution-independent) but is frozen anyway for gpu_ms comparability.
- Thermal state is a real confound: interleave arms (A/B/A/B), never run all A then all B.
- Wallclock is NOT frame time: frame ids and wallclock positions are never scene identity.
  `canon-frame.ks` replay is frame-deterministic for the boot/title/cutscene-skip prefix (proven:
  frame-identical segment boundaries across independent runs).

## 2. Metrics and regime definitions

- Primary: `submit_call_ms`, `interval_ms`, `gpu_ms` — median/p90/p99 per scene segment.
- Workload signature (scene matching only, never a perf metric): `desc_writes`, `passes`,
  `desc_allocs`, `dispatches`, `copies`.
- **Regime occupancy:** fraction of segment frames with `submit_call_ms > 8` (fast/congested boundary
  per fif3 analysis); slow-frame fraction with `interval_ms > 25`. Report per segment.
- Bad-tail metrics: entries/dwell into regime per run when comparing tail-elimination claims.
- gpu/interval ratio: pipe saturation indicator; ≈1.0 in heavy means GPU-elapsed dominates.

## 3. Experiment design

- Counterbalanced interleaved A/B arms; sample cap predeclared per experiment; minimum heavy-segment
  coverage per arm: **≥1,500 heavy frames** (canon duration ≥110–120 s yields ~2,000–4,100 depending
  on pacing).
- Verdict classes: adopt / reject / **inconclusive** (when dispersion overlaps effect size).
- Frame-level data within a run is ONE trial, not thousands. Report run-level effects + dispersion.

## 3a. Noise floor (T16, measured 2026-12-20, binary 72af1c3, internal 3440×1440 rs100,
frame-indexed `canon-frame.ks`, duration 120 s)

Two identical interleaved runs, aa-rs100-1440-a1/a2, both scene-accept:

| metric (heavy segment) | A1 | A2 | Δ | Δ% |
|---|---|---|---|---|
| frames captured | 4,163 | 4,132 | 31 | 0.7 % |
| interval median ms | 17.354 | 17.377 | 0.023 | 0.13 % |
| interval p90 ms | 18.840 | 18.894 | 0.054 | 0.3 % |
| interval p99 ms | 42.939 | 42.965 | 0.026 | 0.06 % |
| gpu median ms | 18.103 | 18.117 | 0.014 | 0.08 % |
| submit_call median ms | 13.159 | 13.226 | 0.067 | 0.5 % |
| regime occupancy (submit>8ms) | 0.8016 | 0.8136 | 0.012 | 1.5 % rel |
| slow fraction (interval>25) | 0.0331 | 0.0368 | 0.004 | 11 % rel |

**Margins derived:** under frame-indexed replay the noise floor is exceptionally tight — medians
reproduce within ~0.1–0.5 %, tails within ~0.1 ms, occupancy fractions within ~1.5 % relative.
Noninferiority/effect margins per experiment:
- **median metrics: 2 %** (4–15× the observed noise — margin for thermal drift over longer spans,
  which the short A/A window does not capture),
- **tail metrics (p99): 5 %**,
- **occupancy fractions: 5 % relative**,
- effects below these margins are definitionally **inconclusive**, not zero.
Caveat honestly stated: frame-indexed replay suppresses sim-drift noise by construction — these
margins are valid ONLY for frame-indexed arms. Wallclock-keyscript arms drift and need wider
margins or more repetitions; the frame-indexed harness is the default for a reason.

## 4. Calibration (T5) — final

### 4.1 Config calibration (what moves where)

| config | evidence | columns shifted |
|---|---|---|
| default sync submits | rs100 arm | reference behavior |
| `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` | sq0rs100 arm | **submit_call → 0.00 everywhere (env var proven live); interval/gpu UNCHANGED** — encode moved to MoltenVK's GCD thread, throughput identical: frames already pipelined via fif3, the GPU-elapsed floor is the bottleneck, NOT main-thread CPU. Regime marker `submit>8ms` becomes useless under async configs — regime definitions are sync-mode-specific |
| `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` | retracted (§4.2) | **arm VOID entirely** |
| render scale 100 vs 67 | sweep doc | gpu/interval/submit all ×0.93 — resolution-independent cost confirmed |

### 4.2 Calibration verdicts (post-adversarial-review, final)

1. **prefill = no-op mirage, retracted entirely.** gpu_ms 0.0000 from frame 2; 106/106 RT + 10/10
   swapchain captures all-zero incl. depth-only passes; vkEndCommandBuffer returns unchecked.
   The 16.66 ms was virtual-vblank pacing of empty frames. Prefill arms prove nothing and are VOID.
2. **submit_call_ms is backpressure, not CPU work.** Evidence: (a) 145-write and 3,753-write frames
   hit the same ~30 ms wall; (b) rs100→rs67 moved submit_call exactly with gpu_ms (×0.93);
   (c) adding ~2 ms cache-hashing CPU shrank submit_call by ~2-3 ms inside a flat interval.
   draw_verrouille total CPU is 1.3 ms/frame (descriptors 0.43 ms).
3. **gpu_ms is real per-CB GPU execution time — pass-count-independent** (38-55-pass cutscene frames
   cost the same as heavy), weakly resolution-dependent (×0.93 at 0.67 scale — mostly fixed cost,
   modest fragment component).
4. sq0: gpu_thread busy 1.79 ms/frame, syncs awaited 63.76 ms/frame (3 syncs/frame — pipeline FULL,
   not starving). Queue saturation is the steady state.
5. Regime markers and cross-config comparison rules remain as written.

### 4.3 Instrumentation overhead (T5, measured 2026-12-20)

- **CSV writer component — direct microbenchmark** (exact writer replication: two fprintfs,
  ~70 columns, flush-per-row, same SSD): median **6.0 µs/frame** (0.036 % of the 16.67 ms budget),
  p99 17 µs, worst 157 µs in 6,000 rows.
- **Total trace apparatus — two-arm comparison** (aa-rs100-1440-a1/a2 trace-on vs notrace-1440-b1,
  console perf windows, same keyscript/duration/resolution): windowed interval p50 16.92/16.95 vs
  **16.93**, p95 29.8/30.0 vs 29.9 — **the total cost of the trace apparatus (CSV + ft GPU timestamps)
  is unresolvable below the run noise floor** (~0.5–2 % per §3a).
- Verdict: instrumentation overhead is negligible for median-level effects; for final verdicts on
  effects near the noise floor the risk-2 escape applies — confirm with a trace-off arm pair.
- Structural note: `ft_enabled()` (GPU timestamps) activates with the CSV alone — there is no
  config with CSV-but-no-timestamps, so the two-arm comparison is the only total-cost instrument,
  and it has spoken: below noise.

## 5. Measurement hazards and exclusions

1. Concurrent worktree mutation: binary sha256 in the row is the exact image that ran — arms
   across a rebuild boundary are never comparable without re-baselining.
2. The skip-transition "boot" extra segment (dark frames f1402-1801) is an artifact of the skip,
   not a real boot — exclude from scene-class statistics comparisons.
3. Cutscene content is input-independent but its length varies with skip timing; only compare
   heavy segments for optimization verdicts, cutscene/title for regime characterization.
4. `RECOMP_PERF=1` pacing-distortion caveat is Linux-slow-clock-specific; macOS clock reads ~16 ns
   — documented non-issue on this platform (arm.py comment).
5. **gpu_ms attribution breaks under prefill encoding** — prefill arms are VOID ENTIRELY (§4.2.1).
6. **Occluded-window OS screenshots capture black** even when rendering is healthy — never use
   window screenshots as a correctness oracle. Render truth comes from `RECOMP_RT_SNAPSHOT`
   readbacks only.
7. **Mutation env vars (`RECOMP_MUTATE_*`, T13 oracle-validation injections) must NEVER be present
   in a measurement arm.** They exist to prove oracle lanes fail on demand. arm.py records all env
   overrides in the row; any row carrying a `RECOMP_MUTATE_*` key is void as performance evidence.
   (Ideally the runner would reject them outright — documented here as a rule until that lands.)

## 6. Scene acceptance

Per arm.py analysis: 100-frame-window median `desc_writes` classification, required-order subsequence
boot→title→cutscene→heavy, tolerance bands an order of magnitude apart (sim drift cannot cross them).
Rejected rows are reported with deviation detail, never silently dropped. Minimum heavy coverage per
§3 is enforced by the experimenter (arm.py reports the count; fail-closed rejection of
missing/empty/mismatched evidence is automatic).
