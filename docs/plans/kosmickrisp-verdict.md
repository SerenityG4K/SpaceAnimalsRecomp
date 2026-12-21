# KosmicKrisp verdict — P1-T5 acceptance / fallback decision

**Date:** 2026-12-21 · **Status:** DRAFT — batch analysis sections marked PENDING are filled after the
combination-arm batch completes · **Spec:** docs/plans/specs/phase-p1-spec.md WS3 · **Subplan:**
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

### 4.1 Per-run validity gates — PENDING BATCH COMPLETION

<!-- filled from t5-analyze.py output: identity/env/cache/scene/witness validation per row -->

### 4.2 Q3 — inert-knob negative control (E vs D, T16 margins 2% med / 5% p99 / 5% occupancy) — PENDING

### 4.3 Q1 — sync-cost replication (A vs B on MoltenVK; C vs D on KK) — PENDING

Pre-registered logic: portable submission-architecture claims require same-direction deltas on both
drivers; verdict classes portable / driver-specific / inconclusive, no post-hoc reclassification.

### 4.4 Q2 — cross-driver parity at fixed config (A vs C sync, B vs D async) — PENDING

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
| KK-sync | pending batch confirmation | prediction: gpu_wait by construction |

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

## 8. Batch results — PENDING

<!-- the Q1/Q2/Q3 verdicts, per-run tables, and the T5 disposition get written here after
     t5-analyze.py runs on the completed batch; then sol adversarial review; then owner decision -->
