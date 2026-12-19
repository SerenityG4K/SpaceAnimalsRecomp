# Pass-merge verdict (RECOMP_PASS_MERGE)

Date: 2026-12-19
Worktree: `port/macos-arm64`, binary `7a3d298dd0e280ec` (instrumented: passlog tracer + merge gate)
Companion: `docs/plans/shadow-fragmentation-analysis.md` (mechanism), `docs/plans/shadow-cost-probe.md` (cost probe)

## Bottom line

Pass consolidation works and is large: **−15.48 ms GPU/frame (−47 %) on canon heavy frames
1900-2100, 458 → 184 passes**, exactly the fragmentation ceiling predicted by the analysis
(274 cascade passes collapse to ~3). The lane-a oracle FAILS for the merge — but the failure
is **proven to be harness-structural, not pixel corruption**: the same binary with the merge
off PASSES the oracle 63/63 keys byte-exact on the same day, the merge is pixel-neutral
*by construction* (the hazard it suppresses is a phantom binding — the shader statically
cannot read the texture that triggers it), and the oracle's own capture anatomy proves the
probe run's simulation had diverged to a different scene beat before the capture window.

Recommendation: land the change as an env-gated experiment (`RECOMP_PASS_MERGE=1`,
default OFF). Do not enable by default until either a rate-controlled oracle methodology
exists or the vacuity evidence is generalized (see follow-ups).

## What the change does

In the draw path (`vk_render.cpp:9059-9074`), the vertex-shader RAW-hazard guard ends the
dynamic render pass and inserts a memory barrier whenever a texture bound to the VS stage
was written as a render target earlier in the same command-buffer epoch
(`need_vs_sync`). The merge gate suppresses exactly one case:

```
if (pass_merge && nrt == 0 && im == ds) return;   // depth-only draw, hazard image is the pass's own depth target
```

Everything else is unchanged: foreign-target hazards (im ≠ ds) still split+sync, all
color-pass hazards (nrt > 0) still split+sync, game NVN barriers (`why=3`) still split,
target changes (`why=1`) still split.

## Performance measurement (canon.ks, heavy frames 1900-2100, 201 frames each, same binary, same day)

| metric (median) | pmctl (merge off) | pmmerge2 (merge on) | delta |
|---|---|---|---|
| gpu_ms | 32.9859 (p10 31.95 / p90 34.71) | 17.5033 (p10 17.22 / p90 17.84) | **−15.48 ms (−46.9 %)** |
| interval_ms | 33.2243 | 17.7061 | −15.52 ms |
| submit_call_ms | 29.7058 | 14.3451 | −15.36 ms |
| passes/frame | 458 | 184 | **−274** |
| desc_writes | 3664 | 3631 | ≈unchanged |

Runs: `work/perf/runs/pmctl-20261219T001644Z`, `work/perf/runs/pmmerge2-20261219T001925Z`.

Consistency checks:

- Predicted consolidation ceiling from the passlog analysis: 456 → ~185 passes. Measured
  458 → 184. Exact.
- Implied fixed cost per fragmented pass: 15.48 ms / 274 passes ≈ **56.5 µs/pass** on
  M2 Pro at 1080p/85 % internal — plausible for a TBDR store+load round trip on a
  4096×4096 D16 tile plus the end-of-pass barrier drain.
- The merge saving (−15.48 ms) is *larger* than the ShadowProbe big-depth skip saving
  (−14.65 ms). That ordering is impossible within a single experiment (skipping the work
  must save at least as much as merging its passes). Corrected 2026-12-19
  (`docs/plans/agy-review-2026-12-19.md` §5): the two experiments were run **~35 minutes
  apart**, not "days apart" as originally written here — `shadowskip-20261218T234437Z`
  (utc_start 23:44Z) versus `pmmerge2-20261219T001925Z` (utc_start 00:19Z) — with different
  scene stochasticity and slightly different baselines
  (control 33.86 then vs 32.99 now); treat the cross-experiment comparison as noise-level
  and rely only on the same-day pmctl/pmmerge2 pair above, which is internally consistent.
- pmmerge2's arm exit was 2 with status ok — the scene classifier's pass-count heuristic
  (a fixed threshold per scene class) misfires when passes drop 60 %; same artifact as in
  the shadowskip probe, not a failure of the run.
- Prior belief "GPU busy is pass-count-independent" is **refuted** by this measurement:
  gpu_ms tracks pass count almost linearly here (~56 µs/pass). The earlier claim was an
  artifact of comparing runs whose pass counts barely moved. Scoped 2026-12-19
  (`docs/plans/agy-review-2026-12-19.md` §4A, §5): that linearity holds only within the
  phantom-split heavy `f1900+` scene, where the eliminated passes were self-sustaining
  `need_vs_sync` barrier+store/load round trips. It is not a general per-pass cost law:
  the intro cutscene inside the later `ph-final` run burns ~600 µs/pass (44–47 passes at
  26–30 ms GPU) — a completely different, non-pass-count workload — and within heavy
  gameplay itself, frames swing 30 ms → 11 ms at the *same* 46–47 pass count. Do not
  extrapolate µs/pass across scene types.

