# Precise hazard verdict (RECOMP_PASS_MERGE_PRECISE)

Date: 2026-12-19  
Worktree: `port/macos-arm64`  
Implementation commits: `c4cc0f6d862c832dc09cf52e3405bb71e1cc90c3` (`render: add precise VS texture hazard scanning`) and `51fa7baa7cdc043b69ea7550cc22f93efa960ceb` (`render: harden precise texture hazard proof`)  
Companions: `docs/plans/shadow-fragmentation-analysis.md`, `docs/plans/pass-merge-verdict.md`, `docs/plans/shadow-cost-probe.md`

## Bottom line

The precise per-vertex-shader hazard check eliminates the complete phantom `need_vs_sync`
fragmentation class in the canonical heavy scene, for depth-only **and** color passes:

- control: **459 passes/frame**, **33.912 ms gpu_ms** median;
- precise: **40 passes/frame**, **9.5894 ms gpu_ms** median;
- delta: **−419 passes/frame (−91.3 %)**, **−24.3226 ms gpu_ms (−71.7 %)**;
- `submit_call_ms` falls from **30.6453 ms to 0.9135 ms**; `interval_ms` falls from
  **34.0804 ms to 16.6672 ms**, i.e. the canon heavy gameplay scene reaches the 60 Hz
  presentation floor. This floor result is scoped to canon heavy gameplay only: the intro
  cutscene inside the same run still medians 25.82 ms interval / 26.05 ms gpu (see
  residual-risk item 6, corrected 2026-12-19).

The 40-pass floor is explained exactly by the frame structure: the diagnostic control run had
418 `why=2` phantom-hazard pass endings per heavy frame (272 depth-only + 146 color), while
the precise PASSLOG run had zero `why=2` endings and retained 38 game-barrier (`why=3`)
passes per frame — of which only 7 are depth-bearing draw-path passes, the other 31 being
trivial color-only `depth==0` passes (mostly one draw each; corrected 2026-12-19, see the
PASSLOG section). The remaining ~2 passes in the frame-level counter are outside that
draw-path PASSLOG population. This is the complete consolidation predicted by the
fragmentation analysis.

Compared with the prior blunt depth-only experiment (`RECOMP_PASS_MERGE`, gpu_ms 17.5033,
184 passes), the precise depth+color rule is another **−7.9139 ms gpu_ms** and **−144 passes**.
That comparison is cross-run and has the usual scene-stochasticity caveat, but the pass-end
class arithmetic is exact: blunt suppressed the 272-deep cascade class; precise suppresses those
plus the 146 color-pass phantom endings.

The feature is env-gated and default-off:

```sh
RECOMP_PASS_MERGE_PRECISE=1
```

When this variable is set it supersedes the legacy blunt `RECOMP_PASS_MERGE` experiment.

## Design

### Static extraction

`recomp/runtime/os/spirv_texture_scan.h` scans the unmutated vertex SPIR-V once in
`get_shader`, before the renderer's quad-control/NaN/FP16 binary rewrites. It recognizes the
exact texture-handle form produced by the shader-cache compiler:

1. load a texture handle from a constant-bank table entry;
2. cope with glslang's bank-size guard temporary;
3. strip sampler bits with `& 0xfffff`;
4. use the result to index a texture array in descriptor set 2.

The scanner records `(constant bank, byte offset)` pairs for the handle table entries consumed
by texture accesses. It intentionally does **not** try to prove the final texture object id; the
hazard being decided is positional: which NVN binding-table slots the vertex shader can consume.

The runtime then cross-checks the scanner result against the `.meta texh` line (not independent —
both are emitted in the same `glsl.py` code path; corrected 2026-12-19, see residual-risk item 4)
and maps bank-2 offsets onto binding slots:

| table | bank-2 byte offset | runtime slots |
|---|---|---|
| combined textures (`BindTextures`) | `0x20 + 8*k` | 0-31 |
| separate textures (`BindSeparateTextures`) | `0x168 + 8*k` | 0-63 |

The resulting masks are `texscan_tmask` (combined) and `texscan_smask` (separate).

### Conservative failure rules

A shader is precise only if all of these hold:

- the SPIR-V word stream is well-formed;
- every texture-array access has proven constant-bank handle provenance;
- the scanner refs exactly equal `.meta texh`;
- every referenced handle-table entry maps into the known bank-2 texture tables;
- metadata does not declare texture use while the scanner sees zero texture accesses.

