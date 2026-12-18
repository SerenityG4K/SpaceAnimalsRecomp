# Phase P4 Spec — Direct NVN→Metal Backend (v2, review-integrated)

**Status:** DRAFT v2 pending owner review · **Effort:** 6–14 weeks staged · **Start:** P4a right after P1 lands (owner decision 3) · **Pre-authorized** (owner decision 1) — measurements inform stage-gate reviews, they don't veto the track
**v2 changes:** integrates review findings 4 (hazard model), 10 (binding ABI truth), 11 (memory feasibility), 14 (RHI seam width), 21 (parity matrix), 22 (archive path conflation)

## Goal

Eliminate the Vulkan/MoltenVK translation layer on macOS: NVN commands translate directly to Metal 4. The ceiling move — removes rather than reduces double-translation cost, unlocks parallel pass encoding. This version contracts the hard parts FIRST, because the review showed the naive version of every foundation is wrong.

## Findings driving this spec (accepted)

- **F4 — ordered commits are not a hazard model.** Apple states `MTLResource.hazardTrackingMode` has NO effect on `MTL4CommandQueue` submissions. `commit:count:` ordering is not resource dependency or CPU-visibility. And `nvn_execute()` mutates shared `g_st` operation-by-operation against live renderer state — `Item::Cmds` is a `vector<Op>`, not an immutable materialized pass; snapshots don't capture mid-list splits, aliased pool/view ranges, late uploads, or retirement. A serial-looking prototype can pass until aliasing/copy-overlap/allocator-reuse is exercised.
- **F10 — the binding ABI is bigger than documented and compilation proves nothing.** The renderer has EIGHT sampled-image arrays (7 ordinary + T2DSH at binding 9), five storage arrays, 512 compact samplers, plus the `smt` buffer (`vk_render.cpp:460-481, 863-883`). `MTL4ArgumentTable` is for root bindings — not a flat replacement for 213k texture slots; Apple snapshots direct table bindings at encode, which is not a snapshot of bytes in an indirect buffer. A compiled sample shader does not prove correct offsets, dynamic indexing, GPU-address math, texture compare, vertex types, or hazards. And pushing argument-table implementation to P4d is backwards — P4b needs a working binding path.
- **F11 — no-copy memory needs a feasibility gate.** `makeBuffer(bytesNoCopy:)` requires a page-aligned range within ONE VM region — guest pools can straddle VM protection/mapping splits; large pools need a `maxBufferLength` budget plan; NVN pool releases overlap neighbor imports; `MTLResidencySet` membership is not a pin, not a lifetime, not a remap fence.
- **F14 — the RHI seam is too narrow.** `vk_render.h` exposes GfxState/Op but NOT startup/selection/capabilities, surface/view/resize, pacing, completion, shader/precompile/cache, capture, menu services. `present.cpp:713` makes SDL video contingent on `SDL_Vulkan_LoadLibrary`; Vulkan init owns the ImGui/swapchain path. A 92-line swap won't boot a Metal windowed app.
- **F21 — no parity matrix or fallback commitment.** The Vulkan "oracle" lane is itself being changed by P2/P3. macOS-only success says nothing about Windows/Linux discrete-GPU behavior for shared code. Ship/bench decisions need acceptance bars and rollback.
- **F22 — archive conflation.** `MTLBinaryArchive` (Metal 3) and `MTL4Compiler`+archive (Metal 4) are different paths; an offline shader corpus is not the live first-seen-material PSO problem.

## Architecture constraints (revised)

1. **RHI split in two stages:** first a Vulkan-only, no-behavior-change adapter that makes the CURRENT seam explicit and frozen (shared invariants: startup/selection/capabilities, surface/view/resize, pacing, completion, shader/precompile/cache, capture, menu) — then the Metal backend behind it. No big-bang.
2. **Vulkan backend stays alive and known-good** — a FROZEN golden build archived for oracle comparisons, plus a tracking current-best Vulkan for performance comparisons. P4 never leaves the program without a working Vulkan fallback artifact.
3. **Contracts before code** — P4a's deliverables are proven contracts, not scaffolding.

## Staged scope

### Stage P4a — Contracts and feasibility gates (~2–3 weeks)
1. **Hazard/epoch execution model** (document + fixtures):
   - Ordered semantic packet/epoch model; immutable per-packet bindings and upload references.
   - Image subresource/buffer-range hazard analysis incl. aliasing; RAW/WAW/WAW ordering rules; explicit inter- and intra-pass synchronization; CPU-visible shared-event completions; residency/retain and allocator-reuse serials.
   - Unknown bindless/BDA accesses stay conservative.
   - Dependency fixtures: attachment→sample, compute→draw, copy→sample, pool remap — proven first in a conservatively synchronized SERIAL lane design.
