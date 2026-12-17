# G1: Replayable Gameplay Baseline

> [!IMPORTANT]
> **CONDITIONAL GATE:** **G1 is BLOCKED on [G0: Local Baseline Qualification](g0-baseline-qualification.md) passing** (including lifting the ledger G0 qualification stop, staging and qualifying `SpaceAnimalsRecomp.app`, locking G0's canonical benchmark preset manifest, and verifying G0's fail-closed LaunchServices isolation procedure). No reusable LaunchServices execution or replay harness is claimed to exist yet.

- **Status:** Conditional draft implementation spec (blocked on G0 qualification + owner gate; not part of the approved `D-06` initial G0 + G2 wave)
- **Ledger Gate Status:** `OPEN` (prior Mac evidence reached Corneria combat + checkpoint only; matched warm/cold cache lanes, mission finish/transition, scenario manifest, A/A noise floor, and stock `1.2.0` oracle remain open)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** [G0: Local Baseline Qualification](g0-baseline-qualification.md) (qualified staged `.app`, canonical preset manifest, and verified fail-closed LaunchServices isolation procedure)
- **Unlocks:** [G4: M2 Pro Profiling and Ranking](g4-m2-pro-profiling-and-ranking.md) (Tier-1 manifest + pre-registered A/A repeatability); Tier-2 expansion unlocks [G7: Integration Gate](g7-integration-gate.md)
- **Human / Owner Gates:** Owner sign-off on G0 closure before G1 execution starts; owner choices on `G1-Q1`–`G1-Q5`; live GUI input (only if unattended scripts cannot reliably clear menus or reach Tier-1/Tier-2 scenarios); optional stock Switch 2 `1.2.0` captures
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [g0-baseline-qualification.md](g0-baseline-qualification.md) · [gate4-interactive-report.md](../gate4-interactive-report.md) · [DEV-NOTES.md](../../DEV-NOTES.md) · [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md)

## Objective & Conditionality

Establish a reproducible, scene-verified Mac gameplay baseline with pinned configuration, cleanly separated **warm** and **controlled cold-start** cache lanes, a **versioned Scenario & Save-Seed Manifest**, and pre-registered A/A repeatability bounds. G1 is the **sole producer** of reusable save seeds, input scripts, and stable `scenario_id`s consumed by G4, G5, G6, and G7.

**Missing stock Switch 2 `1.2.0` footage is NOT a blocker.** Local Mac replayability, A/A repeatability qualification, G2 instruction-level audits, and G4/G5 Mac A/B analysis proceed without waiting for stock console captures. Any missing stock `1.2.0` capture remains logged as an explicit oracle gap, and visual-parity or stock-behavior claims stay `OPEN` until matched console evidence is supplied.

## Inputs, Preconditions & Isolation Boundaries

- **G0-qualified artifact & launch path (superseding `DARWIN-DEFERRED.md §9` for benchmarks):**
  - Use exclusively the G0-qualified `SpaceAnimalsRecomp.app` launched via G0's verified fail-closed LaunchServices procedure. Never use direct binary execution (where local project observations showed roughly half-rate ~30 fps pacing consistent with timer coalescing/App Nap; exact OS causality is not asserted as a universal macOS law) and never use `recomp/tools/lancer_macos.py` (which does not guarantee the packaged `.app`'s pinned bundled MoltenVK and signature provenance).
- **Pre-launch private-data & cache isolation:**
  - Every run must use G0's pre-launch fail-closed isolation for `RECOMP_DATA_DIR`, `RECOMP_SAVE_DIR`, and private `--log`/`RECOMP_FRAME_CSV` outputs. Never touch or risk falling back to the owner's active saves, `recomp.ini`, or caches.
  - **Private-evidence boundary:** Raw save seeds, copied caches, input scripts containing derived offsets/paths, screenshots, audio dumps, CSVs, and raw logs remain strictly private (referenced in the ledger only by private evidence IDs and SHA-256 digests per [correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L10)).
