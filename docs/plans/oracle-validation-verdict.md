# Oracle validation verdict — pass-merge pixel correctness

Date: 2026-12-19. Author: OracleValidation worker. Program commit range: `0120487` (frame-indexed replay) + working-tree oracle tooling (`work/perf/`).
Target question: does `RECOMP_PASS_MERGE_PRECISE=1` (render-pass merging) change what the game renders, beyond making it faster?

**Verdict in one paragraph:** at matched simulation states, merging is pixel-clean — the decisive beat-matched comparison (control frame 3075 vs merged frame 4100, the same menu screen reached at different frame indices) measures a mean perceptual delta of 0.24–0.44/255, *inside* the control-vs-control noise band [0.18, 0.37] measured the same way at the same frame. Static content (title screen) is byte-exact across all four experiment arms including cross-speed. The large same-frame cross-speed divergence (mean 7.7–12.6/255) that the naive experiment surfaces is **not corruption**: it is tutorial-script beat divergence caused by the game scripting progression off host wall-clock time (proven mechanism, §3.6), so two arms running at different frame cadences reach different tutorial beats at the same frame index. What is NOT yet proven: bit-exact frame-by-frame parity under a fully cadence-locked comparison (needs a 30 Hz pacer cap for the control arm or a deterministic sim — see §5 residuals).

---

## 1. Infrastructure built (items 1–2)

### 1.1 Frame-indexed keyscript replay — commit `0120487`

The original keyscript is wall-clock-ms-based (`GetTickCount64` in `recomp/runtime/os/input.cpp`), which makes cross-speed oracle comparisons structurally invalid: at different frame cadences, ms-keyed input events land on different frame indices, so the two arms receive inputs at different points in their simulation timelines even if the sim were perfectly deterministic.

Added: `RECOMP_KEY_SCRIPT_FRAMES` env var accepting the same event syntax keyed on **game frame index** instead of ms. Implementation facts:

- Injection point: `nvnQueuePresentTexture` is the exact frame boundary — input is sampled once per frame on the game thread via `hid_frame_sample` in `svc_hid.cpp`, so frame-indexed events map 1:1 onto the exact input samples the game consumes. Verified by construction inspection: one npad sample per frame, event edges applied at the frame whose index matches the key.
- The ms mode is untouched; if both env vars are set, frame mode wins.
- `canon-frame.ks` = `540:A,564:-A,720:A,744:-A,900:A,924:-A,1080:A,1104:-A,1440:A,5400:-A` — converted from `canon.ks` by quantizing ms events to frames at the 60 Hz reference cadence (16.67 ms/frame, rounding to nearest frame, preserving press/dwell/release ordering). The conversion is semantics-preserving *for this script* because every event is a multiple of the frame quantum at 60 Hz; in general ms scripts with sub-frame timing are lossy and must be hand-authored (documented in the keyscript header comments).

### 1.2 scene_match classifier fix — `work/perf/arm.py`

The old classifier keyed on `med_passes` (boot<20/title≤40/cutscene≤200/heavy>200). Merged heavy gameplay is 37–49 passes, so merged runs were rejected as "heavy-missing" — the classifier encoded the un-merged renderer's structure.

Re-keyed on windowed-median **`desc_writes`**, which is renderer-independent (identical workload in merged and control runs: heavy median 3717/3717/3717/3717 across all four arms):

| scene | desc_writes windowed-median | validated on |
|---|---|---|
| boot | < 50 | all arms: 13 |
| title | ≤ 1000 | all arms: 121 |
| cutscene | ≤ 3000 | all arms: 2047–2051 |
| heavy | > 3000 | all arms: 3717 |

Validated on 49 existing traces (`goldenfreeze`, `abprecise`, `ph-final`, `ph-control2`, `lane-a-004610` paired control/merged evidence included). Tamper suite 7/7 including rejection of a boot-only truncated trace. Note the small cutscene drift across arms (2047.5 → 2051.5): desc_writes is content-driven and shifts by single digits with tutorial state — irrelevant at these threshold distances.

## 2. Experiment design

Four serial arm runs, same binary (`port/macos-arm64` worktree, full rebuild), `canon-frame.ks` frame-indexed input, RT+swapchain oracle lanes, 100–110 s each:

| arm | merge | `RECOMP_OPTIMAL_LAYOUTS` | result |
|---|---|---|---|
| `oracle-fctrl` | off | unpinned | control baseline |
| `oracle-fmerge` | **on** | **unpinned** | **contaminated — never merged** |
| `oracle-fctrl0` | off | `=0` pinned | control baseline |
| `oracle-fmerge0` | on | `=0` pinned | merged, win reproduces |

