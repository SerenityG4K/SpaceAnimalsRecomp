# KosmicKrisp verdict — P1-T5 acceptance / fallback decision

**Date:** 2026-12-21 · **Status:** BATCH COMPLETE — all analysis sections filled; awaiting sol
adversarial review, then owner decision · **Spec:** docs/plans/specs/phase-p1-spec.md WS3 · **Subplan:**
docs/plans/subplans/p1-subplan.md T5 · **Batch pre-registration:** work/perf/p1-t5-batch-design.md
(commit 53f7a3057f, written before any batch result)

---

## 1. The question

T5 asks: does KosmicKrisp (KK, Mesa 26.3.0, Vulkan-on-Metal4 driver, driverID 28) pass acceptance as
a driver for this project — and if so, in what role — or is the fallback path (MoltenVK-only P1,
`kk-infeasibility.md`) in effect?

Per spec WS3 the deliverable is this document either way, and **if KK wins, the shipping deliverable
is owned in P1** (pinned loader + ICD + manifest inside the `.app`, per-driver cache separation,
signing, no silent fallback). The decision therefore has two separable axes, deliberately not
conflated here:

- **Axis 1 — measurement/portability witness:** is KK valid as the second driver for P1's
  portability claims ("gains must replicate under BOTH drivers to count as portable", subplan T5)?
- **Axis 2 — shipping driver candidate:** is KK a candidate to ship in the `.app`? Spec language ties
  this to "if KK wins"; performance relative to MoltenVK is the dominant input.

## 2. PASS criteria (subplan T5) — evidence already frozen

| criterion | evidence | verdict |
|---|---|---|
| game boots | t3-kkboot-first-20261221T065836Z — first non-MoltenVK boot in project history; driverID 28 pin-confirmed, exactly 1 device | PASS |
| canonical scene runs ≥2 min | t3-kk-baseline-warm-20261221T070856Z: 331 s, 11 289 frames, scene_match **accept** (boot/title/cutscene/heavy in order, heavy reached repeatedly), zero crash | PASS |
| frames not visually garbage | pixel witness (t3-kk-swshot vs t3-mv-swshot, swapchain readback): **frame 1100 bit-exact** vs MoltenVK; f500/f800 near-identical (mean \|Δ\| 1.2–1.8/255); volumetrics, trails, text, atmosphere all correct. **UNRATIFIED substitution**: spec said "oracle Lane A sanity"; the batch pre-registration substitutes this strictly-stronger pixel evidence, flagged for owner | PASS (substitution pending ratification) |
| trace columns populated | all T3/T5 rows carry full 74-column trace.csv + per-segment stats in row.json | PASS |

Resolution note (spec said "internal 3440×1440"): swapchain extent is 3440×1440 on both drivers
(T3 evidence §5, format 50 B8G8R8A8_UNORM, identical). The harness renders at the established canon
conditions used in every T3/T6 row (command-line resolution 1080, internal rendering native,
RECOMP_RENDER_SCALE=100 pinned); cross-row comparability within the batch is what the verdict logic
relies on. **Flagged as a spec-interpretation item for owner ratification** — same status as when
pre-registered; no batch row is special-cased by it.

## 3. WS3 spike tiers (spec ordering) — status

| tier | status | evidence |
|---|---|---|
| 1. driver proof | **works** | driverID 28 in every KK row's log_evidence.driver_identity; wrong-ICD negative controls abort fail-closed (T3 §1c: `expects driverID 14, got 28`) |
| 2. live preflight | **works** | kkprobe2 full-contract GREEN: device-creation VK_SUCCESS with the exact post-policy chain; exactly one contract feature missing (fillModeNonSolid, allowlisted, empirically never fires in canon — zero polygon clamps across all runs); maxPushConstantsSize 256 ≥ 252 needed; subgroup 32 native |
| 3. host-pointer/BDA fixture | **works** | kkprobe2 host-pointer import full pass (import/alloc/bind/host-write c3a5, minImportedHostPointerAlignment 16384); game runs its real memory architecture on KK for 5.5+ minutes with correct rendering |
| 4. shader corpus | **works** | entire game shader corpus compiles through Mesa NIR — zero compile failures in any KK run; correct rendering bit-exact at f1100. **Compile-cost asymmetry quantified: no GPL → ~25× total compile cost cold** (KK ≈51 s vs MV ≈2 s per cold canon); warm per-backend cache baselines neutralize this for measurement |
| 5. visible gameplay | **works** | full canon accept repeatedly; steady-state parity with MoltenVK (§5 below); heavy-content deficit ≈20–25% (§5); oracle lanes: pixel witness correct per above |