- **Pinned configuration (`D-04`):**
  - Consume G0's canonical benchmark preset manifest verbatim (display/virtual resolution, `render_scale = 100`, `native_resolution = true`, `refresh_rate = 60`, `fov = 100`, aspect ratio, difficulty, `volumetric_fog = true`, `frame_pacing = true`, `fast_rendering = true`, `fp16 = false`, `optimal_layouts = false`, `overlap_upload = false`, `show_fps = false`, foregrounded/unoccluded window state).
- **Unverified source hooks & mechanisms (require read-only audit in `G1-T1` before execution):**
  - Exact input recording/replay mechanics of `RECOMP_INPUT_RECORD` / `RECOMP_KEY_SCRIPT` in `input.cpp` (reportedly wall-clock ms since first input poll and half-threshold stick quantization/full deflection — **unverified against implementation source**).
  - Exact save/campaign logging and snapshot/audio flags (`svc_fs.cpp` `fs:save` write counting, `RECOMP_SNAPSHOT_CAMPAIGN`, `RECOMP_SNAPSHOT_DIR`, `RECOMP_SNAPSHOT_EVERY`, `RECOMP_SWAPCHAIN_SNAPSHOT_DIR`, `RECOMP_AUDIO_WAV`) — **unverified against implementation source**. Note: `RECOMP_SHOW_FPS=false` is required for clean before/after visual comparisons, not asserted as a hard runtime gate on the swapchain capture hook itself.
  - Exact cache validity checks in `vk_render.cpp` (reportedly requiring `pipelines.ok` metadata/size/mtime matching alongside `pipelines.cache`, `pipelines.pso`, and `shader_cache` — **unverified against implementation source**).

## Scope & Non-Goals

- **In scope (representative two-tier campaign matrix, NOT exhaustive whole-game coverage):**
  - **Tier 1 (initial baseline, unlocks G4):** Title screen, one cinematic, Corneria steady flight and combat, Corneria mission completion/transition (closing the gap noted in [gate4-interactive-report.md](../gate4-interactive-report.md)), and save/restart/load, plus visual-axis tags for G6 inspection.
  - **Tier 2 (pre-G7 expansion):** One alternate route, one representative late boss, and credits.
  - Defining complete warm/cold cache reset & provenance rules, emitting the versioned Scenario & Save-Seed Manifest, and qualifying Tier-1 A/A repeatability.
- **Out of scope:**
  - Claiming Tier 1 + Tier 2 equals exhaustive coverage of every Star Fox mission, route, or mode (any uncovered content must remain explicitly listed).
  - Substituting another translator/emulator as stock Switch 2 ground truth (diagnostic comparator only per [correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L33)).
  - Recording performance metrics during snapshot, readback, audio-dump, or `RECOMP_PERF=1` runs.

## Technical Design & Protocol

### 1. Scene/Replay Matching & Anti-Circularity

- **Wall-clock replay limitation:** As noted in [DEV-NOTES.md](../../DEV-NOTES.md), wall-clock input scripts can drift across combat hits, spawns, and cache stalls (historically 2 of 9 Corneria runs died around 85 s). Wall-clock `RECOMP_KEY_SCRIPT` alone **cannot** prove matched interactive gameplay state.
- **Mandatory game-state boundary matching (never wall-clock time alone):**
  - Performance scenarios must prefer **short save-seeded segments** (anchored by hashed `RECOMP_SAVE_DIR` seeds) whose start, intermediate, and end states are verified by **game-state boundary markers** (save-event sequences/sizes, mission/checkpoint transitions, absence of unexpected death reloads such as `corneria_prewarm_no_cutscene`, and draw/frame-count ranges), **not** elapsed wall-clock seconds since launch.
  - If an interactive combat segment cannot hold bounded state/workload equivalence across repeated runs under wall-clock scripts (or until an approved frame/event-indexed replay mechanism exists—no such harness is claimed or invented here), **reject** that interactive segment for A/B benchmarking and restrict performance claims to marker-verified deterministic segments.
  - **Auxiliary visual snapshots:** Do not treat `RECOMP_SNAPSHOT_CAMPAIGN` (reportedly wall-clock seconds from the 2nd save write — unverified source claim) as primary alignment proof; use visual captures only as auxiliary corroboration paired with game-state markers on separate non-timing passes.