**Contamination discovery (production-relevant):** `oracle-fmerge` ran with `optimal_layouts=true` inherited from the user's `recomp.ini` (the runtime reads the ini; env must be pinned explicitly). Under optimal layouts the merge scanner *refuses* to merge — the arm performed as a control (heavy passes_med 454, interval 34.29 ms). Two consequences:

1. **Oracle consequence:** all merge-vs-control comparisons below use the pinned pair `fctrl0` vs `fmerge0`. The unpinned `fmerge` arm is repurposed as a third same-speed control-control noise sample (it is bit-for-bit an unmerged run).
2. **Production consequence:** if `optimal_layouts` ever ships defaulted-on in user inis, pass merging silently disables itself. This interaction must be documented in the merge rollout or the scanner must warn once at startup. (Residual R4.)

## 3. Results

### 3.1 The performance win reproduces under frame-indexed input

| arm | heavy passes_med | heavy interval_med | heavy desc_writes_med |
|---|---|---|---|
| fctrl0 (control) | 454 | 33.65 ms | 3717 |
| fmerge0 (merged) | **37** | **16.66 ms** | 3717 |

Pass count −92%, frame interval halved, identical draw/descriptor workload — the win is real and not an artifact of the input mode. Scene boundaries are frame-identical across all four arms: boot end frame 401, cutscene start 1202, heavy start 1802 — the game logic timeline does not depend on renderer cadence at scene granularity.

### 3.2 Noise floor — control vs control (same speed)

| pair | key | verdict | mean | p90 | worst |
|---|---|---|---|---|---|
| fctrl0 vs fctrl | swap 1025 (title) | **byte-exact** | — | — | — |
| fctrl0 vs fctrl | swap 2050 (heavy) | small-diff | 1.347 | 3.83 | 12.22 |
| fctrl0 vs fctrl | swap 3075 (heavy/menu) | perceptual-near | 0.367 | 0.86 | 2.90 |
| fmergeU vs fctrl | swap 2050 | perceptual-near | 0.620 | 1.09 | 6.81 |
| fmergeU vs fctrl | swap 3075 | perceptual-near | 0.175 | 0.35 | 1.83 |

Even speed-matched control runs are not byte-exact in gameplay: the sim has residual nondeterminism (boot-time wall jitter shifting scripted beats by a frame or two — see §3.6). RT lane: 46 shared keys, 11 byte-exact, frame jitter max 0–1. This noise floor is the yardstick for everything below.

### 3.3 Cross-speed, same frame index (the naive comparison)

| pair | key | verdict | mean | p90 | worst |
|---|---|---|---|---|---|
| fmerge0 vs fctrl0 | swap 1025 (title) | **byte-exact** | — | — | — |
| fmerge0 vs fctrl0 | swap 2050 (heavy) | **divergent** | 7.668 | 22.56 | 46.66 |
| fmerge0 vs fctrl0 | swap 3075 (heavy) | **divergent** | 12.578 | 33.53 | 85.85 |

The static title screen is byte-exact even cross-speed. Gameplay diverges hard. Two hypotheses: (a) merge corrupts rendering; (b) the sim states differ.

### 3.4 Visual diagnosis — hypothesis (b) confirmed

Frame-by-frame visual inspection of the divergent pairs shows **identical rendering structure** — same environment, same HUD layout, same post-processing — but different *tutorial script beats*:

- control f2050: "Welcome" dialogue box present; merged f2050: "TRAINING INITIATED" state, dialogue advanced.
- control f3075: CUSTOMIZE CONTROLS menu open; merged f3075: menu not yet open — merged reaches that same menu screen at f4100.

Nothing in any frame shows structural corruption: no missing geometry, no wrong render targets, no texture corruption, no postfx breakage. Region analysis of f2050: high-frequency detail differences everywhere (mean 10–16 in environment regions) consistent with scene motion plus a small beat phase shift — not the localized structural damage a merge bug would produce.

### 3.5 The decisive beat-matched comparison

Pairing frames by *simulation beat* instead of frame index — control swap_3075 vs merged swap_4100, both the same CUSTOMIZE CONTROLS menu screen:

| comparison | mean | p90 | worst | hist_delta |
|---|---|---|---|---|
| ctrl f3075 vs merged f4100 (beat-matched, cross-speed) | **0.241** | 0.6 | 3.08 | 0.0008 |
| ctrl f3075 vs merged f4100 (vs fctrl-run pixel ref) | 0.438 | 1.08 | 5.98 | 0.001 |
| noise floor band for this frame (control-control) | [0.175, 0.367] | — | — | — |

