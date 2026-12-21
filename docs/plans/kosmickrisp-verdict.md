# KosmicKrisp verdict — P1-T5 acceptance / fallback decision

**Date:** 2026-12-21 · **Status:** REVISION 3 — the owner-commissioned T5b strict-compliance
follow-up has been executed and reviewed (sol results review verdict **AMEND**, integrated;
work/perf/sol-t5b-results-review.md). The evidence commissioned in §10 is now in and recorded in
§8b. **Disposition: Axis 1 OPEN — decision frame sharpened (§6), final decision pending owner;
Axis 2 NO SWITCH (operating recommendation, formally open)** · **Spec:** docs/plans/specs/
phase-p1-spec.md WS3 · **Subplan:** docs/plans/subplans/p1-subplan.md T5 · **Batch pre-registration:**
work/perf/p1-t5-batch-design.md (commit 53f7a3057f, written before any batch result) ·
**Follow-up pre-registration:** work/perf/p1-t5b-followup-design.md v5

**Revision-2 changes in one paragraph:** the T5 PASS-criteria gate is no longer claimed passed —
two of its criteria rest on spec-interpretation substitutions that were flagged but never owner-
ratified, so the gate is **OPEN**, not PASS and not FAIL. Q3's formal PASS is withdrawn
(margins invalid for wallclock replay; the control cannot detect the failure it claims to) —
replaced by descriptive equivalence plus independent isolation evidence. Q1's PORTABLE
classification is downgraded to an exploratory replication finding — direction replicates for
medians and throughput but not for ordinal p90, and the pre-registration gave no metric primacy.
The GPL explanation of the cold-compile asymmetry was factually wrong and is corrected. The
"no upside at any point" claim was wrong — KK is faster in the first heavy window — and is
corrected. What survives review is stated in §8.6.

**Revision-3 changes in one paragraph:** the T5b strict-compliance follow-up commissioned in §10
has been executed (5 of 7 capped launches consumed, zero retries, ordering unbroken) and reviewed;
results are integrated in §8b. Requirement (a) — internal scene-target resolution — is answered
PARTIAL: the sampled scene-class attachment extent is proven 3440×1440 (full output extent) at
four HUD-witnessed frames, independently corroborated, but extent continuity and ≥120 s
uninterrupted gameplay at extent are not proven. Requirement (b) — real Lane-A oracle assertions —
is NOT DELIVERED: the ground-validation probe is INVALID-ground (the frozen oracle contract
admitted an observed menu-vs-gameplay mismatch under effective ceilings exceeding the metrics'
possible ranges), and attribution between input/state nondeterminism and binary/config drift is
unseparated. Requirement (c) — the redesigned isolation control — yields a formally INVALID result
(§7 seal sequencing not established for the control triple; the analyzer failed non-vacuity review)
while retaining a verified descriptive sensitivity observation (>1,800× witness contrast). The
final axis-1 decision frame is in §6; this document does not close axis 1.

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

## 2. PASS criteria (subplan T5) — evidence status

| criterion | evidence | verdict |
|---|---|---|
| game boots | t3-kkboot-first-20261221T065836Z — first non-MoltenVK boot in project history; driverID 28 pin-confirmed, exactly 1 device | PASS |
| canonical scene runs ≥2 min | t3-kk-baseline-warm-20261221T070856Z: 331 s, 11 289 frames, scene_match **accept** (boot/title/cutscene/heavy in order, heavy reached repeatedly), zero crash | PASS (duration; resolution caveat below) |
| frames not visually garbage | pixel witness (t3-kk-swshot vs t3-mv-swshot, swapchain readback): **frame 1100 bit-exact** vs MoltenVK; f500/f800 near-identical (mean \|Δ\| 1.2–1.8/255); volumetrics, trails, text, atmosphere all correct. **UNRATIFIED substitution**: spec said "oracle Lane A sanity" (internal attachments, masks, missing-capture assertions per p0-oracle-lanes.md); the substitution is a real one-frame witness but strictly *different* evidence, not a stronger form of the same evidence — sol review §B1 | **OPEN** — pending owner ratification |
| trace columns populated | all T3/T5 rows carry full 74-column trace.csv + per-segment stats in row.json | PASS |

Resolution note (spec said "internal 3440×1440" for the ≥2-minute criterion): the batch rows ran at
command-line resolution 1080 with a 2580×1080 virtual display; the **swapchain** extent is
3440×1440 on both drivers (T3 evidence §5, format 50 B8G8R8A8_UNORM, identical), and sol independently
decoded both swsnaps confirming 3440×1440 bit-exact-equal at f1100. But **no evidence attests the
internal scene-target dimensions** — swapchain extent is not internal rendering resolution.
**Flagged as a spec-interpretation item for owner ratification** (§7 item 4). Until ratified, the
duration criterion's resolution component is OPEN.

**Gate status: OPEN.** Two of four criteria pass outright; the oracle and resolution components
rest on substitutions this document cannot ratify itself. Per sol: if the owner declines the
exceptions, the correct path is a ratified, capped follow-up with proven internal resolution and
the required oracle evidence — or the measurement-role fallback — not conversion of missing proof
into a runtime-infeasibility claim.

## 3. WS3 spike tiers (spec ordering) — status

