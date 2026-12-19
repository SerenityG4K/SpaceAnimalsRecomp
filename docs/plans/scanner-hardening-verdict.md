# Scanner hardening verdict — pass-merge precise scan

Date: 2026-12-18/19. Author: ScannerHardening2 (agent). Spec: adversarial review
`/tmp/agy-review-perf.md` §2/§3/§6. Worktree branch `port/macos-arm64`, commits
`aaaaf4b`, `21fe065` (+ doc commit) pushed to fork.

This document closes — or honestly documents why it could not close — every hole the
adversarial review raised against the pass-merge precise texture scanner.

## 1. What was changed

### `recomp/runtime/os/spirv_texture_scan.h` (rewritten, hardened)
- `is_texture_var`/binding classes: T1D (binding 0) is scanned like the other texture
  arrays; storage-image bindings 10/12/13/14/15 and any unrecognized set-2 binding are
  classified **unknown** (conservative wide-open) instead of silently ignored (§2.1).
- `temp_guard_cb` hardened (§2.2): a guard temporary is accepted only when it has no
  `OpVariable` initializer, is never the target of `OpCopyMemory`, never the base of an
  `OpAccessChain`, never passed to a function, and has exactly two stores (one constant
  zero, one direct cb load). The value set is then closed: `{0, cb[bank][word]}`.
- `cb_ref` requires descriptor set 0 — parameterized: the scanner takes the stage's cb
  set (`scan_texture_handles(bytes, size, cb_set)`); VS banks live in set 0, FS banks in
  set 1 (verified against cache decorations). vk_render scans VS only, unchanged (§2.3).
- `bounded_const` parses `OpExtInstImport` **by name** — no hardcoded id 1 — and
  `UMin(c1, c2)` evaluates to `min` (§2.4).
- Untracked-use sweep: any reference of a set-2 opaque variable outside an access-chain
  base position (direct load, `OpPtrAccessChain`, image read/write, pointer escape) is
  unknown (§2.1/§2.5 of the hole list).
- Unclassified texture-access indices (neither proven refs nor provenance-unknown) are
  unknown (`texture-access-no-cb-handle`) — closes the silent-precise hole for
  constant/foreign indexing.
- Mapping factored into the header as `map_texture_scan()` so the exactness/mask logic
  is unit-testable; width `static_assert`s pin 32 combined / 64 separate slots against
  the u32/u64 masks (§2.8); the bank-2 pushed-size invariant behind the UMin proof is
  pinned by `static_assert` in vk_render.cpp.

### `recomp/runtime/os/vk_render.cpp`
- **Guard interaction (§2.6)**: when `RECOMP_OPTIMAL_LAYOUTS` is on, pass-merge-precise
  is loudly refused once per run and every shader is treated wide-open. *This guard
  fired in production during this very audit*: `recomp.ini` in the build directory
  currently carries `optimal_layouts = true` from earlier experimentation, so unforced
  runs do not merge at all. The guard works.
- **Circular tamper hook replaced (§3)**: `RECOMP_PASS_MERGE_PRECISE_TAMPER_MASK` inverts
  the proven masks *before* consultation (exercises lookup, bit positions, routing);
  `RECOMP_PASS_MERGE_PRECISE_TAMPER_WIDEOPEN` forces the conservative fallback per
  shader. The old post-lookup `TAMPER_REAL` is gone.
- **Fragment-shader audit (§2.5)**: FS binds of images that have ever been render
  targets are captured per draw and evaluated after the pass-open decision against a
  pass serial; `vshazsum` now carries `fsevents`/`fsinpass` counters and `[fshaz]`
  one-shot log lines identify the image/slot/frame.
- `map_texture_scan` replaces the inline scan/mask mapping; behavior unchanged.

### Tests — `recomp/verif/test_darwin_spirv_texscan.py` + `texscan_harness.cpp`
30 unit tests, all green; run with `python3 -m unittest recomp.verif.test_darwin_spirv_texscan`
(corpus test with `TEXSCAN_CORPUS=1`).

## 2. Unit-test evidence (review §2.9, §3.3)

Every reject path is hit by a synthesized SPIR-V module (assembled with `spirv-as`),
each negative paired with a positive control so the test demonstrably exercises the
discriminating shape:

- positives: exact glslang guard shape (verified byte-for-byte against cache module
  `0001585928b7f4ce` — refs `2:0x20,2:0x28`, `tmask=3`), T1D binding 0 scanned,
  GLSL.std.450 import at a non-1 id accepted, `UMin(12,8)` → `0x20` (min, not lhs),
  slot mapping: combined slot 31 (`tmask 1<<31`), separate slots 0 and 63
  (`smask 1` / `1<<63`).
- negatives (each verified unknown with the expected reason): dynamic index, `OpPhi`,
  `OpSelect`, bare-constant index (`texture-access-no-cb-handle`), bit surgery with a
  non-`0xfffff` mask, guard initializer/`OpCopyMemory`/access-chain escape/function
  escape/three stores, image bindings 10/12/13/14/15 (`image-access-unscanned`),
  unknown bindings 11/16/30 (`set2-binding-unscanned`), cb bank in set 1 for a VS scan,
  non-GLSL import string (binary-patched module), untracked whole-array load
  (`texture-var-untracked-use`), access-chain arity, malformed inputs (truncated, bad
  magic, odd size, wc overrun, wc=0, empty).
- mapping level: `texh-mismatch`, `texture-access-missing`, `handle-outside-texture-table`
  at the exact edges (0x120 image zone, 0x370 past sep end, non-multiple-of-8, bank 3).

**Tamper verification** (`TestScannerMutationIsCaught`): three deliberately sabotaged
scanners are compiled — neutered copymem sweep, the a[2] string-offset bug, the
`UMin=lhs` bug — and the suite is shown to flip on each, proving the tests are not
vacuous. The string-offset sabotage is a real bug the suite caught in the hardened
rewrite itself (`extinst_name` read from `a[2]`, skipping the first name word — a
latent false-wideopen on all synthesized modules; fixed before commit).

**Corpus parity** (all 2,380 cached modules, hardened vs pre-hardening scanner extracted
from git): **1134/1134 vertex identical, 1126/1126 fragment identical** (FS scanned with
`cb_set=1`), zero regressions, zero tightenings. Compute: 40 modules correctly flip to
`image-access-unscanned` — exactly the intended hardening catch (storage images the
baseline silently ignored; compute is irrelevant to pass-merge anyway). Conclusion:
the hardening changes *nothing* for the entire real shader corpus — every new rejection
is a latent hole no current shader exercises.

## 3. Runtime evidence