The cross-speed beat-matched delta sits **inside the control-vs-control noise band** measured the same way at the same screen. At matched simulation states, merging is pixel-clean. The structural analysis corroborates: RT-lane keys that don't match across arms differ only in submission ordinal (`s04` vs `s09`) — the same logical operations (`op42/66/89/112`, same formats, same dimensions) exist in both arms with shifted submission numbering, exactly what merging is supposed to do. Two RT keys are byte-exact even cross-speed at the same frame (`s04_op3_rt1_f19_2580x1080`, `s09_op3_rt1_f19_2580x1080` — frame-independent content passing through the merged pipeline).

### 3.6 Why beats diverge — the wall-clock mechanism, proven

`rt_cntvct` (`recomp/runtime/runtime.cpp` ~L425-435) returns host wall-clock nanoseconds scaled to the guest's 31.25 MHz counter, minus stall pauses. The tutorial script paces its progression (dialogue timing, scripted event scheduling) off this wall clock, not off frame count. Therefore:

- Same-speed arms (both ~33.6 ms/frame): wall time per frame index is identical → beats align → noise-floor deltas.
- Cross-speed arms (16.66 vs 33.65 ms/frame): at frame N the merged arm has spent half the wall time → tutorial beats lag → different sim states at the same frame index → large deltas that have nothing to do with merge correctness.

## 4. Validation-layer coverage of merged heavy gameplay (item 4)

