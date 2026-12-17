# G7: Integration Gate

> [!IMPORTANT]
> **CONDITIONAL GATE:** **G7 follows the completed disposition of [G3](g3-layered-fixes-and-regressions.md) and [G5](g5-same-quality-optimization.md) — explicitly INCLUDING an empty set** (zero proved original-guest defects and/or zero accepted G5 optimizations) — plus [G1](g1-replayable-gameplay-baseline.md) Tier-1 and Tier-2 Scenario Manifest completion. G7 does **NOT** depend on accepting any optional [G6](g6-visual-quality-evaluation.md) enhancement. Absence of a crash on one run is NOT full coverage; every untested mission/route/control and missing stock-console check must remain explicitly listed.

- **Status:** Conditional draft implementation spec (blocked on G1 Tier-1/Tier-2 + G3 disposition + G5 disposition)
- **Ledger Gate Status:** `OPEN` (combined validation, review trail, and covered-scenario scope remain open; no whole-program completion claim)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** Completed disposition of [G3](g3-layered-fixes-and-regressions.md) (zero or more accepted fixes) + completed disposition of [G5](g5-same-quality-optimization.md) (zero or more accepted optimizations) + [G1](g1-replayable-gameplay-baseline.md) Tier-1/Tier-2 Scenario & Save-Seed Manifest (+ `D-05` disposition from [G6](g6-visual-quality-evaluation.md) only if any default changed)
- **Unlocks:** Program milestone closure for this `port/macos-arm64` wave
- **Human / Owner Gates:** Settlement of `G7-Q1`–`G7-Q5` (save-compatibility contract before the first state-affecting G3 fix closes; cross-platform check depth; accepted residuals), live-play fallback only for explicit G1 manifest gaps, optional stock Switch 2 `1.2.0` captures, and final owner gate sign-off
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [g0-baseline-qualification.md](g0-baseline-qualification.md) · [g1-replayable-gameplay-baseline.md](g1-replayable-gameplay-baseline.md) · [g3-layered-fixes-and-regressions.md](g3-layered-fixes-and-regressions.md) · [g4-m2-pro-profiling-and-ranking.md](g4-m2-pro-profiling-and-ranking.md) · [g5-same-quality-optimization.md](g5-same-quality-optimization.md) · [gate4-interactive-report.md](../gate4-interactive-report.md) · [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md)

## Objective & Conditionality

Validate the final integrated `port/macos-arm64` line end-to-end after all G3 and G5 dispositions (whether zero, one, or multiple changes landed):
- Prove full commit -> object -> dev executable -> staged `.app` provenance, automated `verif/` + exact-artifact preflight, and signature/dyld integrity.
- Prove stability, save/reload compatibility, reversibility, and timing/resource parity across **G1's canonical Tier-1 + Tier-2 Scenario Manifest** and heaviest G4 stress windows via LaunchServices.
- Publish an explicit, honest Residual Inventory listing every untested mission/route/control, cross-platform verification limit, hardware scope (`Apple M2 Pro` / tested macOS), and open stock Switch 2 `1.2.0` oracle gaps.

## Inputs, Preconditions & Isolation Boundaries

- **Integrated codebase:** Clean final commit on `port/macos-arm64` reflecting all accepted G3/G5 (and any `D-05`-ratified G6) dispositions, with zero unreviewed workarounds or unverified defaults.
- **Reversibility & save contracts:**
  - Any landed G3 guest patches remain version-fenced and reversible via the kill-switch frozen under `G3-Q2` (exact toggle name/precedence defined in the ledger, not assumed beforehand); landed G5 optimizations retain their `G5-Q2` fallbacks until explicitly retired.
  - Consume G1's **versioned save-seed manifest** and every **G3 Save-Impact Statement**; `G7-Q3` backward/forward save compatibility rules must already be settled before the first state-affecting G3 fix closes.
- **User data & private-evidence boundaries:**
  - Run exclusively via G0's fail-closed LaunchServices procedure under isolated `RECOMP_DATA_DIR` and `RECOMP_SAVE_DIR`. Protect owner saves, `recomp.ini`, and caches.
  - Generated guest C++, linked binaries, saves, caches, CSVs, screenshots, and traces stay strictly private (ledger records sanitized summaries + private evidence IDs/hashes only).

## Scope & Non-Goals

- **In scope:**
  - Full G0-compliant build, object provenance, non-destructive staged `.app` packaging with rollback retention, and exact-artifact preflight (dev + non-mutating packaged `.app`).
  - Paired LaunchServices integration matrix across **G1's Tier-1 + Tier-2 Scenario Manifest** (Corneria completion & transitions, checkpoint restart/retry, one alternate route, one representative late boss, credits), cold/warm transitions, copied-save compatibility, reversibility checks, and worst-case G4 stress scenes.
  - Cross-platform guard audit and complete Residual Inventory.
