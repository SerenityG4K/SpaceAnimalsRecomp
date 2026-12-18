# Phase P4 Spec — Direct NVN→Metal Backend (Track B)

**Status:** DRAFT pending owner review · **Effort:** 6–14 weeks total (staged) · **Start:** groundwork right after P1 lands (owner decision 3) · **Pre-authorized** (owner decision 1)

## Goal

Eliminate the Vulkan/MoltenVK translation layer entirely on macOS: NVN commands translate directly to Metal 4 (`MTL4CommandBuffer`, parallel encoding, `MTL4ArgumentTable`, `MTLResidencySet`), with shaders SPIR-V→MSL via spirv-cross. This is the ceiling move — the only architecture that removes (rather than reduces) the double-translation encode cost, and the only one that unlocks parallel pass encoding across the game's 35–50 passes/frame.

## Architecture constraints

1. **RHI split first.** `vk_render.h` is only 92 lines and `nvn_exec.cpp`/`nvn_cmd.cpp`/`nvn_gpu.cpp` don't know Vulkan exists — the boundary is already clean. Step zero is making that boundary explicit and backend-neutral, so `vk_render.cpp` and the new `mtl_render.mm` are interchangeable behind it. No big-bang rewrite.
2. **Vulkan backend stays alive** — Windows/Linux need it, and it remains the correctness oracle for A/B frame comparisons throughout P4. This is a second backend, not a replacement of shared code.
3. **spirv-cross (CompilerMSL)** for the 2,380 cached `.spv` modules — same conversion MoltenVK does internally, but owned by us, cacheable ahead-of-time into a metallib.
4. **Metal 4 baseline** (macOS 26+ floor already accepted in decision 2). Metal 3 fallback only if a blocker appears; the design targets MTL4 primitives from day one.

## Staged scope

### Stage P4a — Groundwork (~1–2 weeks, starts right after P1)
- Extract the RHI interface above `vk_render.h` (backend-neutral types, no Vulkan leakage).
- Inventory the exact backend surface: what `nvn_exec` actually calls, sorted by frequency (drives implementation order).
- spirv-cross integration spike: translate a sample of real game shaders (incl. one compute BDA/GTAB shader, one depth2d shadow sampler, one integer-input vertex shader) to MSL and validate compilation. **This is the riskiest single assumption — test it first.**
- Residency/lifetime design document: how `dead_images → dummy → dead_zombie` retirement maps to `MTLResidencySet` + `MTL4ArgumentTable` updates at commit boundaries.
- ABI contract document: the bespoke SPIR-V binding contract (31 UBOs/set, 252-byte push constants, 7×16,384 sampled arrays, T2DSH shadow mirror, `smt` SSBO, `SMP[512]`, 5×16,384 storage arrays, GTAB at bank 0 offset 0x600) mapped to MSL argument-table layout.
- **[HUMAN]** install the Metal toolchain component if offline metallib compilation is wanted (`xcodebuild -downloadComponent MetalToolchain`) — optional, runtime source compile works without it.

### Stage P4b — Boot prototype (~2–3 weeks)
- `MTLDevice`/`CAMetalLayer` swapchain, `MTL4CommandQueue`, single-threaded encoding first.
- `newBufferWithBytesNoCopy` unified-memory pool wrapping (replaces `VK_EXT_external_memory_host` — simpler on UMA, but page-alignment rounding + pinning still apply).
- Texture creation/deswizzle reuse: the ~1,400 lines of block-linear deswizzle/hash/cache logic are pure CPU and mostly portable verbatim.
- Title screen rendering: enough of draw_verrouille's semantics for non-compute frames.
- Gate: boots to title, visually correct vs Vulkan-backend capture.

