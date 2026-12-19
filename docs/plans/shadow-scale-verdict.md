# Shadow-resolution scale option — verdict (2026-12-19)

**Scope.** Owner-directed implementation of `RECOMP_SHADOW_SCALE` as an option, plus the owner-directed default-enable of precise pass merging. Work on `port/macos-arm64`: pass-merge default in `4ff5c6df6c`, shadow scaling in `2c0c95d081` + `764a9e2196`. Six measurement/diagnostic arms were used in total: two for pass-merge default validation, three scale A/B arms, and one final per-pass diagnostic arm.

## Verdict in one paragraph

`RECOMP_SHADOW_SCALE` is implemented and engages the real shadow targets, but it is **not a performance lever on this workload**. At 0.5 the primary cutscene window improves only about 0.8 ms median GPU/interval, within run noise; at 0.25 the same window is statistically flat to slightly worse. The per-pass decomposition explains why: scaling the 8192² D16 target to 2048² does collapse the two shadow-raster passes from **4169-7605 µs to 664 µs**, but the dominant shaded main pass does **not** fall — in the single scale-0.25 frame-1300 sample it rose from the historical 10.6-10.7 ms to 13.7 ms, offsetting the savings. The earlier hypothesis that the main pass is dominated by the 134 MB shadow-map footprint is therefore **not supported as the controlling mechanism**; the fixed number of depth-compare/PCF operations and the rest of the shading work remain. The option is still useful as an explicit memory/quality tradeoff, but it must remain opt-in and default `1.0`.

## Correctness analysis before implementation

The naive concern was real: shadow sampling uses normalized UVs, but the manual PCF filter offsets are texel-space-derived. Both forms exist in this engine:

1. **Banked constants.** A capture of bank 6 at cutscene frame 1300 contained exactly `cb[84]=8192.0`, `cb[85]=8192.0`, `cb[86]=cb[87]=1/8192`. In the main fragment shader `4f420df06d6a73e1`, one manual PCF block converts normalized shadow UVs to texel coordinates with cb1_6[84:85] and converts tap offsets back to UV with cb1_6[86:87].
2. **Hardcoded shader constants.** The same shader also contains PCF blocks using immediate `8192.0` / `4096.0` (`0x46000000` / `0x45800000`) and `1/8192` / `1/4096` (`0x39000000` / `0x39800000`). Static SPIR-V census of the generated cache: 2380 modules total; 1126 fragment modules, of which 264 contain Dref opcodes and 252 contain the exact four-constant atlas set. Across all stages, 253 Dref modules contain all four target constants. One compute module also matches the narrow census, but vertex modules do not use Dref.

Therefore UBO patching alone would have been incorrect. The implementation handles both:

- texture creation and metadata dimensions are scaled;
- viewports, scissors, pilot viewport state, texture aliases by guest dimensions, and copy regions are scaled proportionally, preserving atlas layout;
- copied bank-6 constants `cb[84:87]` are patched only when the dimension/inverse pair is internally consistent;
- SPIR-V modules containing Dref opcodes have the exact known float32 atlas constants rewritten at shader creation: dimensions × scale, inverses ÷ scale.

Atlas scaling is proportional rather than subregion-specific. Runtime evidence confirms the copy-region math: at scale 0.5, a 1024² source tile is copied as `512x512` into the scaled `4096x2048` atlas at `(512,0)`, exactly half of the original `(1024,0) 1024x1024` copy.

### Narrowness and residual correctness caveats

- Candidate textures are deliberately narrow: depth formats 50/52, power-of-two square or 2:1 rectangle, minimum dimension 1024, level 0, one level/layer, depth 1, target 2D/3D. Color render targets and small noise/lookup textures are untouched.
- Scales are positive, ≤1, and aligned to 1/1024; invalid values warn and fall back to 1.0. Power-of-two scales such as 0.5/0.25 are the intended values.
- SPIR-V patching is exact-bit-pattern based and very effective for this cache, but a coincidental use of the same numeric constants for a non-atlas purpose in a Dref module would also be rewritten. No such case was identified; this remains an honest residual.
- Banked-constant failure is loud for the first few occurrences; successful bank patching is not separately logged.
- CPU `CopyBufferToTexture` into scaled depth targets would be resolution-mismatched. No such copy was observed for the scaled targets; the observed atlas tile traffic is GPU `CopyTextureToTexture`, which is scaled.
- Mixed scaled/unscaled attachments use the first scale and log once. No mixed attachment was observed in these runs.

## Runtime engagement evidence

At scale 0.5 the run logged:

- `4096x4096 fmt 50 → 2048x2048`
- `8192x4096 fmt 52 → 4096x2048`
- `1024x1024 fmt 52 → 512x512`
- `8192x8192 fmt 50 → 4096x4096`
- `1024x1024 fmt 50 → 512x512`

At scale 0.25 the same population became `1024²`, `2048x1024`, `256²`, `2048²`, and `256²` respectively. Eight shader-constant patch lines appear at startup (the intentional log cap); no descriptor-ring exhaustion, validation errors, or scale fallback occurred in any scaled run. Four early “bank pair not recognized (0,0 / 0,1)” warnings occur before valid shadow constants are first uploaded; they do not recur at the cutscene point.

## Performance measurements

Primary window: cutscene frames 1100-1899 with `desc_writes >= 1500`, canonical frame-indexed input, 1080p, pass merging enabled by default, identical swapchain-capture cadence in all three arms.

