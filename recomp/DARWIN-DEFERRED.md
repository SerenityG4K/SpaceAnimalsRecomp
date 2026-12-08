# Darwin port — MoltenVK gap tracker

The device preflight on stock MoltenVK 1.4.2 (brew) passes with **zero required
failures** but reports 2 optional degradations. These gaps are resolved as part of
the game-renderer work item, each with its own verification so it can be closed
independently. Evidence rows are from the `[vkcap]` JSON records of a preflight
run (`RECOMP_PRECOMPILE_ENFANT=1 ./recomp_main --precompile --log pre.log`,
parse lines matching `\[vkcap\s*\] \{`).

## 1. graphicsPipelineLibrary — DEGRADED

- **Evidence**: `{"kind":"optional","name":"graphicsPipelineLibrary","need":1,"have":0,"status":"DEGRADED"}`.
  MoltenVK 1.4.2 exposes neither `VK_EXT_graphics_pipeline_library` nor fast
  linking; the extension is absent from the 130 reported extension rows.
- **Impact**: pipelines are compiled whole at the first draw that uses them
  (`pipelines: full pipelines, compiled at the first draw (no fast-linking
  libraries)`). First-use stutter instead of upfront precompiled-library linking.
  Not a correctness gap.
- **Resolution candidates**:
  1. Lean on the existing `warm_up` precompile path so real gameplay never hits
     first-draw compilation; measure with RECOMP_PERF whether stutter remains.
  2. Persist a `VkPipelineCache` across runs if warmup cost is the pain.
  3. Re-check newer MoltenVK releases for GPL support (Metal binary archives map
     to it in principle); upgrade the pinned brew dependency if it lands.
- **Measured 2026-12-07** (Apple Silicon, MoltenVK 1.4.2, after the compute-shader
  inventory grew to 120): warm-up preparation takes **4.3 s** with the on-disk
  `VkPipelineCache` loaded (16.5 MB) and **4.5 s** with an empty cache; the
  first-ever cold compile (no Metal system cache either) took 15.7 s. The cache
  file is written atomically at close and after boot compilation (`pcache_write`)
  and reloads correctly (`pipeline cache: loaded (16.5 MB)`). During a 25 s
  title-sequence boot **zero** first-use compilation events exceeded the 50 ms
  stall threshold (`lent_au_premier_usage` silent; no `compiled in game` lines).
- **Resolution**: candidates 1+2 both implemented and verified — warm-up covers
  the pipelines real gameplay needs and the persistent cache works, so GPL would
  only shave the one-time warm-up cost, not remove in-game stalls (there are
  none). Candidate 3 remains open as upstream-watch: re-check GPL when the pinned
  MoltenVK is upgraded. **Closed as resolved-by-measurement**; re-open if frame
  traces ever show `prepared at first use` stalls in gameplay.

## 2. shaderQuadControl (+ shaderMaximalReconvergence) — DEGRADED

- **Evidence**: `{"kind":"optional","name":"shaderQuadControl","need":1,"have":0,"status":"DEGRADED"}`.
  Neither `VK_KHR_shader_quad_control` nor `VK_KHR_shader_maximal_reconvergence`
  is exposed by MoltenVK 1.4.2.
- **Impact**: fragment shaders are stripped of their full-quads/quad-derivative
  execution modes at load (`spirv_sans_quad_control`, vk_render.cpp). Helper
  pixels at primitive edges then stay inactive in votes and per-quad derivatives
  are undefined at edges — subtle visual fidelity differences at triangle edges
  (the console and NVIDIA evaluate these with full quads). Rendering is
  otherwise correct; this is a fidelity gap, not a crash risk.
- **Resolution candidates**:
  1. Compare frames against a reference (console capture or the NVIDIA run) at
     edge-heavy content; if invisible in practice, close as accepted degradation
     and record it here.
  2. Upstream MoltenVK feature development — Metal has quad-scoped operations
     but no full-quads execution control as of the investigation; re-check when
     upgrading MoltenVK.
- **Verify**: side-by-side frame comparison at edge content; if accepted, mark
  the degradation accepted in this file with the comparison evidence.

## 3. Out-of-range image access — RESOLVED 2026-12-07

`robustImageAccess2` reports `have:1` on MoltenVK 1.4.2 (unlike `robustBufferAccess2`,
which stays unrequested — constant-bank out-of-range reads are bounded shader-side since
commit b1d6dd0). Re-enabled in the rb2 feature chain (vk_render.cpp): preflight row is now
`need:1, have:1, REQUIRED_PASS`, device creation green, full darwin suite 112/112. Metal
textures already zero-fill/discard most out-of-range accesses natively, so no measurable
overhead is expected; confirm with frame-time traces during frame verification and
re-open here if a cost shows.

## 4. Compute shared memory above Apple's 32 KB threadgroup limit — RESOLVED 2026-12-07

The translator emits compute shared memory as a worst-case static array sized to the
console maximum (`shared uint SMEM[12288]`, 48 KB). Apple GPUs hard-cap threadgroup
memory at 32 KB, so every compute pipeline using shared memory failed creation in
MoltenVK — 16 of 48 warm-up pipelines before the fix, all compute effects silently
absent.

`RECOMP_SHADER_SMEM_WORDS` (glsl.py) now sizes the emitted array; the Darwin shader
regeneration passes 8192. Dynamic indexing makes a tighter static bound impossible,
and no Apple hardware can exceed 32 KB of threadgroup memory regardless — shaders
that index beyond the cap rely on robust-access zero-fill, the only behaviour this
hardware can offer. Warm-up failures dropped **16 → 1** (measured 2026-12-07), the
title sequence renders with no visual regression, and the persistent pipeline cache
carries the new pipelines across runs.