### 2. Complete Cache Provisioning & Separate Measurement Lanes

- Before execution, `G1-T1` must audit `vk_render.cpp` read-only to enumerate the **complete** cache artifact set (`pipelines.cache`, `pipelines.pso`, `pipelines.ok`, `shader_cache`, and any exclusion/tracking files) and exact invalidation triggers (such as file size/mtime metadata checks).
- **Warm lane:** Clone a single deterministic golden precompile set (preserving exact required metadata/hashes) into the isolated `RECOMP_DATA_DIR` before **each** run, verifying input hashes prior to launch.
- **Controlled cold-start lane:** Wipe the **complete** game cache artifact set inside the isolated `RECOMP_DATA_DIR` before each run so no leftover `shader_cache` or stale `pipelines.ok` contaminates cold behavior. Document explicitly that OS/Metal system shader caches reside outside `RECOMP_DATA_DIR` and persist across runs unless cleared at the OS level.
- **Strict pass separation:**
  - **Instrumented timing pass:** LaunchServices `.app` with `RECOMP_FRAME_CSV` only (`RECOMP_PERF`, `RECOMP_GPU_PROFILE`, `RECOMP_SNAPSHOT*`, `RECOMP_SWAPCHAIN_SNAPSHOT_DIR`, `RECOMP_AUDIO_WAV`, and `RECOMP_TEX_AUDIT` all **OFF**). Inherit G0's `RECOMP_FRAME_CSV` instrumented-comparator designation (`G0-Q5`) and `gpu_ms` warmup-trim rule; keep `gpu_ms` labeled diagnostic until `G0-Q5` and `G4-Q3` resolve overhead and slot lag.
  - **Verification / alignment pass:** Separate run with `RECOMP_SHOW_FPS=false` and visual/audio capture flags to confirm boundary landmarks match the scenario specification.

### 3. Versioned Scenario & Save-Seed Manifest Schema

G1 must produce a private versioned manifest consumed verbatim by G4, G5, G6, and G7. Each scenario record must define:
- `scenario_id` (stable identifier), `tier` (`Tier-1` or `Tier-2`), canonical `mission` / `route` / `checkpoint` / `credits` tags,
- `visual_axes` tags (HUD/text, edges/fur, fog, lighting, TAA motion/cuts, combat effects — for G6 consumption),
- `preset_ref` (G0 pinned preset manifest ID/hash),
- `save_seed` provenance (producing commit/build, patch/toggle state, SHA-256, or `none`),
- `input_script` provenance (method, SHA-256, recording build),
- `cache_lane` (`warm` or `cold`) + golden cache artifact SHA-256 digests,
- `boundary_markers` (required save/log/frame markers and failure/death-reload guards) and `valid_frame_range`.

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

1. Every Tier-1 scenario has a complete entry in the versioned Scenario & Save-Seed Manifest and reaches its declared game-state boundary markers cleanly across LaunchServices runs.
2. Separate-pass verification captures (`RECOMP_SHOW_FPS=false`) + logs confirm matched visual boundaries and non-divergent state (including Corneria mission completion/transition and save/restart/load persistence).
3. Repeated clean `RECOMP_FRAME_CSV` timing runs (warm and cold lanes strictly separated) satisfy the **pre-registered quantitative A/A repeatability rules** settled under `G1-Q2` (required valid run count, maximum rejection rate, outlier policy, and maximum `p50`/`p95`/`p99`/hitch variance).
4. Missing stock Switch 2 `1.2.0` captures and pending Tier-2 scenarios are explicitly logged in the ledger; Tier-1 closure advances `G1` only to `PARTIAL` (unlocking G4 upon owner review), while `PASS` requires Tier-2 completion plus owner review.

### Stop & Rejection Rules