| scale | n | interval med / p90 ms | gpu med / p90 ms | submit med / p90 ms | passes med |
|---|---:|---:|---:|---:|---:|
| 1.0 | 438 | 27.286 / 37.852 | 27.512 / 34.090 | 24.154 / 33.614 | 44 |
| 0.5 | 446 | 26.472 / 36.819 | 26.597 / 34.929 | 23.672 / 32.789 | 44 |
| 0.25 | 428 | 27.611 / 36.608 | 27.002 / 36.041 | 24.145 / 33.696 | 44 |

Canonical classifier cutscene rows tell the same story with more run-to-run spread: medians 28.032/27.209/29.450 ms interval and 27.705/26.584/29.183 ms GPU for 1.0/0.5/0.25. There is no monotonic bandwidth win. Treat the 0.5 improvement as small positive noise and the 0.25 regression as negative noise unless repeated; neither supports the original bandwidth model.

Heavy-gameplay regression check, frames ≥1802:

| scale | n | interval med ms | gpu med ms | submit med ms | passes med |
|---|---:|---:|---:|---:|---:|
| 1.0 | 2597 | 16.577 | 10.205 | 0.827 | 38 |
| 0.5 | 2030 | 16.524 | 10.156 | 0.857 | 38 |
| 0.25 | 2114 | 16.569 | 10.017 | 0.864 | 38 |

No heavy regression is visible; the scene is frame-rate capped and pass counts remain merged at 38 median.

### Per-pass mechanism, frame 1300

Historical scale-1.0 decomposition (`cutscene-fixedcost-verdict.md`, two samples):

- q5+q6, the two 8192² D16 shadow passes: **4169 µs** in one run and **7605 µs** in another;
- q14 main shaded pass: **10597/10703 µs**;
- total pass chain: **20833/24425 µs**.

Scale-0.25 diagnostic arm `shipwin-shadow025-passts-20261219T122604Z`:

- q1-q4 small shadow chain: 152+72+55+79 = **358 µs** (was ≈472 µs);
- q5+q6, now 2048²: 362+302 = **664 µs** — an **84-91 % reduction** in the shadow-raster pair;
- q7 prepass: **3326 µs** (vs 428 µs historically; scene/timing variance makes this row non-diagnostic);
- q14 main shaded pass: **13733 µs** — no savings, +3.0-3.1 ms vs both historical samples;
- total pass chain: **23171 µs**.

The robust mechanistic result is asymmetric: creation/raster clear-store bandwidth of the giant depth targets does scale down strongly, but the main pass does not benefit from the smaller sampling footprint. A single frame and cutscene timeline drift forbid claiming a proven main-pass regression, but they do not obscure the negative result: even a 16× footprint reduction produced no q14 win.

## Visual-quality assessment

Swapchain captures were taken every 100 frames with FPS overlay disabled. They establish that the feature does not produce catastrophic missing, displaced, or inverted shadows:

- control and scale-0.5 frame 1400 are compositionally close; the large architectural shadow shapes and soft edges are visually near-identical at output resolution;
- scale-0.25 frame 1300 shows the same room configuration with structurally correct cast shadows and no obvious shadow-map collapse;
- at 0.25 the expected quality cost is sharper/noisier shadow edges and loss of fine contact detail, but the available captures do not support a precise numeric quality ranking.

Important limitation: the intro cutscene is **not frame-deterministic visually** even under frame-indexed input. At identical frame numbers the camera and character entrance drift across runs; whole-image differences are dominated by scene phase, particles, and animation timing, not shadow resolution. Therefore these captures are a smoke/landmark comparison, not a pixel oracle. A deterministic visual oracle would need a fixed gameplay camera or a wall-clock-independent scene.

## Item 1 — precise pass merging now default

Commit `4ff5c6df6c` makes precise pass merging default-on and `RECOMP_PASS_MERGE_PRECISE=0` the opt-out. The forced `optimal_layouts=false` interaction is now the default path and emits its loud HLOG exactly once.

Validation at clean commit `4ff5c6df6c`, canonical frame-indexed input, no performance-related environment overrides except input:

| arm | cutscene f1202-1501 medians interval/gpu/submit/passes | heavy medians interval/gpu/submit/passes |
|---|---|---|
| default `shipwin-merge-default-20261219T115629Z` | 26.3437 / 26.635 / 24.0363 / 44 | 16.5688 / 10.7467 / 0.8517 / 38 |
| opt-out `shipwin-merge-optout-20261219T120003Z` | 26.4305 / 26.6527 / 23.9871 / 49 | 32.488 / 32.1639 / 29.0473 / 455 |

This is the intended production outcome: cutscene remains content-bound and unchanged, while heavy gameplay keeps the merged-pass win by default. The opt-out regression path is also proven: pass count returns to the unmerged 455 median and the force-off HLOG is absent.

## Disposition

Ship the implementation as an opt-in experiment exactly as written: default `RECOMP_SHADOW_SCALE=1.0`; document 0.5/0.25 as quality/memory tradeoffs, not performance settings. Do not enable reduction by default. The strongest future use is memory-pressure reduction or investigation of depth-compare sampler cost, not bandwidth savings. If revisited, measure a deterministic gameplay camera and add direct memory-usage accounting; do not spend further arms on the intro cutscene without solving its visual timeline drift.