- **Out of scope:**
  - Overclaiming exhaustive "whole-campaign" coverage from G1's representative Tier-1 + Tier-2 matrix (uncovered missions/routes/modes must be listed explicitly).
  - Claiming unverified compatibility on untested Macs, OS versions, or Windows/Linux binaries, or hiding missing stock `1.2.0` checks.

## Technical Design & Protocol

### 1. Integrated Build, Provenance & Exact-Artifact Automated Gate

On the final clean `port/macos-arm64` commit (following G0's verified procedures):
1. Regenerate guest modules privately (`fullbuild.py` when `hooks.txt` or used-op `a64/*.py` changed) and/or validate full object provenance across all linked modules; relink (`link.py`).
2. Package into a fresh staged `SpaceAnimalsRecomp.app` without overwriting the prior known-good bundle until qualified; record commit SHA, object-provenance receipt, dev + bundled `.app` SHA-256, bundled `libMoltenVK.dylib` and `libSDL3.0.dylib` SHA-256, and confirmed settings.
3. Verify `file` reports `arm64`, `codesign --verify --deep --strict` exits `0`, and `otool` confirms `@rpath`/bundled library isolation on the promoted `.app`.
4. Run full `recomp/verif/` + Vulkan preflight for **both** the dev executable (`RECOMP_VK_TEST_EXE`) and the packaged `.app` executable via G0's non-mutating preflight path -> **0 failures, 0 skips** (covering all existing tests plus every G3/G5 regression added).

### 2. Paired LaunchServices Matrix (Consuming G1 Scenario Manifest)

Execute against G1's Scenario & Save-Seed Manifest (G1 is sole producer; G7 invokes a documented owner-approved live-play fallback only for explicit gaps):
1. **Tier-1 + Tier-2 representative campaign coverage:**
   - Corneria mission completion & inter-mission transition (`gate4-interactive-report.md` closure).
   - Checkpoint restart / retry loops, any landed G3 bug-fix regressions (patched vs. no-patch toggle), and reachable historical controls (`E-05` Nintendo `1.1.0`/`1.2.0` cases re-verified per `G2-Q4`, with live-run feasibility scoped in `G7-Q2`).
   - Covered alternate route, representative late boss, and credits + post-credits state.
2. **Complete cache transitions:** Both strictly reset **warm** (`pipelines.cache`, `pipelines.pso`, `pipelines.ok`, `shader_cache`) and strictly wiped **controlled cold** transitions with zero device loss, missing shaders, or abnormal hangs.
3. **Copied-save reload compatibility (governed by settled `G7-Q3` + G3 Save-Impact Statements):**
   - Load pre-program / baseline copied save seeds (from G1's versioned seed manifest) on the integrated build and verify the required outcome.
   - Save on the integrated build, reload from disk, and verify state integrity and rollback/no-patch behavior if applicable.
4. **Worst-case stress & separate-lane parity:**
   - **Lane 1 (`RECOMP_FRAME_CSV`-only, instrumented comparator per `G0-Q5`):** Reproduce the heaviest G4 `scenario_id`s and confirm combined changes preserve or improve `p50`/`p95`/`p99` intervals and hitch counts vs. G1/G4/G5 Lane-1 baselines.
   - **Lane 4 (strictly separate attributable resource runs):** Measure physical footprint/peak and verified macOS energy/power (if available) against **G4/G5 Lane-4 attributable resource baselines** (never mixing timing and resource runs in one pass).

### 3. Cross-Platform Guard Audit & Residual Accounting

- Audit all G3–G6 diffs for Darwin-only `#ifdef __APPLE__` / module isolation and Windows/Linux guard hygiene. Unless Windows/Linux cross-build or CI runs under `G7-Q4`, state the residual honestly as: **"macOS behavior verified; Windows/Linux preservation source-inspected but unexecuted."**
- Compile a formal **Residual & Untested Scope List** enumerating:
  - every campaign mission, route, boss, or mode not covered by G1 Tier-1 + Tier-2,
  - every Nintendo `1.1.0`/`1.2.0` control verified only statically (not triggered live),
  - missing stock Switch 2 `1.2.0` behavior/visual parity captures,
  - hardware scope strictly limited to tested Apple M2 Pro / macOS version,
  - current pinned-MoltenVK / long-tail limitations (`DARWIN-DEFERRED.md §1` `graphicsPipelineLibrary`, §2 `shaderQuadControl` as a current pinned-MoltenVK 1.4.2 limitation rather than a proved permanent hardware ceiling, and §9 deliberate long-tail items).

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

1. Full G0-compliant provenance build, non-destructive staged `.app` promotion, `arm64`/`codesign`/`otool` checks, and `verif/` + dev/packaged preflight all pass with **0 failures and 0 skips**.
2. Paired LaunchServices runs across G1's Tier-1 + Tier-2 Scenario Manifest, warm/cold transitions, copied-save reload matrix, reversibility controls, and worst-case stress scenes pass with zero crashes (`PANIC`/`DEVICE_LOST`/access violation), zero unexplained Lane-1 timing regressions vs. G1/G4/G5 baselines, and zero unexplained Lane-4 footprint/energy regressions vs. G4/G5 baselines.
3. Explicit Residual & Untested Scope List and cross-platform wording accurately reflect what was executed vs. source-inspected vs. untested.

### Stop & Rejection Rules

- **Reject gate closure** if combined G3+G5 changes introduce any cross-fix regression, break copied-save compatibility (`G7-Q3`), regress Lane-1/Lane-4 baselines, fail `verif/`/preflight, or diverge from exact artifact provenance.
- **Never claim** "full-campaign complete," "works on all Macs," "Windows/Linux tested," or "matches stock Switch 2" beyond directly observed evidence.

## Review & Ledger Handoff

- **Independent corroboration:** Independently re-run `verif/` + dev/packaged preflight, `codesign --verify`, copied-save reload matrix, and load-bearing LaunchServices checks on the final `.app`.
- **Contrarian review (`agy`):** Attack combined G3+G5 interactions, save compatibility across patched vs. unpatched saves, hidden gaps between representative scenarios and full-game claims, Windows/Linux guard honesty, and residual accuracy.
- **Ledger updates:** Record final commit, full provenance digests, Lane-1/Lane-4 summary tables, private evidence IDs/hashes, `agy` review disposition, and the Residual List in [correctness-performance-ledger.md](../correctness-performance-ledger.md). Requires final owner gate approval.

## Concrete Task Breakdown *(Conditional on G1 Tier-1/Tier-2 + G3/G5 Dispositions)*

- **G7-T1 — Integrated provenance build & staged packaging:** Produce the combined commit's object-provenance receipt, staged `SpaceAnimalsRecomp.app`, rollback retention, and exact artifact fingerprints per G0.
- **G7-T2 — Automated suite, exact-artifact preflight & cross-platform audit:** Run full `verif/` + dev/non-mutating packaged `.app` preflight (0 skips/failures), `file`/`codesign`/`otool`, and cross-platform source/CI checks (`G7-Q4`).
- **G7-T3 — G1 Tier-1/Tier-2 & worst-case LaunchServices integration:** Run paired LaunchServices validations across G1's Scenario Manifest (Corneria completion, checkpoint restart, alternate route, late boss, credits) plus separate Lane-1 timing and Lane-4 footprint/power runs on worst-case G4 scenes.
- **G7-T4 — Cache transition, save-compatibility & reversibility checks:** Verify warm/cold cache transitions, pre-fix/post-fix copied-save matrix (`G7-Q3` + G3 Save-Impact Statements), and frozen G3/G5 rollback toggles.
- **G7-T5 — Residual inventory, final contrarian review & owner sign-off:** Finalize the Residual & Untested Scope List, run `agy` contrarian review, update the ledger, and obtain final owner gate approval.

## Open Questions

- **G7-Q1:** For any Tier-2 scenario or live fallback not fully covered by G1's replayable Scenario Manifest, will the owner run live play into isolated `RECOMP_SAVE_DIR` or authorize a fallback capture protocol?
- **G7-Q2:** Given `G2-Q4`'s re-verification of Nintendo `1.1.0`/`1.2.0` patch notes (e.g., Corneria restart, Aquas/Area 6 restart+refight freeze, Titania Goras, Venom cross-mode, and `1.1.0` checkpoint/gold-rings), which historical controls are feasible to trigger live in G7 vs. documented as G2 static/state-verified only?
- **G7-Q3 (Save-Compatibility Contract — must settle before first state-affecting G3 fix closes):** If a G3 original-game or runtime-state fix alters checkpoint/campaign state semantics, what exact backward/forward behavior is required for copied pre-fix saves (non-destructive auto-repair on load, crash-free load with unchanged progression, or controlled migration/rejection)?
- **G7-Q4 (Owner Cross-Platform Verification Depth):** Should G7 verify Windows/Linux preservation strictly as `"macOS behavior verified; Windows/Linux preservation source-inspected but unexecuted"`, or require a Windows/Linux compile/CI check for any shared-file changes before closing G7?
- **G7-Q5 (Owner Residual Sign-Off):** Which open residuals (missing stock Switch 2 `1.2.0` captures, untested Apple Silicon devices/macOS versions, uncovered campaign missions/routes, and `DARWIN-DEFERRED.md §9` long-tail items) are accepted as documented residuals at G7 close vs. held as blockers?