- **Reject any capture** whose route, save state, death-reload log, cache-input hash, or drawn scene diverges from its manifest entry, whose window was occluded/unfocused, or whose settings drifted from G0's pinned preset.
- **Reject any timing metric** taken from a run with snapshots/readbacks, `RECOMP_PERF=1`, direct spawn, `lancer_macos.py`, or un-reset/mixed caches.
- **Human gate pause:** If unattended scripts cannot reliably finish Corneria or reach Tier-2 scenes, pause that scenario for owner-approved live GUI input or owner-supplied isolated save seeds rather than accepting drifted runs.

## Review & Ledger Handoff

- **Independent corroboration:** Replay each Tier-1 scenario independently from its manifest entry, verify boundary markers and `RECOMP_FRAME_CSV` distributions, and confirm owner saves/configs/caches remained untouched.
- **Contrarian review (`agy`):** Attack replay determinism in combat, wall-clock vs. state-marker alignment, complete cache-lane reset hygiene (`pipelines.ok` / `shader_cache` / Metal OS cache), and A/A variance thresholds.
- **Ledger updates:** Record the sanitized scenario-manifest summary (private IDs/hashes only), A/A repeatability distributions, Tier-1 `PARTIAL` / Tier-2 `PASS` status, and the labeled stock `1.2.0` oracle gap in [correctness-performance-ledger.md](../correctness-performance-ledger.md). Owner sign-off is required before unlocking G4.

## Concrete Task Breakdown *(Conditional on G0 Sign-Off)*

- **G1-T1 — Read-only replay/cache audit & manifest schema lock:** Audit `input.cpp`, `svc_fs.cpp`, and `vk_render.cpp` read-only to confirm complete cache artifact/metadata rules, snapshot/input behavior, and lock the Scenario & Save-Seed Manifest schema plus `G1-Q2` A/A thresholds.
- **G1-T2 — Tier-1 save seeds & replay scripts:** Establish isolated golden save seeds and replay inputs for title, one cinematic, Corneria steady flight & combat, mission completion/transition, and save/restart/load (invoking the human gate where live play is needed).
- **G1-T3 — Game-state boundary & visual-landmark verification:** Validate log markers, save-event sequences, death-reload guards, and separate-pass visual landmarks (`RECOMP_SHOW_FPS=false`) for every Tier-1 `scenario_id`.
- **G1-T4 — Tier-1 A/A repeatability qualification:** Execute the pre-registered number of clean LaunchServices `RECOMP_FRAME_CSV` trials in strictly reset warm and cold lanes and compute A/A noise bounds.
- **G1-T5 — Tier-2 manifest expansion & stock oracle log:** Populate isolated save seeds and scripts for one alternate route, one representative late boss, and credits (before G7), keeping missing stock `1.2.0` captures logged as an explicit oracle gap.
- **G1-T6 — Corroboration, contrarian review & ledger sign-off:** Independently re-verify Tier-1 baselines, run `agy` review, and submit G1 Tier-1 (`PARTIAL` -> G4) or full G1 (`PASS`) for owner approval.

## Open Questions

- **G1-Q1:** How should Tier-1 mission completion and Tier-2 scenarios (alternate route, representative late boss, credits) be captured and seeded — owner live play directly into an isolated `RECOMP_SAVE_DIR`, or human-approved live GUI automation?
- **G1-Q2 (Pre-registered Quantitative Contract):** What exact A/A acceptance parameters should be locked in the ledger before G1/G4 execution: minimum valid run count per scene/lane, permissible rejection causes and maximum rejection rate, outlier handling, and maximum allowed A/A variance on `p50`/`p95`/`p99` and `>33 ms` hitches?
- **G1-Q3:** After `G1-T1`'s read-only audit, are existing log/save markers plus separate-pass snapshots sufficient to prove state equality at segment boundaries, or must G1 restrict interactive combat benchmarks / request an approved diagnostic scene-marker hook?
- **G1-Q4 (Owner Preset Choice, paired with `G0-Q3`):** Which single canonical output resolution and aspect preset (`1920x1080` `16:9` vs. bench display native `auto`) will G0 lock for G1–G7 consumption?
- **G1-Q5:** Which specific scenarios (if any) will the owner eventually capture on stock Switch 2 `1.2.0` to resolve visual-parity and behavior-oracle questions in G6/G7?
