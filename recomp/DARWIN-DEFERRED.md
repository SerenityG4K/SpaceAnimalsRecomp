# Darwin port — MoltenVK gap tracker

The device preflight on stock MoltenVK 1.4.2 (brew) passes with **zero required
failures** but reports 2 optional degradations. These gaps are resolved as part of
the game-renderer work item, each with its own verification so it can be closed
independently. Evidence rows are from the `[vkcap]` JSON records of a preflight
run (`RECOMP_PRECOMPILE_ENFANT=1 ./recomp_main --precompile --log pre.log`,
parse lines matching `\[vkcap\s*\] \{`).

## 1. graphicsPipelineLibrary — DEGRADED: accepted first-seen-pipeline stutter (reclassified 2026-12-08)

- **Evidence**: `{"kind":"optional","name":"graphicsPipelineLibrary","need":1,"have":0,"status":"DEGRADED"}`.
  MoltenVK 1.4.2 exposes neither `VK_EXT_graphics_pipeline_library` nor fast
  linking; the extension is absent from the 130 reported extension rows.
- **Impact**: graphics pipelines are compiled whole at the first draw that uses
  them. Without GPL there is no library linking shortcut, and because monolithic
  pipelines are keyed by draw-time state they cannot be warmed up upfront either —
  the warm-up pass covers compute pipelines only (`0 vertex, 0 fragment, 120
  compute` in every boot log). First-use stutter is structural, not a correctness
  gap.
- **Honest measurement 2026-12-08** (Apple M2 Pro, MoltenVK 1.4.2, always-on
  first-use stall logging added to the non-GPL `vkCreateGraphicsPipelines` path —
  the earlier "zero stalls" closure measured two dead-code signals that only ever
  fired on the GPL path, so it observed nothing):
  - **Cold pipeline cache** (deleted `pipelines.cache`, gameplay key script):
    13 first-use compilations of **51–66 ms** each (720 ms total), clustered at
    material-first-appearance frames — character materials (Fox, James, chr_skin),
    environments, the Arwing. Each is a visible one-frame hitch.
  - **Warm pipeline cache** (36 MB, next run): zero stalls on all previously built
    pipelines — the persistent cache works — **but** the first-time-ever creation
    of one new enemy-material pipeline cost **1417 ms** in a single frame. A few
    such novel pipelines in the same window are what produced the multi-second
    freezes seen in earlier cold boots (7 s in boot-s2). The Metal system cache
    does not cover first-ever variants either.
- **Verdict**: DEGRADED — accepted platform cost. Mitigations in place: warm-up
  covers all compute pipelines; the persistent `VkPipelineCache` (atomic
  `pcache_write` at close and after boot compilation) eliminates repeats across
  runs. What remains is first-time-ever pipeline stutter of ~50 ms–1.4 s per new
  material, inherent to monolithic compilation on this backend. Re-check GPL when
  the pinned MoltenVK is upgraded — Metal binary archives map to it in principle.
- **Update 2026-12-10 (batch PSO + manifest):** the same-frame parallel batch compile
  (`precompile_ops`, gpu_thread pre-scan) now compiles multi-PSO bursts together (23/23 in
  ~303 ms on 8 threads vs ~33 s serial), and `pipelines.pso` manifest replay pre-warms recorded
  single PSOs at boot and at `--precompile`. Residual: a *first-time-ever* single PSO still
  compiles once (~50 ms-1.4 s) until the manifest learns it. The 2026-12-08 stall measurements
  above were taken via **direct spawn**, which macOS timer-coalesces to ~half fps; via
  LaunchServices the same scenes run ~60 fps (see §9). Re-check GPL on MoltenVK upgrade.

## 2. shaderQuadControl (+ shaderMaximalReconvergence) — DEGRADED: accepted platform ceiling (verdict 2026-12-08)

