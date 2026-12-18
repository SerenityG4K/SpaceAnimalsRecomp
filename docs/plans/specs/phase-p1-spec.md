# Phase P1 Spec — Driver-Level Quick Wins

**Status:** DRAFT pending owner review · **Effort:** 1–2 days · **Depends on:** P0 protocol · **Unlocks:** P4 groundwork start (owner decision 3)

## Goal

Exhaust every zero/low-code performance lever at the driver level and get each one a verified adopt/reject verdict — including the KosmicKrisp spike, which owner decision 2 makes potentially shipping-critical.

## Scope

### In scope
1. **A/B arms under the P0 protocol** (each ≥2 runs at default res, plus one run at internal 3440×1440 for winners):
   - `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` — early data already gathered (master plan §8: neutral single-run, submission metric invalid); complete the protocol properly.
   - `MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE=0` — minor, safe.
   - `RECOMP_TEX_WRITE_BATCH=1` — batches 1-element `vkUpdateDescriptorSets` storms on the 212,992-slot texset; line 6890 already calls `flush_tex_writes()`. Watch `dead_zombie` ordering (lines 3284–3290).
   - `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` — document the no-op (UpdateAfterBind forces 0) as a verified negative result; useful because it proves the constraint empirically.
2. **KosmicKrisp spike** (the phase's centerpiece):
   - Install LunarG Vulkan SDK ≥1.4.363 (contains KK as core ICD); keep contained/documented.
   - Launch the game against the KK ICD via `VK_ICD_FILENAMES`/`VK_DRIVER_FILES` override.
   - **Compatibility checklist before any perf judgment:** (a) does the shader corpus compile (NIR path, not SPIRV-Cross)? (b) `T2DSH` depth-mirror correctness (shadow sampling — visual oracle); (c) BDA/`GTAB` global-memory compute shaders; (d) `vk_retype` integer vertex inputs; (e) quad-control stripping ceiling; (f) `VK_EXT_external_memory_host` pool imports — **CRITICAL: KK may not implement this extension**; check `vkEnumerateDeviceExtensionProperties` first — if absent, the spike is dead on arrival and that IS the verdict; (g) pipeline cache behavior.
   - If compatible: full P0 protocol, KK vs MoltenVK 1.4.2, default res + ultrawide.
   - Deliverable either way: `docs/plans/kosmickrisp-verdict.md` with compatibility evidence, numbers, and a ship/no-ship recommendation (owner decision 2 pre-authorizes shipping KK if it wins).
3. **Adopt-and-ship step:** every arm with a positive verdict gets wired into the build (env defaults in `host_main.cpp` or launcher config) with the evidence in the commit message.

### Out of scope
- vk_render.cpp/nvn_exec.cpp surgery (that's P2). Exception: if TEX_WRITE_BATCH needs a small correctness fix to be adoptable, that fix is in scope.
- GPU-bandwidth items (P3).

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Each env arm has a verdict | results.tsv rows per arm meeting the P0 protocol; verdict + numbers recorded in `phase-p1-results.md` |
| R2 | KK extension check first | log evidence of the required-extension inventory on KK before any gameplay attempt |
| R3 | KK verdict document | `kosmickrisp-verdict.md` covering compat items (a)–(g) even if the spike dies early |
| R4 | Winners shipped | adopted settings in the build with commit messages citing results.tsv rows |
| R5 | No regression | losers documented as rejected with evidence (prevents future re-litigation) |

## Interfaces produced for later phases

- Driver verdicts shaping P2's priorities (e.g. if async submits don't help, P2's cost-reduction is confirmed as the only real lever).
- KK compatibility profile — if KK ships, P4's design must beat/match it; if KK dies on extension gaps, that list defines what any Metal backend must implement.
- **Trigger for Track B:** P1 completion starts P4 groundwork (owner decision 3).

## Risks

1. **KK lacks `VK_EXT_external_memory_host`** — highly likely actually (it's an obscure extension); then KK is dead regardless of perf and we learn fast. Mitigation: the extension check is R2, before investing in gameplay runs.
2. **Env arms bistable noise** — false adopt. Mitigation: P0 protocol multi-run mandate, no exceptions.
3. **SDK install footprint** — LunarG SDK is a machine-level install. Mitigation: document install; if a contained extract is feasible (ICD dylib + json copied into work/), prefer that.

## Open questions

*None at spec time.*