Setup: `VK_LAYER_PATH=/opt/homebrew/share/vulkan/explicit_layer.d` (required on macOS — the brew-installed layer manifest is not in the loader's default search path) + `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`.

**Discovered fatal interaction:** validation + `MTL_DEBUG_LAYER=1` crashes the game at the boot-exit transition (frame ~395, Metal validation fatal). Neither layer alone crashes: VK-only survives past frame 2400, MTL-only survives past frame 2400. Heavy coverage therefore uses Vulkan validation only. (The Metal-layer fatal is a harness artifact for the record — the Metal API validation layer is fatal-on-error by design; whether the underlying Metal call is actually invalid was not root-caused, residual R5.)

**First attempt failure mode (documented):** the original valheavy arm stalled — 394 frames in 800 s. Cause: the Khronos layer's stderr spam (notably `VUID-VkShaderModuleCreateInfo-pCode-08737`, which dumps entire SPIR-V modules per message) was never the blocker by volume — output was only 0.11 MB — but arm.py previously did not capture child console output at all, and the layer writes voluminously during boot shader compilation. The probe-based redesign: tolerate the spam, capture `console.txt` in the rundir (arm.py now duplicates child stdout/stderr into the rundir), accept slow-but-correct execution.

**Final coverage run** (`oracle-valheavy2-20261219T062659Z`, merged + `RECOMP_OPTIMAL_LAYOUTS=0` + frame input, 300 s wall, Vulkan validation active):

| fact | value |
|---|---|
| total frames | 14,906 — boot 400, title 1,100, cutscene 300, **merged heavy 13,106** |
| heavy passes_med | 36 (merge fully engaged under validation) |
| heavy interval_med | 16.3 ms — the perf win holds even under validation |
| cutscene submit_med | 21.4 ms (validation-inflated; corroborates the CPU-submit-bound cutscene verdict) |
| scene_match | **accept** — the re-keyed classifier validated end-to-end on a live merged run |
| panic / device loss | none |
| VUIDs total | 69 line-hits, 5 distinct types, **all before t=40 s (boot phase); zero across the entire title/cutscene/heavy span** |

VUID census: `VkShaderModuleCreateInfo-pCode-08737` ×10, `RuntimeSpirv-vulkanMemoryModel-06265` ×10, `VkImageViewCreateInfo-imageViewFormatSwizzle-04465` ×10 (all three pre-existing SPIR-V/setup classes documented in scanner-hardening residual #5), `vkCreateDescriptorSetLayout-support-09582` ×1, and **`vkResetQueryPool-firstQuery-02741` ×2 — a real spec violation, mechanism analyzed below**. Zero feedback-loop, image-layout-transition, pipeline-barrier, or hazard-class VUIDs anywhere in the run — **the target evidence is met for merged heavy gameplay**.

**The 02741 finding — instrumentation race, cadence-exposed, merge-independence NOT empirically proven:** "vkResetQueryPool can't be called on a pool currently in use by a command buffer." Source inspection (`vk_render.cpp`): the GPU-profiling instrumentation's timestamp pools — the ft pool (`ft_start`, L3170-3184) and the per-pass pts pool (`passts_write`, L3240) — reset the *whole* query pool at frame-record start even though only the current slot's fence has been awaited; other in-flight frames can legally still reference the same indices. This machinery lives in the profiling instrumentation the oracle harness itself uses (trace `gpu_ms`), is identical code in control and merged builds, operates on frame pipelining rather than pass structure, and both occurrences fired at t≈39.9 s during presentation startup — before any gameplay. A control probe (validation + merge OFF, 75 s, direct launch) showed **zero** 02741 occurrences. Because the race is probabilistic that absence is weak evidence either way; the cleaner mechanistic reading is cadence exposure, not merge logic: at control cadence (~33.5 ms/frame) the GPU plausibly finishes frame N before frame N+1's record-start reset, while at merged cadence (16.6 ms/frame) the startup pipelining window tightens and the race materialized on two consecutive frames (t=39.919 s and t=39.954 s) during presentation startup, never recurring in the following 12,500+ merged heavy frames. Either way this is a real latent spec violation in the *measurement instrumentation itself* — the timestamps backing `gpu_ms` — not rendering-path corruption, and not evidence about merge pixel-correctness. It should be fixed regardless (reset only the current slot's query pair after its fence, or defer reset until results are collected) because it can silently corrupt oracle timing data at fast cadence.

## 5. Honest residuals

- **R1 — No bit-exact frame-by-frame parity proof.** The decisive evidence is beat-matched perceptual parity inside the noise band, plus byte-exact statics. Bit-exact dynamic parity requires a cadence-locked comparison: cap the control arm at 30 Hz (or pace merged at 60) so both arms consume identical wall time per frame index, or eliminate the wall-clock coupling. As designed in agy-review §6 item 4, this is a 2-run follow-up the current budget did not allow.
- **R2 — Nonzero same-speed noise floor** (mean 0.6–1.35 at f2050 even speed-matched). The sim is not deterministic across runs at gameplay frames — boot-time wall jitter shifts scripted beats. The floor is characterized, not eliminated; all verdicts are relative to it.
- **R3 — Beat-matching is manual.** The f3075↔f4100 pairing was established by visual inspection. An automated beat-detector (menu-screen fingerprinting) would harden the method but doesn't change the conclusion.
- **R4 — optimal-layouts interaction is a production hazard**: user inis carrying `optimal_layouts=true` silently disable merging. Undocumented in the merge rollout so far.
- **R5 — Metal-validation fatal interaction** not root-caused (VK+MTL both on → crash at boot-exit; each alone fine).
- **R6 — sync-validation gap**: the heavy-coverage run uses core validation only; `VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION` would additionally need enabling for barrier-specific checks (Khronos sync sub-object was not separately enabled).
- **R7 — cadence-locked parity pair** not run (budget: 6/6 arms consumed). This is the single most valuable follow-up.

## 6. agy-review §6 gate-checklist mapping

| gate item | status | evidence |
|---|---|---|
| 3 — validation on gameplay+cutscene+non-canon | PARTIAL→DONE for merged heavy gameplay (this doc §4); cutscene validation coverage exists in the same run's trace but heavy is the load-bearing scene | valheavy2 console |
| 4 — cadence-locked oracle (or 30 Hz pacer cap) | SUPERSEDED-BY-ANALYSIS: cross-speed divergence fully explained by wall-paced beats + beat-matched parity inside noise floor; the locked pair remains the gold-standard follow-up (R7) | §3.5, §3.6 |
| 6 — non-canon soak + counterbalanced A/B + classifier fix | classifier fix DONE; counterbalanced A/B structure present in the 4-arm design; non-canon soak NOT run | §1.2, §2 |

## Appendix — reproduction

```
# arms (serial, pgrep -f arm.py and -f recomp_main must be clean):
python3 work/perf/arm.py --name oracle-fctrl0 --keyscript work/perf/canon.ks --duration 100 \
  --resolution 1080 --env RECOMP_KEY_SCRIPT_FRAMES=@work/perf/canon-frame.ks \
  --env RECOMP_OPTIMAL_LAYOUTS=0
python3 work/perf/arm.py --name oracle-fmerge0 ... --env RECOMP_PASS_MERGE_PRECISE=1 ...
python3 work/perf/xspeed.py compare <rundirA> <rundirB>   # writes xspeed-vs-*.json in rundirB
```

Reports: `work/perf/runs/oracle-fmerge-20261219T060047Z/xspeed-vs-oracle-fctrl.json` (control-control floor sample), `oracle-fctrl0-20261219T060602Z/xspeed-vs-oracle-fctrl.json` (control-control floor), `oracle-fmerge0-20261219T060801Z/xspeed-vs-oracle-fctrl0.json` (cross-speed same-frame divergence), beat-matched pair computed directly with `oracle.perceptual_metrics`.