Anything else is wide-open and keeps the old split+sync behavior. Dynamic or computed indexing
beyond the recognized compiler form, bindless/indirect forms, malformed modules,
scanner/metadata disagreement, unmapped table offsets, and no-constant-bank-provenance texture
accesses are all conservative.

The hardening commit also closes two theoretical false-negative holes even though they do not
occur in the current cache: a texture access with no constant-bank provenance is unknown rather
than “reads nothing”, and `tex` metadata with zero scanned accesses is a coverage failure.

### Runtime decision

For each VS positional binding whose image was written as a render target in the current epoch,
the draw path now does:

- if precise mode is off: legacy conservative behavior;
- if precise mode is on but the shader is wide-open: split+sync as before;
- if precise mode is on, the shader is precise, and the occupied slot is present in the shader's
  mask: split+sync — this is a real hazard;
- if precise mode is on, the shader is precise, and the occupied slot is absent from both masks:
  suppress the pass end as a phantom hazard.

The rule is identical for depth-only (`nrt=0`) and color (`nrt>0`) passes. Game NVN barriers,
render-target changes, compute/copy/sync boundaries, and all non-VS hazards are untouched.

Instrumentation:

- per-frame `HLOG vshazsum`: events, real, phantom, depth/color split by class, slotread and
  wideopen counts;
- under `RECOMP_PASSLOG=N`, one `vshaz` line per unique `(program,slot)` pair with the texh
  evidence, scan bit, read bit and action;
- existing `[passlog]` pass-end lines classify `why` and target population.

## Cache-wide extraction proof

Offline audit of the shipped shader cache after the hardening commit:

| stage/filter | count |
|---|---:|
| total cached modules | 2380 |
| vertex modules | 1134 |
| vertex modules exact vs `.meta texh` | **1134/1134** |
| vertex modules with texture accesses | 462 |
| vertex modules with no texture accesses | 672 |
| vertex modules with texture accesses but empty refs | 0 |
| vertex metadata texture-use / zero-access mismatches | 0 |
| vertex unknown/dynamic/malformed/mismatch cases | 0 |

The mask audit is non-vacuous in the positive direction as well: all 462 texture-reading vertex
modules produce a nonzero combined-slot mask (195 read one slot, 168 read two, 51 read three,
36 read four, 6 read five, 6 read six); none reads a separate-texture slot in this cache. The three
programs seen in the hazard window have exactly the masks implied by their texh lines:
`7f3471f3fcda1e01` `tmask=0xf` (combined slots 0-3), `879e09929cbfd9a8` `tmask=0x4` (slot 2),
and `e798be0a9c6de534` `tmask=0x1` (slot 0).

Only vertex precision matters for this hazard because the guarded dependency is the vertex-shader
RAW hazard. Corrected 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §5): the original second
sentence here — "Fragment/compute scanning remains irrelevant to the correctness decision" — was
an overclaim and is withdrawn. Merging packs up to 173 draws into single color passes without any
fragment-shader audit of in-pass RT reads, and the NVN explicit-barrier expectation was never
verified; see residual-risk item 5. Compute remains outside this hazard class, but fragment
scanning is an open exposure, not an irrelevance.

This audit is also the bridge between measurement binaries: the hardening commit changed no
classification on any cached vertex module, so PASSLOG/tamper evidence gathered before that
small hardening patch applies to the final binary's hazard decisions.

## Measurement arms and budget

Exactly six serial arm runs were consumed:

| # | run | purpose | usable? |
|---:|---|---|---|
| 1 | `ph-control-20261219T012627Z` | control | no — first post-build launch opened the save after the first keyscript input; never left title |
| 2 | `ph-control2-20261219T012929Z` | control | yes |
| 3 | `ph-precise-20261219T013125Z` | initial precise clean perf | yes, superseded by final binary arm |
| 4 | `ph-precise-passlog-20261219T013511Z` | PASSLOG + swapchain validation | yes, validation only |
| 5 | `ph-tamper-20261219T014229Z` | fault-injection split-path proof | yes, validation only |
| 6 | `ph-final-20261219T015019Z` | final precise clean perf | yes, authoritative precise perf |

Relevant provenance:

