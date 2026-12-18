# P1 Subplan — Submission Architecture, task-by-task

**Parent spec:** `docs/plans/specs/phase-p1-spec.md` (v2) · **Status:** executable after P0 gate · **Written:** 2026-12-18
**Depends on:** P0 trace schema (T1–T5), arm runner (T14–T15), protocol (T17), baseline (T18).

---

## WS1 — KosmicKrisp spike (upfront, timeboxed ½ day, ends P1 or unlocks it)

### Loader-trap facts (verified in code, block all naive approaches)

- `resolve_vulkan_loader` (vk_render.cpp:1017-1028): direct `dlopen` of MoltenVK (`libMoltenVK.dylib`); `gfx_vk_get_proc` resolves core entry points from it. **ICD-discovery env vars (`VK_ICD_FILENAMES`/`VK_DRIVER_FILES`) never apply** — there is no loader in the process.
- Precompile path uses a separate `dlopen` (lines 39-46).
- `present.cpp:713`: SDL video init contingent on `SDL_Vulkan_LoadLibrary` — SDL-side loading must agree with the render-side choice or surface creation diverges.
- ImGui init inside vk (1657-1664) shares the instance.

### Tasks

- [ ] **T1. KK acquisition + inventory.** Obtain KosmicKrisp (LunarG SDK 1.4.363+ or Mesa build). Inventory: does it ship a direct-linkable `libKosmicKrisp.dylib` exporting vk entry points? A loader-mediated ICD JSON? Both? Record conformance/version evidence (Vulkan 1.4, Mesa NIR→Metal4, macOS 26+ requirement).
- [ ] **T2. Feature-coverage matrix.** From the renderer's actual usage (DarwinVkPreflight, vk_render.cpp:1124-1268, 1423-1536): needed extensions/features vs KK-reported support. Predicted gaps documented BEFORE running. Inputs: `VkPhysicalDeviceFeatures`/`vkGetPhysicalDeviceProperties` probing harness — small standalone probe binary or in-game diagnostic env var.
- [ ] **T3. Loader seam refactor (minimal).** Concentrate ALL Vulkan-resolution behind one seam: the direct-`dlopen` paths (1017-1028, 39-46) become a single `load_vulkan_backend()` that can (a) dlopen MoltenVK directly [default], (b) dlopen KK directly if present, (c) optionally use the system loader with `VK_DRIVER_FILES` for diagnostics. SDL-side (`SDL_Vulkan_LoadLibrary` / `SDL_Vulkan_GetVkGetInstanceProcAddr`) must agree — SDL loads through its own hint (`SDL_HINT_VULKAN_LIBRARY`); verify the two never instantiate divergent devices. **Refactor lands behavior-neutral for MoltenVK** — this is useful even if KK fails, and it is P4-RHI groundwork.
- [ ] **T4. KK bring-up ladder.** Headless compute probe → clear-only swapchain frame → full game boot. Record the exact failure surface at each step with evidence. Timebox hard: ½ day total including T1–T3.
- [ ] **T5. KK acceptance / fallback decision.**
  - **PASS criteria:** game boots; internal 3440×1440 canonical scene runs ≥2 min; frames not visually garbage (oracle Lane A sanity); trace columns populated.
  - If PASS: mandatory cross-driver combination arm — MoltenVK-sync × KK-sync × KK-async × KK-prefill-attempt — with in-process driver proof (vkGetPhysicalDeviceProperties driverVersion+deviceName, loader-path evidence) in every row + negative control (row purporting to be KK proven to actually be KK). Gains must replicate under BOTH drivers to count as portable.
  - If FAIL: write `work/perf/kk-infeasibility.md` (failure surface, missing features, evidence); P1 continues on MoltenVK-only with a cap on achievable enqueue relief documented; verdict framing adjusts.

## WS2 — fif3 validation (multi-run) — parallel with WS1

- [ ] **T6. Powered fif3 vs fif3-ref** (pre-fif3 parent commit) at internal 3440×1440, alternating ×N per protocol T17, trace columns as primary metrics + regime occupancy. Adopt/reject documented with numbers in `work/perf/p1-fif3-verdict.md`.
- [ ] **T7. sq0 retest under fixed schema** — the earlier sq0 arm measured enqueue-only (invalid); rerun with correct per-call-site attribution. If sq0's effect interacts with fif3, combination arm.

## WS3 — Submission lanes

- [ ] **T8. Lane A: bounded in-flight submissions** (the big fif3-adjacent win candidate). Cap in-flight CBs to K; when cap hit, wait oldest fence BEFORE enqueueing new work. K tuned (2/3/4 arms). Implementation site: submit paths in vk_render.cpp/nvn_gpu.cpp — the wait must absorb into natural backpressure, not add a new stall class. Acceptance: trace shows enqueue_wait_ms bounded, no regression in translate/record columns.
- [ ] **T9. Lane B: fewer submits** — merge adjacent submissions that never separately signal observable fences. Inventory first: which submits actually must stay separate (fence-flush visibility vs pure batching). Trace `submit_count` is the primary metric. **Pinned failure mode: merging submissions does not reduce enqueue cost if the merged CB is longer — total GPU queue occupancy can stay identical while latency within the batch worsens. The lane must show end-to-end benefit, not just fewer submits.**
- [ ] **T10. Lane C: async/prefill** — the fif3-style deferred processing generalized; move encoding+submit off the present-critical path where legal. Constraint: `g.async` infrastructure exists (`!g.async` wait at 11081) — understand and extend rather than parallel-build. **Honesty constraint: async moves cost, never removes it — verdict on totals (translate+record+submit) not on the moved column alone.**
- [ ] **T11. Deadlock-freedom proof for adopted lanes.** Argument + stress evidence: lane cannot self-block when (a) all in-flight slots exhausted, (b) fence-flush ordering inverted, (c) present-path reentrancy. Documented in the verdict.

## WS4 — Acceptance + verdict

- [ ] **T12. Combination acceptance arms.** Adopted lanes together: internal 3440×1440 primary, A/B per protocol. Regime metrics: bad-tail occupancy/entries/dwell. Verdict `work/perf/p1-verdict.md` — totals across translate/record/submit/enqueue_wait + frame outcome; portability across drivers if KK passed.
- [ ] **T13. Oracle gates.** Lanes A+B+C green on the adopted combination (mutation-matrix confidence per P0-T13).

## Exit check (P1 gate)

Either (a) adopted submission architecture with measured end-to-end improvement and oracle-green, or (b) documented negative verdict with per-lane numbers — both satisfy the phase. **P4 proceeds post-P1 either way** (pre-authorized); its scale may adapt to findings.

## Estimates

KK spike ½ day hard cap · fif3 validation ~½ day mostly run-time · lanes 1.5–2 days · acceptance ½ day. **Total: 2.5–3.5 days** (consistent with spec v2 after loader-trap scope addition).
