# Phase P3 Spec — GPU-Bandwidth Hygiene (Apple Silicon TBDR)

**Status:** DRAFT pending owner review · **Effort:** 2–4 days · **Depends on:** P0 protocol (parallel-ok with P2) · **Scope:** owner decision 1 (max) puts this fully in scope

## Goal

Reclaim GPU memory bandwidth and encoder efficiency on Apple Silicon's tile-based deferred renderer. Not required for the 60 fps lock (GPU wait is already 0.00) — this is headroom work for native ultrawide robustness and future res/fps margins. Every item also reduces encoder breaks, which marginally helps CPU encode too.

## Scope

### WS1 — lossless-compression restoration
- **Today:** `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` unconditionally at `vk_render.cpp:4935` → MoltenVK forces `MTLTextureUsagePixelFormatView` → **AGX lossless texture compression disabled** on every render target.
- **Target:** only set mutable when a view actually reinterprets format class; otherwise use `VkImageFormatListCreateInfo` (or nothing) so compression stays enabled. Requires auditing which textures are actually viewed with a different format (the format table at `vk_render.cpp:494-570` + view creation sites).

### WS2 — discard-hint wiring
- **Today:** `nvnCommandBufferDiscardColor`/`DiscardDepthStencil` are stubbed no-ops (`nvn_cmd.cpp:525-526`); storeOp unconditionally STORE.
- **Target:** wire discards so a subsequent `end_render()` can use `storeOp = DONT_CARE` when the game declares a target dead (and no later read references it). Zero-copy skip of DRAM writebacks.

### WS3 — same-res pass-chain audit + `VK_KHR_dynamic_rendering_local_read` merge probe
- **Today:** observed chains like `s03_op42..op135` (5 consecutive 640×360 R32F passes) and the G-buffer reopened across s03–s05.
- **Target:** audit with `RECOMP_FRAME_STATS` whether consecutive same-resolution passes read only the current pixel (feedback-loop pattern). If yes and MoltenVK 1.4.2 exposes `VK_KHR_dynamic_rendering_local_read` (verify in device extension list), merge into one on-chip tile pass. Separable blurs/mip chains with neighbor taps CANNOT merge — the audit must classify, not assume.

### WS4 — barrier-scope narrowing (the GPU-side half)
- **Today:** end-of-pass barrier emits 1 memory barrier + up to 9 image barriers with maximal stage/access scopes; `begin_frame` `barrier_all`; NVN barrier bits dropped (`nvn_exec.cpp:338`).
- **Target:** scope barriers to actual producer→consumer pairs per pass transition; honor `NVNbarrierBits` where correct. (Shared with P2-WS1's encoder-reset cost — coordinate to avoid double-patching; the CPU-side submit reduction is P2, the GPU-side scope accuracy is P3.)

### Out of scope
- Memoryless attachments as a standalone workstream: consult verdict is LOW value here (no MSAA, nearly all RTs cross passes). Only falls out naturally if WS2 makes some target truly single-pass.
- Tile shaders/imageblocks: rejected in consult (weeks per pass, fragile) — not in scope.

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | compression restoration | verify via Metal capture or MoltenVK statistics that render targets no longer carry forced PixelFormatView; no visual regression in RT-snapshot oracle |
| R2 | mutable-format audit | documented table: which formats are actually aliased by views — the minimal mutable set |
| R3 | discard wiring | dont-care store measurable in pass statistics for at least one real target class (e.g. bloom temporaries); no corruption in oracle |
| R4 | pass-merge verdict | audit document classifying the same-res chains; merge implemented only where class is feedback-safe; negative verdict documented if nothing qualifies |
| R5 | GPU frame-time headroom | measurable reduction in GPU frame time or bandwidth proxy on canonical scene (Metal System Trace, GPU counters, or the resolution-headroom proxy: max internal res holding 60 improves) |
| R6 | no CPU regression | encode cost numbers from P2 don't regress |

## Interfaces produced for later phases

- The mutable/aliasing audit (R2) is required knowledge for P4's `MTLTexture` creation logic.
- Discard semantics map directly to Metal `storeAction` — the wiring is portable to P4.
- Pass-chain classification informs P4's parallel-encoding granularity decisions.

## Risks

1. **Aliasing audit incomplete** — dropping mutable on a texture that IS reinterpreted → corruption. Mitigation: exhaustive view-creation audit + oracle.
2. **Discard too aggressive** — game discards but later reads anyway (game bug tolerated by current unconditional STORE). Mitigation: per-target validation, conservative rollout.
3. **Feedback-hazard misread** — merging passes that do neighbor taps → visual corruption. Mitigation: hard rule — only merge proven same-pixel chains; RT oracle.
4. **Benefit unmeasurable** — GPU already has headroom at 60 fps; wins only show in stress. Mitigation: R5 accepts proxy measurements (res-headroom, bandwidth counters).

## Open questions

*None at spec time.*