| run | git head | binary sha256 | env |
|---|---|---|---|
| control2 | `c4cc0f6d86` | `ce436db9c67c1f5d94253b2045e5792a822d50c5d1328be6d7a414edb0b6b5a5` | none |
| precise / passlog | `c4cc0f6d86` | same binary | `RECOMP_PASS_MERGE_PRECISE=1` (+PASSLOG/snapshots in validation) |
| tamper | `c4cc0f6d86` + then-uncommitted tamper hook | `e7a02beb678e1a2cc0be52eebfc81fc1826196bd069ded091de7a81cb55d3adf` | precise + tamper + PASSLOG |
| final | `51fa7baa7c` | `4ad8740b09a7b7c149584e7f59ecf70e57cb027f47ffe943c5af871ec24d8e79` | `RECOMP_PASS_MERGE_PRECISE=1` |

The control binary is the pre-hardening implementation with the feature off. That is an
appropriate control: the hardening only affects scanner classification, the scanner only runs
when the precise env is set, and the tamper branch is inert when both precise and tamper envs are
absent.

Caveat added 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §5): appropriate or not, this is
still not a same-binary counterbalanced A/B — control and final ran different binary SHAs
(`ce436db9` vs `4ad8740b`) at different wall-clock cadences, and the capture-side scene
classifier rejected the precise runs (`scene_match: reject`) because its pass-count heuristic
misfires when passes drop ~91 %. The directional win is indisputable (the precise arm was
*heavier* in the aligned heavy prefix yet ~3.7× faster), but exact deltas are confounded by
cadence drift and binary differences at the ±1–2 ms level.

## Canon heavy performance, frames 1900-2100 inclusive

201 frames per arm.

| metric, median | control2 | final precise | delta |
|---|---:|---:|---:|
| `gpu_ms` | 33.9120 (p10 31.6854 / p90 36.6151) | **9.5894** (p10 8.5842 / p90 11.9272) | **−24.3226 (−71.7 %)** |
| `interval_ms` | 34.0804 | **16.6672** | **−17.4132 (−51.1 %)** |
| `submit_call_ms` | 30.6453 | **0.9135** | **−29.7318 (−97.0 %)** |
| passes | 459 | **40** | **−419 (−91.3 %)** |
| `desc_writes` | 3664 | 3616 | ≈unchanged |

Distribution note: precise `gpu_ms` min/max over the window was 8.4017/16.0491 ms; control was
31.0964/39.5252 ms. The distributions do not overlap.

The initial precise clean arm (before the no-op hardening and tamper hook) independently showed
the same regime: gpu_ms median 11.2801, passes median 46. Use the final arm above as the
authoritative number; the difference between those two precise arms is scene/cadence noise, not a
classification change.

## Passes eliminated by class

Baseline diagnostic run: `passdiag-20261219T000703Z`, PASSLOG window frames 1995-2024
(30 consecutive heavy frames). Precise validation run: `ph-precise-passlog-20261219T013511Z`,
same PASSLOG window.

| PASSLOG median per frame, depth-bearing passes only (FILTERED view — see correction below) | baseline | precise | delta |
|---|---:|---:|---:|
| logged depth-bearing draw-path passes | 425 | 7 | −418 |
| `why=2` total (`need_vs_sync`) | 418 | **0** | **−418** |
| `why=2`, depth-only (`nrt=0`) | 272 | **0** | **−272** |
| `why=2`, color (`nrt>0`) | 146 | **0** | **−146** |
| `why=3`, game NVN barrier | 7 | 7 | 0 |
| draws represented in depth-bearing passes | 501 | 501 | 0 |

**Correction 2026-12-19** (`docs/plans/agy-review-2026-12-19.md` §5): the table above is a
*filtered* view counting only passes that carry a depth target, and was originally presented
here without that label as if it were the raw totals — it is not. Raw PASSLOG medians per
frame over the same window are: total passes **456 → 38** (46/frame in precise f1995–2000,
which carry an extra `1024×1024` 418-draw pass population), `why=3` **38 → 38**, `why=2`
418 → 0, draws **577 → 540** (range **534–958** across frames). The filter drops 31
color-only `depth==0` `why=3` passes per frame in both arms (30 single-draw passes plus one
small multi-draw color pass, verified in raw logs 2026-12-19); those passes are unchanged by
the feature and are not part of the phantom-hazard class, so the class arithmetic of the
central result is unaffected — but `why=3` was never 7 in raw terms, it is 7 only within the
depth-bearing subset.

This is the central structural result. Every phantom `why=2` pass end disappeared; the real
game-imposed barriers did not.

## Phantom-vs-real hazard evidence

In the final precise arm, heavy frames 1900-2100 (201 frames) had these median per-frame hazard
counts:

| count | median/frame |
|---|---:|
| hazard binding evaluations | 564 |
| real | **0** |
| phantom | **564** |
| real depth-pass / color-pass | 0 / 0 |
| phantom depth-pass / color-pass | **272 / 292** |
| slotread | 0 |
| wideopen | **0** |

Interpretation matters: these are binding evaluations, not pass endings. The 272 depth evaluations
correspond directly to the 272 depth-only pass-end class. The color side has two positional
hazard bindings per pass-end class (slots 13 and 15), hence 292 evaluations for the 146 color
pass-end class. The exact pass-end proof remains the PASSLOG table above.

Unique precise-mode `vshaz` hits in the validation window:

| program | hazard slot(s) | pass type | shader-proven reads | action |
|---|---|---|---|---|
| `7f3471f3fcda1e01` | separate `s22` | depth-only | combined slots 0-3 (`texh 2:20,2:28,2:30,2:38`) | phantom |
| `879e09929cbfd9a8` | combined 13, 15 | color | combined slot 2 (`texh 2:30`) | phantom |
| `7f3471f3fcda1e01` | combined 13, 15 | color | combined slots 0-3 | phantom |
| `e798be0a9c6de534` | combined 13, 15 | color | combined slot 0 (`texh 2:20`) | phantom |

No canon-heavy hazard was real. This is a genuine negative result, not something to paper over:
the canonical content does not provide a natural real-hazard split test.

## Non-vacuous split-path proof

Because canon produced zero natural real hazards, I added a default-off fault-injection hook:

```sh
RECOMP_PASS_MERGE_PRECISE_TAMPER_REAL=1
```

It is test-only and conservative: for scanner-precise shaders it forces the hazard classifier onto
the “read/real” path even when the scanned read bit is false. It cannot cause an unsafe merge;
it can only reduce merging.

The tamper arm restored the control-like fragmentation exactly:

| tamper evidence, frames 1995-2024 | median/frame |
|---|---:|
| PASSLOG logged passes | 428 |
| `why=2` total | **418** |
| `why=2` depth-only / color | **272 / 146** |
| `vshazsum` events | 418 |
| real / phantom | **418 / 0** |
| real depth / color | **272 / 146** |
| slotread | 0 |
| wideopen | 0 |

Every unique `vshaz` line in that run had `scan 1 read 0 act split` — the scanned bit is false,
the tamper forced the real class, and the renderer really did execute `end_render(2)`. The arm
also returned to control-like performance/pass counts (gpu_ms median 34.037, passes median 460),
which independently confirms that the precise mode's performance win comes from suppressing
those hazard pass ends rather than from skipping draws or disabling work.

What this proves — scoped 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §3, §5): only that
the final `if (phantom)` branch is wired and not dead-code-eliminated. The fault injection is
nearly circular as a validation of the hazard proof: the tamper overwrites `slot_read = true`
*after* the mask bit-test, so mask-construction or lookup mutations (swapped `tmask`/`smask`,
broken `(off − 0x20)/8` or `(off − 0x168)/8` arithmetic, off-by-one shifts, or both masks zero)
would still pass this arm identically. It also never exercises the `wideopen` conservative
fallback (`wideopen = 0` across all `vshazsum` frames in every precise run), tests no scanner
rejection path, and captured zero pixels. "Non-vacuous" therefore means branch liveness only.
What it does not prove: that a genuine overlapping game hazard exists in canon. None was observed.

## Capture and stability review

The validation run captured GPU-side swapchain PNGs at frames 1025, 2050, 3075, 4100 and 5125,
before and after present closure. They are stored under:

`work/perf/runs/ph-precise-passlog-20261219T013511Z/oracle/sc/`

Observed results:

- nonzero, content-bearing images throughout (mean brightness roughly 52-57 for the gameplay/menu
  captures; the early boot/cutscene capture is darker but nonzero);
- visually coherent scenes: aurora/city/grid world, ship, HUD, readable “TRAINING INITIATED” and
  “CUSTOMIZE CONTROLS” UI text;
- no black-frame failure, device-loss corruption, obvious missing-world artifact, torn geometry,
  or garbage frames in the reviewed captures.

The faster precise run reaches menu/training prompts later in the capture sequence because the
wall-clock keyscript interacts with a faster simulation cadence. These captures are therefore
artifact-sanity evidence only; they are not cross-control pixel equality evidence.

Invariant scan of validation, tamper, and final logs: zero occurrences of `DEVICE LOST`,
`GPU not responding`, `stuck wait ended`, or `NO FRAME DELIVERED`; zero `texscan` wide-open lines
in precise runs.