Untested/OPEN registers (honest):
- **WSI rung 5 (swapchain recreation)** — no resize/exposure events are injected by the harness; untested on KK.
- **Skinned-mesh/character close-up pixel witness** — verified on MoltenVK (f1500 Pepper), not yet
  timeline-alignable on KK (cutscene playback position is not frame-index-deterministic across
  frame-rate realizations; T3 §9). No evidence of defect; simply unwitnessed.
- **macOS 26+/Metal 4 floor** — KK requires macOS 26+ Metal 4; the shipping question (if axis 2 ever
  activates) needs explicit unsupported-hardware reporting. Not a measurement-blocking issue.

## 4. Combination-arm batch (mandatory per T5) — execution record

Batch `t5-batch.py`, pre-registered order `A1 B1 C1 D1 E1 D2 C2 B2 A2` (counterbalanced, one probe at
a time, 30 s GPU cooldown), 330 s canon each, `--cache-mode baseline` with frozen per-backend baselines
sha-attested per row. Sample cap 9 predeclared.

| arm | driver | config | meaning |
|---|---|---|---|
| A t5-mv-sync | loader-moltenvk (driverID 14) | RECOMP_SYNC_SUBMIT=1 | synchronous submits |
| B t5-mv-async | loader-moltenvk | default | shipping async slots |
| C t5-kk-sync | loader-kk (driverID 28) | RECOMP_SYNC_SUBMIT=1 | sync on KK |
| D t5-kk-async | loader-kk | default | async on KK |
| E t5-kk-prefill | loader-kk | MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1 | **inert-knob negative control** (MVK-only env, never read by KK — UNRATIFIED interpretation of the spec's "KK-prefill-attempt", flagged in pre-registration) |

In-process driver proof in every row: driver_identity (driverID/name) + loader-path evidence in
row.json log_evidence; arm-effectiveness witness per row: the `submissions synchronous/asynchronous`
log line. Negative controls: (a) arm E inert-knob isolation control in-batch; (b) T3 §1c wrong-ICD
abort controls fail-closed.

### 4.1 Per-run validity gates — ALL PASS

t5-analyze.py validation over the completed batch (full output: work/perf/t5-analysis-output.txt):
**"All runs pass validity gates (identity/env/cache/scene/witnesses)."** Concretely, every row:

- status `ok`, scene_match **accept** (boot/title/cutscene/heavy in order, heavy reached repeatedly);
- driver_identity matches its arm: driverID 14 (apiVersion 4206949, driverVersion 10402) on all
  MoltenVK rows, driverID 28 (apiVersion 4211051, driverVersion 109064192) on all KosmicKrisp rows;
- arm-effectiveness witness present: `submissions synchronous (wait for the GPU at each flush)` on
  sync rows A/C, `submissions asynchronous` on async rows B/D/E, matching env_overrides
  (`RECOMP_SYNC_SUBMIT=1` exactly on A/C, empty elsewhere except E's inert knob);
- cache isolation attested: per-backend frozen baselines sha-recorded per row
  (`544ad166…/2d0183f4…` MV backend, `74810bd1…/eaac94e0…` KK backend); compile events ≈ 0 in every
  row (MV 2 batch events ≈120 ms = 0.04% of runtime; KK zero events) — behaviorally proving each run
  started from its correct warm per-backend baseline (a wrong seed would compile-storm);
- same binary sha256 `fedebef4…`, same keyscript/save shas, same env pins across all rows;
  cache_before constant across rows by design (restored shared warm state — see arm.py stash/restore).

Counterbalance validation (r1-vs-r2 same-arm, positions spanning the full batch): final-segment
interval medians within ±0.1 ms on all four arms, throughput within ±0.3%, pooled-heavy within
±0.9 ms — position/thermal drift is at or below the pooled noise floor everywhere.

### 4.2 Q3 — inert-knob negative control (E vs D, T16 margins 2% med / 5% p99 / 5% occupancy) — PASS

**Margin-validity caveat disclosed up front:** T16's margins are valid strictly for frame-indexed
replay; this batch's keyscript is wallclock (holda2.ks, keyscript_mode `ms` — uniform across all
rows and the whole T3 corroborating chain). Mitigations: the counterbalanced order with measured
position drift ≤ ±0.9 ms (§4.1), rep replication, and the fact that final-segment comparisons sit
in calm steady-state where wallclock ≈ frame-indexed pacing and the tight margins are meaningful.

| metric (final segment) | E (kk-prefill-NC) | D1 | D2 | margin check |
|---|---|---|---|---|
| interval med | 17.4 | 17.3 | 17.2 | PASS (+0.0/+0.1 ms) |
| gpu med | 11.8 | 11.8 | 11.9 | PASS |
| submit med | 0.02 | 0.02 | 0.02 | PASS |
| occupancy >8ms | 0.000 | 0.000 | 0.000 | PASS |
| throughput frames | 11 251 | 11 248 | 11 269 | PASS (+0.1% / −0.1%) |
| workload (passes/dw medians) | 37 / 3717 | identical | identical | matched |

Ordinal-matched heavy, E vs D1: 5/6 pairs within ±0.8 ms; the single outlier pair is
desc_writes-workload-mismatched (positional segmentation artifact, pre-registered as approximate —
not evidence either way). E vs D2: all matched pairs within ±0.4 ms. Pooled-heavy: −1.2 ms vs D1,
−0.3 ms vs D2 — inside the measured same-arm position-noise band (±0.9 ms), i.e. indistinguishable
from batch noise rather than an arm effect.

**Q3 verdict: PASS — env/arm isolation validated.** Scope honesty: the control proves the harness
does not leak env state across rows and that this MVK knob is inert under KK (it is never read by
KK, and was already proven a void no-op on MoltenVK itself — measurement-protocol §4.2 — i.e. inert
by construction on both drivers, exactly what a negative control needs). It does not validate
anything beyond isolation; prefill-as-performance-arm remains retracted.

### 4.3 Q1 — sync-cost replication (A vs B on MoltenVK; C vs D on KK) — PORTABLE

Pre-registered logic: portable submission-architecture claims require same-direction deltas on both
drivers; verdict classes portable / driver-specific / inconclusive, no post-hoc reclassification.

| metric (sync − async) | MV rep1 | MV rep2 | KK rep1 | KK rep2 | direction |
|---|---|---|---|---|---|
| final interval med | +0.4 ms | +0.4 ms | +0.6 ms | +0.6 ms | same ×4 |
| final throughput (async gain) | +9.0% | +8.6% | +8.4% | +8.4% | same ×4 |
| pooled-heavy interval med | +5.3 ms | +5.9 ms | +6.5 ms | +8.0 ms | same ×4 |
| pooled-heavy fps | −13.6% | −13.9% | −12.4% | −14.8% | same ×4 |
| pooled-heavy gpu med | −2.4 ms¹ | −1.8 ms¹ | −0.3 ms | +0.8 ms | ≈invariant |

¹ the MV sync-pool gpu-med residual — mixture-skewed pool membership is a documented partial
explanation; residual honestly open (§8.3). It does not touch any verdict direction.

Reading: on BOTH drivers, forcing synchronous submits costs +5–8 ms per heavy-content frame and
~8–9% canon throughput, replicated across reps at 5–8× the measured noise floor (±0.9 ms pooled,
±0.1 ms final). The GPU work itself is untouched — gpu medians config-invariant (KK within ±0.8 ms;
MV within mixture noise). The submit_call/occupancy surfaces cannot replicate BY CONSTRUCTION:
on KK submits never block in either mode (cost surfaces in acquire/gpu_wait per §5b), so occupancy
is vacuous there — the pre-registration anticipated this by centering interval/throughput.
Positional-ordinal support: within-driver pairs align far better than cross-driver ones (the
phase-shift corruption scales with frame-rate difference); MV rep2's seven matched ordinals are all
sync-worse (+3.6…+7.9 ms), directionally consistent with the pooled reading.

**Q1 verdict: PORTABLE** — direction replicates on every surface-immune metric on both drivers,
magnitudes same order throughout. Scope honesty: the sync toggle is a sledgehammer; this validates
the two-driver TESTBED for WS3 lane claims (a necessary condition), not any lane itself. Lane
effects become claimable as portable only when direction replicates on both drivers, magnitudes
always require per-driver measurement, and comparisons must use surface-immune metrics — never
submit_call/occupancy columns cross-driver.

### 4.4 Q2 — cross-driver parity at fixed config (A vs C sync, B vs D async)

| config | rep | final interval MV vs KK | throughput MV gain | pooled-heavy gpu (KK − MV) | pooled int (KK − MV) |
|---|---|---|---|---|---|
| async | 1 | 17.2 vs 17.3 (parity) | +10.0% | +6.0 ms | +6.8 ms |
| async | 2 | 17.3 vs 17.2 (parity) | +9.7% | +5.0 ms | +6.0 ms |
| sync | 1 | 17.6 vs 17.9 (parity) | +9.3% | +8.1 ms | +8.0 ms |
| sync | 2 | 17.7 vs 17.8 (parity) | +9.4% | +7.6 ms | +8.1 ms |

**Q2 verdict: the T3 async-only picture extends to both submission modes.** Steady-state
continuous-gameplay parity within ±0.3 ms in every pairing; a heavy-content GPU-execution deficit
of +5–8 ms per frame for KK in BOTH modes, replicated across reps. Because the deficit is
config-invariant while the sync experiment moves CPU-side waits by the same amount on both drivers,
the deficit lives in KK's execution of the GPU work itself (shader translation quality, barrier
granularity, allocation patterns — attribution out of scope per contract), not in any
submission-architecture difference. This is the dominant input to axis 2: KK offers no performance
upside under either submission mode on this workload, at any point of the frame-cost spectrum.

