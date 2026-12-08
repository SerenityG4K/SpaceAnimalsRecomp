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
- **Verify**: preflight row flips to `have:1`/`REQUIRED_PASS`, or frame-time
  traces show no compile stalls after warmup; document whichever candidate was chosen.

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