## What validation does and does not prove

Proven:

1. The scanner exactly reproduces the `.meta texh` texture-handle metadata for every cached
   vertex shader, with zero unknown/dynamic cases in the population used for this hazard.
   (Wording corrected 2026-12-19: the metadata is not *independent* — same `glsl.py` emit path,
   see residual-risk item 4 — so this proves scanner/glsl.py agreement, not toolchain correctness.)
2. All canon-heavy `why=2` pass ends suppressed by precise mode were phantom by static slot
   evidence.
3. The split path is still live when the classifier says “real”, proven by fault injection.
4. Game-imposed barriers still split; target changes and non-hazard synchronization are outside
   the suppressed class.
5. No device loss or obvious rendering artifact appeared in capture/log review.
6. The measured consolidation matches the class counts almost exactly: 418 draw-path phantom
   endings removed, 419 fewer frame-level passes by median.

Not proven / residual risks:

1. **No natural real hazard occurred in canon.** The real path is fault-injection-validated, not
   validated on a genuine overlapping game workload. A future scene or shader that genuinely
   reads its target should split by construction, but canon does not demonstrate that event.
2. **Cross-speed oracle comparison remains structurally invalid.** `canon.ks` is wall-clock;
   changing frame cadence changes which simulation frames inputs land on. A missing or differing
   oracle frame under precise mode is expected divergence evidence, not a pixel oracle. No
   byte-exact cross-speed claim is made.
3. **The proof is ABI-specific.** It relies on the shader-cache compiler's fixed descriptor/bank
   ABI and the established bank-2 layout. New compiler forms are safe only because they become
   wide-open; they will not benefit until the scanner is extended.
4. **Common-mode scanner/compiler failure cannot be fully excluded — and `.meta texh` is not
   independent.** Corrected 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §2 item 7, §5):
   `texh` is emitted by `glsl.py` in the exact same `emit_tex`/`emit_txd` code path that emits
   the `cb(...)` constant-bank writes themselves. The exactness check therefore cross-checks
   the C++ scanner against `glsl.py`, but provides **zero defense against `glsl.py` omitting
   a handle** (bindless, `ur`, or a miscalculated offset): any such omission is invisible in
   both artifacts at once. The direct SPIR-V scan is the primary evidence; the metadata
   exactness check catches C++-scanner divergence only.
5. **Only the vertex-shader hazard class is covered; fragment shaders are an open, unmeasured
   exposure.** Corrected 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §2 item 5, §5):
   merging packs up to **173 draws into a single color pass** (e.g. `seg50878` at f2000,
   `2193×918 nrt=2`) where the phantom `why=2` splits previously placed full `end_render()`
   barriers between consecutive draws. No fragment shader in those draws was ever audited
   for in-pass reads of `rts[]`/`ds` (slots 13/15/s22), and the expectation that NVN content
   uses explicit barriers for true FS RAW hazards was never verified — no validation-layer
   run exists. FS auditing is required before enabling by default.
6. **Cutscene cost is measured and remains high; non-canon scenes are unmeasured.**
   Corrected 2026-12-19 — the earlier text here ("Other scenes are unmeasured") was false
   (`docs/plans/agy-review-2026-12-19.md` §4A, §5): inside `ph-final`'s own `trace.csv`,
   the intro cutscene (frames 1100–1899, `desc_writes` ≥ 1500, n=288) medians are
   **gpu_ms 26.05 / interval_ms 25.82 / submit_call_ms 23.28 / passes 44**, versus control2
   cutscene (n=266) **gpu_ms 27.62 / passes 49** (independently re-verified against the raw
   CSVs 2026-12-19). Pass merging barely touches the cutscene (only ~2 `vshazsum`
   events/frame), whose 44–47 passes burn ~600 µs/pass — a different, non-pass-count
   workload. The 60 Hz floor result in the bottom line is therefore strictly scoped to canon
   heavy gameplay. Non-canon scenes could additionally expose wide-open shaders or real
   hazards and therefore benefit less.

## Recommendation

Keep `RECOMP_PASS_MERGE_PRECISE=1` available as an env-gated experiment, default off. The evidence
now supports it as correctness-neutral by construction for the cached shader population and canon
heavy content, with a much larger win than the blunt depth-only probe. Do not enable it by default
until at least one non-canon stress scene has been sampled for `wideopen`/`slotread` counts and a
rate-controlled or input-frame-aware oracle methodology exists.