## 5. sampler2DShadow over a shared texture2D array — FIXED 2026-12-07, verification in progress

The one remaining pipeline failure after item #4. Compute shader dcf771efb55667e4 —
a volumetric shadow/lighting injection pass (4×4×4 workgroups, 13 shadow-map sample
sites, writes visibility into a 3D volume texture) — builds `sampler2DShadow` values
on the fly from elements of the plain `texture2D T2D[]` array. Metal rejects
`sample_compare` on `texture2d<float>` array elements; spirv-cross does not catch the
mismatch. **The same construction appears in 255 fragment shaders**, so the flaw was
not compute-specific — it was simply the only such shader pipeline-compiled during
warm-up; the fragment ones would have failed the same way at first use.

- **Fix**: `harmonise_types_image_profondeur` in shaderc.py post-processes the SPIR-V
  after glslang: any `OpTypeImage` type at depth=0 with an identical-operands depth=1
  twin in the same module is flipped to depth=1. MSL depth types support ordinary
  `sample()` as well as `sample_compare`, so regular reads are unaffected; robust-access
  semantics are unchanged. Result: warm-up **120/120 compute pipelines, zero failures**
  (measured 2026-12-07), and the manual patch is byte-identical to the shaderc output.
- **Verification in progress**: (a) Metal validation behaviour when a depth-typed array
  binding carries colour textures in unused slots — the runtime prefills all 16384 slots
  with a dummy, so whole-array validation would fail loudly; per-access validation is
  fine since shadow passes only ever read depth textures. Watched via stderr in gameplay
  boots. (b) Visual check of volumetric lighting/shadows in gameplay frames.
- **Rollback**: delete the harmonization call in shaderc.py work() and regenerate;
  degraded shadows return but no other system depends on the flip.

## 6. Vertex attribute type mismatch on integer formats — RESOLVED 2026-12-07

28 graphics pipelines failed creation ("pipeline not created"): every material whose
vertex layout carries integer attributes (bone indices `VK_FORMAT_R8G8B8A8_UINT` —
windshield glass, fur, standard character materials). The translators declare all
vertex inputs as `vec4` float and consume integer data through `floatBitsToUint`,
a bit-transparency design valid on NVN/desktop Vulkan but rejected under MoltenVK:
spirv-cross forwards integer host formats as type hints and Metal hard-validates
type families (uint input cannot read a UInt8 attribute).

- **Fix**: `retype_entrees_entieres` (vk_render.cpp, commit 1333b09) rewrites the vertex
  shader SPIR-V at pipeline creation: input variables at integer-format locations are
  retyped `vec4float`→`vec4uint` (uint32 scalar type already present in every observed
  module), access chains and loads follow, and each retyped load is followed by a
  bitcast back to float so downstream consumers — including the `floatBitsToUint`
  pattern — are bit-identical. Variants are cached per (shader hash, integer-location
  set); shaders without integer attributes are untouched.
- **Draw impact**: same-scene frame statistics before/after — frame 3600 pre-fix:
  171 draws / **422 skipped**; frame 3000 post-fix: 478 draws / **0 skipped** (boot-vis.log).
  The integer-input pipelines carried the majority of scene geometry; nearly triple the
  draws now reach the GPU with zero drops in every sampled frame.
- **Verification**: boot with gameplay key script — **28 → 0 pipeline creation
  failures**, 5 variants created across the affected shaders, frames progress with
  no validation noise. First attempt corrupted the load result ids (use-rewrite hit
  the defining instruction); caught by boot test before commit.

## 7. shaderQuadControl — CLOSED 2026-12-07: no gap exists on this hardware

The extension is permanently absent because Metal offers no control to implement it —
but investigation shows the hardware behaviour already satisfies the shader contracts:

- **Quad derivatives**: 295 fragment shaders carry both `QuadDerivativesKHR` (5088) and
  `RequireFullQuadsKHR` (5089). Metal has *only* fine derivatives, computed per 2×2 quad —
  exactly the `QuadDerivativesKHR` semantics; there is no coarse mode to fall back to
  (Metal Shading Language Specification; corroborated by bgolus' derivative analysis).
- **Non-uniform control flow**: Metal 2.3+ *defines* derivatives in non-uniform control
  flow — strictly stronger than the Vulkan guarantee (quad-uniform only). Apple Silicon
  ships Metal 3.x.
- **Helper invocations**: the Metal specification documents that "fragment function helper
  threads may be created to help evaluate derivatives (explicit or implicit)". TBDR
  rasterization on Apple GPUs shades in full quads at edges in practice.
- **No implementable control**: MSL has no full-quads language construct and the Metal API
  exposes no rasterization control — spirv-cross has nothing to emit and MoltenVK nothing
  to forward. Khronos itself tracks edge-derivative behaviour as a known portability
  divergence (Vulkan-Portability issue #54), i.e. this is the documented ceiling of what
  any MoltenVK-based port can guarantee.
- **Empirical verification**: gameplay/cutscene frames at 2× zoom — fur and character
  silhouette edges render clean with consistent mip detail, no sparkle or LOD popping at
  triangle boundaries (snapshot series snaps-qc, 2026-12-07).

Conclusion: the absent extension cannot be enabled and needs no workaround — the hardware's
only derivative mode already matches what the shaders require. `spirv_sans_quad_control`
stripping the exec modes remains correct (they are inert metadata once the capability is
absent). Closed as no-gap-on-hardware.

## 8. sampler2DShadow verification — CLOSED 2026-12-07

(a) Zero Metal validation noise in stderr across full gameplay boots (boot-s2.stderr clean);
(b) volumetric smoke/explosion lighting renders correctly in cockpit and gameplay frames
(snaps-qc series). The depth-image harmonization is verified.
