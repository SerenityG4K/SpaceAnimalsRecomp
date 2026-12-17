# G6: Visual Quality Evaluation

> [!IMPORTANT]
> **CONDITIONAL GATE:** G6 has three distinct conditional states aligned with [correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L27) and [correctness-performance-ledger.md](../correctness-performance-ledger.md#L26):
> 1. **Private observational prep** may run only after G1 provides visual-tagged `scenario_id`s and G4 provides baseline costs (defaults unchanged).
> 2. **Formal quality-vs-cost evaluation** is **BLOCKED on [G4](g4-m2-pro-profiling-and-ranking.md) baseline + [G5](g5-same-quality-optimization.md) disposition** (if zero G5 optimizations are accepted, G6 evaluates presets against the unmodified G4 baseline).
> 3. **Any shipped-default recommendation or change is STRICTLY BLOCKED on Owner Decision `D-05`** and matched still + motion + resource evidence.

- **Status:** Conditional draft implementation spec (blocked on G1 + G4/G5; default changes blocked on `D-05`)
- **Ledger Gate Status:** `OPEN` (`D-05` currently `PROPOSED`: faithful presentation default with opt-in enhancements; whether saved resources may fund visibly better defaults is `OPEN`)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** [G1](g1-replayable-gameplay-baseline.md) (visual-tagged Scenario IDs) + [G4](g4-m2-pro-profiling-and-ranking.md) (Lane-1/Lane-4 baselines) + [G5](g5-same-quality-optimization.md) (completed disposition, zero or more accepted wins); Owner Decision `D-05` for any default change
- **Unlocks:** Optional preset/default decision feeding [G7: Integration Gate](g7-integration-gate.md) (**G7 does NOT depend on accepting any optional G6 enhancement**)
- **Human / Owner Gates:** Owner Decision `D-05` (`G6-Q1`); scope/motion-capture sign-off (`G6-Q2`, `G6-Q4`); optional stock Switch 2 `1.2.0` captures for cross-platform visual parity claims (`G6-Q5`)
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [g1-replayable-gameplay-baseline.md](g1-replayable-gameplay-baseline.md) · [g4-m2-pro-profiling-and-ranking.md](g4-m2-pro-profiling-and-ranking.md) · [g5-same-quality-optimization.md](g5-same-quality-optimization.md) · [2026-12-11-exact-resolution-design.md](../2026-12-11-exact-resolution-design.md) · [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md) · [DEV-NOTES.md](../../DEV-NOTES.md)

## Objective & Conditionality

Evaluate whether Apple Silicon headroom established by G4/G5 can preserve native composition/output while improving image quality on matched scenes—comparing **current faithful rendering**, **measured cheaper equivalents**, and **proposed visual enhancements** as strictly separated presets or experiments.

**Missing stock Switch 2 `1.2.0` footage is NOT a blocker** for comparing Mac presets side-by-side and measuring visual vs. resource tradeoffs. However, any claim that a preset matches stock console appearance stays explicitly `OPEN` until matched `1.2.0` stock captures exist.

## Inputs, Preconditions & Isolation Boundaries

- **Matched scenes, launch path & provenance:** Consume G1 visual-tagged `scenario_id`s verbatim using G0's staged `SpaceAnimalsRecomp.app`, G0's fail-closed LaunchServices procedure, and G0's preset manifest in isolated `RECOMP_DATA_DIR` / `RECOMP_SAVE_DIR`.
- **Enhancement separation:** Track every enhancement strictly separately from correctness fixes ([correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L11), `D-04`). Do not alter shipped defaults during evaluation.
- **Unverified codebase & platform claims (require read-only verification before running G6 experiments):**
  - **Fast-math semantics (`host_main.cpp`, MoltenVK config, shader corpus):** Review flagged that `MVK_CONFIG_FAST_MATH_ENABLED=1` vs. `RECOMP_NO_MVK_FAST_MATH=1` may **not** test fast-math ON vs. OFF (if `RECOMP_NO_MVK_FAST_MATH=1` falls back to MoltenVK mode `2` on-demand and the shader corpus lacks `FloatControls2`/fast-math decorations). Verify `host_main.cpp`, MoltenVK fast-math documentation (`0`=off, `1`=always on, `2`=on-demand), and the shader corpus read-only before running precision experiments; include an explicit fast-math-OFF arm (`0` if verified) rather than treating `RECOMP_NO_MVK_FAST_MATH=1` as fast-math OFF.
  - **`shaderQuadControl` vs. `VK_KHR_shader_maximal_reconvergence` (`DARWIN-DEFERRED.md §2`):** Review challenged `DARWIN-DEFERRED.md §2`'s claim that neither extension is exposed and "neither can ever be" (reporting `VK_KHR_shader_maximal_reconvergence` is exposed and `shaderQuadControl` was disabled in MoltenVK 1.4.2 as non-working rather than proved permanently impossible). Treat both claims as **unverified against baseline `vkcap` logs and MoltenVK notes** until checked; classify `shaderQuadControl` as a **current pinned-MoltenVK limitation** to re-check on MoltenVK upgrades, with stock Switch 2 `1.2.0` parity `OPEN`.
  - **Motion capture & other renderer hooks:** Claims regarding `record.cpp` being stubbed on non-Windows, `upsample.frag` / `volumetric_fog_light.comp` / SSAO bank-3 shaders, `vk_render.cpp` 1px windowed blit (`2293x960` -> `959`), and `settings.h` defaults (`fp16`, `optimal_layouts`, `resolution_oversample`, `volumetric_fog`) are treated as unverified source/prior-doc leads until verified read-only during G6 prep.
- **Private-evidence boundary:** Raw stills, motion captures, swapchain dumps, CSVs, and traces stay strictly private (referenced only by private evidence IDs/hashes). **Only a sanitized aggregate quality-vs-cost summary matrix** may be published ([correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L10)).

## Scope & Non-Goals

- **In scope (strictly separated preset/experiment buckets):**
  1. **Bucket A — Faithful baseline:** Shipped defaults (plus any G5-accepted same-quality win; if zero G5 optimizations were accepted, Bucket A equals the G4 baseline).
  2. **Bucket B — Cheaper / budget presets:** Any lower-cost settings audited honestly for both resource savings and visual regressions (never labeling reduced effects, lower resolution, or precision cuts "same quality").
  3. **Bucket C — Visual enhancement experiments (subject to `G6-Q2` scope lock):** Resolution/supersampling (`render_scale = 100` vs. `resolution_oversample` vs. sub-native `render_scale`), volumetric fog + deferred compute-stage FOV alignment (`fov != 100`) / SSAO projection audit, precision/layout audits (`fp16`, `optimal_layouts`, verified fast-math ON vs. `0`/OFF), `shaderQuadControl` fur/silhouette inspection, and presentation/1px windowed-blit fidelity.
- **Out of scope (unless explicitly added by owner under `G6-Q2`):**
  - HDR10 output, gray-haze ellipses (`DEV-NOTES.md` lim 25), Opus/GameChat voice, or the 80 untranslated DLSS tensor shaders (`DARWIN-DEFERRED.md §9`).
  - Silently changing defaults before Owner Decision `D-05`.

## Technical Design & Protocol

### 1. Split Scene-Matching Rules (Resolving the Resolution-Axis Contradiction)

- **Non-resolution comparisons** (precision, fast-math, fog/FOV, layouts, presentation): Match **output AND internal resolution**, `scenario_id`, camera motion, and gamestate identically across presets.
- **Resolution-axis comparisons** (`render_scale = 100` vs. `resolution_oversample` vs. sub-native `render_scale`): Hold **host display/output resolution, `scenario_id`, camera motion, and gamestate** constant while explicitly recording the intended internal-resolution delta and scaling path (`2026-12-11-exact-resolution-design.md`).

### 2. Matched Still + Motion Evaluation Matrix (6 Mandatory Axes)

Every preset comparison must inspect **both matched stills AND matched motion sequences** (a clean still never proves temporal/TAA stability). Motion evaluation requires a **verified macOS motion-capture method (`G6-Q4`)** settled before formal G6 execution (no capture tool is claimed to exist yet). If no valid motion-capture method is available, temporal/TAA stability must be marked `UNVERIFIED` and no equivalent-quality or default-change recommendation may close.

Required evaluation axes:
1. **HUD & text:** Readability, sharpness, wide-aspect centering, scaling edges (including 1px windowed-blit check).
2. **Edges & fine detail:** Fur (Pepper/Fox/Peppy), Arwing silhouettes, fine geometry under pinned MoltenVK.
3. **Fog & atmosphere:** Volumetric fog density, banding, silhouette artifacts, and `fov != 100` alignment.
4. **Lighting & shading:** Specular/PBR precision (`fp16` / verified fast-math `0` vs. `1`), shadow transitions, absence of NaNs or feedback hazards (`optimal_layouts`).
5. **Temporal stability (motion):** TAA shimmer, disocclusion/camera-cut ghosting, reticle stability.
6. **Effect-heavy combat:** Particle/explosion overdraw, alpha blending, and frame-pacing stability under peak load.

### 3. Separate Clean Cost Accounting

For each evaluated preset, run separate Lane-1 `RECOMP_FRAME_CSV` runs (inheriting G0's `G0-Q5` overhead qualification and warmup-trim rule) and separate Lane-4 footprint/power runs (`RECOMP_SHOW_FPS=false` reserved for visual capture passes) so every visual finding pairs with exact `p50`/`p95`/`p99`, hitch counts, physical footprint, and attributable energy (or `UNAVAILABLE` if not measured).

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

1. Read-only pre-check verifies fast-math modes, `vkcap` quad-control/reconvergence status, candidate shader/settings flags, and a working macOS motion-capture method (`G6-Q4`).
2. Side-by-side private still + motion evidence (`RECOMP_SHOW_FPS=false`) and separate clean Lane-1/Lane-4 cost runs are completed for Buckets A, B, and C across all 6 axes.
3. Sanitized aggregate quality-vs-cost matrix and explicit `D-05` recommendation are presented to the owner (shipped defaults remain unchanged unless the owner ratifies a specific preset change under `D-05`).

### Stop & Rejection Rules

- **Reject any "equivalent quality" claim** backed only by stills (missing motion/TAA check) or obtained via reduced resolution, disabled effects, or unverified `fp16`/fast-math cuts.
- **Reject any fast-math precision claim** unless a verified fast-math-OFF (`0`) control arm was tested against `1`/default.
- **Keep `optimal_layouts` disabled by default** unless its intra-pass feedback hazard is proved absent across all tested scenarios.
- **Never publish** raw game screenshots or motion captures in the ledger/public matrix.

## Review & Ledger Handoff

- **Independent corroboration:** Independently inspect private still/motion captures, fast-math/vkcap verification records, and clean Lane-1/Lane-4 preset cost tables.
- **Contrarian review (`agy`):** Hunt for hidden precision regressions (`fp16` / fast-math), TAA ghosting/shimmer in motion, feedback hazards, confounded resolution comparisons, and publication-boundary leaks.
- **Ledger updates:** Record the sanitized aggregate quality-vs-cost matrix, private evidence IDs/hashes, `D-05` owner resolution, and remaining stock `1.2.0` visual-parity oracle gaps in [correctness-performance-ledger.md](../correctness-performance-ledger.md).

## Concrete Task Breakdown *(Conditional on G1 + G4/G5; defaults on D-05)*

- **G6-T1 — Pre-evaluation audit, motion-capture lock & preset matrix:** Audit `host_main.cpp`, `vkcap` logs, MoltenVK fast-math `0`/`1`/`2` semantics, shader corpus float-control flags, and settle `G6-Q2`–`G6-Q4` (motion-capture method + Bucket A/B/C preset matrix).
- **G6-T2 — Matched still + motion scenario selection:** Map G1 visual-tagged `scenario_id`s across all 6 visual axes (HUD/text, fur/edges, fog, lighting, TAA motion/cuts, combat effects).
- **G6-T3 — Private visual capture & separate clean cost runs:** Capture private stills + motion sequences (`RECOMP_SHOW_FPS=false`) AND separate Lane-1 CSV + Lane-4 footprint/power runs for each preset.
- **G6-T4 — Precision, hazard & presentation evaluation:** Evaluate `fp16`, `optimal_layouts`, verified fast-math `0` vs. `1`, fog+FOV alignment, `shaderQuadControl` edges, and 1px windowed scaling under split matching rules.
- **G6-T5 — Contrarian review, `D-05` owner decision & sanitized ledger handoff:** Run `agy` review, present the sanitized quality-vs-cost report to settle `D-05`, and record dispositions in the ledger.

## Open Questions

- **G6-Q1 (Owner Decision `D-05`):** After G5 same-quality disposition, should visibly higher quality remain opt-in while keeping faithful defaults, or may a measured enhancement spend part of saved headroom in shipped defaults?
- **G6-Q2 (Owner Scope Choice):** Which optional Bucket-C experiments beyond existing runtime/ini toggles are authorized for G6 (e.g., compute-stage fog+FOV alignment, 1px windowed-blit fix, or whether a native macOS upscaler such as MetalFX is explicitly out of scope)?
- **G6-Q3:** After auditing `host_main.cpp`, MoltenVK fast-math mode `0`/`1`/`2`, and the shader corpus read-only, should G6 test `MVK_CONFIG_FAST_MATH_ENABLED=0` (true fast-math OFF) alongside `1` (always-on) and `RECOMP_NO_MVK_FAST_MATH=1` (mode `2`)?
- **G6-Q4:** Because `record.cpp` is reported as non-functional/stubbed on non-Windows (unverified against source), what exact macOS motion-capture method (external lossless screen capture vs. sequential snapshot bursts on non-timing runs vs. a separately approved capture hook) will G6 validate to evaluate TAA/motion quality?
- **G6-Q5:** Which specific visual dimensions (such as `shaderQuadControl` fur/silhouette rendering or volumetric fog appearance) remain open as stock Switch 2 `1.2.0` oracle questions until console captures exist?