| tier | status | evidence |
|---|---|---|
| 1. driver proof | **works** | driverID 28 in every KK row's log_evidence.driver_identity; wrong-ICD negative controls abort fail-closed (T3 §1c: `expects driverID 14, got 28`) |
| 2. live preflight | **works** | kkprobe2 full-contract GREEN: device-creation VK_SUCCESS with the exact post-policy chain; exactly one contract feature missing (fillModeNonSolid, allowlisted, empirically never fires in canon — zero polygon clamps across all runs); maxPushConstantsSize 256 ≥ 252 needed; subgroup 32 native |
| 3. host-pointer/BDA fixture | **works** | kkprobe2 host-pointer import full pass (import/alloc/bind/host-write c3a5, minImportedHostPointerAlignment 16384); game runs its real memory architecture on KK for 5.5+ minutes with correct rendering |
| 4. shader corpus | **works** | entire game shader corpus compiles through Mesa NIR — zero compile failures in any KK run; correct rendering bit-exact at f1100. **Compile-cost asymmetry quantified: ~24× total compile-event time cold** (KK ≈51 s vs MV ≈2 s per cold canon, sol-verified event sums 38 274 ms + 13 213 ms vs 2 123 ms). **Correction (sol §M5): both cold logs record "full pipelines … no fast-linking libraries" and `graphicsPipelineLibrary have:0` — GPL is OFF in both, so this is NOT a GPL on/off experiment and the asymmetry cannot be attributed to GPL absence.** The asymmetry stands without explanation; attribution unknown. Warm per-backend cache baselines neutralize compile cost for measurement. |
| 5. visible gameplay | **works** | full canon accept repeatedly; steady-state parity with MoltenVK (§5); heavy-content deficit ≈20–25% (§5); oracle lanes: pixel witness correct per above |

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

### 4.1 Per-run validity gates — pass, with a verifier defect honestly registered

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

**Verifier defect (sol §M8/M9):** the analyzer's validity banner checks *presence*, not effective
agreement — sol's mutation test (a fabricated row with `scene_verdict='reject'`, wrong env, bogus
cache dict) still returned an empty defect list, and rundir selection used unpinned `newest_rundir`
globbing. This is a verifier defect, **not** evidence of a bad run: sol independently inspected the
nine actual rows and confirmed matching driver IDs, scene acceptance, and active modes. Post-review
the analyzer has been corrected to pin the nine rundir IDs explicitly (see §8.7); the defect is
carried here because the frozen banner above was produced by the defective verifier.

Counterbalance validation (r1-vs-r2 same-arm, positions spanning the full batch): final-segment
interval medians within ±0.1 ms on all four arms, throughput within ±0.3%, pooled-heavy within
±0.9 ms — position/thermal drift is at or below the pooled noise floor everywhere.

### 4.2 Q3 — inert-knob negative control (E vs D) — formal test INCONCLUSIVE; descriptive equivalence

**Why the formal PASS is withdrawn (sol §B2):** the pre-registration borrowed T16's margins
(2% med / 5% p99 / 5% occupancy), but T16:47–73 explicitly limits those margins to frame-indexed
replay, and this batch's keyscript is wallclock (holda2.ks, keyscript_mode `ms`). The analyzer
prints no p99 comparison and applies no margins mechanically — the revision-1 "PASS" column was
asserted, not computed. Two further defects: (a) final-segment submit>8 ms occupancy is
2/5 851 vs 2/5 848 vs 1/5 869 frames for E/D1/D2 — descriptively all ≈0, but not the equal-zero the
margin logic requires (~+101% relative E vs D2); (b) E−D1 pooled interval is −1.171 ms, outside the
±0.9 ms same-arm noise band the revision-1 text claimed contained it — before mixture balancing
(see below). Most importantly the control is **insensitive by design**: E sits between two async KK
rows in the batch order (D1 before, D2 after), so no ordering tests sync→async carryover *into* E;
and because the knob is never read by KK, a dropped-or-leaked variable produces the identical
outcome — the control cannot distinguish "isolation works" from "the variable never mattered".
T16:86–90 separately voided the prefill knob on MoltenVK because it rendered empty frames — that is
evidence the knob is meaningless, not evidence of measurement equivalence.

| metric (final segment) | E (kk-prefill-NC) | D1 | D2 | reading |
|---|---|---|---|---|
| interval med | 17.4 | 17.3 | 17.2 | descriptively equal (+0.0/+0.1 ms) |
| gpu med | 11.8 | 11.8 | 11.9 | descriptively equal |
| submit med | 0.02 | 0.02 | 0.02 | descriptively equal |
| occupancy >8ms | ≈0 (2 frames) | ≈0 (2 frames) | ≈0 (1 frame) | descriptively ≈0, not equal-zero |
| throughput frames | 11 251 | 11 248 | 11 269 | descriptively equal (±0.2%) |
| workload (passes/dw medians) | 37 / 3717 | identical | identical | matched |

**Descriptive equivalence, strengthened post-review:** sol's mixture-balanced recomputation (§8.3)
moves the raw E−D1 pooled discrepancy from −1.171 ms to **−0.02 ms** (E−D2 −0.22 ms) — the raw
deviation was episode-mixture noise, not an arm effect. Ordinal-matched heavy pairs: 5/6 within
±0.8 ms vs D1, all within ±0.4 ms vs D2. Separately attested independent evidence of isolation:
active-mode log witnesses differ correctly per row, the T3 wrong-ICD aborts prove env-sensitive
fail-closed behavior, and driver_identity/env_overrides are per-row correct (sol-verified).

**Q3 verdict: INCONCLUSIVE as a formal margin test; descriptive isolation supported.** What this
means for the batch: there is no positive evidence of contamination, and independent narrower
controls behave correctly — but the batch does not carry a *sensitive* formal isolation proof.
Per sol, a formal pass would need a valid predeclared margin and a control sensitive to the failure
it claims to detect. Prefill-as-performance-arm remains retracted regardless.

### 4.3 Q1 — sync-cost replication (A vs B on MoltenVK; C vs D on KK) — direction replicates for medians/throughput; confirmatory classification INCONCLUSIVE

