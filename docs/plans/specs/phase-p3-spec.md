# Phase P3 Spec — GPU-Bandwidth Hygiene (v2, review-integrated)

**Status:** DRAFT v2 pending owner review · **Effort:** 2–4 days · **Depends on:** P0 (protocol+oracle); final integration rebaselines after P2 and the P1 driver verdict · **Scope:** fully in scope per owner decision 1
**v2 changes:** integrates review findings 9 (storeOp timing impossibility), 12 (barrier ownership + stale baseline), 15 (local-read reality), 19 (compression proof)

## Goal

Reclaim GPU memory bandwidth and encoder efficiency on Apple Silicon TBDR — headroom work for native ultrawide robustness and future margins. Every claim proven by bandwidth/GPU-time measurement, never by flag metadata.

## Findings driving this spec (accepted)

- **F9 — storeOp is begin-time.** Vulkan dynamic rendering takes `VkRenderingAttachmentInfo::storeOp` at `vkCmdBeginRendering`; `vkCmdEndRendering` has no attachment arguments. A discard discovered later cannot retroactively change an earlier writeback, and a discard isn't necessarily "all later writes unneeded" — it can mean "invalidate before redraw". WS2 as originally written was impossible.
- **F12 — barrier baseline is stale and ownership was split.** Default `end_render()` ALREADY uses execution-only shader-WAR plus scoped attachment producer stages/accesses (`vk_render.cpp:3410-3510`); the unconditional `RECOMP_OLD_END_BARRIER` path is a separate legacy lane. The full barrier at head-of-command-buffer (`3314-3323`) is a distinct item. NVN barrier bits ARE dropped (`nvn_exec.cpp:338`) — real work — but narrowing based on nominal target changes alone can drop hazards from bindless shader reads, aliasing, or cross-command-buffer gaps. Single-owner rule: **P2 owns submission-count reduction; P3 owns the hazard-contract/barrier-scope work** — no duplicate edits.
- **F15 — local-read merging requires shader redesign.** Input-attachment consumers in dynamic-rendering local-read are fragment input attachments with matching indices/layouts — not existing sampled-image instructions unchanged. API support ≠ guaranteed on-chip fusion. Guest submission boundaries (s03–s05) are not necessarily mergeable Vulkan rendering scopes.
- **F19 — compression eligibility ≠ compression.** Removing forced `PixelFormatView` doesn't prove compression activated or traffic dropped; `promote_storage` carries its own mutable flag (`vk_render.cpp:9751`); swizzle/sRGB-only views may not require PixelFormatView at all; a max-res proxy on a CPU-limited refresh-capped game may not move even when bandwidth improves.

## Scope

### WS1 — Compression restoration with proof
- Audit the REAL create/format/view/usage tuples: base image creation, `render_view`/sample/storage view creation and replacement, late aliasing, sRGB reinterpretation, depth/stencil — including the `promote_storage` path.
- Classify which images actually need mutable (true format-class reinterpretation) vs which only needed the blanket flag. Use `VkImageFormatListCreateInfo` where a bounded view set exists.
- **Proof requirement:** matched GPU frame-time or bandwidth/occupancy measurement under a controlled GPU-sensitive stress setting (e.g. elevated internal resolution where GPU cost dominates) — flag state is necessary evidence, not sufficient.

### WS2 — Discard semantics via pass-construction lookahead
- First trace what the game actually emits: `nvnCommandBufferDiscardColor`/`DiscardDepthStencil` frequency, target index/aspect/mip/layer, use-before-write vs invalidate-then-redraw patterns. The stubs (`nvn_cmd.cpp:525-526`) mean even the SEMANTICS are unestablished — establish them from the game binary/docs first.
- Implement via deferred pass construction or bounded lookahead: the load/store ops are decided at `vkCmdBeginRendering` time with knowledge of the discard — never retrofitted at end.
- Distinguish skip-load from skip-store — they are independent wins with different hazards.
- Proof: preserve-and-read vs discard-and-overwrite pair fixtures; explicit acceptance of a documented not-applicable verdict if no safe live opportunities exist (do not force a bloom target to justify the workstream).

### WS3 — Barrier hazard contract (P3-owned per single-owner rule)
- Map NVN barrier bits to accurate scopes: explicit RAW/WAW visibility, WAR execution, subresource and aliasing awareness, transfer/compute/host/cross-submit edges, conservative fallback for unknown bits/resources.
- Profile the CURRENT default barrier graph first (it is already partially scoped — no rediscovery of shipped optimizations); the head-of-command-buffer barrier is a separate evaluation item.
- Test on actual Vulkan backends, keep `RECOMP_OLD_END_BARRIER` comparisons diagnosable without treating it as the baseline.

### WS4 — local-read timeboxed audit-only probe
- Trace candidate same-res chains properly: subresources, shader coordinate/filter semantics, dependencies, render area/layer/sample, attachment count/tile budget, all operations between passes.
- ONE synthetic color-only input-attachment probe to prove physical encoder/tile behavior on this driver/hardware.
- Timeboxed; an evidence-backed audit-only negative result is a perfectly good outcome.

### Out of scope
- Memoryless attachments as a standalone workstream (consult verdict: low value, no MSAA) — falls out naturally only where WS2 proves a truly single-pass target.
- Tile shaders/imageblocks (rejected in consult).
- Submission-count reduction (P2's).

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Compression proof | bandwidth/GPU-time improvement measured under controlled GPU-bound stress OR documented absence of improvement with evidence of correct flag state — never flag-only claims |
| R2 | Mutable audit | documented table of real aliasing needs; no regression in oracle lanes for aliased formats |
| R3 | Discard correctness | fixtures prove no content loss in preserve/overwrite pairs; activation logged in uninstrumented path; not-applicable verdict acceptable if evidence-backed |
| R4 | Barrier ownership | hazard contract documented; no P2 duplicate edits; current-graph profile published before changes |
| R5 | local-read verdict | audit document classifying candidates + synthetic probe result; implementation only if both positive |
| R6 | No CPU regression | P2's encode numbers don't regress from P3 barrier changes |

## Interfaces produced for later phases

- Aliasing/mutable audit → P4's `MTLTexture` creation logic.
- Discard semantics mapped to Metal `storeAction` → P4c.
- Pass-chain classification → P4d parallel-encoding granularity.
- Hazard contract → P4a's synchronization model input.

## Risks

1. **Aliasing audit incomplete** → corruption on reinterpreted formats. Mitigation: exhaustive tuple audit + oracle lanes.
2. **Game emits no useful discards** — the hints may be rare or absent in this title. Mitigation: trace-first ordering; not-applicable is a valid verdict.
3. **Benefit unmeasurable at 60 fps cap** — GPU has headroom already. Mitigation: controlled GPU-bound stress setting as the measurement vehicle, per R1.

## Open questions

*None at spec time.*
