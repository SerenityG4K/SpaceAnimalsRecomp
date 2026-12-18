# Shadow big-depth differential cost probe

Date: 2026-12-18  
Worktree head for probe and both measurement arms: `4ec5e69732f202a753ad7b67f0d23e5126daddb1` (`port/macos-arm64`)  
Binary sha256 for both arms: `ff140976aed64ee5cd8e881f439945d7affbb931b7ddfc993229900f7ee2462b`

## Probe semantics

`RECOMP_PROBE_SKIP_BIGDEPTH=1` is a diagnostic-only, default-off mutation in `recomp/runtime/os/vk_render.cpp`.

At draw time `draw_verrouille` has already resolved:

- `rts[]` / `nrt` from `s.rt[]`;
- `ds` from `s.depth`;
- the effective render extent `W`/`H`, including the depth mip level (`ds->w/h >> s.depth_level` when no color target is bound).

The probe runs immediately after that extent is known and before texture binding, pipeline creation, or render-pass creation for the draw. It skips only non-clear draws when all of these are true:

1. `nrt == 0` (depth-only draw);
2. a depth target is bound;
3. effective depth-target width **and height** are both at least 2048 pixels.

The height condition is deliberate. A width-only test would also match the 2580×1080 main-scene depth prepass (2580 is wider than 2048), which the probe is required to spare. Requiring both dimensions selects the large square shadow/depth targets such as the 4096×4096 captures while excluding 2580×1080.

`ClearDepth`/`ClearColor` operations are not filtered. If a depth clear reaches the big target it still executes normally. Thus the measurement is **draw rasterization plus the render-pass/encoder fragmentation caused by those draws**, not the cost of depth clears or target allocation.

The implementation uses the existing `skip()` path. This is the same accounting/logging mechanism already used for mid-pass draw elision (`pipeline not created`, missing index buffer, descriptor exhaustion, `RECOMP_SKIP`), so an elided draw cannot leave a partially created pipeline or invalid dynamic state behind. Because interception is before big-depth pass creation, a completely skipped depth-only draw never opens its render pass. If a pass was already opened by a clear, skipping later draws is still valid Vulkan: a render pass containing only clear/load-op work is legal.

## Measurement arms

Both runs used `canon.ks`, duration 100 s, resolution 1080, strictly serial execution, and the exact same binary hash above.

| arm | run dir | env | arm status / scene match |
|---|---|---|---|
| control | `work/perf/runs/shadowctl-20261218T234200Z` | none | `ok` / `accept` |
| probe | `work/perf/runs/shadowskip-20261218T234437Z` | `RECOMP_PROBE_SKIP_BIGDEPTH=1` | `ok` / `reject` |

The probe arm's `scene_match: reject` needs care: the canonical scene classifier derives its classes from the per-frame `passes` count, with heavy gameplay above the 200-pass cutscene boundary. The mutation removes the very passes being measured; its heavy-scene median falls to 195, mechanically below that boundary, so the pass-count classifier labels the scene as cutscene. This is not a crash or missing driver evidence — the row status is `ok` — but it does mean scene alignment must be assessed rather than assumed. The keyscript is wall-clock based, so late-window drift is possible once the mutant runs faster. For that reason both the mandated full window and a conservative aligned prefix are reported below.

Safety evidence from logs:

- control: zero probe lines, zero skipped draws in periodic frame summaries;
- probe: four distinct program labels logged under `draw skipped (RECOMP_PROBE_SKIP_BIGDEPTH)`, including `main_clip.shader_graph[shadow]`;
- probe periodic frame summaries at frames 2400, 3000 and 4800: **282 skipped draws/frame**;
- scene-alignment cross-check at frame 3000: control logged **592 draws / 0 skipped**, while probe logged **310 draws / 282 skipped** — exactly 592 potential draws when the mutation is added back. This does not prove every frame is aligned, but it strongly supports scene equivalence at that landmark;
- neither arm logged `DEVICE LOST` or `pipeline creation failed`.

## Mandated heavy-window medians, frames 1900–2100 inclusive

201 frames per arm.