Pre-registered logic: portable submission-architecture claims require same-direction deltas on both
drivers; verdict classes portable / driver-specific / inconclusive. **What the pre-registration did
not do (sol §M3):** it lists interval/GPU/submit medians and p90s, submit occupancy, and whole-run
progression without giving any metric primacy, exempting any metric, or stating that same-direction
alone suffices; pooled-heavy is absent from it entirely. Revision 1's claim that pre-registration
"anticipated this by centering interval/throughput" was retrospective and is withdrawn.

| metric (sync − async) | MV rep1 | MV rep2 | KK rep1 | KK rep2 | direction |
|---|---|---|---|---|---|
| final interval med | +0.3 ms¹ | +0.4 ms | +0.6 ms | +0.6 ms | same ×4 |
| whole-run throughput (async gain) | +9.0% | +8.6% | +8.38% | +8.32% | same ×4 |
| pooled-heavy interval med | +5.3 ms | +5.9 ms | +6.5 ms | +8.0 ms | same ×4 |
| pooled-heavy fps | −13.6% | −13.9% | −12.4% | −14.8% | same ×4 |
| pooled-heavy gpu med | −2.4 ms² | −1.8 ms² | −0.3 ms | +0.8 ms | see §8.3 |
| ordinal-1 interval **p90** | +6.3 ms | +13.0 ms | **−1.8 ms** | **−1.2 ms** | **OPPOSITE ×2** |

¹ revision-1 rounding error corrected: measured +0.3481 ms, displays +0.3.
² superseded by mixture balancing — see §8.3: after equal-mix weighting the sync−async gpu-med
difference is −2.71/−2.61 ms on MV and −2.36/−2.13 ms on KK, i.e. gpu is **not** config-invariant
within driver on either backend; carried as open residual, touches no cross-driver direction.

Reading: on BOTH drivers, forcing synchronous submits costs +5–8 ms per heavy-content frame
(pooled median) and ~8–9% whole-run throughput, replicated across reps at 5–8× the measured noise
floor (±0.9 ms pooled, ±0.1 ms final). Ordinal-1 interval **medians** replicate (+4.3/+3.6 MV,
+4.1/+4.3 KK). But ordinal-1 interval **p90** does **not** replicate — positive on MV, negative on
KK — and the submit-call/occupancy surfaces cannot replicate by construction (on KK submits never
block in either mode; cost surfaces elsewhere per §5b).

**Q1 verdict: direction replication is real for interval medians and throughput — the metrics the
verdict logic actually rests on — but as a confirmatory classification across the pre-registered
metric set, PORTABLE is withdrawn as INCONCLUSIVE** (metric selection and pooling were exploratory,
not predeclared-primary). What this licenses, unchanged in substance: lane effects are claimable as
portable only when direction replicates on both drivers on surface-immune metrics, magnitudes always
require per-driver measurement, and submit_call/occupancy columns are never compared cross-driver.
Whether the two-driver testbed's validation is *formally* confirmed or rests on this exploratory
replication is part of the axis-1 owner decision.

### 4.4 Q2 — cross-driver parity at fixed config (A vs C sync, B vs D async)

| config | rep | final interval MV vs KK | throughput MV gain | pooled-heavy gpu (KK − MV) | pooled int (KK − MV) |
|---|---|---|---|---|---|
| async | 1 | 17.2 vs 17.3 (parity) | +10.0% | +6.0 ms | +6.8 ms |
| async | 2 | 17.3 vs 17.2 (parity) | +9.7% | +5.0 ms | +6.0 ms |
| sync | 1 | 17.6 vs 17.9 (parity) | +9.3% | +8.1 ms | +8.0 ms |
| sync | 2 | 17.7 vs 17.8 (parity) | +9.4% | +7.7 ms | +8.1 ms |

**Q2 verdict: the T3 async-only picture extends to both submission modes — with one correction and
one caveat.** Steady-state continuous-gameplay parity within ±0.3 ms in every pairing; a
heavy-content GPU-execution deficit of +5–8 ms per frame for KK in BOTH modes, replicated across
reps, and surviving sol's mixture balancing (§8.3: equal-mix gpu deficits +6.88/+7.02 sync,
+6.13/+5.72 async). **Correction (sol §M6):** revision 1's "no upside at any point of the
frame-cost spectrum" is **disproved** — in the first heavy window KK interval medians are
**3.1–3.7 ms faster** than MV in all four fixed-mode pairings (ord1 medians: sync 31.8/32.0 vs
35.1/35.0; async 27.7/27.7 vs 30.8/31.4, with close descriptor medians). The deficit accumulates in
later heavy episodes; "parity" itself describes the final **median**, not the distribution (final
p90s differ: 39.0 vs 33.7–33.9 ms). The within-driver gpu config-invariance premise of the
causal chain is weakened by mixture balancing (§8.3); the cross-driver deficit itself is robust.
Attribution (shader translation quality, barrier granularity, allocation patterns) remains out of
scope per contract.

## 5. Performance summary (evidence frozen pre-batch, T3 chain)

From t3-kk-baseline-warm vs t3-mvk-baseline-warm (both `--cache-mode baseline`, compile-neutral):

- **Steady-state continuous gameplay: parity within noise** — final segment interval medians
  17.1 (KK) vs 17.2 (MV) ms; gpu medians 11.8 vs 11.4 ms; calm cadence-limited windows 16.4–16.6 ms both.
