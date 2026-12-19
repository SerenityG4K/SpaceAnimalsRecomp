<!--
Provenance note (added 2026-12-19 when filing this copy): this is an EXTERNAL adversarial
review authored by agy (Gemini) outside this repository, received 2026-12-18/19 and copied
verbatim from /tmp/agy-review-perf.md below this comment so citations of it are durable.
Its findings are verified-in-part: the controller spot-checked the load-bearing claims
against raw run artifacts before applying corrections (DEVICE LOST frames 398/478/662 in
the three gpu-busy-decomposition runs; raw PASSLOG medians 456 -> 38 passes, why=3 38 -> 38,
draws 577 -> 540 range 534-958; ph-final cutscene f1100-1899 dw>=1500 n=288 gpu_ms 26.05 /
interval 25.82 / submit_call 23.28 / passes 44, control2 n=266 gpu_ms 27.62 / passes 49;
shadowskip 23:44Z vs pmmerge2 00:19Z ~35 min apart; optimal_layouts=false default in
settings.h). Treat unverified remainder as advisory, not fact. Corrections applied to the
five docs on 2026-12-19 cite this file.
-->

# Harsh Review — Evening Metal Perf Program Results (2026-12-18 / 19)

**Scope:** Read-only audit of all five documents (`precise-hazard-verdict.md`, `pass-merge-verdict.md`, `shadow-fragmentation-analysis.md`, `shadow-cost-probe.md`, `gpu-busy-decomposition.md`), commits `4ec5e69`..`2bae082`, `spirv_texture_scan.h`, `vk_render.cpp`, `glsl.py`, `nvn_exec.cpp`, `settings.h/cpp`, an independent scan of all 2,380 cached `.spv`/`.meta` files, and raw artifacts under `work/perf/runs/`. Zero repository files modified.

---

## Executive Verdict

**The headline win on canon heavy gameplay is real, not a mirage** — eliminating 418 self-sustaining phantom `why=2` (`need_vs_sync`) pass-end barriers genuinely drops canon heavy `f1900–2100` from **33.91 ms → 9.59 ms GPU**, **34.08 ms → 16.67 ms interval**, and **30.65 ms → 0.91 ms `submit_call_ms`**, and the resulting swapchain frames render cleanly.