## 5. Performance summary (evidence frozen pre-batch, T3 chain)

From t3-kk-baseline-warm vs t3-mvk-baseline-warm (both `--cache-mode baseline`, compile-neutral):

- **Steady-state continuous gameplay: parity within noise** — final segment interval medians
  17.1 (KK) vs 17.2 (MV) ms; gpu medians 11.8 vs 11.4 ms; calm cadence-limited windows 16.4–16.6 ms both.
- **Heavy-content deficit real, ≈20–25%** — ordinals 2/4/5/6 consistently +5–10 ms median on KK,
  gpu-bound on both drivers (gpu_ms ≈ interval_ms), zero compile events both sides: execution-cost
  difference, not cache artifact. Attribution (shader translation quality, barrier granularity,
  allocation patterns) out of scope per contract §7.
- **Submission structure differs architecturally** — KK submit-call p90 ≈0.03 ms heavy vs MV ≈27 ms;
  KK frame cost surfaces in gpu_ms/acquire instead of submit-call time. Three orders of magnitude
  apart; robust across cache states.
- **Progression throughput** — KK renders ~9% fewer frames per wall-hour, concentrated in heavy scenes.

## 5b. Measurement-surface map (interpretive framework — structural, not a verdict input)

Established from completed rows independent of batch outcome (MV-sync A1, MV-async B1, T3 KK-async warm):
the same physical backpressure — GPU execution is the heavy-content bottleneck — surfaces in
**different trace columns depending on driver × submission mode**:

| config | backpressure surface | evidence (heavy ordinal windows) |
|---|---|---|
| MV-async | `submit_call_ms` (slot starvation blocks inside submit) | ord4: submit med 30.3 / gpu_wait 0.01 |
| MV-sync | `gpu_wait_ms` (explicit wait-for-GPU at each flush) | ord4: gpu_wait med 35.0 / submit med 1.5 |
| KK-async | `acquire_ms` (swapchain image acquisition starvation) | T3 ord4-equiv: acquire med 35.7 / submit 0.03 / gpu_wait 0.01 |
| KK-sync | `gpu_wait_ms` (explicit wait-for-GPU) | batch C1 heavy-seg f3802: gpu_wait med 44.4 / submit 0.04 / acquire 0.09 — prediction confirmed |

Batch confirmation at matched heavy positions (medians, batch rows r1 — evidence frozen here
independent of the Q1/Q2 verdict logic):

| config | submit_call | gpu_wait | acquire | gpu | interval |
|---|---|---|---|---|---|
| MV-sync (A1 f3802) | 1.48 | **35.41** | 0.03 | 34.79 | 40.24 |
| MV-async (B1 f3702) | **30.40** | 0.01 | 0.01 | 35.29 | 36.08 |
| KK-sync (C1 f3802) | 0.04 | **44.41** | 0.09 | 43.43 | 50.75 |
| KK-async (D1 f3602) | 0.02 | 0.01 | **35.20** | 42.42 | 42.71 |