2. **Binding ABI contract + GPU-readback spike** (the riskiest assumption, tested properly):
   - Reflect/define the per-stage root-slot packing and Tier-2 indirect argument-buffer layout for the TRUE inventory: 8 sampled arrays (incl. T2DSH), 5 storage arrays, 512 compact samplers, smt, 31+31 UBO banks, push-constant guards, GTAB/BDA.
   - Define how resource IDs, sampler remaps, dummy resources, per-submission backing versions survive until completion.
   - spirv-cross spike over a representative corpus sample, validated by **actual GPU readbacks**: UBO guard behavior, BDA read/write/atomic preservation where supported, sampled+shadow compare, storage writes, integer vertex inputs, dynamic indices. Scan and report attempted/compiled/unsupported classes across the full 2,380-shader corpus — not just "it compiles".
3. **Memory feasibility gate** (before any boot work):
   - Probe representative misaligned, VM-region-split, and large guest-pool windows; remap/unmap while submissions in flight.
   - Decide per case: direct import vs explicit coherent staging/copy-back; guest→GPU address translation/invalidation; completion/visibility ownership; delayed destruction; worst-case memory budget.
   - Native unit fixture with OBSERVED failure modes — not a no-crash soak.
4. **RHI seam stage 1** — the Vulkan-only adapter refactor (no behavior change, oracle-verified).
   - **[HUMAN]** optional: `xcodebuild -downloadComponent MetalToolchain` for offline metallib work.

### Stage P4b — Boot prototype on proven contracts (~2–3 weeks)
- Metal SDL/window setup (explicit, replacing the SDL_Vulkan contingency), `MTL4CommandQueue`, serial single-threaded conservative-sync lane first.
- Binding path per the P4a ABI — the argument table is born here, not in P4d.
- Memory import per the feasibility decisions.
- Title screen correct vs oracle. Explicitly-disabled-or-adapted backend-specific settings documented (FSR/DLSS menu items etc.).
- Gate: boots to title, oracle-verified, on the contracts.

### Stage P4c — Gameplay parity (~3–5 weeks)
- Compute (BDA/GTAB), shadow path with explicit depth2d test, full post-fx, copy/clear/barrier edges, ImGui via imgui_impl_metal, integer-input retyping, depth↔color raw copies, 3D targets, storage promotion equivalent.
- PSO-stutter program with the two paths NOT conflated: choose `MTL4Compiler`+archive as primary (Metal 4 native), replicate `pipelines.pso` manifest replay + parallel precompile; cold first-seen-material hitch measured honestly.
- Feature/limitations matrix maintained: what works, what doesn't, what's different.
- Gate: canonical-scene gameplay parity per oracle lanes — including the no-snapshot soak.

### Stage P4d — Metal-4-native performance (~1–3 weeks)
- Parallel command encoding built on the PROVEN serial lane: workload DAG analysis, dependency fixtures green, then parallel CPU recording of independent packets with ordered commit.
- Argument-table reuse optimization (the table already exists from P4b — this is optimization, not invention).
- Final verdict per the P0 protocol: `p4-verdict.md` — encode CPU, robustness tail metrics, oracle state — vs frozen-golden Vulkan AND current-best Vulkan AND KosmicKrisp (if it shipped).

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Contracts precede code | hazard model, ABI contract, memory feasibility documents + fixtures exist before P4b starts; owner sees them at the P4a gate |
| R2 | ABI spike is readback-proven | GPU readback comparisons pass for the representative shader classes; corpus scan coverage report published |
| R3 | Memory gate is failure-aware | fixture demonstrates the decided behavior under misalignment/splits/remap — with observed failures documented, not just passes |
| R4 | Parity is matrixed | feature/limitations matrix; frozen-golden oracle + current-best comparisons; no parity claims from single captures |
| R5 | Fallback always exists | working Vulkan build reproducible at every gate; rollback never requires archaeology |
| R6 | Ship decision evidenced | owner decides at P4d verdict with real numbers — ship default, option, or completed-but-benched; pre-authorization covers doing the work, not forcing the outcome regardless of evidence |
| R7 | Cross-platform honesty | shared-code changes carry a declared build/runtime matrix or stay opt-in where untested |

## Hard parts register (updated)

1. Exact SPIR-V→MSL ABI parity — now with the true 8-array inventory and readback-proven spike.
2. Residency/lifetime without nullDescriptor — retirement ordering vs `MTLResidencySet` updates at commit boundaries.
3. Unified-memory edge cases — feasibility-gated in P4a, not discovered in P4c.
4. PSO stutter without GPL — path chosen, cold-hit cost measured.
5. Compute/copy edge cases — incl. deciding parity vs fix for unimplemented CopyTextureToBuffer.
6. Maintenance fork cost — mitigated by two-stage RHI split; never zero.

## Risks

1. **ABI infeasible at scale** — readback spike may reveal systemic mismatch. Mitigation: R2 gates before heavy investment; partial-fallback designs documented if so.
2. **Schedule scale** — largest investment in the program. Mitigation: stage gates with working software at each; owner checkpoints at every gate.
3. **KK redundancy** — if KK closes most of the gap, marginal value shrinks. Mitigation: R6 — the verdict compares against KK explicitly; benched-with-evidence is a legitimate outcome of a pre-authorized program.
4. **Parallel-lane corruption** — nondeterministic, timing-dependent. Mitigation: serial lane correct FIRST; parallelism strictly additive; dependency fixtures mandatory.

## Open questions

*Owner checkpoints at stage gates. No spec-time questions.*