| metric | rs100 reference | control, probe inactive | probe active | probe − control | probe − rs100 |
|---|---:|---:|---:|---:|---:|
| `interval_ms` | 33.4682 | 34.0930 | 19.5127 | **−14.5803 ms** | −13.9555 ms |
| `gpu_ms` | 34.7161 | 33.8600 | 19.2122 | **−14.6478 ms** | −15.5039 ms |
| `submit_call_ms` | 31.3332 | 30.5554 | 17.0550 | −13.5004 ms | −14.2782 ms |
| `passes` | 458 | 467 | 195 | **−272 passes** | −263 passes |
| `rt_begins` | 458 | 467 | 195 | −272 | −263 |
| `desc_writes` | 3702 | 3793 | 2425 | −1368 | −1277 |
| `desc_allocs` | 832 | 841 | 569 | −272 | −263 |

Distribution check for `gpu_ms` over the same window:

- control: p10 31.7553, p90 34.8157, minimum 31.2690, maximum 37.2263 ms;
- probe: p10 18.4280, p90 19.9740, minimum 16.7970, maximum 22.0850 ms.

The distributions do not overlap: the slowest probed frame (22.085 ms) is still 9.184 ms faster than the fastest control frame (31.269 ms).

Control-arm integrity: with the probe code present but inactive, the patched binary remains in the old baseline regime — `gpu_ms` 33.8600 ms vs 34.7161 ms in `rs100` (−0.8561 ms), and `interval_ms` 34.0930 ms vs 33.4682 ms (+0.6248 ms). Those small differences are not remotely the ≈14.6 ms probe delta. The +9-pass median versus the older `rs100` binary reflects existing lineage/run variation, which is exactly why the same-binary control is the attribution baseline.

## Aligned-prefix sensitivity check

The control is stable in the first part of the mandated window before its workload transition at frame 1999. Restricting comparison to frames 1900–1998 (99 frames/arm) gives:

| metric | control | probe | probe − control |
|---|---:|---:|---:|
| `interval_ms` | 32.8155 | 19.3624 | **−13.4531 ms** |
| `gpu_ms` | 32.1830 | 19.0992 | **−13.0838 ms** |
| `submit_call_ms` | 29.3148 | 16.9263 | −12.3885 ms |
| `passes` | 456 | 195 | **−261 passes** |
| `desc_writes` | 3595 | 2425 | −1170 |

So the verdict is not an artifact of the later frame drift: even in the conservative aligned prefix, the big-depth mutation removes about **13.1 ms** of timestamped GPU work per frame.

## Verdict

The shadow/big-depth hypothesis is **strongly confirmed**, not weakened.

The most honest headline number is the same-binary differential:

> **Big-depth depth-only draws cost ≈14.65 ms of `gpu_ms` per heavy frame** (and ≈14.58 ms of frame interval) in the mandated 1900–2100 window.

The conservative aligned-prefix estimate is ≈13.08 ms GPU/frame. Against the older `rs100` reference the probe is ≈15.50 ms GPU/frame cheaper, but the same-binary control is the valid attribution baseline.

Important interpretation boundaries:

1. **This is not proof that pure 4096² pixel rasterization alone costs 14.65 ms.** The probe removes the whole big-depth draw system: vertex processing, depth rasterization/writeback, and the dynamic-render pass/encoder boundaries and end-of-pass barriers associated with those draws. The 272-pass median reduction is part of the measured system cost.
2. `passes` here means renderer dynamic-rendering passes ended by `end_render`, not distinct logical NVN render-target states. Repeated closure/reopening around the same logical target is therefore included in the measurement. The near-one-to-one ratio — 282 skipped draws/frame versus a 272-pass median reduction — is consistent with the big-depth path being fragmented at close to one encoder pass per skipped draw in this scene; that association is strong evidence of fragmentation, but not by itself proof of causality for every pass.
3. `submit_call_ms` also falls by ≈13.5 ms, but that column is a mixture of CPU encoding and queue/backpressure blocking, not a pure CPU cost measurement. The descriptor-count drops are real CPU-side work removal, but they do not explain the timestamped GPU delta by themselves.
4. Depth clears, target allocation, and later shadow-map sampling remain in place. The probe measures neither atlas memory residency nor the cost of sampling the shadow atlas in the lighting pass.
5. The remaining probed `gpu_ms` is still ≈19.21 ms median, above the 16.66 ms frame budget. Big-depth work is the dominant fixed-cost suspect, but not the only remaining cost; volumetric fog/post-chain/blits/other fixed passes must still be attacked after the shadow system.

Practical consequence: optimizing or restructuring the big-depth shadow path is now the highest-value performance target. The delta is large enough that the next decomposition should separate **shadow rasterization proper** from **render-pass fragmentation/barrier cost** rather than continuing to treat descriptor encoding or CPU submission as the primary bottleneck.