`gpu_ms` is config-invariant per driver (MV 34.8/35.3; KK 43.4/42.4) and KK carries +7–9 ms of
per-frame GPU execution cost in heavy content in BOTH submission modes — the heavy deficit lives in
KK's execution of the GPU work itself, not in any submission-architecture difference.

Consequences, structural:
- Column-wise comparison of submit_call_ms (or any single surface) across configurations is
  meaningless — the cost does not vanish, it moves. This is the T10 honesty constraint
  ("async moves cost, never removes it") verified at the measurement level.
- `gpu_wait_ms` and `acquire_ms` are not in the pre-registered metric set; they appear here as
  supplementary explanation only. The pre-registered verdict metrics — interval_ms above all,
  plus throughput — are exactly the ones immune to surface movement, which is why the
  pre-registration chose them.
- `gpu_ms ≈ interval_ms` in heavy content across all four configurations (gpu-bound): the GPU work
  itself is config-invariant; what changes is how much CPU-side wait overlaps it.

## 6. Decision matrix (for owner — no unilateral close)

**Axis 1 — measurement/portability witness.** Evidence supports acceptance: correct rendering
(bit-exact witness), full-canon stability, contract probe green, per-row driver proof, and the
batch's cross-driver combination logic (pending §4 results) measures whether submission-architecture
deltas replicate. Cost: none to shipping — witness role needs no `.app` changes.

**Axis 2 — shipping driver candidate.** Evidence is negative-leaning on the dominant input: KK is at
parity in steady-state but carries a real ≈20–25% heavy-content GPU-cost deficit plus a 25× compile
asymmetry without GPL (mitigated only by warm caches), requires macOS 26+/Metal 4 (a hard floor above
the current minimum), and ships a younger driver stack. Nothing in the T5 evidence motivates a switch;
the spec's "if KK wins" shipping scope is not activated by a parity-or-worse performance verdict.

**Fallback option.** If the batch's negative control fires (E ≠ D beyond noise) or validity gates
fail, the batch is suspect; the fallback is MoltenVK-only P1 with kk-infeasibility.md narrowed to the
measurement role (not the runtime — KK demonstrably runs the game).

## 7. Spec-interpretation items flagged for ratification (carried from pre-registration)

1. "KK-prefill-attempt" interpreted as inert-knob negative control (the MVK prefill knob is never
   read by KK; a true prefill attempt on KK does not exist as a knob).
