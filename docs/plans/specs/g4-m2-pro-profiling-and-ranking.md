# G4: Profile and Rank M2 Pro Bottlenecks

> [!IMPORTANT]
> **CONDITIONAL GATE:** **G4 is BLOCKED on [G0: Local Baseline Qualification](g0-baseline-qualification.md) AND [G1: Replayable Gameplay Baseline](g1-replayable-gameplay-baseline.md) Tier-1 closure** (qualified staged `.app`, canonical G0 preset manifest, G1 Scenario & Save-Seed Manifest, and verified A/A repeatability). Do NOT collect or rank bottlenecks from historical reports ([classc-overlap-and-cpu-cut.md](../classc-overlap-and-cpu-cut.md), [classc-cpu-cuts.md](../classc-cpu-cuts.md), [gate4-interactive-report.md](../gate4-interactive-report.md), [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md)), direct-spawn runs, `lancer_macos.py`, or non-default `recomp.ini` settings (`E-03`/`E-04`).

- **Status:** Conditional draft implementation spec (blocked on G0 + G1 Tier-1 closure)
- **Ledger Gate Status:** `OPEN` (`E-01` checked host template listing on Apple M2 Pro macOS 27.0.1 and noted `Power Profiler` is iOS/iPadOS-only; no fresh matched gameplay profile yet; `P-01` / `P-02` remain `HISTORICAL; RE-MEASURE`)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** [G0](g0-baseline-qualification.md) (qualified staged `.app`, pinned preset manifest, fail-closed LaunchServices procedure, `G0-Q5` CSV overhead check) + [G1](g1-replayable-gameplay-baseline.md) (Tier-1 Scenario & Save-Seed Manifest + A/A noise bounds)
- **Unlocks:** [G5: Highest-Value Same-Quality Optimization](g5-same-quality-optimization.md) and [G6: Visual Quality Evaluation](g6-visual-quality-evaluation.md) (provides ranked hotspot table, Lane-1 timing baseline, and Lane-4 attributable footprint/power baselines)
- **Human / Owner Gates:** Owner review of ranked bottleneck attribution and confidence level before selecting G5's #1 optimization target, plus authorization for host attach/power telemetry (`G4-Q1`–`G4-Q2`)
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [g0-baseline-qualification.md](g0-baseline-qualification.md) · [g1-replayable-gameplay-baseline.md](g1-replayable-gameplay-baseline.md) · [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md) · [DEV-NOTES.md](../../DEV-NOTES.md)

## Objective & Conditionality

Quantify and rank Apple M2 Pro runtime bottlenecks across matched G1 Scenario IDs, cleanly separating:
1. Guest CPU execution (recompiled ARM64, dispatch/call cache, HLE/IPC/SVC),
2. Render translation CPU (`nvn_exec.cpp`, `vk_render.cpp`, `precompile_ops`),
3. GPU execution (MoltenVK -> Metal graphics/compute passes),
4. Present / acquire / pacing waits (`vkAcquireNextImageKHR`, `vkQueuePresentKHR`, `nvn_gpu.cpp` virtual vblank pacing),
5. Cold PSO compiles (Class B: monolithic non-GPL compiles, batch vs. single first-seen PSOs),
6. Texture streaming / deswizzle / upload (Class C: `upload_packaged`, `borner_transit`, memory commit/release/decommit),
7. Memory & resource pressure (physical footprint, peak memory, memory pressure, staging/VRAM blocks).

G4's Lane 4 also establishes the program's **first attributable physical-footprint and power/energy baselines** consumed by G5, G6, and G7. Historical findings (`P-01`, `P-02`) are hypotheses to re-measure, not current evidence. Missing stock Switch 2 `1.2.0` captures do **not** block G4.

## Inputs, Preconditions & Isolation Boundaries

- **Artifact & host:** G0-qualified staged `SpaceAnimalsRecomp.app` on Apple M2 Pro, `arm64`, macOS 27.0.1 (`E-01`), launched exclusively via G0's fail-closed LaunchServices procedure (`DARWIN-DEFERRED.md §9` is superseded for benchmarks; never use `lancer_macos.py` or direct spawn, where direct-spawn ~30 fps behavior is noted strictly as locally observed).
- **Scenarios & configuration:** Consume G1 **Scenario IDs** verbatim (covering steady flight, combat, and mission transition/load in strictly reset warm and controlled cold cache lanes) under G0's pinned preset manifest (`D-04`) and isolated `RECOMP_DATA_DIR` / `RECOMP_SAVE_DIR`.
- **Host-tool availability (`E-01`):** `xcrun xctrace list templates -v` lists `Time Profiler`, `Metal System Trace`, and `Game Performance Overview`; attach permissions and per-process power attribution on macOS 27.0.1 remain **unverified** (`G4-Q1`). `Power Profiler` explicitly supports only iOS and iPadOS and must NOT be used.
- **Unverified in-process telemetry assumptions (audit read-only before `G4-T3`):** Exact internal behavior of `RECOMP_FRAME_CSV`, `RECOMP_PERF=1`, `RECOMP_GPU_PROFILE=N|auto`, `g_ft_last` slot lag, `wait_serial()`, and `120`-frame perf summaries across `vk_render.cpp`, `nvn_gpu.cpp`, `nvn_exec.cpp`, and `host_main.cpp` are treated as unverified source assumptions until checked read-only.
- **Private-evidence boundary:** Raw `.trace` bundles, `RECOMP_FRAME_CSV` files, logs, memory snapshots, and power logs stay strictly private (referenced in the ledger only by private evidence IDs/hashes; publish only sanitized aggregate rankings and tables).