- **Evidence**: `{"kind":"optional","name":"shaderQuadControl","need":1,"have":0,"status":"DEGRADED"}`.
  Neither `VK_KHR_shader_quad_control` nor `VK_KHR_shader_maximal_reconvergence`
  is exposed by MoltenVK 1.4.2 — and neither can ever be: Metal offers no control
  to implement them, so spirv-cross has nothing to emit and MoltenVK nothing to
  forward. `spirv_sans_quad_control` stripping the exec modes at load stays correct.
- **Why the shaders want it**: not primarily derivatives. 251 of the 295
  `QuadControlKHR` fragment shaders use `VOTE.ALL` → `subgroupAll` (compiled to
  `simd_all`/`simd_ballot` in the pipeline cache) so helper threads at triangle
  edges vote alongside covered pixels — that is what keeps texture-LOD coordinate
  computation consistent across the quad. Metal exposes no `RequireFullQuadsKHR`-
  equivalent contract guaranteeing edge helper-thread participation in votes;
  `simd_all` evaluates only active SIMD lanes. The visual cost of that difference
  is unknown — it is the documented ceiling of what any MoltenVK-based port can
  guarantee (Khronos Vulkan-Portability issue #54).
- **What the hardware does provide**: only fine per-quad derivatives — exactly the
  `QuadDerivativesKHR` semantics, with no coarse mode to fall back to. Metal 2.3
  clarified that `discard_fragment` does not make control flow non-uniform for
  derivatives, but `dfdx`/`dfdy` in genuinely divergent control flow remain
  undefined (0/295 shaders use OpKill/OpDemote, so this exposure does not arise).
- **Verdict**: DEGRADED — accepted platform ceiling. An earlier closure as "no gap
  exists on this hardware" was retracted: it overlooked the subgroup-vote purpose,
  overstated the Metal 2.3 guarantee, and its visual sign-off crops were rendered
  under the item-5 colour collapse (one visibly shows green checkerboard artifacts).
  A definitive verdict needs a side-by-side frame comparison against a console or
  NVIDIA reference capture at edge-heavy content (fur, silhouettes), possible now
  that colour is correct.
  The stock Apple Silicon run used 15 shaders whose cache modules declared
  `QuadControlKHR`, rendered nonblank frames, and presented through four live
  resizes without a device loss. The console/NVIDIA comparison was not run;
  the local run verifies the fallback, not cross-platform pixel equivalence.
- **Local edge-heavy check 2026-12-10:** fur (General Pepper / Fox) and Arwing silhouette frames
  captured via LaunchServices render clean — correct multi-channel colour, no green-checkerboard
  or edge-vote artifacts. This verifies the local fallback visually; cross-platform pixel
  equivalence still requires a console/NVIDIA reference capture (not available here), so the
  ceiling verdict stands pending that comparison.

## 3. Out-of-range image access — RESOLVED 2026-12-07

`robustImageAccess2` reports `have:1` on MoltenVK 1.4.2 (unlike `robustBufferAccess2`,
which stays unrequested — constant-bank out-of-range reads are bounded shader-side since
commit b1d6dd0). Re-enabled in the rb2 feature chain (vk_render.cpp): preflight row is now
`need:1, have:1, REQUIRED_PASS`, device creation green, full darwin suite 124/124 at the
time (140/140 with RECOMP_VK_TEST_EXE at Gate-3 close, 2026-12-08). Metal
textures already zero-fill/discard most out-of-range accesses natively, so no measurable
overhead is expected; confirm with frame-time traces during frame verification and
re-open here if a cost shows.

## 4. Compute shared memory above Apple's 32 KB threadgroup limit — RESOLVED 2026-12-08

The translator originally emitted compute shared memory as a worst-case static array
sized to the console maximum (`shared uint SMEM[12288]`, 48 KB). Apple GPUs hard-cap
threadgroup memory at 32 KB, so every compute pipeline using shared memory failed
creation in MoltenVK — all compute effects silently absent.

Correction of two false claims in the original writeup (found in adversarial review):

- **No robust-access cover exists for threadgroup memory.** Neither `robustBufferAccess`
  nor `robustImageAccess2` touches `Workgroup`/`shared` storage in Vulkan or Metal; an
  out-of-bounds `SMEM[]` access is undefined behaviour, and the translator emits no
  bounds clamping. "Shaders that index beyond the cap rely on robust-access zero-fill"
  was never true.
- **A tighter static bound was always available.** The NVN compute `.ctl` control
  header at offset `+0x64` declares each shader's exact shared-memory byte size:
  across all 2440 dumped shaders the maximum is **16,384 B** (half the Apple cap) and
  none exceeds 32 KB. Dynamic indexing only hid the bound from the translator, not
  from the author — the console driver allocates exactly this size.

**Fix (final)**: glsl.py sizes the emitted array per shader from `.ctl+0x64`
(`(bytes + 3) / 4` words, zero-declared shaders fall back to 8192 words);
`RECOMP_SHADER_SMEM_WORDS` remains as a diagnostic override only. The default is
correct on every platform, so regeneration cannot silently regress — the earlier
interim design (flat 8192 passed by hand at regeneration time) did exactly that once.
Distribution across the 21 SMEM-using compute shaders: 20 sized exactly (10 to 4096
words, 40 B to 16 KB) plus one (`3bdc1e234b1c408d`) at the 8192-word fallback because its
`.ctl` section declares no size — instead of a flat 32 KB each. A large
threadgroup-occupancy win on top of correctness. Warm-up failures **0**, zero skipped
compute draws in gameplay boots (measured 2026-12-08).

## 5. sampler2DShadow over a shared texture2D array — RESOLVED 2026-12-08 (T2DSH mirror)

Compute shader dcf771efb55667e4 — a volumetric shadow/lighting injection pass — and
**255 fragment shaders** build `sampler2DShadow` values on the fly from elements of the
plain `texture2D T2D[]` array. Metal rejects `sample_compare` on `texture2d<float>`
array elements; spirv-cross does not catch the mismatch.

**The first fix was wrong and is documented here so the mistake is not repeated.**
`harmonise_types_image_profondeur` flipped every `OpTypeImage` at depth=0 with an
identical-operands depth=1 twin to depth=1. That made `sample_compare` compile — but
under MoltenVK 1.4.2 the *whole T2D array* is declared from that image type, so T2D
became `array<depth2d<float>, 16384>` in MSL. Ordinary colour sampling through
`depth2d::sample()` returns only the red channel, splatted `(R,R,R,R)` — silently,
with zero validation noise even under `MTL_DEBUG_LAYER=1`. 221 such float4 splats
shipped in the pipeline cache: albedo collapsed to grayscale (the "gray fur" on Pepper
and James), normals and PBR data corrupt. MSL depth types do **not** support ordinary
multi-channel `sample()` the way the original writeup claimed.

- **Fix (final, commit 4b87147)**: shadow compares get a mirror array instead of
  sharing T2D's type. glsl.py emits `layout(set=2, binding=9) uniform texture2D T2DSH[]`
  in shaders that depth-compare and routes `sampler2DShadow` construction to it.
  `recible_types_image_profondeur` (shaderc.py) retypes exactly the T2DSH variable,
  its access chains and its loads to the depth=1 image twin — T2D keeps depth=0.
  vk_render mirrors binding-1 descriptor writes into binding 9 (identical images),
  with matching layout/pool/dummy-prefill. Metal sees `array<depth2d<float>> T2DSH`
  for compares and `array<texture2d<float>> T2D` for colour.
- **Verified 2026-12-08**: all 256 shadow-using shaders in the 2380-spv cache retarget
  clean; zero depth=1 T2D contamination; zero duplicate image types. Boot: 0 pipeline
  failures, 0 skipped draws, 0 `[mvk-error]` lines; pipelines.cache embedded MSL holds
  22 `depth2d` T2DSH array declarations and 349 `sample_compare` calls, with zero
  depth-typed T2D arrays and **zero float4 splats**. Later private close-ups of
  Pepper and Peppy show multi-channel fur and material color; the captures
  are visual corroboration, not a side-by-side reference comparison.

## 6. Vertex attribute type mismatch on integer formats — RESOLVED 2026-12-07

28 graphics pipelines failed creation ("pipeline not created"): every material whose
vertex layout carries integer attributes (bone indices `VK_FORMAT_R8G8B8A8_UINT` —
windshield glass, fur, standard character materials). The translators declare all
vertex inputs as `vec4` float and consume integer data through `floatBitsToUint`,
a bit-transparency design valid on NVN/desktop Vulkan but rejected under MoltenVK:
spirv-cross forwards integer host formats as type hints and Metal hard-validates
type families (a float shader input cannot be fed by a UInt8 attribute).

- **Fix (final, commit 92c30d5, replacing the broken first design)**: `vk_retype.h`
  rewrites the vertex shader SPIR-V at pipeline creation. Each input variable at an
  integer-format location is retyped by signedness — unsigned formats to `uvec4`/uint32,
  signed (`*_SINT`) to `ivec4`/int32, since Metal hard-validates the family — the load
  keeps a **fresh** result id and an `OpBitcast` back to the float type is inserted
  immediately after it, so every downstream consumer (including the `floatBitsToUint`
  pattern) is bit-identical without touching a single use. New types are inserted after
  the last type/constant with the target variables erased first and reinserted after
  them, so no forward type references exist; lookup misses never default-insert
  location 0 (the BuiltIn corruption of the first design). Variants are cached per
  (shader hash, integer-location sets); shaders without integer attributes untouched.
- **Draw impact**: same-scene frame statistics before/after — frame 3600 pre-fix:
  171 draws / **422 skipped**; frame 3000 post-fix: 478 draws / **0 skipped** (boot-vis.log).
  The integer-input pipelines carried the majority of scene geometry; nearly triple the
  draws now reach the GPU with zero drops in every sampled frame.
- **Verification**: boot with gameplay key script — **28 → 0 pipeline creation
  failures**; unit suite `recomp/verif/test_darwin_vk_retype.py` 26/26; corpus scan
  (2026-12-08, hardened scan): **1110/1134** vertex shaders retype clean, **zero
  refusals** — the remaining 24 have no integer inputs at all. The earlier "234
  legitimate refusals" figure was itself mostly false positives: OpMemberDecorate
  carries decoration-enum literals that alias variable ids, and the foreign-reference
  scan read them as uses of the target (affected any shader writing gl_Position through
  the per-vertex block — those materials fell back to the unretyped module and their
  pipelines failed, silently dropping geometry). The first design corrupted non-ID literals (OpConstant/OpSource
  operands rewritten as if they were ids — 244/1134 shaders), emitted forward type
  references in 97.9% of modules, failed Metal on every `*_SINT` format, and corrupted
  BuiltIn inputs at location 0 through a default-inserting map lookup — all caught in
  the adversarial review, all fixed by the rewrite, none detectable by the boot test
  alone (the corruption was silent misrendering, not a compile failure).

## 7. sampler2DShadow verification — SUPERSEDED 2026-12-08

This closure verified the harmonize design that the adversarial review later proved
broken (item 5): "zero validation noise" was meaningless because the colour collapse
is silent even under `MTL_DEBUG_LAYER=1`, and the snaps-qc frames it cited were
themselves flattened. The verification that actually holds is the item-5 T2DSH one:
zero float4 splats in the pipeline cache, correct multi-channel colour in frame
captures, 349 valid `sample_compare` calls across 22 depth-typed mirror arrays.

## 8. Vertex stream from unimportable memory — RESOLVED 2026-12-10 (staging fallback)

`find_import()` rounds a misaligned NVN pool outward to host pages (tested in the Gate-3
runtime fixture: a 4-byte-misaligned pool base (0x8004) imports at the outward-rounded 16 KiB
window with the correct offset, and a GPU copy read through that import matches the host write). If a vertex stream's memory cannot be imported at all, the draw binds the
constants ring at offset 0 and logs "vertex buffer not found" — no staging copy. Upstream
behavior on every host, not a Darwin regression; a staging fallback would be a
cross-platform feature change outside Gate 3.

**Fix 2026-12-10:** when `find_pool` fails, the draw now copies the guest stream into a host-visible
staging buffer (`VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`) and binds it (freed via the staging lifecycle),
instead of reading the constants ring at 0. `RECOMP_NO_VB_STAGING=1` restores the old behavior.
Not triggered in normal gameplay (pools import cleanly); exercised only when import fails.

## 9. Spawn-path fps throttling + opt-in decisions + long-tail (2026-12-10)

- **Spawn path dominates fps:** macOS timer coalescing / App Nap throttles non-LaunchServices
  spawns (direct binary / detached subprocess) to ~half fps (~30 vs 60) with inflated GPU times.
  Launch via the .app (paquet_macos.py) or `tools/lancer_macos.py`. An in-process NSProcessInfo
  latency-critical activity does NOT fix this (it prevents App Nap / idle sleep only); the spawn
  path is the lever. Perf numbers taken via direct spawn (gate4 / classc reports, §1 above)
  understated real fps; re-measured via LaunchServices: combat median ~53 fps, GPU ~9 ms.
- **FP16 (`RECOMP_FP16`) and optimal layouts (`RECOMP_OPTIMAL_LAYOUTS`): kept opt-in (default OFF).**
  Both validated clean on cutscene / training / combat, but FP16 trades precision and optimal
  layouts have a feedback hazard (a target re-read within its own pass); not ruled out across all
  content, so they stay opt-in rather than default-on. Decision ratified 2026-12-10.
- **Long-tail limitations (deliberate / out of scope, not regressions):** Opus/GameChat decoders
  silent (libopus absent; online voice disabled by design); ~100-140 ms audio latency; mouse mode
  Windows-only; gray-haze ellipses (DEV-NOTES lim 25); 80 untranslated shaders (79 DLSS tensor-core
  + 1, unused because HLE replaces DLSS). None block gameplay; each is a separate feature if wanted.

## 10. Analytic fog fallback silhouettes distant objects — RESOLVED 2026-12-10 (commit 0012b5a)

The title-screen Great Fox **and the Corneria planet** rendered as flat dark-blue invisible
silhouettes ("model not rendered"). **Not** a shadow, normal, or light-buffer defect — those
hypotheses were refuted by an adversarial audit (agy/Gemini Neon, `/tmp/fox-agy-analysis2.md`):
the CSM atlas renders the ship correctly, sun radiance `cb1_6[92..94]` is bright, and forcing
shadow comparison to `ALWAYS` or flipping `gl_FrontFacing` left the hull black.

- **Root cause:** `volumetric_fog = false` (the perf toggle, `recomp.ini`) leaves `cb1_6[156] = 0`,
  so the engine falls back to analytic distance/height fog whose params are authored for
  indoor/hangar scale (distance density `cb1_6[143] = 1.0`/100u, height density `[151] = 8.55`,
  start `[149] = 74.3`, max opacity `[152] = 1.0`). At the Great Fox's orbital distance (~16k units)
  optical depth ~160-185 saturates fog opacity to `1.0`, and `fma(fog - lit, 1.0, lit)` replaces
  100% of sun/local/IBL/emissive shading with the view-ray-only blue fog color.
- **Fix:** in the fragment UBO bind (`vk_render.cpp`, bank 6 path, line 9381), when
  `!settings().volumetric_fog`, copy `cb1_6` into the constants ring and zero words 143 and 151
  **in the copy** (guest memory untouched), so the analytic gate
  `P0 = ((0 < cb1_6[151]) || (0 < cb1_6[143])) && (0 == cb1_6[156])` is false. The volumetric-fog-on
  path is unaffected; the perf option is preserved.
- **Verified:** Great Fox + Corneria fully lit at 60 fps via the `.app` (LaunchServices), fog still
  off, no descriptor exhaustion; `verif/` 147 passed 1 skipped.
- **Trap for the next person:** `cb1_6[252] = 0` in `frontend.level` means `cb1_16` (the GI voxel
  irradiance volume) is never read there — it is NOT the local-light buffer (local lights are
  `cb1_8/9/10/15`, populated). A zero `cb1_16` is benign. Check the fog UBO densities before
  chasing shadows/normals/light buffers for a "model not rendered" report.

## 11. Rumble fidelity, fps cost, and stop-on-exit — RESOLVED 2026-12-10 (commit 41db2cf)

Controller rumble was "always maximum" with no intensity variation, dropped fps while vibrating,
and kept buzzing after the game closed. Fixes in `runtime/os/input.cpp` (per the
`macos-sdl3-gamepad-rumble` skill):

- **Intensity:** `amplitude()` now passes the game's amplitude linearly; the old boost curve
  `0.5*(a + a^0.35)` squashed everything toward max. SDL→DS4-Bluetooth was faithful all along.
- **fps:** game-driven vibration writes are mailboxed to a dedicated writer thread (one-slot
  mailbox, idle↔active transitions immediate, value changes coalesced to 10 Hz, 150 ms keepalive,
  stop repeated 3×), so sustained BT HID writes (5-20 ms, peaks 78-142 ms) no longer steal frames.
  Controller discovery still issues a brief synchronous zero-rumble capability probe
  (`suivre_pads()`, `input.cpp:307`, every 30 polls) on the input thread — a single (0,0,0) check,
  negligible, not a sustained vibration write.
- **Stop-on-exit:** the writer writes 3 zero frames on quit; `atexit` joins it; SIGTERM/SIGINT
  handlers only set an atomic flag and wait (no SDL calls in signal context).
- **Diagnostics:** `RECOMP_RUMBLE_DEMO` (scripted full-range ramp), `RECOMP_RUMBLE_TRACE`
  (nonzero game amplitudes + per-write + writes/s avg/max ms).
- **Verified:** distinct intensities and silent-on-exit confirmed by hand; regression green.

## 12. Developer-folder cleaner — added 2026-12-10 (commit e837c51)

`recomp/nettoyer.py` is the dev-worktree counterpart of `launcher/desinstaller.py` (which refuses
source folders). Tiers: `--nettoyer` (debug artifacts: `tex_dump/`, `drawdump/`, `rt_*.png`,
`snapshot_*.png`, `recomp_textures_*.tmp`), `--caches` (+ `shader_cache` + `pipelines.cache`),
`--build`/`--tout` (+ `build/` + `out/`). Never deletes the game copy (`.nup/.nsp/.xci/.nsz`),
saves, or `recomp.ini`; refuses folders lacking the `recomp/` dev markers. `--lister` dry-run.
Covered by `verif/test_darwin_nettoyer.py` (6 tests).

## Open for long-horizon work (status 2026-12-10)

Gates 0-5 landed; the items below are what remains. Accepted degradations (§1, §2) and deliberate
long-tail limitations (§9) are ratified, not regressions.

- **Full-gameplay verification (the main real gap):** Gate 4 reached active Corneria combat + a
  checkpoint but did **not** finish the mission. **Alternate routes and credits are not reached**;
  the port plan (`MACOS-PORT-PLAN.md`, at the project root above this worktree, not tracked in it)
  gate 4 requires them before the full-game port is "complete". Needs a longer interactive session
  (owner or agent). Authoritative in-worktree source: `docs/plans/gate4-interactive-report.md`
  "Not reached".
- **Cold-compile stutter (Class B):** first Corneria load ~13 s on cold full-pipeline compiles; a
  warm `pipelines.cache` + batch-PSO (961ad4a) mitigate it. A further prewarm could smooth first
  load; not a correctness issue.
- **HDR10 (upstream PR #52, deferred):** the ultrawide change adopts only the aspect-ratio
  mechanism from the PR. The HDR10 output path is separate future work; this change leaves SDR
  presentation unchanged.
- **Compute-stage FOV alignment (volumetric fog, deferred):** `volumetric_fog` still defaults to
  `true` on macOS. With fog on and `fov != 100`, graphics use a patched projection, but volume
  shadow/light injection and other volumetric compute passes reconstruct rays with the game's
  native bank-7 words 21 and 25 (`P[5]`/`P[9]`) and inverse view. Until the producer and reprojection
  paths are aligned, set `volumetric_fog = false` in `recomp.ini` or turn **Fog** off in
  **F1 → Graphics** and relaunch. Changing the macOS fog default to off is optional future
  work, not part of this change. Bank-7 words 48–63 are inverse view and must stay unchanged;
  no reads of words 64–95 were found in the 2,380 cached shaders audited.
- **Ultrawide/FOV verification follow-ups:** repeat synchronized pre-feature/current captures
  at 16:9 and 1.0× for a bit-exact nonblack title/gameplay comparison. Verify sustained 60 fps
  in wide fullscreen gameplay with warmed caches and no capture overhead. Check TAA ghosting
  at camera cuts and while dragging the live FOV slider; keyboard adjustment alone was verified.
  Use an Area 6 replay to check sub-view framing, multi-camera cache pressure, and runtime
  coverage of the 48 split-projection vertex shaders not seen in the tested route. Audit SSAO's
  separate bank-3 projection constants at non-native FOV. The 3440×1440 source filled the frame,
  but a 2293×960 window rounded the destination height to 959, leaving one black bottom row.
  Fullscreen fit and the remaining HUD centering checks are still open.
- **Exact-resolution cap (2026-12-11, `docs/plans/2026-12-11-exact-resolution-design.md`):** the virtual
  display is fit-capped to the host panel's backing-pixel grid (`gfx_screen_pixels`, snapshotted on the
  main thread at video init, BEFORE the lock/notify that wakes guest-thread readers), so a pick larger
  than the panel renders at most the panel size; deliberate supersampling stays available through
  `resolution_oversample` (`RECOMP_RESOLUTION_OVERSAMPLE` or a hand-written ini key, which survives every
  F1 menu save: the menu write path only rewrites its own keys). The density gate (auto+auto exact-fit
  only at density 1.0) reads `max(pixel_density, content_scale)` and FAILS CLOSED: an unreadable or
  garbage density reads as 4.0 (conservative table pick, logged) instead of enabling exact-fit on an
  unknown grid; the Windows getter returns `echelle_ecran()` (DPI-aware, `RECOMP_DPI`-overridable) so a
  150 % Windows display never takes the exact-fit path, and `RECOMP_DPI` drives both the points pick
  and the density gate, keeping the DEV-NOTES 2026-11-12 contract (`RECOMP_DPI=144` -> conservative
  720p). Deferred edges: the cap measures the PRIMARY display at launch, so a laptop-primary +
  larger-external setup undersamples on the external (renders only the primary's grid; the hatch
  is the only escape — an exact `WxH` is capped to the same primary grid); on Retina/scaled
  displays (density > 1) the auto default stays the conservative points-based table pick, so
  exact-fit auto applies only where the backing grid equals the physical panel (owner decision
  2026-12-11); windowed mode presents with scaling because the window is smaller than the panel
  (and the 2293×960 window rounds the destination height to 959, one black bottom row — separate
  pre-existing bug; a capped 1440p windowed launch has the same class of 1px bar, deferred with
  it); the Windows/Linux launcher parses `WxH` with `atoi` and corrupts the key on save (unused
  on macOS); Ver+ camera support for genuinely taller-than-16:9 rendering is separate work
  (taller panels do get an exact full-width 16:9 frame instead of a table snap, which needs no
  camera change; a PORTRAIT panel floors that frame to 1080x604, which reads just over the wide
  threshold — accepted, the letterboxed frame stays pixel-perfect).
- **Opt-ins still default-OFF (ratified):** FP16 (`RECOMP_FP16`, precision tradeoff) and optimal
  attachment layouts (`RECOMP_OPTIMAL_LAYOUTS`, target-re-read feedback hazard) — see §9.
- **Deliberate long-tail (§9):** Opus/GameChat voice silent, ~100-140 ms audio latency, mouse mode
  Windows-only, gray-haze ellipses (DEV-NOTES lim 25), 80 untranslated DLSS shaders. Each a separate
  feature if wanted; none block gameplay.