Arm-run budget note: two early runs were destroyed by a foreign concurrent run
(serial-discipline violation by another agent) and the wrong flag spelling in the docs
(`RECOMP_PASS_MERGE` vs the binary's actual `RECOMP_PASS_MERGE_PRECISE`). Four useful
runs were executed, strictly serial thereafter.

### 3a. Validation layers — `vallayer-20261219T035304Z`
`VK_LAYER_KHRONOS_validation` (brew 1.4.363, layer dylib presence proven by ctypes
instance creation) + `MTL_DEBUG_LAYER=1` + `RECOMP_PASS_MERGE_PRECISE=1`, canon
keyscript. 12,684 validation lines captured to file.

- **Zero synchronization-hazard, feedback-loop, layout-transition, barrier, or
  render-pass VUID lines** — verified by pattern sweep over the whole output.
- Non-shader findings (all pre-existing, merge-unrelated): 4×
  `imageViewFormatSwizzle-04465`, 2× `descriptorSetLayout-support-09582`, 4×
  `resetQueryPool-firstQuery-02741`, 8× benign `vkGetDeviceProcAddr` warnings.
- Dominant noise: 2358× `pCode-08737` spirv-val rejections — a **pre-existing glslang
  artifact** (`RelaxedPrecision` multi-decoration of the GLSL import id) plus 338×
  `vulkanMemoryModel-06265` device-scope atomics. These are shader-authoring artifacts
  present in every module regardless of pass merging; they do not affect hazard
  correctness but would deserve their own cleanup pass.

**Honest limitation**: validation overhead collapsed the frame rate (~400 frames in
100 s), so validation coverage spans boot/title only — *not* the merged heavy gameplay
(f1800+). The heavy-gameplay validation run remains an open residual (needs either a
longer run or a selective sync-only layer configuration).

### 3b. Wideopen fallback demonstration — `tamperwo-20261219T035444Z`
`RECOMP_PASS_MERGE_PRECISE_TAMPER_WIDEOPEN=1` forces the conservative path for every
shader. Result: heavy frames `455` passes, interval med 32.6 ms — versus the merged
evidence below. **The wideopen fallback demonstrably splits passes end-to-end**: the
`vshazsum` counter stream shows `wideopen` accounting for 100% of the ~954K heavy-frame
hazard evaluations, and the pass count matches the pre-merge baseline exactly. This is
the runtime coverage the review said the old tamper never exercised (§3.2). Note this
run is *also* the behavioral control lane for the A/B (same binary, conservative split
everywhere).

### 3c. The `optimal_layouts` discovery (guard interaction, §2.6 — validated in anger)
The first precise-on run (`abprecise`) produced 455 passes — identical to the tamper
run. Cause: `recomp.ini` in the build tree carries `optimal_layouts = true` from earlier
experiments, and the new refusal guard correctly vetoed precise merging everywhere.
This is exactly the dangerous interaction §2.6 warned about, caught live: under optimal
layouts the in-pass layout is not GENERAL, so the precise proof does not apply. All
final evidence below uses `RECOMP_OPTIMAL_LAYOUTS=0`.

### 3d. Precise-merged run — `precisefinal-20261219T035932Z` (PRECISE=1, OPTIMAL_LAYOUTS=0)
5,411 frames canon, passlog at 2000. Every hazard evaluation scanned precise:
**wideopen=0, real=0 across the entire run** — zero shaders rejected by the hardened
scanner in real gameplay, zero true overlapping VS hazards; phantom=1,791,361 (frames
≥2000), i.e. every single hazard evaluation was correctly proven a non-read and the
split skipped. Zero `texscan` refusal/wide-open lines in the log. Passlog shows the
merged structure directly (`f2000` shadow segments pack 136–141 draws per pass,
`why=3`). The arm.py `scene_match: reject` is the classifier artifact the review
itself predicted (§6.6): the classifier keys "heavy" on a 460–470 pass count that
merged frames no longer produce — heavy gameplay frames carry 37–49 passes and file
as "title/cutscene". Frame-aligned comparison below bypasses the classifier entirely.

## 4. Fragment-shader audit (review §2.5) — the important finding

The review was right to reject the "FS scanning is irrelevant" overclaim, but the truth
is more interesting than either position:

**FS reads of currently-attached images are inherent engine behavior, not a merge
artifact.** In the *unmerged* control runs (passes split exactly at NVN barriers —
the original semantics), the audit counts `fsinpass` ≈ **97–98 events per heavy frame**
(≈1.45M FS binds of ever-render-target images per 1845 frames, of which ≈178K hit the
very pass of the draw). Logged examples bind slots 10/13/14 from frame 1 onward. Even
the original, unmerged NVN pass structure exhibits fragment-stage sampling of images
that are attachments of the live pass at rates of ~100 per frame.

Yet the validation layer reported **zero feedback-loop violations** across the boot/title
segment where such events occur from frame 1. The natural reading is that these binds
are validation-benign patterns — depth/stencil aspect separation, read-only attachment
use, disjoint subresources, or attachments never actually written in that pass segment
(Vulkan only forbids overlapping write/read hazard patterns, not co-attachment per se).

**What this means for merge soundness**: the correctness question is not "does any FS
sample an attached image" — it already does, constantly, in the original structure —
but "does merging create *new* overlap between a write and a sample of the same image".
The decisive comparison is `fsinpass` merged-vs-control on the same frames:

Merged run `fsinpass` mean **96.65/frame** (frames ≥2000, n=3412) versus **96.75**
(`abprecise` control) and **98.41** (`tamperwo` control) per heavy frame in the
unmerged lanes. **Merging does not increase in-pass FS exposure** — the rate is
statistically identical (marginally lower, consistent with fewer passes over the same
content). Combined with the NVN-barrier argument above and zero validation feedback
hits on the covered segment, the FS soundness position is: the engine already operates
with benign co-attachment binds at NVN granularity; pass merging neither creates
measurable new exposure nor interferes with the barrier discipline that guards true
hazards.

**Residual risk, honestly stated**: the audit counts binds, not proven pixel overlaps;
validation coverage of merged heavy gameplay is missing (see 3a). The FS counters are
the right smoke detector — a merged run showing materially higher `fsinpass` than the
control would be proof that merging creates new feedback exposure — but the converse
is necessary-not-sufficient evidence. NVN's barrier discipline (`OpType::Barrier` →
`barrier_all()` → `vs_rt_epoch` bump → forced pass split) remains the load-bearing
correctness mechanism: any true RAW hazard the game inserts a barrier for still splits
the pass, merged or not — merging can only coalesce draws the game itself declared
barrier-free.