- **Heavy-content deficit real, ≈20–25%** — positional-ordinal deltas for ordinals 2/4/5/6 are
  +7.04/+7.04/+11.60/+2.71 ms (corrected per sol §M7 — revision 1's "consistently +5–10 ms"
  understated the spread), gpu-bound on both drivers (gpu_ms ≈ interval_ms), zero compile events
  both sides. **Positional matching is unreliable beyond ord1** (§8.2): a monotone
  descriptor-signature remap gives −3.14/+9.64/−3.69/+8.55/+7.36/+8.01 ms for ord1–6 — two windows
  favor KK. The deficit claim therefore rests on pooled/heavy-aggregate analysis, not ordinal
  positions: the pooled T3 arithmetic (+5.499 ms interval / +4.566 ms gpu / −14.14% heavy fps,
  KK−MV both async, nonfinal heavy frames) is real and survives mixture balancing (sol: equal-mix
  TK−TM +6.22 ms interval / +5.45 ms gpu), but it is not ordinal-level corroboration. Attribution
  (shader translation quality, barrier granularity, allocation patterns) out of scope per contract §7.
- **Submission structure differs architecturally** — KK submit-call p90 ≈0.03 ms heavy vs MV ≈27 ms;
  KK frame cost surfaces in gpu_ms/acquire instead of submit-call time. Three orders of magnitude
  apart; robust across cache states.
- **Progression throughput** — KK renders ~8.4–9% fewer frames per wall-hour, concentrated in heavy scenes.

## 5b. Measurement-surface map (interpretive framework — structural, not a verdict input)

Established from completed rows independent of batch outcome (MV-sync A1, MV-async B1, T3 KK-async warm):
the same physical backpressure — GPU execution is the heavy-content bottleneck — surfaces in
**different trace columns depending on driver × submission mode**:

| config | backpressure surface | evidence (heavy ordinal windows) |
|---|---|---|
| MV-async | `submit_call_ms` (slot starvation blocks inside submit) | ord4: submit med 30.3 / gpu_wait 0.01 |
| MV-sync | `gpu_wait_ms` (explicit wait-for-GPU at each flush) | ord4: gpu_wait med 35.0 / submit med 1.5 |
| KK-async | `acquire_ms` (swapchain image acquisition starvation) | T3 ord4-equiv: acquire med 35.7 / submit 0.03 / gpu_wait 0.01 |
| KK-sync | `gpu_wait_ms` (explicit wait-for-GPU) | batch C1 heavy-seg f3802: gpu_wait med 44.4 / submit 0.04 / acquire 0.09 |

Batch confirmation at matched heavy positions (medians, batch rows r1):

| config | submit_call | gpu_wait | acquire | gpu | interval |
|---|---|---|---|---|---|
| MV-sync (A1 f3802) | 1.48 | **35.41** | 0.03 | 34.79 | 40.24 |
| MV-async (B1 f3702) | **30.40** | 0.01 | 0.01 | 35.29 | 36.08 |
| KK-sync (C1 f3802) | 0.04 | **44.41** | 0.09 | 43.43 | 50.75 |
| KK-async (D1 f3602) | 0.02 | 0.01 | **35.20** | 42.42 | 42.71 |