### Stage P4c — Gameplay parity (~3–5 weeks)
- Compute dispatches (BDA/GTAB global memory), shadow path with correct depth2d semantics (remember `DARWIN-DEFERRED.md` §5: mixing texture2d/depth2d silently splats with zero validation errors — explicit test required), full post-fx chain, copy/clear/barrier edges, ImGui overlay (imgui_impl_metal), `pipelines.pso`-equivalent manifest backed by `MTLBinaryArchive` + parallel `MTL4Compiler` precompile.
- Integer vertex input retyping (vk_retype equivalent or CompilerMSL input retyping).
- CopyTextureToTexture depth↔color raw-byte copies, 3D render targets, storage-format promotion.
- Gate: canonical-scene gameplay visually matches Vulkan backend (RT-snapshot oracle), all correctness gates green.

### Stage P4d — Metal 4-native performance (~1–3 weeks)
- Parallel command encoding: worker threads record independent passes/submissions (s01–s10 structure) into separate `MTL4CommandBuffer`s, single ordered `commit:count:` — requires snapshotting GfxState per submission (natural fit for `nvn_exec`'s `Item::Cmds`).
- `MTL4ArgumentTable` direct implementation of the binding model — zero per-draw descriptor allocation or texset rebind (the P2 lessons land here).
- Batched commit, residency set updates at commit boundaries.
- Gate: P0-protocol measurement vs Vulkan backend — the verdict document.

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | spirv-cross spike first | sample MSL translations compile and the three risky shader classes validated BEFORE full commitment — documented in `p4-spirv-spike.md` |
| R2 | RHI split non-invasive | Vulkan backend builds+passes oracle at every stage; no shared-file regression |
| R3 | memory correctness | unified-memory pool wrapping handles unaligned guest pools + remapping (level unload); zero faults in gameplay soak |
| R4 | residency correctness | no use-after-free faults across texture-streaming churn (level transitions); retirement ordering documented |
| R5 | visual parity | RT-snapshot oracle matches Vulkan backend on canonical frames |
| R6 | performance verdict | `p4-verdict.md`: P0-protocol comparison — encode CPU ms/frame, goodwin%, tail metrics, vs Vulkan backend (MoltenVK and, if shipped, KK) |
| R7 | shipping decision | owner review of the verdict — ship Metal backend as default, keep as option, or document as completed-but-benched |

## Hard parts register (from consult, acknowledged upfront)

1. Exact SPIR-V→MSL ABI parity across 2,380 shaders (push-constant bank guards, T2DSH, BDA alignment/atomics — `DARWIN_INT64_ATOMICS = false` in contract).
2. Residency & lifetime: no `nullDescriptor` in Metal — reading a destroyed texture's gpuResourceID faults immediately.
3. Unified-memory wrapping edge cases (page rounding, remap-on-unload).
4. PSO compilation stutter without GPL fast-linking — Metal monolithic pipeline states; manifest replay + parallel compile + binary archive mandatory.
5. Compute/copy edge cases (depth↔color raw copies, 3D targets, unimplemented CopyTextureToBuffer in Vulkan backend too — decide parity vs fix).
6. Maintenance fork cost — mitigated by the RHI split, never zero.

## Risks

1. **spirv-cross ABI mismatch** — could multiply effort or force per-shader patching. Mitigation: R1 spike first.
2. **Schedule scale** — 6–14 weeks is the largest single investment in the program. Mitigation: staged gates, each producing working software; owner can re-prioritize at every gate without sunk-cost pressure (max scope pre-authorizes but doesn't force completion regardless of findings).
3. **KK makes it redundant** — if KosmicKrisp ships and closes most of the gap, P4's marginal value shrinks. Mitigation: P4d verdict must compare against KK too; the owner decides with real numbers. (Pre-authorization stands either way per decision 1.)
4. **Parallel-encoding complexity** — GfxState snapshotting bugs → nondeterministic corruption. Mitigation: single-threaded correct first (P4c), parallelism strictly additive in P4d.

## Open questions

*Execution-time findings only. Owner checkpoints at each stage gate (P4a→b→c→d) are part of the rhythm, not re-approval requests.*