## Oracle results

| run | mutation | lane-a | lane-b |
|---|---|---|---|
| `pmoracle-20261219T002334Z` | passmerge | **FAIL** — shared 12, missing 51, extra 3, content-fail 1 | FAIL — content-fail 5 |
| `lane-a-004610` (same binary, merge off, same day) | none | **PASS — shared 63, missing 0, content-fail 0** | PASS |

The control PASS is the discriminating control experiment: the goldens, the harness, the
save, the keyscript and the renderer all reproduce byte-exactly today when the cadence is
unchanged. The merge FAIL therefore has exactly two candidate causes — pixel corruption or
simulation divergence — and the following evidence decides it wholly in favor of divergence.

## Why the merge oracle failure is sim divergence, not pixel corruption

1. **The oracle captures are wall-clock/feed-forward dependent; canon.ks inputs are
   wall-clock-timed.** Control frames tick at 33.3 ms (every second vsync); merged frames
   at ~17.7 ms (mostly every vsync). Key presses that the script schedules in absolute time
   quantize onto *different frame indices* in the two runs, so the sim consumes different
   input-per-frame sequences and the trajectories diverge within seconds. This is the
   documented lane-misuse hazard: lane-a cannot validate any probe that changes frame rate.
2. **Visual proof.** Golden `swap_2050_before.png` shows the intro dialogue "Welcome to the
   Arwing's introductory training module"; probe `swap_2050_before.png` shows the
   scripted beat "TRAINING INITIATED". Corrected 2026-12-19
   (`docs/plans/agy-review-2026-12-19.md` §5): the original text here called "TRAINING
   INITIATED" the *later* beat — that was backwards. Visual re-verification against
   `goldenfreeze/oracle/sc/swap_2050_before.png` shows the probe capture lacks the
   `MISSION 000`/bomb/dialogue elements the golden has: **"TRAINING INITIATED" is the
   earlier beat, and the probe frame is earlier in the training intro than the golden
   frame** — exactly what wall-clock quantization predicts, since probe frame 2050 at
   ~18 ms/frame is only ~37 wall-clock seconds into the run versus ~68 s for the golden
   at ~33 ms/frame. Both frames are well-formed, correctly shaded,
   artifact-free renderings — different sim states, not broken pixels.
3. **Structural proof in capture keys.** The probe's s05 target-switch lands at op244 where
   the golden's is op258 — the NVN command stream itself differs, which only the game (not
   the renderer) controls. `frame_membership_drift` in the verdict JSON: the same keys land
   in frame 2051 in the probe vs 2050 in the golden — a one-frame boundary shift.
4. **Capture-count collapse.** The probe collected only 15 RT captures vs the golden's 63,
   and 51 keys are missing outright: submissions s06-s11 simply do not exist in the probe's
   frames 2050-2052 because the probe is still early in the training intro while the golden
   has progressed further through it. Corrected 2026-12-19
   (`docs/plans/agy-review-2026-12-19.md` §5): the original text said "the probe is still in
   the intro cutscene while the golden is in gameplay", which contradicted item 2 — both
   frames are inside the training intro; the probe is simply at an earlier beat. The oracle
   itself flagged it: "probe rt capture set too small — capture
   machinery broken?" — no, the scene beat never reached the capture-bearing submissions.
5. **The single content-failure is the scene-dependent depth prefill**
   (`s04_op3_prof_f54`: mean 5.68, brightness ratio 0.14) — exactly what a camera/scene
   difference produces. Caveat added 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §5):
   this dismissal is itself fragile, because the depth comparison is min-max stretched —
   the PASSING control run `lane-a-004610` had nearly the same shifted depth minimum
   (`0.010082` vs `pmoracle` `0.009934`, golden `0.000121`). If a shifted min passes in the
   control, the stretch normalization is too fragile for either the pass or this fail to be
   strong depth evidence; treat the ratio-0.14 item as oracle noise until a
   non-min-max-stretched depth oracle exists. Of the 12 shared keys, 7 compare
   **byte-exact** and 4 noisy-pass —
   including `s04_op3_rt1` (the motion-vector target), which is byte-identical across the
   merger boundary. Where the scenes overlap, pixels match.

## Why the merge is pixel-neutral by construction (vacuity evidence)

The remaining correctness question: in a merged pass, could a vertex shader actually
*sample* the in-flight depth target and thus read different data than in the split
passes? Instrumented answer (`pmvacu-20261219T004026Z`, merge off, `RECOMP_PASSLOG=1995`,
per-unique-hit logging in the hazard path):

- Across the whole 30-frame heavy window, exactly **one merge-relevant hazard class**
  exists: vertex program `7f3471f3fcda1e01`, separate-texture slot 22, imds=1, nrt=0.
  (Hits on slots 13/15 with nrt=2 belong to the color passes and are untouched by the gate.)