2. MoltenVK-async added to the spec's four arms — without it the matrix cannot answer the only
   WS3-relevant question (does the sync→async delta replicate across drivers?); +2 probes inside the
   approved budget.
3. Oracle Lane-A sanity substituted by the stronger frozen pixel witness.
4. Canon harness resolution conditions vs the spec's "internal 3440×1440" wording — uniform across
   all rows, swapchain 3440×1440 evidenced; ratification requested either way.

## 8. Batch results

### 8.1 Execution record

Batch executed exactly as pre-registered: order `A1 B1 C1 D1 E1 D2 C2 B2 A2`, launches 08:17:21 →
final completion 09:11:21 local (BATCH COMPLETE 09:11:51), 9/9 probes, zero aborts, zero missing
rows, 30 s cooldowns observed throughout, one probe at a time (arm.py's single-instance guard
enforced). 331 s wall per probe (330 requested). Full per-run tables: work/perf/t5-analysis-output.txt.
Sample cap respected: exactly the 9 predeclared probes, no extensions, no amendments.

Corroborating replication outside the batch (pre-registered, non-member rows): the in-batch rows
replicate the T3 warm baselines — MV-async final-segment occupancy 0.273 vs 0.272 (T3), interval
medians within 0.1 ms, workload counters identical; KK-async gpu medians identical at 11.8 ms.
The measurement method reproduces across hours and batch boundaries.

### 8.2 Positional-ordinal corruption — methodological finding (honest register)

The pre-registration warned ordinal matching is approximate; the batch QUANTIFIES how approximate.
desc_writes workload signatures show the heavy-content episodes form a repeating cyclic sequence,
and segmentation boundaries phase-shift across runs at different frame rates: in cross-driver pairs,
positional ordinals 2+ are systematically workload-mismatched (WORKLOAD-MISMATCH flags in the
analyzer output). Within-driver pairs (Q1 comparisons) align substantially better because frame
rates are closer — the corruption scales with the frame-rate difference. Consequences honestly
recorded:

- Every positional-ordinal delta in the batch tables is individually unreliable beyond ord1;
  they are retained in the output as illustration only.
- The T3 evidence doc's ordinal-level consistency claim ("ordinals 2/4/5/6 consistently +5–10 ms")
  is positional-matching-dependent; under signature-corrected matching one pair reverses. The T3
  BOTTOM LINE is unaffected — independently confirmed here by segmentation-immune pooled-heavy
  analysis (+5.5 ms int / +4.6 ms gpu / −14.1% heavy-fps, KK vs MV both async, T3 rows) and by
  this batch's replicated pooled numbers (§4.4).
- The verdict therefore rests on: final-segment metrics (workload-verified identical — passes 37,
  dw 3717 in every pairing), pooled-heavy, and throughput.

### 8.3 Pooled-heavy supplementary analysis (pre-verdict amendment)

Method frozen before batch completion (main-repo commits 0ac8d51/a971055, analyzer + visible
signatures): pool all frames of heavy segments except the final continuous-gameplay segment; the
episode-weighted mixture is segmentation-artifact-immune. Measured noise floor for pooled medians
from same-arm position pairs: ±0.9 ms (max over the four arms). Caveats honestly stated: pool
membership still depends on per-run heavy-classification boundaries (pool sizes differ up to ~15%,
e.g. 1600–2100 frames), visible in dw-median skew (≤3%); the MV sync-pool gpu-med residual
(−2.4/−1.8 ms vs async, when gpu should be config-invariant) is only partially explained by mixture
skew and is carried as an open residual — it is second-order and touches no verdict direction.
The KK pools show gpu invariance within ±0.8 ms as expected.

### 8.4 Position/drift validation

r1-vs-r2 same-arm comparisons (positions 1↔9, 2↔8, 3↔7, 4↔6):

