# G5: Highest-Value Same-Quality Optimization

> [!IMPORTANT]
> **CONDITIONAL GATE:** **G5 is BLOCKED on [G1: Replayable Gameplay Baseline](g1-replayable-gameplay-baseline.md) (Scenario Manifest + pre-registered A/A repeatability) AND [G4: M2 Pro Profiling and Ranking](g4-m2-pro-profiling-and-ranking.md) (owner-reviewed, host-externally corroborated #1 bottleneck + Lane-4 resource baselines).** No hotspot or optimization is pre-selected. Implement strictly **one** measured change at a time in the #1 G4-demonstrated bottleneck, holding behavior, visual settings, and scene constant (`D-04`). Keep all existing defaults and fallbacks until paired A/B proof justifies changing them.

- **Status:** Conditional draft implementation spec (blocked on G1 + G4)
- **Ledger Gate Status:** `OPEN` (no optimization benchmarked or changed in this program; historical `P-01` / `P-02` must be re-measured in G4 first)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** [G0](g0-baseline-qualification.md) (staged packaging + exact-artifact preflight) + [G1](g1-replayable-gameplay-baseline.md) (Scenario IDs + A/A repeatability) + [G4](g4-m2-pro-profiling-and-ranking.md) (ranked hotspot + Lane-1/Lane-4 baselines)
- **Unlocks:** [G6: Visual Quality Evaluation](g6-visual-quality-evaluation.md) (measured headroom) and [G7: Integration Gate](g7-integration-gate.md) (disposition of G5 candidates—including empty set if no safe win exists)
- **Human / Owner Gates:** Owner sign-off on the selected #1 G4 target and pre-registered statistical/visual acceptance thresholds before authoring a subplan; owner approval before promoting any change to default-on
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [g0-baseline-qualification.md](g0-baseline-qualification.md) · [g1-replayable-gameplay-baseline.md](g1-replayable-gameplay-baseline.md) · [g4-m2-pro-profiling-and-ranking.md](g4-m2-pro-profiling-and-ranking.md) · [classc-overlap-and-cpu-cut.md](../classc-overlap-and-cpu-cut.md) · [classc-cpu-cuts.md](../classc-cpu-cuts.md) · [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md)

## Objective & Conditionality

Eliminate the highest-impact M2 Pro bottleneck ranked by G4 **without degrading visual quality (including temporal/TAA motion stability), correctness, physical memory footprint, attributable energy, or Windows/Linux behavior**.

Speedups achieved by lowering resolution/render scale, changing precision (`fp16`), toggling `optimal_layouts`, disabling `volumetric_fog`, or dropping effects are **strictly excluded** from G5 (those belong to [G6](g6-visual-quality-evaluation.md) if ever evaluated).

## Inputs, Preconditions & Isolation Boundaries

- **Preconditions:**
  - G4 owner-reviewed #1 hotspot with host-external corroboration + Lane-1 timing and Lane-4 footprint/power baselines.
  - G1 Scenario & Save-Seed Manifest entries (by `scenario_id`) and pre-registered A/A noise floor for every affected scene.
  - Cross-phase statistical decision rule (`G5-Q1`) and visual quality metrics (`G5-Q4`) pre-registered in the ledger **before** candidate A/B benchmarking starts.
- **Candidate inspection points (conditional on G4 ranking — exact symbols/toggles are unverified source leads until inspected read-only if G4 implicates them):**
  - `recomp/runtime/os/vk_render.cpp`: `precompile_ops`, `borner_transit`, `submit_locked`, draw translation / bind-cache / bank-set paths.
  - `recomp/runtime/os/nvn_gpu.cpp`: GPU thread queue execution, `Fence`/`Wait` sync overhead, virtual vblank pacing, `max_in_flight`.
  - `recomp/runtime/os/present.cpp`: SDL3 event loop / Metal layer / drawable presentation.
- **Cross-platform, reversibility & private-evidence boundaries:**
  - Gate Darwin-only changes behind `#ifdef __APPLE__` (or Darwin-only modules) and preserve Windows/Linux code paths. Note honestly that macOS guard inspection + macOS `verif/` verifies source guard hygiene and macOS execution only; unexecuted Windows/Linux binaries remain unverified unless cross-build/CI is required under `G7-Q4`.
  - Keep every G5 change reversible behind a frozen fallback/toggle (`G5-Q2`) until G7 completes.
  - **Private-evidence boundary:** Raw A/B CSVs, paired snapshots, motion captures, `.trace` bundles, caches, and logs stay strictly private (referenced only by private evidence IDs/hashes; publish only sanitized aggregate distributions per [correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L10)).

## Scope & Non-Goals

- **In scope:** Single-variable same-quality optimization targeting G4's #1 hotspot, paired A/B evaluation (>=3 interleaved pairs per affected `scenario_id`), still + motion/temporal correctness oracles, footprint/power comparisons, and full `verif/` + exact-artifact preflight.
- **Out of scope / explicit anti-patterns (must NOT repeat):**
  - **Do NOT redo upload pre-warming:** Prior work (`P-01`, [classc-overlap-and-cpu-cut.md](../classc-overlap-and-cpu-cut.md)) ruled out pre-warming with 0–1 frame lead.
  - **Do NOT claim wins from confounded runs:** Unverified toggles such as `overlap_upload` or `RECOMP_DESWIZZLE_STNP` stay opt-in and unpromoted unless clean paired A/B proves a net win.
  - **Do NOT assume a native Metal rewrite is needed:** Target the G4-proven bottleneck first.
  - **Do NOT alter shipped visual defaults (`D-04`).**

## Technical Design & Protocol

### 1. Paired Artifact Provenance & Mandatory Per-Run State Reset

- **Paired Artifact Provenance Manifest:** Every A/B comparison must record a full provenance manifest for **both** Baseline (`A`) and Candidate (`B`): git commit + clean tree status, dev `recomp_main` SHA-256, G0-staged `.app` executable SHA-256, bundled `libMoltenVK.dylib` and `libSDL3.0.dylib` SHA-256, `codesign` verification status, active patch/toggle settings, and G0 preset manifest ref.
- **Strict isolation & per-run reset:**
  - Launch exclusively via G0's verified fail-closed LaunchServices procedure on G0's staged `.app`.
  - Before **every** individual `A` or `B` run, reset isolated `RECOMP_SAVE_DIR` from the Scenario Manifest's golden save seed **and** reset/re-verify the complete cache lane (`RECOMP_DATA_DIR`) with explicit SHA-256 checks (`A` and `B` must maintain independent per-artifact cache provenance so neither contaminates the other).

### 2. Interleaved Paired A/B Benchmarking (Clean Timing vs. Separate Resource/Diagnostic Lanes)

- Run **at least 3 interleaved A/B pairs per affected `scenario_id`** (`A, B, A, B, A, B` or counterbalanced) using **Lane-1 `RECOMP_FRAME_CSV`-only** (`RECOMP_PERF`, `RECOMP_GPU_PROFILE`, snapshots, and readbacks all OFF). Treat `RECOMP_FRAME_CSV` as an instrumented comparator inheriting G0's `G0-Q5` overhead qualification and `gpu_ms` warmup-trim rule; label `gpu_ms` diagnostic until `G0-Q5`/`G4-Q3` resolve.
- **Full distribution reporting:** Report per-run and paired-aggregate distributions (never averages alone):
  - `interval_ms`: `p50`, `p95`, `p99`, `max`, and `>33.3 ms`, `>50 ms`, `>100 ms` frame counts.
  - Diagnostic `gpu_ms` distribution.
- **Separate resource & diagnostic corroboration:** Measure physical memory footprint/peak and attributable power/energy against G4 Lane-4 baselines in dedicated Lane-4 runs (strictly separate from Lane-1 timing), plus separate Lane-2/Lane-3 checks confirming the targeted bottleneck actually moved without shifting work elsewhere.

### 3. Correctness, Still + Motion Visual Oracle & Exact-Artifact Preflight

- Run affected `recomp/verif/` tests and full `verif/` with `RECOMP_VK_TEST_EXE` using **G0's exact-artifact (dev + non-mutating packaged `.app`) preflight rule** -> **0 failures, 0 skips**.
- **Hot paths affecting rendered output, shaders, precision, pipeline state, presentation, or synchronization:**
  - On **separate non-timing verification runs** (`RECOMP_SHOW_FPS=false`), run a **non-empty still pixel/semantic oracle** (matched layout/color/features against Baseline `A`) **AND a matched motion / temporal-stability (TAA) oracle** using the macOS motion-capture method verified under `G6-Q4` (no capture harness is claimed to exist yet). Stills alone do **not** suffice to promote render-affecting optimizations as same-quality (aligned with [G6](g6-visual-quality-evaluation.md) and [correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L24)).
- Where texture/upload/descriptor/memory paths are touched, audit read-only and run separate verification passes with diagnostic checks (such as `RECOMP_TEX_AUDIT` / `RECOMP_NAN_SCAN` if confirmed available) to verify zero stale textures or unexpected NaNs/Infs.

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

1. Improvement on the target metric(s) satisfies the **pre-registered quantitative decision rule (`G5-Q1`)** across >=3 interleaved A/B pairs (exceeding G1 A/A repeatability with consistent directional wins).
2. Zero unexplained regressions in frame pacing (`p95`/`p99`/hitches), physical footprint/peak, or attributable energy (against G4 Lane-4 baselines).
3. Same-quality visual verification passes **both** the non-empty still oracle **and** the matched motion/TAA oracle (for any render/sync/presentation-affecting path).
4. Paired Artifact Provenance Manifest, full `verif/`, and G0 dev + packaged `.app` preflight/codesign checks all pass after the final edit.

### Stop & Rejection Rules

- **Reject / revert** (or keep disabled behind its toggle) if:
  - A/B delta fails the pre-registered `G5-Q1` threshold against A/A noise,
  - any non-target scene, tail metric (`p99`, hitches), memory footprint, or energy regresses beyond tolerance,
  - still OR motion/TAA visual verification fails (or motion verification is unavailable for a render-affecting change),
  - any cache reset/hash verification fails or `verif/`/preflight fails.

## Review & Ledger Handoff

- **Independent corroboration:** Re-verify paired artifact manifests, raw A/B CSV distributions, still + motion oracle outputs, Lane-4 footprint/power deltas, and `verif/` + preflight runs independently.
- **Contrarian review (`agy`):** Attack A/B pairing hygiene (per-run save/cache reset, thermal drift), hidden quality or temporal/TAA degradation, instrumentation bias (`G0-Q5`), and resource tradeoffs.
- **Ledger updates:** Record hypothesis, paired artifact digests, pre-registered rule evaluation, full A/B distributions, visual/resource results, commit SHA, and disposition in [correctness-performance-ledger.md](../correctness-performance-ledger.md). Owner approval required before making any optimization default-on or advancing to another hotspot / G6.

## Concrete Task Breakdown *(Conditional on G1 + G4)*

- **G5-T1 — Hotspot lock & pre-registered rule confirmation:** Confirm the #1 G4 hotspot, G1 `scenario_id` targets, G1 A/A noise floor, and ledger-frozen `G5-Q1`/`G5-Q4` acceptance thresholds with owner sign-off.
- **G5-T2 — Optimization design, toggle & dual visual-oracle plan:** Audit the implicated source files read-only; specify the isolated change, reversibility toggle, Windows/Linux guards, and matched still + motion/TAA verification procedure (prior to subplan).
- **G5-T3 — Isolated implementation, preflight & visual-oracle verification:** Land the isolated change (via approved subplan), stage `.app` per G0, pass full `verif/` + dev/packaged preflight, and pass separate-run still + motion/TAA correctness oracles.
- **G5-T4 — Paired LaunchServices A/B & Lane-4 resource verification:** Generate the Paired Artifact Provenance Manifest, run >=3 interleaved A/B trials (`RECOMP_FRAME_CSV`-only) with mandatory per-run save/cache resets, plus separate Lane-4 footprint/power checks.
- **G5-T5 — Corroboration, contrarian review & disposition:** Run `agy` review, update the ledger, and obtain owner approval to keep/promote or revert before proceeding.

## Open Questions

- **G5-Q1 (Pre-registered Statistical Contract):** What exact rule defines "exceeds measured repeatability" across >=3 interleaved A/B pairs (directional consistency across all pairs, effect size vs. G1 A/A estimator, outlier policy, and maximum allowed `p99`/footprint/energy regression tolerances)?
- **G5-Q2 (Cross-Phase Toggle Policy):** Should every G5 optimization keep a frozen runtime kill-switch env var through [G7](g7-integration-gate.md) for instant paired A/B and rollback, and what naming/precedence convention governs it?
- **G5-Q3:** Should existing unpromoted macOS experiments (`overlap_upload`, `RECOMP_DESWIZZLE_STNP` — unverified source toggles) be re-tested under G5's clean paired A/B protocol to promote or prune them, or only inspected if G4 ranks Class C upload/deswizzle among top bottlenecks?
- **G5-Q4 (Pre-registered Visual Metric):** What exact still pixel/semantic metric AND motion/TAA temporal metric (e.g., bit-exact vs. bounded SSIM/PSNR/channel-delta + temporal stability threshold) define "same quality" for render-affecting G5 changes?
- **G5-Q5:** What stopping criterion governs G5 iteration — stop after landing the top #1 win, or iterate through #2/#3 bottlenecks until M2 Pro `p99` / `>33 ms` hitches meet an agreed budget?