## Scope & Non-Goals

- **In scope:** Four-lane profiling across locked G1 Scenario IDs; producing the ranked M2 Pro bottleneck table, Lane-1 distributions, and Lane-4 attributable footprint/power baselines.
- **Out of scope:** Modifying runtime/renderer code or `recomp.ini` defaults; proposing native Metal rewrites without corroborated evidence; merging numbers across different measurement lanes.

## Technical Design & Protocol

G4 enforces **four strictly separated measurement lanes** on the same qualified `.app` and matched G1 Scenario IDs.

### Lane 1 — Clean App-Only Instrumented Timing (`RECOMP_FRAME_CSV`)
- Run via LaunchServices with `RECOMP_FRAME_CSV=<private>.csv` **only** (`RECOMP_PERF`, `RECOMP_GPU_PROFILE`, `RECOMP_SNAPSHOT*`, `RECOMP_TEX_AUDIT`, and `xctrace` all OFF).
- Inherit G0's `RECOMP_FRAME_CSV` instrumented-comparator designation (`G0-Q5`) and G0's slot-lag warmup-trim rule (`N` initial rows trimmed).
- Report per `scenario_id` and per cache lane (warm vs. controlled cold):
  - `interval_ms` distributions (`p50`, `p95`, `p99`, `max`),
  - hitch counts (`> 33.3 ms`, `> 50 ms`, `> 100 ms`),
  - diagnostic `gpu_ms` distribution (explicitly labeled **diagnostic** until `G0-Q5` overhead and `G4-Q3` slot-lag scene mapping are resolved).

### Lane 2 — In-Process Diagnostic Counters (`RECOMP_PERF=1` & `RECOMP_GPU_PROFILE`)
- Run separately on the same build and Scenario IDs with `RECOMP_PERF=1` and targeted `RECOMP_GPU_PROFILE` to decompose translation CPU, GPU shader/target budgets, texture upload stages, and queue sync/acquire waits (subject to read-only verification of counter definitions).
- Explicitly label Lane-2 outputs **diagnostic only** (cannot substitute for Lane 1 because diagnostic logging/queries perturb cadence and sync behavior).

### Lane 3 — Host-External Corroboration (`xctrace` / External Counters)
- Attach separately to the running LaunchServices `.app` PID (`<game-pid>`) on the target `scenario_id`:
  - `xcrun xctrace record --template 'Time Profiler' --attach <game-pid> --time-limit 60s --output <private-path>.trace`
  - `xcrun xctrace record --template 'Metal System Trace' --attach <game-pid> --time-limit 60s --output <private-path>.trace` (and `Game Performance Overview` if verified functional in `G4-Q1`).
- Corroborate whether CPU hotspots sit in guest recompiled code, render translation/MoltenVK, Metal shader compilation, or lock contention, and whether GPU idle gaps come from CPU stalls, barriers, or shader execution.

### Lane 4 — Attributable Memory Footprint, Thermal & Power Baseline
- Establish the program's attributable resource baselines in dedicated runs (strictly separate from Lane 1):
  - **Physical memory footprint & peak:** Measured via verified macOS host tools (`footprint` / `vmmap` / `Allocations` once verified on this host), reporting median/peak across repetitions per `scenario_id`.
  - **Thermal & energy/power baseline:** Measured **only** using a macOS-capable method verified on macOS 27.0.1 (do **not** use iOS/iPadOS-only `Power Profiler`; verify any candidate such as `powermetrics` or host energy samplers before relying on it). Record exact metric/unit, attribution limits (e.g., system-wide vs. process-attributed estimate), AC/battery/charge state, thermal warmup/cooldown protocol, ambient/fan state, repetitions, and variance. If no reliable macOS energy method is verified, explicitly mark energy `UNAVAILABLE` rather than fabricating or inferring watts.

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