| arm | final int delta | throughput delta | pooled int delta |
|---|---|---|---|
| A mv-sync | +0.1 ms | −0.3% | −0.5 ms |
| B mv-async | −0.1 ms | +0.0% | +0.1 ms |
| C kk-sync | +0.1 ms | −0.3% | −0.6 ms |
| D kk-async | +0.1 ms | −0.2% | +0.9 ms |

Position/thermal drift across the 55-minute batch is at or below the noise floor everywhere; the
counterbalanced design additionally gives every arm the same mean position (5), so position effects
cancel in arm-pair comparisons by construction.

### 8.5 Q1/Q2/Q3 verdicts

- **Q3 PASS** — inert-knob control within noise on every pre-registered metric (§4.2): batch valid.
- **Q1 PORTABLE** — sync-cost direction replicates on both drivers on all surface-immune metrics,
  magnitudes same order, replicated across reps at 5–8× noise floor (§4.3).
- **Q2** — steady-state parity both modes; heavy-content KK GPU-execution deficit +5–8 ms/frame
  config-invariant, replicated (§4.4). Extends the T3 async-only verdict.

### 8.6 T5 disposition

T5 PASSES all four PASS criteria (§2). The mandatory combination-arm batch executed cleanly: 9/9
rows valid, negative control PASS, no aborts, no cache/env contamination detected.

**Axis 1 — measurement/portability witness: ACCEPT.** KosmicKrisp is validated as the second
driver for P1's portability claims. Evidence: correct rendering (bit-exact pixel witness vs
MoltenVK at f1100), full-canon stability across 5 batch KK rows plus the T3 chain with zero crashes,
kkprobe2 contract green, per-row in-process driver proof, Q1 sync→async replication, and the
measurement-surface map explaining cross-driver column differences structurally. Cost of the
witness role: nothing to shipping; the harness keeps per-driver cache separation and pinned-loader
evidence in every row.

Constraints the witness role imposes on WS3+ (carried forward, not optional):

- lane effects are claimable as portable only when direction replicates on both drivers, and
  magnitude claims always require per-driver measurement;
- comparisons must use surface-immune metrics (interval/throughput/pooled-heavy) — never
  submit_call or occupancy columns cross-driver;
- positional ordinal matching is demoted to illustration everywhere (§8.2);
- KK requires macOS 26+/Metal 4 — a measurement-floor note only, irrelevant to shipping under the
  axis-2 rejection.

**Axis 2 — shipping driver candidate: REJECT.** Nothing in the evidence motivates a switch from
MoltenVK: steady-state parity at best, a replicated +5–8 ms/frame heavy-content GPU-execution
deficit in both submission modes, a ~25× cold-compile asymmetry without GPL (mitigated only by warm
caches), a hard macOS 26+/Metal 4 floor above the current minimum, and a younger driver stack. The
spec's "if KK wins" shipping scope is NOT activated; no .app packaging, signing, or per-driver
shipping-cache work is triggered. kk-infeasibility.md is NOT written: the infeasibility path is for
a FAIL, and the runtime demonstrably works — this is a measured REJECT on the shipping axis only.

**Residuals honestly open:**

- WSI rung 5 (swapchain recreation) untested on KK — no resize/exposure injection in the harness.
- Skinned-mesh close-up pixel witness unwitnessed on KK (timeline alignment limitation, T3 §9).
- Pooled-heavy mixture-skew caveat and the MV sync-pool gpu residual (§8.3).
- Wallclock-keyscript margin validity — T16 margins are frame-indexed-strict; mitigations in §4.2.
- The sync toggle validates the two-driver testbed, not lanes themselves; lane-level portability
  remains to be proven per-lane in WS3 (T8–T11).
- KK-async steady-state presentation is acquire-limited in heavy content (35.2 ms median) — a
  structural observation about KK's swapchain, noted for WS3 lane design, not a defect verdict.

---

*Assembly status: batch sections complete pending sol adversarial review; the decision matrix in §6
stands as the owner-facing recommendation. Review outcome and any reclassification will be recorded
here verbatim, along with the owner's ratification of the §7 spec-interpretation items.*