## 5. A/B same-binary oracle (review §6.6 partially)

Same binary, same keyscript, frame-aligned window f2000–3600 (n=1601 frames per lane,
medians). Control lane: `tamperwo` — forced wide-open conservative split everywhere,
which is behaviorally the flag-off path (same-binary control; the scan cost it carries
over a true flag-off is negligible and conservative against the merge).

| metric | control (split) | precise merged | ratio |
|---|---|---|---|
| passes/frame | 455 | 49 | 9.3× fewer |
| `submit_call_ms` | 29.12 | 0.90 | **32.3×** |
| `gpu_ms` | 32.23 | 10.87 | 3.0× |
| `interval_ms` | 32.56 | 16.58 | 2.0× — locked at refresh |
| `desc_writes` | 3719 | 3793 | 0.98× (same content) |

The user-facing result: heavy gameplay goes from half-speed (32.6 ms frames) to locked
60 Hz. `gpu_ms` roughly thirds rather than vanishing — consistent with the review's §4A
finding that non-pass GPU work dominates the residue; the pass-merge win is real and
correctly sized, not the overclaimed elimination. Caveat: no counterbalanced second
precise lane — budget was consumed by the contaminated early runs; order effects cannot
be excluded, though a 32× effect size dwarfs run-to-run noise, and `desc_writes` parity
confirms the lanes captured the same scene content.

## 6. Hole-by-hole closure table

| review hole | status | evidence |
|---|---|---|
| §2.1 T1D/images unrecognized | **closed** | scanner classes + unit tests + corpus (40 compute catches) |
| §2.2 temp_guard purely syntactic | **closed** | mutation/alias rejection + 5 negative unit tests, tamper-verified |
| §2.3 cb set unchecked | **closed** | `cb_set` param, set-1 negative test; VS scans set 0 |
| §2.4 extinst id 1 hardcode, UMin lhs | **closed** | name parsing + min; non-id-1 positive, UMin(c,c) tests; sabotage-flip proof |
| §2.5 FS never audited | **addressed with residual** | runtime FS audit counters + analysis §4; heavy-gameplay validation outstanding |
| §2.6 optimal_layouts interaction | **closed** | loud refusal guard — fired live on the real config (§3c) |
| §2.7 meta not truly independent | **documented, not closed** | inherent: texh and cb emission share glsl.py code paths; the scanner is the independent re-derivation, corpus parity shows zero drift |
| §2.8 slot-width asymmetry | **closed** | static_asserts in header + vk_render; edge tests at exact boundaries |
| §2.9 zero unit tests | **closed** | 30 tests green, tamper-verified |
| §3 circular tamper | **closed** | pre-consultation mask inversion + wideopen force; wideopen end-to-end split demonstrated (§3b) |
| §6.3 validation layers | **partially closed** | zero hazard-class findings on covered segment; heavy merged segment uncovered — residual |

## 7. Remaining honest residuals

1. Validation coverage of merged heavy gameplay is missing (validation cost; needs a
   long run or sync-only layer config).
2. FS audit counts binds, not pixel-level overlaps; benign-vs-hazardous discrimination
   rests on zero-validation-feedback evidence over boot/title + NVN barrier discipline
   argument, not on a full heavy-gameplay validation pass.
3. A/B counterbalance incomplete (single precise lane vs tamper-control).
4. `.meta texh` independence (§2.7) is structural and cannot be closed without a second
   compiler; mitigated by corpus parity.
5. The `RelaxedPrecision` spirv-val artifact (2358× in one run) is pre-existing noise
   that will mask future validation signal until the shader build is cleaned.