1. **Independent host-external corroboration:** Every #1 bottleneck ranking must be corroborated by **at least one host-external signal** (e.g., verified `xctrace` `Time Profiler` / `Metal System Trace` / `Game Performance Overview` attach, or another verified low-intrusion external host counter) alongside Lane-1/Lane-2 evidence. Lane 1 (`RECOMP_FRAME_CSV`) + Lane 2 (`RECOMP_PERF`) alone are **both in-process** and do **not** suffice as independent corroboration. If no host-external attach succeeds, downgrade ranking confidence and **hold G5 entry** pending owner review.
2. Warm-cache and controlled cold-cache behaviors are reported separately, noting OS/Metal system shader caches outside `RECOMP_DATA_DIR`.
3. All included runs pass G1 Scenario Manifest boundary markers (zero diverged/death-reloaded runs) and show hotspot signal above G1's pre-registered A/A noise floor (`G4-Q5`).
4. Outputs include: ranked M2 Pro bottleneck table, Lane-1 timing baselines, Lane-4 attributable footprint/power baselines (or explicit `UNAVAILABLE` energy status), and exact inspection targets for G5.

### Stop & Rejection Rules

- **Reject any run** from direct spawn, `lancer_macos.py`, occluded/unfocused windows, mismatched FPS/scale/preset, un-reset caches, or diverged G1 boundary markers.
- **Never substitute** Lane-2 (`RECOMP_PERF`), Lane-3 (`xctrace`), or Lane-4 runs for Lane-1 clean timing.
- **Stop** and return to G1 if A/A variance exceeds the candidate hotspot signal (`G4-Q5`).

## Review & Ledger Handoff

- **Independent corroboration:** Re-compute percentiles/hitch counts from private `RECOMP_FRAME_CSV` logs, verify Scenario ID boundary markers on every included run, and cross-check `xctrace` / diagnostic attributions.
- **Contrarian review (`agy`):** Attack CPU vs. GPU vs. MoltenVK vs. pacing attribution, check whether in-process instrumentation distorted rankings, verify Lane-4 power/thermal attribution honesty, and challenge the #1 target selection.
- **Ledger updates:** Promote `G4` in [correctness-performance-ledger.md](../correctness-performance-ledger.md), update `P-01` / `P-02`, and record sanitized baseline tables, private evidence IDs/hashes, and untested scope. Owner sign-off required before G5 starts.

## Concrete Task Breakdown *(Conditional on G0 + G1 Tier-1)*

- **G4-T1 — Precondition, telemetry & host-tool lock:** Verify G0+G1 closure, lock G1 Scenario IDs, audit `RECOMP_FRAME_CSV`/`RECOMP_PERF`/`RECOMP_GPU_PROFILE` code read-only, and verify `xctrace` attach and macOS footprint/power methods on macOS 27.0.1 (`G4-Q1`–`G4-Q3`).
- **G4-T2 — Lane-1 clean `RECOMP_FRAME_CSV` baseline:** Capture distributions (`p50`/`p95`/`p99`, `>33`/`>50`/`>100 ms`, trimmed diagnostic `gpu_ms`) per Scenario ID across strictly reset warm and cold cache lanes.
- **G4-T3 — Lane-2 diagnostic decomposition:** Capture `RECOMP_PERF=1` and targeted `RECOMP_GPU_PROFILE` runs aligned to Scenario IDs (`G4-Q3`).
- **G4-T4 — Lane-3 host-external `xctrace` corroboration:** Record private `Time Profiler` and `Metal System Trace` (and `Game Performance Overview` if verified) attached to `<game-pid>` and extract sanitized hotspot attribution.
- **G4-T5 — Lane-4 attributable footprint, thermal & power baseline:** Capture repeated physical footprint/peak, thermal state, and verified macOS energy telemetry (or document `UNAVAILABLE`) under controlled AC/battery/cooldown rules.
- **G4-T6 — Ranked bottleneck synthesis, review & owner sign-off:** Produce the corroborated bottleneck ranking and baseline tables, run `agy` contrarian review, update the ledger, and obtain owner sign-off for G5.

## Open Questions

- **G4-Q1:** On macOS 27.0.1 with the ad-hoc-signed `SpaceAnimalsRecomp.app`, do `xcrun xctrace record --attach` with `Time Profiler`, `Metal System Trace`, and `Game Performance Overview` succeed without extra entitlements or root privileges, and which verified macOS tool (`powermetrics` vs. host telemetry) provides valid energy/power attribution?
- **G4-Q2:** What exact Lane-4 power/thermal protocol should be locked (AC-connected at 100% charge vs. battery, mandatory thermal cooldown window, ambient/fan logging, repetitions, and variance rules)?
- **G4-Q3:** After read-only audit of `vk_render.cpp` and `nvn_gpu.cpp`, how will G4 align slot-lagged `gpu_ms` (`g_ft_last`) and 120-frame `RECOMP_PERF` summaries onto G1 `scenario_id` boundaries without distorting Lane 1?
- **G4-Q4:** Because macOS/Metal persists system shader caches outside `RECOMP_DATA_DIR`, how should G4 characterize cold game-cache (`pipelines.cache`/`pipelines.pso`/`pipelines.ok`/`shader_cache` absent) vs. cold Metal system-cache compiles?
- **G4-Q5 (Pre-registered Ranking Threshold):** What minimum corroborated signal size relative to G1's A/A noise floor (e.g., share of `p95`/`p99` interval or `>33 ms` hitches) qualifies a bottleneck as the #1 target to enter G5?
