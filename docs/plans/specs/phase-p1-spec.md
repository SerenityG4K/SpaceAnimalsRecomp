# Phase P1 Spec — Driver-Level Quick Wins (v2, review-integrated)

**Status:** DRAFT v2 pending owner review · **Effort:** 1–2 days · **Depends on:** P0 (protocol, oracle, runner) · **Unlocks:** P4a groundwork start (owner decision 3)
**v2 changes:** integrates review findings 8 (KK loader trap), 13 (readiness sequencing/shipping ownership), 18 (combination acceptance + rollback)

## Goal

Exhaust the zero/low-code driver-level levers with verdicts that are actually believable — meaning the driver being measured is provably the driver running, and adopted combinations are tested as combinations.

## Findings driving this spec (accepted)

- **F8 — the KK trap (verified in code):** the live renderer resolves Vulkan through SDL's dispatch library (`vk_render.cpp:1017-1028` → `gfx_vk_get_proc()`), and the proven perf setup pins `SDL_VULKAN_LIBRARY=libMoltenVK.dylib` — a **direct dlopen of the MoltenVK driver**, bypassing the Khronos loader entirely. `VK_DRIVER_FILES`/`VK_ICD_FILENAMES` control the loader, which is never in the loop — a naive KK arm would silently benchmark MoltenVK. The windowless precompile path has its own separate dlopen search (`vk_render.cpp:39-46`), so even `vulkaninfo`/`--precompile` evidence can describe the wrong library. LaunchServices doesn't inherit arbitrary shell env either.
- **F13 — readiness is deeper than one extension:** `DarwinVkPreflight` (`vk_render.cpp:1124-1268, 1423-1536`) checks exact features, format capabilities, subgroup and descriptor/push limits. Vulkan 1.4 conformance does not promise this application's large layout or host-pointer/BDA combination. Missing host-import means incompatible with the *current runtime*, not an intrinsic driver no-go. Shipping KK means owning a pinned loader+ICD bundle validated system-install-free — not an env var.
- **F18 — combinations and rollbacks:** independent toggles don't prove the combined default; `RECOMP_TEX_WRITE_BATCH` tests env **presence**, not value (`vk_render.cpp:3018-3062`) — setting it to `0` afterwards is not a rollback. Verdicts must distinguish `adopt`/`reject`/`blocked`/`inconclusive`.

## Scope

### WS1 — Driver-proof infrastructure (prerequisite for every arm)
- Establish the exact launch mechanism that makes the LIVE game run a chosen Vulkan driver:
  1. Inventory how `gfx_vk_get_proc()`/SDL loads the dispatch library; determine the correct way to point it at the LunarG **loader** (`libvulkan.1.dylib`) instead of MoltenVK-direct — or whether a driver dylib can be direct-loaded the same way (KK ships an ICD; check whether it's directly loadable).
  2. Implement per-arm driver pinning inside the launcher/config (not shell env that LaunchServices strips).
  3. **Proof-of-active-driver row:** every run logs driver name/version/loader path/ICD manifest path from inside the running process (vkGetPhysicalDeviceProperties driverVersion + device name + loader instance layers evidence).
  4. **Negative control:** one arm pinned to a deliberately invalid sole ICD must fail cleanly (no silent fallback to MoltenVK). If it doesn't fail, the proof mechanism is broken and no KK row counts.

### WS2 — MoltenVK config arms (under P0 protocol, internal 3440×1440)
- `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` — the early sq0 single run was neutral WITH INVALID METRICS; rerun properly under the trace schema. Watch FenceSync latency/frame pacing.
- `MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE=0` — minor.
- `RECOMP_TEX_WRITE_BATCH=1` — **after fixing the presence-vs-value bug** so a real off-state exists; validate same-slot-collapse and retirement interactions (mid-record repeated same-slot updates, epoch reuse).
- `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` — single functional negative-control run documenting the forced-off no-op (one run, not a perf contest — the point is proving the UpdateAfterBind constraint empirically).
- Screening vs acceptance separated: individual arms screen; the **combined default** (whatever wins together) gets its own acceptance run including present/resize/recreate and async+batch interaction cases.

### WS3 — KosmicKrisp spike (sequenced, evidence-tiered)
Strict order, each tier documented `fail` / `not reached` / `not tested` / `works` with direct evidence:
1. **Driver proof** — live game provably on KK per WS1 (if KK can't be driven at all: `fail` here, spike ends).
2. **Live preflight** — `DarwinVkPreflight` exact feature/limit results on KK: descriptor indexing counts for the 16,384-array layouts, push constant size, subgroup, format caps, `VK_EXT_external_memory_host` presence. If host-import absent: record as *Vulkan-interop finding* (not an intrinsic KK no-go — but yes, fatal for the current runtime).
3. **Host-pointer/BDA fixture** — alignment, memory types, GPU read/write of imported pools actually working.
4. **Shader corpus** — does the bespoke SPIR-V contract compile through Mesa NIR: T2DSH depth mirror, `vk_retype` integer inputs, quad-control stripping, BDA/GTAB compute. Cold/warm cache behavior.
5. **Visible gameplay** — P0-protocol comparison vs MoltenVK 1.4.2 at internal 3440×1440, oracle lanes green.
- Deliverable either way: `docs/plans/kosmickrisp-verdict.md`.
- **If KK wins:** the shipping deliverable is owned here, not deferred — pinned loader + ICD + manifest + deps inside the `.app`, per-driver cache separation, validation on the minimum supported OS without system install, signing, explicit unsupported-hardware reporting, no silent fallback, and a reproducible Vulkan-fallback reference build even if MoltenVK is dropped.

### Out of scope
- vk_render.cpp/nvn_exec.cpp surgery (P2). Exception: the TEX_WRITE_BATCH presence-vs-value one-liner, which is measurement-hygiene.
- GPU-bandwidth items (P3).

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Driver proof infrastructure | proof-of-active-driver rows on every run; negative control fails cleanly and loudly |
| R2 | Config arm verdicts | each WS2 arm has adopt/reject/inconclusive per protocol; combined-default acceptance run exists before anything becomes default |
| R3 | KK verdict document | all five tiers marked with evidence, even if the spike dies at tier 1–2 |
| R4 | Winners shipped safely | adopted settings wired with commit evidence; rollback path TESTED (off-state proven functional, not presumed) |
| R5 | No silent MoltenVK fallback | any KK-pinned run that can't get KK is a rejected row, never a hidden MoltenVK benchmark |

## Interfaces produced for later phases

- Driver verdicts shaping P2 priorities and P3's extension/barrier assumptions.
- KK compatibility profile — the extension/feature gap list is what any Metal backend must implement (P4a input).
- Combined-default configuration — the baseline P2 optimizes.
- **Trigger for Track B:** P1 completion starts P4a (owner decision 3).

## Risks

1. **KK undrivable** — SDL direct-dlopen architecture may resist clean loader substitution. Mitigation: WS1 items 1–2 are the feasibility answer; worst case, a small code change makes the dispatch library configurable — that IS in scope here as measurement infrastructure.
2. **Host-import absent on KK** — likely; fast verdict either way, documented as interop finding.
3. **Config interactions untested** — covered by R2 combined-acceptance requirement.

## Open questions

*None at spec time.*