**However, the claim chain around it is sloppy, overclaimed, and in one doc outright poisoned:**
1. **`gpu-busy-decomposition.md` profiled a dead GPU** (`DEVICE LOST` at frames 398/478/662) and declared `gpu_ms` void and 60 Hz impossible hours before pass merging hit 9.59 ms.
2. **The 60 Hz claim omits a 26–30 ms cutscene right inside the same `ph-final` trace** (only 44–47 passes, `gpu_ms = 26.05 ms`, `submit_call_ms = 23.28 ms`).
3. **The tamper/fault-injection test is nearly circular** (overwrites `slot_read = true` *after* mask lookup, never exercises `wideopen`, checks zero pixels).
4. **Zero pixel oracle passed and zero validation layer ran** for either `RECOMP_PASS_MERGE` or `RECOMP_PASS_MERGE_PRECISE`.
5. **`precise-hazard-verdict.md`'s PASSLOG table drops 31 passes**, reporting `425 → 7` (`why=3 = 7`, `draws = 501`) when raw logs show **`456 → 38`** (`why=3 = 38`, `draws = 577 → 540..958`).
6. **`spirv_texture_scan.h` and the "by construction" argument have real latent gaps** (safe on today's 2,380-shader cache, NOT sound in general, and fragment shaders were never audited).

Keep `RECOMP_PASS_MERGE_PRECISE=1` **default-off** until the gate checklist in §6 is met.

---

## 1. Worst Finding: `gpu-busy-decomposition.md` Is Poisoned by Unnoticed Device Loss

All three runs cited by `gpu-busy-decomposition.md` ran binary `6dd7c4f4ed690c91` (built from dirty `7499cb8` — the broken, later-reverted dynamic-offset commit!) and died with `DEVICE LOST (reuse of a slot)`:

| run | `DEVICE LOST` frame | frozen `gpu_ms` (f1900–2100) | frozen `gpu_frame` | `submit_call_ms` | `desc_writes` |
|---|---:|---:|---:|---:|---:|
| `gpuprof2000-20261218T230435Z` | **398** | `2.6243` (const) | `395` | `0.0009` | `276` |
| `xcearly-20261218T231328Z` | **478** | `3.7428` (const) | `475` | `0.0008` | `225` |
| `mvkperf180-20261218T225203Z` | **662** | `7.8619` (const) | `659` | `0.0010` | `303` |

- **Bogus postmortem #1:** "`gpu_ms` in `trace.csv` is void — stuck at constant 2.6243 ms." False: `ft_collect()` stops updating `g_ft_last_frame` once the GPU dies, so it froze on frame 395's last valid timestamp.
- **Bogus postmortem #2:** "`RECOMP_GPU_PROFILE=2000` silently fails on MoltenVK." Unproven: frame 2000 never executed on a live GPU because the device died at frame 398.
- **Refuted headline conclusion:** "There is no CPU-side starvation slack... heavy frames genuinely require >16.6 ms because of the 8192×8192 `Depth16Unorm` shadow atlas." Two hours later, suppressing 418 phantom pass-end barriers dropped heavy gameplay from **33.91 ms → 9.59 ms** without touching the shadow atlas.
- **Actual valid item in that doc:** `xccap-20261218T232203Z` really did hit `svcBreak` in `uniform_int_distribution` at `76.808 s` under `MTL_CAPTURE_ENABLED=1`, and `xcearly` really captured boot frames `2–8` before dying at frame 478 (though its 130 MiB 8192×8192 attribution for *heavy* frames is pure speculation).

Retract `gpu-busy-decomposition.md` outright and rerun `RECOMP_GPU_PROFILE` on a live binary.

---

## 2. Is the "Correctness-by-Construction" Argument Sound for Merging Passes?

**For today's 2,380-shader cache and VS bank-2 reads, practically yes — as a general theorem, NO.**

### Independent audit of the full shader cache (`recomp/build/full/shader_cache`)
I independently parsed all 2,380 `.spv` modules (`1,134` vertex, `1,126` fragment, `120` compute) and their `.meta` files:
- VS with `meta img`: **0** (only compute has images: `41` modules)
- VS with `tex` and no `texh`, or `texh` and no `tex`: **0 / 0**
- VS with `texh` `bank != 2`, unmapped offset, or separate-texture offset (`0x168+`): **0 / 0 / 0**
- VS with `T2DSH` (`b=9`): **0**; VS set-2 `UniformConstant` bindings: `{1: 462, 8: 462, 5: 2}` (`T2D`, `SMP`, `T2DARRAY`)
- VS with `GLSL.std.450` ext-inst set ID `!= 1`: **0**
- VS with `StorageUniform` `set != 0`: **0**
- VS with `Function`-scope `OpVariable` initializer: **0**
- VS with non-`OpAccessChain` use of set-2 texture vars, or `OpImageRead`/`Write`/`CopyMemory`/`PtrAccessChain`: **0**
- VS with `UMin` on two constants: **0**
- VS `texh` slots used: `t0..t10` only (`0x20..0x70`)
- Runtime bank-2 construction verified: `vk_render.cpp:9711-9714` synthesizes bank 2 itself (`0x20` combined ×32, `0x120` img ×8, `0x168` septex ×64, `0x568` sepsamp ×32) and pushes `stg[2] = 0x680 / 4` (`vk_render.cpp:9801`), matching `bounded_const`'s assumption.

### Real latent soundness holes in `spirv_texture_scan.h` and `vk_render.cpp`
1. **`is_texture_var` misses `T1D` (`b=0`) and storage images `IMG*`/`IMGU*` (`b=10,12,13,14,15`).**
   `spirv_texture_scan.h:336` checks `(b >= 1 && b <= 6) || b == 9`, whereas `glsl.py:1583,1588` binds `T1D` at `0` and images at `10,12,13,14,15`. A non-bindless `T1D` would be caught by `r.refs != meta`, but a **bindless/`ur` `T1D` or any `IMG*` in VS** sharing a module with a normal `T2D` access would be silently ignored (neither `missing_accesses` nor `r.refs != meta` catches it).
2. **`temp_guard_cb` is purely syntactic and ignores mutation/aliasing.**
   `spirv_texture_scan.h:218-245` accepts *any* `StorageFunction` variable with `stores[var].size() == 2` (one `0`, one `OpLoad(cb_ref)`). It does not reject an `OpVariable` initializer (4th operand), `OpCopyMemory`, `OpAccessChain`, `OpFunctionCall` pointer escapes, or non-guard control flow.
3. **`cb_ref` ignores descriptor set.**
   `spirv_texture_scan.h:205-206` checks `vars[base].storage == StorageUniform && deco_bind[base] >= 0` without checking `deco_set[base] == 0`.
4. **`bounded_const` hardcodes ext-inst ID `1` and drops `min` for two constants.**
   `spirv_texture_scan.h:182-195` assumes ID `1` is `GLSL.std.450` without reading `OpExtInstImport`, and on `UMin(c1, c2)` unconditionally returns `lhs` rather than `min(lhs, rhs)`.
5. **Fragment shaders are never audited — dismissing them is an overclaim.**
   `precise-hazard-verdict.md:130-131` states *"Fragment/compute scanning remains irrelevant to the correctness decision."* Wrong: before merging, 146 color-pass `why=2` splits (`2193×918 nrt=2`) *incidentally* placed full `end_render()` barriers between consecutive draws. Now `ph-precise-passlog` `f2000` `seg50878` packs **173 draws into one color pass** without scanning whether any fragment shader in those 173 draws samples `rts[0]/rts[1]/ds` (e.g., slots `13`/`15`/`s22`). Even if NVN expects explicit `OpType::Barrier` for true FS RAW hazards, that was never verified or validation-checked.
6. **`RECOMP_OPTIMAL_LAYOUTS=1` + `RECOMP_PASS_MERGE_PRECISE=1` interaction is unguarded.**
   Under `optimal_layouts=true`, `rts[i]`/`ds` transition to `*_OPTIMAL` during the pass while remaining bound in `g.texset` expecting `GENERAL` (`vk_render.cpp:3492-3494, 9239-9294`). Nothing disables or warns on combining the two flags (safe today only because `optimal_layouts = false` in `settings.h`).
7. **`.meta texh` is not truly independent.**
   `glsl.py:843-845, 1017-1019` appends `self.tex_handles` in the exact same `emit_tex`/`emit_txd` path that emits `self.cb(...)`. It cross-checks the *C++ scanner* against `glsl.py`, but provides zero defense against `glsl.py` omitting a handle (bindless, `ur`, or miscalculated offset).
8. **Slot-width asymmetry (`s.tex[6][64]` vs `CacheBlocB2::tex[32]` vs `uint32_t tmask`).**
   `nvn_exec.cpp:313` and `note_tex` (`vk_render.cpp:9185`) accept 64 combined slots, while `CacheBlocB2` (`vk_render.cpp:9605, 9711`) copies only 32 (`0x20..0x11f`) and `texscan_tmask` is `uint32_t`. Safe today (`handle-outside-texture-table` rejects `>= 0x120`, cache stops at `t10`), worth asserting explicitly.
9. **Zero unit tests** exist in `recomp/verif/` for `spirv_texture_scan.h` or `pass_merge`.

---

## 3. Is the Fault-Injection Validation Convincing or Circular?

**Mostly circular — it validates the last two lines of an `if` statement, not the hazard proof.**

Look at `vk_render.cpp:9143-9150`:
```cpp
if (pass_precise && sm->texscan_precise) {
    if (sep) slot_read = slot < 64 && ((sm->texscan_smask >> slot) & 1) != 0;
    else     slot_read = slot < 32 && ((sm->texscan_tmask >> slot) & 1) != 0;
}
const bool scanned_slot_read = slot_read;
if (pass_precise_tamper && pass_precise && sm->texscan_precise) slot_read = true;
const bool phantom = pass_precise && sm->texscan_precise && !slot_read;
```

What `RECOMP_PASS_MERGE_PRECISE_TAMPER_REAL=1` (`ph-tamper`) actually proves:
- Only that `if (phantom) return; need_vs_sync = true;` wasn't dead-code-eliminated and still splits into `418` `why=2` passes (`gpu_ms 34.037`, `passes 460`).

What it **does NOT** test:
1. **Mask construction or lookup.** Because `slot_read = true` overwrites `slot_read` *after* the bit-test, swapping `tmask`/`smask`, breaking `(off - 0x20)/8` or `(off - 0x168)/8`, using `>> (slot + 1)`, or leaving both masks `0` would **still pass `ph-tamper` identically**.
2. **The `wideopen` conservative fallback (`!sm->texscan_precise`).** `ph-final` has `wideopen = 0` across all 3,474 `vshazsum` frames, and the tamper skips non-precise shaders. That branch has **zero runtime coverage**.
3. **Any scanner rejection path.** Zero negative unit tests for malformed SPIR-V, dynamic indexing, `OpPhi`, `OpSelect`, `temp_guard_cb` misuse, `T1D`, `IMG*`, `texh` mismatch, or `missing_accesses`.
4. **Any pixel output.** `ph-tamper` captured zero RTs and zero swapchain frames.
5. **Any real overlapping VS hazard.** As the doc honestly admits, `slotread = 0` across every frame in canon.

---

## 4. What Is Vacuous or Broken in the Measurement Chain?

### A. Cutscene (`f1220–1899`) and the 47-pass beat are STILL 26–30 ms GPU — inside the same run
`precise-hazard-verdict.md:325` writes *"Other scenes are unmeasured."* **False.** Inside `ph-final`'s own `trace.csv`:

| run / window | n | `gpu_ms` med | `interval_ms` med | `submit_call_ms` med | `passes` | `desc_writes` |
|---|---:|---:|---:|---:|---:|---:|
| `ph-control2` cutscene `f1100–1899` (`dw≥1500`) | 266 | 27.62 | 30.87 | 27.52 | 49 | 2130 |
| `ph-final` cutscene `f1100–1899` (`dw≥1500`) | 288 | **26.05** | **25.82** | **23.28** | **44** | 2128 |
| `ph-final` `f1852` (pre-window 47-pass beat) | 1 | **30.10** | 25.81 | 20.39 | 47 | 5678 |
| `ph-precise` `f1900–1909` (same beat shifted!) | 10 | **27.76–30.87** | 25.96–53.27 | 21.13–28.54 | 46–49 | 5521–5682 |
| `ph-final` `f1900–1998` (aligned heavy prefix) | 99 | **8.82** | 16.67 | 0.99 | 46 | 5498 |
| `ph-final` `f1999–2100` | 102 | **10.78** | 16.67 | 0.85 | 38 | 3516 |
| `ph-final` `f2101–5086` | 2986 | **10.88** | **16.58** | **0.86** | 37 | 3719 |

- Only `2` `vshazsum` events/frame exist in cutscene (`f1221–1899`), so pass merging barely touches it. A **44–47-pass** cutscene still burns **~600 µs/pass** (~26–30 ms GPU).
- `ph-final` also hit `gpu_ms = 27.94 ms` at `f2201` (`p=38`, `4/2986` frames >16.67 ms in `f2101–5086`).
- Therefore, **`pass-merge-verdict.md:65`** (*"'GPU busy is pass-count-independent' is refuted; gpu_ms tracks pass count linearly at ~56 µs/pass"*) overgeneralizes: phantom barriers drove ~58 µs/pass in heavy `f1900+`, while a completely different non-pass-count GPU workload dominates cutscene `f1220–1852` (and `f1892` drops from 30.10 to 11.28 ms at the *same* 46–47 passes and ~5,521–5,678 writes!).

### B. Zero pixel-correctness oracle passed, and `ph-precise-passlog` didn't even capture RTs or depth
- **`pmoracle` FAILED** lane-a (`n_missing=51` [only 40 listed in JSON], `n_extra=3`, `content_mismatch=1`) and lane-b (`5` failures, including `3075_before` hot-cell `0.107`).
- **`ph-precise-passlog` ran NO `RECOMP_RT_SNAPSHOT`**, produced **0** RT PNGs, **0** depth PNGs, **0** `oracle-verdict.json`, and `scene_match: reject`. Only 5 swapchain landmarks (10 PNGs) were taken — coherent, nonzero (`mean 9.76..57.57`), visually clean (`swap_2050_before.png` inspected directly), and visibly earlier in the intro animation than `pmoracle` (top-left `SYSTEMS` bar mid-fill).
- **Zero runs in the entire `work/perf/runs/` directory enabled `VK_LAYER_KHRONOS_validation` or `MTL_DEBUG_LAYER=1`**, contradicting `pass-merge-verdict.md:147`.
- **Cross-run scene/beat drift persists even inside "aligned" windows:** `pmmerge2` had `dw=5498` in `f1900–1998` vs `pmctl`'s `3571`; `ph-final` had `dw=5498` (`p=46`) in `f1900–1998` vs `ph-control2`'s `3595` (`p=456`); `ph-precise` caught the 30 ms `f1900–1909` beat that `ph-final` exited at `f1892`. Because `ph-final` was *heavier* in `f1900–1998` yet 3.65× faster (`8.82` vs `32.22 ms`), the directional win is indisputable — but exact deltas (±1–2 ms) are confounded by wall-clock cadence drift and different binary SHAs (`ce436db9` vs `4ad8740b`).

### C. `shadowskip` vs `pmmerge2` proves shadow rasterization is small — and `why=1 == 0`
- `shadowskip` (skips 282 shadow draws + 272 passes) hit **19.21 ms** (`195` passes), whereas `pmmerge2` (skips **0** draws, merges 274 passes) hit **17.50 ms** (`184` passes). The actual rasterization of 282 `4096×4096` shadow draws appears small (≤1–2 ms, inside run-to-run variation); nearly all 24 ms was the 418 `end_render()` barriers + store/load round trips.
- Notice `passlog` shows **`why=1` (`rtkey` change) = 0** in every logged frame (`passdiag`, `ph-precise-passlog`, `ph-tamper`): every logical pass switch is preceded by an NVN `OpType::Barrier` (`why=3`), which drops `NVNbarrierBits` and fires `barrier_all()`.

### D. Confirmed-accurate items (for balance)
- Headline `f1900–2100` CSV medians match raw `trace.csv` to 4 decimal places for `shadowctl`, `shadowskip`, `pmctl`, `pmmerge2`, `ph-control2`, `ph-precise`, `ph-tamper`, and `ph-final`.
- `shadowskip` `f3000` draw check (`310 + 282 = 592` vs `shadowctl` `592`) matches raw logs.
- `ph-precise-passlog` `vshaz` hits (7 unique lines, all `scan 1 read 0 act phantom`) and `ph-tamper` (7 unique lines, all `scan 1 read 0 act split`) match raw logs; `ph-final` has `real=0, wideopen=0, slotread=0` across all 3,474 `vshazsum` frames.
- `lane-a-004610` really did pass 63/63 RT + lane-b on the baseline binary.

---

## 5. Catalog of Overclaims & Factual Errors in the Five Docs

| Doc & Line | Claim | Reality (Verified) |
|---|---|---|
| `gpu-busy-decomposition.md:45-48` | `gpu_ms` void / stuck at `2.6243 ms`; `RECOMP_GPU_PROFILE=2000` silently fails | Binary `6dd7c4f4` hit `DEVICE LOST` at **f398** (`xcearly` f478, `mvkperf180` f662); timestamps froze after death |
| `gpu-busy-decomposition.md:9,52-53` | Heavy frames genuinely need >16.6 ms; no slack without attacking 8192² shadow atlas | Heavy `f1900–2100` hit **9.59 ms GPU** (`16.67 ms` int) via pass-barrier removal alone |
| `precise-hazard-verdict.md:20-23,192-197` | Logged passes `425 → 7`, `why=3`: `7 → 7`, `draws`: `501 → 501`, "~33 passes outside PASSLOG" | Raw `passlog` `f1995–2024`: **`456 → 38`** (`46` in f1995–2000), `why=3`: **`38 → 38`**, `draws`: **`577 → 540` (range `534–958`, incl. extra `1024×1024` 418-draw pass)**; `7` comes from dropping 31 `depth==0`/`draws==1` color-only `why=3` passes |
| `precise-hazard-verdict.md:325` | "Other scenes are unmeasured." | Cutscene `f1220–1899` (`n=288`) is right inside `ph-final/trace.csv`: **26.05 ms GPU, 23.28 ms `submit_call_ms`, 44 passes** |
| `precise-hazard-verdict.md:265` | Fault injection proves real-hazard path is non-vacuous | Only proves the final `if (phantom)` branch; overwrites `slot_read` post-lookup, skips `wideopen`, checks 0 pixels |
| `precise-hazard-verdict.md:56,319-322` | Calls `.meta texh` "independent" | Emitted by `glsl.py:845,1019` in the same code path that writes `cb(...)`; misses compiler-side omissions |
| `precise-hazard-verdict.md:130-131` | "Fragment/compute scanning remains irrelevant to the correctness decision." | Overclaim: merging 146 color-pass splits packed 173 draws into `seg50878` without auditing FS in-pass RT reads |
| `precise-hazard-verdict.md:159-162` | Control binary `ce436db9` vs final `4ad8740b` | Disclosed honestly, though still not a same-binary counterbalanced A/B; `ph-final` has `scene_match: reject` |
| `pass-merge-verdict.md:59` | `shadowskip` and `pmmerge2` run "days apart" | Raw `utc_start`: `23:44Z` vs `00:19Z` (**35 minutes apart**) |
| `pass-merge-verdict.md:65` | "`gpu_ms` tracks pass count linearly; pass-count-independence refuted" | Only within heavy `f1900+` phantom splits; 44-pass cutscene burns **26–30 ms** (~600 µs/pass) |
| `pass-merge-verdict.md:90-91` | Calls `"TRAINING INITIATED"` the *later* beat vs `"Welcome to the Arwing's introductory training module."` | **Backwards** — verified visually against `goldenfreeze/oracle/sc/swap_2050_before.png` (`pmoracle` lacks `MISSION 000`/bomb/dialogue; 2050×18 ms is *earlier* in time than 2050×33 ms) |
| `pass-merge-verdict.md:99` | "probe is still in the intro cutscene while the golden is in gameplay" | Contradicts lines 90–91; both are in the training intro, probe is just earlier |
| `pass-merge-verdict.md:102-104` | Dismisses `s04_op3_prof_f54` (`ratio 0.14`) as "scene-dependent depth prefill" | `lane-a-004610` (PASS) had nearly the same shifted min (`0.010082` vs `pmoracle` `0.009934` vs golden `0.000121`), showing min-max stretch oracle fragility |
| `pass-merge-verdict.md:147` | "MoltenVK validation is silent" | **Zero** runs enabled `VK_LAYER_KHRONOS_validation` or `MTL_DEBUG_LAYER=1` |
| `shadow-fragmentation-analysis.md:110` | Claims reopens pay "GENERAL→optimal layout transitions" | False under defaults (`optimal_layouts = false` in `settings.h`; `GENERAL → GENERAL`) |

---

## 6. Requirements Before Enabling `RECOMP_PASS_MERGE_PRECISE=1` by Default

1. **Harden and unit-test `spirv_texture_scan.h`:**
   - Add `b == 0` (`T1D`) and image bindings `10, 12, 13, 14, 15` (`IMG*`/`IMGU*`) to `is_texture_var` (or conservatively mark any non-scanned set-2 access `unknown`).
   - Tighten `temp_guard_cb` (reject `OpVariable` initializer, `OpCopyMemory`, `OpAccessChain`, `OpFunctionCall` pointer escapes), check `deco_set[base] == 0` in `cb_ref`, verify `OpExtInstImport` name == `"GLSL.std.450"`, and fix `UMin(c1, c2)` to return `min(c1, c2)`.
   - Add a `recomp/verif/` unit test suite hitting every reject path, plus `static_assert`/runtime check on `tmask` (32) vs `CacheBlocB2::tex[32]`, and disable/warn if combined with `RECOMP_OPTIMAL_LAYOUTS=1`.
2. **Replace the circular tamper hook:**
   - Fault-inject *before* the mask lookup (e.g., flip a specific `tmask`/`smask` bit or feed a synthetic VS module reading `s22`/`13`/`15`) AND exercise the `wideopen` fallback path end-to-end.
3. **Run real validation layers and audit fragment shaders:**
   - Run `VK_LAYER_KHRONOS_validation` + `MTL_DEBUG_LAYER=1` with `RECOMP_PASS_MERGE_PRECISE=1` on gameplay, cutscene, and at least one non-canon mission (zero feedback-loop, layout, or barrier errors).
   - Audit fragment shaders in merged color passes (`seg50878` and non-canon scenes) for in-pass reads of `rts[]`/`ds`.
4. **Build a cadence-locked oracle test:**
   - Frame-index-lock `canon.ks` (or add a test-only 30 Hz pacer cap for oracle parity runs) so `RECOMP_PASS_MERGE_PRECISE=0` vs `1` execute the exact same simulation frames on the **same binary**, passing Lane A + Lane B (RT, **non-min-max-stretched depth**, and SC captures).
5. **Profile the live binary properly:**
   - Retract `gpu-busy-decomposition.md` and run `RECOMP_GPU_PROFILE` on a healthy binary for heavy (`f2000`, precise on/off) **and cutscene (`f1300`, `f1850`)** to identify what burns 26–30 ms in 44–47-pass cutscenes and 9.6–11 ms in heavy gameplay.
6. **Broaden coverage & fix measurement hygiene:**
   - Run a non-canon multi-level soak logging `wideopen`/`slotread`/`real` counts and checking crash/hang/device-loss/visuals.
   - Run one counterbalanced same-binary A/B on `51fa7ba` (and fix the `scene_match` classifier so it doesn't reject runs solely because `passes < 200`).
   - Correct every doc error listed in §5.