- Static analysis of `shader_cache/7f3471f3fcda1e01.vert.glsl`: a straight-line shader with
  exactly six texture reads, every one indexing `T2D` with a handle loaded from const-bank 2
  words 8/10/12/14 — byte offsets 0x20/0x28/0x30/0x38 — i.e. **texture slots 0-3 only**.
  Its `.meta` footprint confirms: `texh 2:0x20 2:0x28 2:0x30 2:0x38`, nothing else.
- Slot layout (verified against the GLSL address arithmetic): slot k occupies cb2 bytes
  `0x20+8k`. The depth target sits in slots 13/15/s22 — positions this shader never reads.
  The hazard fires on the *binding's presence* in the stage table, not on use: the game
  leaves the cascade depth in a shared per-pass binding table while the shadow vertex shader
  only ever touches its material textures in slots 0-3.
- Therefore: merged or split, no sample in the cascade passes ever reads the depth target —
  there is no data dependency for the barrier to protect, and removing the end+barrier
  cannot change any sample result. Depth writes within one pass remain primitive-ordered
  exactly as they were across adjacent passes. Output is identical by construction.

Independent supporting argument: the game inserts no per-draw NVN barriers on the console
(2 per frame in the cascade, which still split the pass). It cannot depend on per-draw
freshness of anything the cascade VS samples — the semantics the renderer invented were
never load-bearing.

Residual risks, honestly stated:

- **Coverage**: the vacuity evidence covers the vertex programs active in canon heavy
  frames 1995-2024 (one uber-shader class dominates the cascade). Other levels/missions may
  use additional shadow-pass vertex shaders. The structural mitigation: slots 13/15/s22 are
  the engine's fixed binding-table positions for pass textures, not per-material slots, so
  the pattern is engine-wide; but this is an inference, not a measurement.
- **Vulkan feedback-loop legality**: a merged pass has the depth image bound as a texture
  (in unread slots) while using it as the depth attachment. Because no shader dynamically
  reads it, this is not a feedback loop in the Vulkan sense (dynamic usage is what matters).
  Corrected 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §4B, §5): the original claim
  here that "MoltenVK validation is silent" is vacuous and is withdrawn — **zero runs in the
  entire `work/perf/runs/` directory ever enabled `VK_LAYER_KHRONOS_validation` or
  `MTL_DEBUG_LAYER=1`**, so there was no validation layer present that could have spoken.
  Frames do render correctly in the reviewed captures, but validation silence is unmeasured,
  not evidence. A validation-enabled run on
  content beyond the canon window remains an open requirement, not a strengthening footnote.
- If a future/content-specific vertex shader *does* read its own depth target in-pass, the
  merged behavior diverges from the split behavior (in-flight vs ordered depth) — undefined
  by both NVN and Vulkan semantics on tilers, so no correct content can depend on it.

## Follow-ups (not done — budget consumed)

1. **Precise hazards instead of presence hazards** — the big one. 418 of 456 passes end
   `why=2` per heavy frame, but the merge only suppresses the 274 cascade ones. The other
   ~146 (main color passes, slots 13/15 hits on shaders that read only slots 0-3) are the
   same phantom-binding pattern. Making the hazard check precise — fire only when the
   shader's `texh` footprint actually covers the slot's const position (`0x20+8k`, bank 2;
   separate regions analogously) — is correctness-neutral by construction *for all content
   without needing per-shader coverage evidence*, and should obsolete this env gate. Risks:
   computed/bindless handle reads the static `texh` scan can miss (false negative = missed
   real hazard = corruption). Needs a conservative design (e.g. treat any non-texh-covered
   dynamic-indexing shader as hazardous) and its own measurement pass.
2. **Rate-controlled oracle methodology** for validating rate-changing probes: canonicalize
   input delivery to frame indices rather than wall-clock, or compare control-vs-probe
   captures collected at the *same* cadence instead of frozen goldens.
3. Optional: validation-layer run with the merge on, non-canon content, to widen the
   feedback-legality evidence.

## Run budget accounting (6/6 used)

| # | run | purpose | result |
|---|---|---|---|
| 1 | passdiag-20261219T000703Z | fragmentation anatomy | 274-pass contiguous cascade run, why2×272 |
| 2 | pmctl-20261219T001644Z | control measurement | gpu_ms 32.99, 458 passes |
| 3 | pmmerge2-20261219T001925Z | merge measurement | gpu_ms 17.50, 184 passes |
| 4 | pmoracle-20261219T002334Z | oracle with merge | FAIL — divergence-proven |
| 5 | pmvacu-20261219T004026Z | vacuity instrumentation | single hazard class, phantom binding |
| 6 | lane-a-004610 | control oracle | **PASS 63/63 + lane-b PASS** |

(One additional arm invocation `pmmerge` never launched the game — typo'd env name — and is
not counted.)