**Caveats on the quantitative cells (sol §M6/M7):** the structural effect — *which column dominates*
— is robust across boundary choices (independently reproduced by sol). But the exact numbers are
sensitive to ±1-frame window-boundary decisions (e.g. including B1's next frame yields submit
30.40/gpu 35.29/interval 36.08; dropping D1's first frame shifts gpu to 42.42), the window rule was
not reported in revision 1, and **the windows are frame-matched, not workload-matched** — descriptor
medians across these four windows are 4 818/6 962/9 652/4 867. Treat the table as qualitative
structure, not measurement.

Consequences, structural:
- Column-wise comparison of submit_call_ms (or any single surface) across configurations is
  meaningless — the cost does not vanish, it moves. This is the T10 honesty constraint
  ("async moves cost, never removes it") verified at the measurement level.
- `gpu_wait_ms` and `acquire_ms` are not in the pre-registered metric set; they appear here as
  supplementary explanation only. The verdict-resting metrics — interval_ms above all, plus
  throughput — are the ones immune to surface movement. (Revision 1 attributed this choice to the
  pre-registration; corrected per sol §M3 — it is a post-hoc but principled selection, now explicit.)
- `gpu_ms ≈ interval_ms` in heavy content across all four configurations (gpu-bound): GPU work
  dominates the frame; what changes with config is how much CPU-side wait overlaps it.

## 6. Decision matrix (for owner — no unilateral close)

**Axis 1 — measurement/portability witness. Recommendation: OPEN/conditional acceptance.** What is
established: KK boots, renders the sampled content correctly (bit-exact f1100 swapchain witness),
runs the full canon repeatedly with zero crashes across 5 batch rows plus the T3 chain, kkprobe2
contract green, per-row in-process driver proof, and the sync-toggle direction replication for
medians/throughput (exploratory but replicated, §4.3). What is missing for unconditional acceptance:
owner ratification of the oracle and resolution substitutions (§7 items 3–4), and a decision on
whether the exploratory replication suffices or a formally predeclared confirmatory pass is required.
Cost: none to shipping — witness role needs no `.app` changes.

**Axis-1 revision-3 update (post-T5b).** Beyond revision 2 the follow-up establishes: the sampled
internal scene-class attachment extent 3440×1440 == output extent on KK at 1440, at a HUD-witnessed
four-frame capture window (independently corroborated, §8b). It does not establish: extent
continuity, uninterrupted gameplay duration at extent, any Lane-A oracle assertion on KK, or a
formal isolation-control verdict. The decision frame sharpens to: (i) commission a discrimination-
restoring oracle-contract revision plus a §7-conformant control re-run (both prerequisite
redesigns are now precisely documented in §8b), or (ii) ratify acceptance on the bit-exact f1100
pixel witness plus the probe-2 sampled-extent evidence with Lane-A explicitly waived, or (iii)
keep the measurement-role fallback. Axis 1 stays OPEN; this document does not close it.

**Axis 2 — shipping driver candidate. Recommendation: NO SWITCH (reject).** Established inputs: KK
is at parity in steady-state final-medians but carries a replicated heavy-content GPU-execution
deficit of +5–8 ms/frame in both submission modes (mixture-balanced), whole-run throughput loss of
~8.4–10%, a ~24× cold-compile asymmetry **of unknown cause** (corrected — not GPL-attributable, §3
tier 4; mitigated in practice only by warm caches), requires macOS 26+/Metal 4 (a hard floor above
the current minimum), and ships a younger driver stack. KK is faster than MV in the first heavy
window (§4.4) — a real upside in early-heavy content — but the aggregate picture does not motivate
a switch. The spec's "if KK wins" shipping scope is not activated.

**Fallback option.** If the owner declines the §7 substitutions and no ratified follow-up is
commissioned, the fallback is MoltenVK-only P1 with kk-infeasibility.md narrowed to the measurement
role (not the runtime — KK demonstrably runs the game). Note the batch is *not* suspect: validity
gates pass on independent inspection and there is no positive evidence of contamination (§4.2).

## 7. Spec-interpretation items flagged for ratification (carried from pre-registration)

1. "KK-prefill-attempt" interpreted as inert-knob negative control (the MVK prefill knob is never
   read by KK; a true prefill attempt on KK does not exist as a knob). **Post-review note:** sol
   additionally showed this control is insensitive by design (§4.2) — ratification should weigh
   whether the negative-control requirement is met at all, or needs a redesigned control.
   **Revision-3 note:** the redesigned control mechanism demonstrably detects the mode it targets
   (witness contrast >1,800×, §8b), but its first formal execution failed §7 sequencing and its
   analyzer failed non-vacuity review — the requirement for a sensitive control is shown feasible,
   not yet satisfied. OPEN.
2. MoltenVK-async added to the spec's four arms — without it the matrix cannot answer the only
   WS3-relevant question (does the sync→async delta replicate across drivers?); +2 probes inside the
   approved budget.
3. Oracle Lane-A sanity substituted by the frozen pixel witness (bit-exact f1100). Sol: the
   substitution is a real one-frame witness but strictly different evidence — Lane A asserts on
   internal attachments, masks, and capture completeness, which pixels alone do not cover.
   **Revision-3 note:** OPEN, and now evidenced as blocked at contract level (§8b) — the
   substitution cannot yet be lifted; re-running the unchanged contract would not discriminate the
   divergence class observed.
4. Canon harness resolution conditions vs the spec's "internal 3440×1440" wording — uniform across
   all rows, swapchain 3440×1440 evidenced, internal scene-target dimensions unattested;
   ratification requested either way.
   **Revision-3 note:** substantially answered at the capture window — 3440×1440 proven on KK at
   native scale, four-frame sample, independently corroborated (§8b); continuity and duration
   components stay OPEN. The depth-IHDR literal-wording deviation needs owner ratification as an
   exception or a conformance fix in future captures.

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

**Provenance corrections (sol §M6–M8):** the pooling method commit (0ac8d51, 08:46) *lagged all
four first-rep outcomes* — it precedes all second reps but is exploratory relative to the first
reps, not a confirmatory pre-registration for them; and the KK-sync surface prediction commit
(080f420) postdates the completion of the C1 row it "predicted" by ~38 s — the prediction narrative
is downgraded to contemporaneous observation. Neither affects the measurements themselves; both
affect how confirmatory the analysis layers are.

### 8.2 Positional-ordinal corruption — methodological finding (honest register)

The pre-registration warned ordinal matching is approximate; the batch QUANTIFIES how approximate.
desc_writes workload signatures show the heavy-content episodes form a repeating cyclic sequence,
and segmentation boundaries phase-shift across runs at different frame rates: in cross-driver pairs,
positional ordinals 2+ are systematically workload-mismatched (WORKLOAD-MISMATCH flags in the
analyzer output). Within-driver pairs align substantially better because frame rates are closer —
the corruption scales with the frame-rate difference. Consequences honestly recorded:

- Every positional-ordinal delta in the batch tables is individually unreliable beyond ord1;
  they are retained in the output as illustration only.
- The T3 evidence doc's ordinal-level consistency claim is positional-matching-dependent: positional
  deltas for ordinals 2/4/5/6 are +7.04/+7.04/+11.60/+2.71 ms, and under a monotone
  descriptor-signature remap (ord1–6 → +9.64/−3.69/+8.55/+7.36/+8.01 for ord2–6 with ord1 at
  −3.14) **two windows favor KK** (sol §M7 — revision 1's "one pair reverses" had no auditable
  pairing and understated this). The T3 BOTTOM LINE is unaffected — independently confirmed by
  segmentation-immune pooled-heavy analysis (+5.499 ms int / +4.566 ms gpu / −14.14% heavy fps,
  KK vs MV both async, T3 rows; mixture-balanced +6.22/+5.45) and by this batch's replicated pooled
  numbers (§4.4) — but it is pooled arithmetic, not ordinal-level corroboration.
- The verdict therefore rests on: final-segment metrics (workload-verified identical — passes 37,
  dw 3717 in every pairing), pooled-heavy (mixture-balanced), and throughput.

### 8.3 Pooled-heavy analysis — mixture-balanced (sol's recomputation replaces revision 1's)

Method: pool all frames of heavy segments except the final continuous-gameplay segment. Revision 1
conditioned on each treatment's realized 100-frame classifications, weighting frames, not episodes —
vulnerable to a selection-effect null (different cadence moves episode edges, changing how many fast
and slow sub-beats cross the median even if per-workload timings are equal). Sol re-tested this
directly: stratify pooled frames by `floor(desc_writes/250) × floor(passes/5) ×
floor(desc_allocs/50) × floor(dispatches/4) × floor(copies/4)`, retain each arm's empirical
within-stratum distribution at common total weight `min(n_left, n_right)` (79–89% of the smaller
pool retained), take weighted medians; GPU keyed to the CSV's `gpu_frame`. Composition-only placebo
(swap arms' stratum-frequency weights, hold within-stratum timings fixed): at most **1.77 ms**
interval / **1.17 ms** gpu shift in Q1 pairs — composition alone cannot manufacture the observed
effects. Exact nine-counter matching retains only 11–18% of pools but preserves all eight relevant
signs. Results (left − right, ms; raw → equal-mix):

| pair | interval raw → balanced | gpu raw → balanced |
|---|---|---|
| A1−B1 (MV sync−async) | +5.27 → **+4.98** | −2.37 → −2.71 |
| A2−B2 | +5.87 → **+5.36** | −1.84 → −2.61 |
| C1−D1 (KK sync−async) | +6.48 → **+4.64** | −0.29 → −2.36 |
| C2−D2 | +7.96 → **+5.37** | +0.83 → −2.13 |
| C1−A1 (sync KK−MV) | +8.02 → **+7.40** | +8.06 → **+6.88** |
| C2−A2 | +8.08 → **+7.62** | +7.66 → **+7.02** |
| D1−B1 (async KK−MV) | +6.81 → **+6.62** | +5.97 → **+6.13** |
| D2−B2 | +5.99 → **+6.40** | +4.99 → **+5.72** |
| TK−TM (T3 async KK−MV) | +5.50 → **+6.22** | +4.57 → **+5.45** |
| E−D1 / E−D2 | −1.17/−0.29 → **−0.02/−0.22** | −1.19/−0.24 → +0.01/−0.11 |

What survives mixture balancing: (a) the sync effect — positive +4.6…+5.4 ms on **both** drivers;
(b) the cross-driver heavy deficit — +6.1…+7.6 ms interval and +5.7…+7.0 ms gpu in both submission
modes, plus the T3 pair; (c) E's raw deviation vanishes (−0.02 ms) — mixture noise, not an arm
effect. What does **not** survive: within-driver gpu config-invariance — sync pools sit 2.1–2.7 ms
*below* async on gpu-med after balancing on both drivers, a residual interaction (lighter GPU
content in sync pools beyond the five stratification counters, or a real interaction) carried as
open; it is small relative to the +5.7…+7.0 ms cross-driver gpu deficit and touches no direction.
**Scope limit (sol):** balancing is over *measured* counters — latent scene state, draw/shader mix,
or scheduling differences are not excluded. Frame samples are not independent.

### 8.4 Position/drift validation

r1-vs-r2 same-arm comparisons (positions 1↔9, 2↔8, 3↔7, 4↔6):

| arm | final int delta | throughput delta | pooled int delta |
|---|---|---|---|
| A mv-sync | +0.1 ms | −0.3% | −0.5 ms |
| B mv-async | −0.1 ms | +0.0% | +0.1 ms |
| C kk-sync | +0.1 ms | −0.3% | −0.6 ms |

Position/thermal drift across the 55-minute batch is at or below the noise floor everywhere; the
counterbalanced design additionally gives every arm the same mean position (5), so position effects
cancel in arm-pair comparisons by construction.

### 8.5 Q1/Q2/Q3 verdicts (revision 2)

- **Q3 INCONCLUSIVE (formal) / descriptive equivalence** — margins invalid for wallclock replay,
  control insensitive by design; mixture-balanced E≈D within 0.22 ms on every surface plus
  independent isolation evidence (§4.2). No positive evidence of contamination; no sensitive formal
  isolation proof either.
- **Q1 direction replication for medians/throughput (exploratory); confirmatory classification
  INCONCLUSIVE** — sync-cost direction replicates on both drivers for interval medians and
  whole-run throughput at 5–8× noise floor; ordinal p90 does not replicate; the pre-registration
  gave no metric primacy (§4.3).
- **Q2** — steady-state final-median parity both modes; heavy-content KK GPU-execution deficit
  +5–8 ms/frame in both modes, replicated and mixture-balanced; KK faster by 3.1–3.7 ms in the
  first heavy window (§4.4). Extends the T3 async-only verdict with the ordinal-level corroboration
  withdrawn.

### 8.6 T5 disposition (revision 2 — post-review)

The T5 PASS-criteria gate is **OPEN** (§2): two criteria pass outright; the oracle and resolution
components await owner ratification of their substitutions. The batch executed cleanly: 9/9 rows
valid on independent inspection, no aborts, no cache/env contamination detected, no positive
evidence of isolation failure.

**Axis 1 — measurement/portability witness: OPEN / conditional acceptance — owner decision.**
Established: correct rendering (bit-exact f1100 swapchain witness), full-canon stability, contract
probe green, per-row driver proof, sync-toggle direction replication for medians/throughput. Open:
ratification of the oracle/resolution substitutions; whether exploratory replication suffices or a
formally predeclared confirmatory pass is required. If the owner ratifies the substitutions and
accepts the exploratory replication, the witness role is accepted on the conditions below. If the
owner declines, the correct path is a ratified capped follow-up (proven internal resolution, Lane-A
oracle evidence, sensitive control under valid margins) or the measurement-role fallback — **not**
a runtime-infeasibility claim, per sol's explicit guidance.

Constraints the witness role imposes on WS3+ if accepted (carried forward, not optional):

- lane effects are claimable as portable only when direction replicates on both drivers on
  surface-immune metrics, and magnitude claims always require per-driver measurement;
- comparisons must use surface-immune metrics (interval/throughput/mixture-balanced pooled-heavy) —
  never submit_call or occupancy columns cross-driver;
- positional ordinal matching is demoted to illustration everywhere (§8.2);
- KK requires macOS 26+/Metal 4 — a measurement-floor note only, irrelevant to shipping under the
  axis-2 recommendation.

**Axis 2 — shipping driver candidate: NO SWITCH recommended.** Nothing in the evidence motivates a
switch from MoltenVK: steady-state final-median parity at best, a replicated mixture-balanced
+5–8 ms/frame heavy-content GPU-execution deficit in both submission modes, ~8.4–10% whole-run
throughput loss, a ~24× cold-compile asymmetry of unknown cause (mitigated only by warm caches), a
hard macOS 26+/Metal 4 floor above the current minimum, and a younger driver stack. KK's first-heavy-
window advantage (3.1–3.7 ms) is real but does not reverse the aggregate. The spec's "if KK wins"
shipping scope is NOT activated; no .app packaging, signing, or per-driver shipping-cache work is
triggered. kk-infeasibility.md is NOT written: the infeasibility path is for a FAIL, and the runtime
demonstrably works — this is a measured NO-SWITCH recommendation on the shipping axis only.

**Residuals honestly open:**

- WSI rung 5 (swapchain recreation) untested on KK — no resize/exposure injection in the harness.
- Skinned-mesh close-up pixel witness unwitnessed on KK (timeline alignment limitation, T3 §9).
- Within-driver gpu config-invariance fails mixture balancing (sync pools −2.1…−2.7 ms gpu-med) —
  residual interaction, small vs the cross-driver deficit, touches no direction (§8.3).
- Mixture balancing covers measured counters only — latent scene state, draw/shader mix, scheduling
  not excluded; frame samples are not independent (§8.3).
- Wallclock-keyscript margin validity — T16 margins are frame-indexed-strict; the formal Q3 test is
  inconclusive for this reason (§4.2).
- The sync toggle validates the two-driver testbed for medians/throughput, not lanes themselves;
  lane-level portability remains to be proven per-lane in WS3 (T8–T11).
- KK-async steady-state presentation is acquire-limited in heavy content (35.2 ms median) — a
  structural observation about KK's swapchain, noted for WS3 lane design, not a defect verdict.
- Analyzer validity banner was presence-not-agreement at batch time (§4.1); rows verified
  independently; pinning fixed post-hoc (§8.7).

### 8.7 Post-review corrections to tooling

Following sol's verifier-defect finding (§4.1), t5-analyze.py was corrected to pin the nine rundir
IDs explicitly rather than globbing `newest_rundir`, and the validation tightened. The analysis
output frozen in work/perf/t5-analysis-output.txt is unaffected (same input rows, independently
verified correct); the fix prevents silent row substitution in any future rerun.

## 8b. T5b strict-compliance follow-up — execution record (2026-12-21)

- Design: work/perf/p1-t5b-followup-design.md v5 (sol-ratified; AMEND×2 → RATIFY chain in
  sol-t5b-rereview.md / sol-t5b-ratify5.md). Analysis: work/perf/p1-t5b-analysis.md revision 2,
  integrating the sol results review (sol-t5b-results-review.md, verdict AMEND).
- Batch evidence manifest: work/perf/t5b-batch-manifest.json. 5 of 7 capped launches consumed,
  zero retries, launch ordering unbroken, per-row prelaunch env audits clean.
- **Process deviation registered:** §7 per-attempt seals for control rows were written after the
  successor launches (formal sequencing not establishable for the control triple); probe-row
  raw-media sealing retrospective. No retro-dating; custody unrepairable for this batch.

### Requirement (a) — internal scene-target resolution: PARTIAL — sampled extent proven, continuity/duration unproven

Probe t5b-kk-res1440 (KK, output 3440×1440, native scale pinned): the frozen Appendix A
discriminator — independently reproduced in review — resolves the sampled scene-class typed-triple
attachment extent to **3440×1440 on all four captured frames f4500–4503** (full output extent),
corroborated by source suffix, color/depth decode, and exact halving chain (full-precision
intersection [3440,3441]×[1440,1441]). All 13 reached cadence ordinals decodable at 3440×1440;
effective native/scale settings evidenced in-log; gameplay HUD witnessed at the four capture frames.
**Limits, exactly:** this is a sampled attachment extent at four frames — not an active render-area
claim, not uninterrupted extent, not a 1440 oracle result. The row's own cadence screenshots show
the CUSTOMIZE CONTROLS modal at f6150 and later, inside the heavy segment: active uninterrupted
gameplay duration is not proven, and ≥120 s at verified internal extent is not proven. Continuity
stays OPEN as split evidence (design §6.2.6). One spec-wording deviation is owner-visible: depth
attachments decode full-size (40/252), contradicting design §6.2.2's literal half-scale
preregistration — consistent on golden and probe, so evidence rather than corruption, but a
literal mismatch either way.

### Requirement (b) — real Lane-A oracle assertions on KK: NOT DELIVERED — INVALID-ground

Probe 0 (MV probe vs frozen MV reference) emitted a raw oracle PASS but failed the frozen
admissibility overlay: the probe and reference were not at the same gameplay state at required
f10250 (menu vs gameplay) nor across the witness window (modal vs gameplay), and the pixel
thresholds admitted this observed mismatch. Quantitatively: lane-b counted f10250 as pass at mean
34.46/255 with 47% hot cells, under effective ceilings that exceed the metrics' possible ranges
(hot-fraction ceiling 1.0706 > 1.0; worst-cell ceiling 257.44 > 255) — actual lost discrimination.
**Attribution is unseparated:** golden binary 8c2a9fd6 (worktree 2acf5d6) differs from probe
binary fedebef4 (worktree bc9472b); input/state nondeterminism, binary/config drift, and capture
effects were not separated by this batch. Probe 1 (KK) skipped per frozen rule; no KK Lane-A
comparison exists. Any future Lane-A evaluation first needs a contract revision that re-establishes
discrimination at the required keys.

### Requirement (c) — redesigned isolation control: FORMAL RESULT INVALID (§7 sequencing); descriptive sensitivity evidence delivered

The three control rows observably ran async → sync → async in strict order with correct
per-row effective-mode witnesses and clean prelaunch env audits; the sync row shows a >1,800×
final-heavy gpu_wait median contrast (12.347 ms vs ~0.006 ms, archived sync anchors ~13.3 ms) —
a sensitivity indication for the witness detector on this workload. **However:** the machine
verdict is retracted as authority — the analyzer demonstrably PASSes the same async rundir in all
three slots, PASSes rows swapped out of order, and PASSes negative cases (empty CSV, DEVICE LOST,
foreign stdout witness); and the contemporaneous §7 seals required for custody do not exist.
Therefore **no admissible batch PASS exists**: the formal outcome (design §6.3) is INVALID / §7
sequencing not established. What is retained is the verified descriptive observation — not
harness-hygiene evidence in the frozen sense. T5 Q3 stays formally inconclusive regardless.


## 9. Sol adversarial review — integration record

Review: work/perf/sol-t5-review.md (gpt-6.2-sol:xhigh, 2026-12-21, raw-trace-validated).
Verdict: **INVALIDATE — the revision-1 verdict as written, explicitly not the nine runs.**

| finding | severity | integration |
|---|---|---|
| B1 PASS gate self-upgraded despite unratified substitutions | blocker | §2 rewritten — gate OPEN; disposition downgraded |
| B2 Q3 formal PASS unsupported (margins/margins-not-applied/insensitive control/occupancy not equal-zero/E−D1 outside band) | blocker | §4.2 rewritten — formal INCONCLUSIVE + descriptive equivalence; §8.5 updated |
| M3 Q1 PORTABLE overreach (no metric primacy; p90 anti-replicates; "centering" retrospective) | major | §4.3 rewritten — exploratory replication for medians/throughput, confirmatory inconclusive |
| M4 mixture counterfactual | major | §8.3 replaced with sol's stratified balancing — core effects survive, gpu-invariance residual opened |
| M5 GPL attribution factually wrong | major | §3 tier 4 + §6 + §8.6 corrected — asymmetry stands without explanation |
| M6 "no upside at any point" disproved (ord1 KK faster) | major | §4.4 corrected; first-window advantage now reported in §6/§8.6 |
| M7 §5b table not workload-matched / boundary-sensitive / T3 understatement | moderate | §5b caveats added; §5/§8.2 T3 numbers corrected (+7.04/+7.04/+11.60/+2.71; two remap windows favor KK) |
| M8 analyzer validity overpromises; prediction provenance | moderate | §4.1 verifier defect registered; §8.1 provenance corrections; §8.7 tooling fix |
| M9 rounding/labels (+8.38/+8.32%, whole-run not final throughput, +0.3, +7.7) | minor | corrected throughout |

Sol's "may stand" list, confirmed here: KK boots, renders the sampled content, and runs the canon;
the toggle's end-to-end direction replicates; dominant wait columns differ by driver×mode; the
observed aggregate heavy-window/timing and whole-run throughput disadvantage survives the tested
counterfactual; the measured cold-compile asymmetry stands without its GPL explanation; retaining
MoltenVK as shipping default is defensible.

---

## 10. Owner decisions (2026-12-21, OWNER-RESOLVED)

- **Axis 1: strict-compliance follow-up commissioned before acceptance.** The owner declined both
  immediate ratification-and-acceptance and the measurement-role fallback. A small capped probe
  round — pre-registered, sol-reviewed design — must first deliver: (a) proven internal scene-target
  resolution, (b) real Lane-A oracle assertions (internal attachments, masks, missing-capture per
  p0-oracle-lanes.md), and (c) a redesigned isolation control sensitive to the failure it claims to
  detect, under margins valid for wallclock replay. Axis-1 acceptance will be decided on that
  evidence. Follow-up pre-registration: work/perf/p1-t5b-followup-design.md.
- **Axis 2: keep open.** NO SWITCH stands as the operating recommendation (MoltenVK remains the
  shipping driver; no packaging work proceeds), but the shipping question is not formally closed —
  it may be revisited after Mesa/KK maturation or if KK's first-heavy-window advantage proves
  dominant in other workloads.
- **Axis 1 final-frame decision (2026-12-21, OWNER-RESOLVED): option (i) — commission another round.**
  On the T5b evidence the owner chose to commission a discrimination-restoring oracle-contract
  revision plus a §7-conformant isolation-control re-run (the redesign prerequisites documented in
  §8b), declining both immediate ratification-with-Lane-A-waived (ii) and the measurement-role
  fallback (iii). Axis 1 stays OPEN until that round's evidence is in. The round's pre-registration
  must solve, at minimum: oracle ceilings validated against metric mathematical bounds at design
  time; analyzer non-vacuity proven by negative cases BEFORE any machine verdict is authority;
  §7 seals written contemporaneously per attempt before any successor launch; golden/probe binary
  identity or explicit attribution separation; gameplay-state continuity at required keys.

*Assembly status: revision 3 complete — T5b strict-compliance follow-up executed, sol results
review (AMEND) integrated, the commissioned evidence for requirements (a)/(b)/(c) recorded in §8b.
Owner decision recorded: axis-1 option (i) — discrimination-restoring oracle-contract revision plus
§7-conformant control re-run commissioned. Next: pre-registration of the follow-up round
(design → sol adversarial review → RATIFY → execution → analysis → review), then the axis-1
acceptance decision on that evidence; axis 2 stays at the NO SWITCH operating recommendation,
formally open.*
