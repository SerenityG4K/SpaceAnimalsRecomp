# Phase P2 Spec — Encode-Cost Surgery (`vk_render.cpp` / `nvn_exec.cpp`)

**Status:** DRAFT pending owner review · **Effort:** 3–5 days core + 2–3 days WS5 restructure · **Depends on:** P0 protocol, P1 verdicts · **Owner decision 4:** texture-streaming restructure is IN SCOPE

## Goal

Reduce the actual CPU cost of encoding a frame — the only lever proven to matter (sq0 showed moving the cost changes nothing). Five workstreams, ordered by leverage. Cross-platform benefit; macOS feels it most because of the prefill ban.

## Scope

### WS1 — FenceSync submit coalescing (highest leverage on submit-count)
- **Today:** every `OpType::FenceSync` (`nvn_exec.cpp:339-347`) forces `vkr::flush_async()` → `end_render()` + `vkQueueSubmit()` + next-CB `barrier_all()` — multiple synchronous encode bursts per frame plus encoder resets.
- **Target:** defer/coalesce submissions whose fence no waiter has observed — batch into one submission per frame (or per actual `WaitSync`/`Present`/`Flush`/`borner_transit`).
- **Safety analysis first (mandatory):** audit all guest-visible sync behaviors — does the game poll `nvnSyncWait(sync,0)` from the CPU thread for staging-memory reuse or frame pacing? Trace `sync_wait` call sites and `sync_fence_executed` consumers. If polls exist, the coalescing must flush when `sync_wait` observes an unsubmitted fence.
- Ship behind `RECOMP_FENCE_COALESCE` (default-on after validation) with env fallback off.

### WS2 — texset bind-once tracking
- **Today:** `vk_render.cpp:9545-9546` rebinds `all[3] = {sets[0], sets[1], g.texset}` on **every draw** (212,992-slot set); `dispatch()` line 10140 same.
- **Target:** track bound state per command buffer per bind point (reset on `begin_frame()` and on compute↔graphics switches); bind set 2 only when actually changed.

### WS3 — bank-set descriptor cache / dynamic-offset UBOs
- **Today:** 1-entry `CacheEtage cache[2]` per stage (`vk_render.cpp:9321-9547`); misses cost `vkAllocateDescriptorSets` + `vkUpdateDescriptorSets` (up to ~35 bindings per stage); `dispatch()` allocates fresh every time (`10035-10140`).
- **Target (staged):**
  1. N-entry per-recording hash cache keyed on `(shader_banks, buffer, offset, range)` → `VkDescriptorSet`, incl. the compute path.
  2. If measurements still hot: migrate ring-allocated banks (bank 2, bank 0x18, patched FOV/fog copies) + guest UBOs to `UNIFORM_BUFFER_DYNAMIC` or a persistent per-frame descriptor cache (within MoltenVK dynamic-offset limits).
- Correctness: conservative keys; per-CB invalidation; cache-hit counters behind perf-log to prove hit rate.

### WS4 — TEX_WRITE_BATCH default
- If P1 validates `RECOMP_TEX_WRITE_BATCH=1`: make it default-on, remove experiment toggle, document in experiment-keys.md.

### WS5 — texture-streaming restructure: drop `UpdateAfterBind` (owner decision 4)
- **The deep cut.** `descriptorBinding*ImageUpdateAfterBind` (`vk_render.cpp:1487-1488`) is what bans Metal prefill. It is only needed because streaming writes texset descriptors *while the set is bound* mid-frame.
- **Target:** restructure so all `g.texset` writes happen before the set is first bound each frame (or at submit boundaries when unbound): batch texture uploads/descriptor writes to frame start; streaming completes during the frame go to a *next-frame* pending queue.
- **Verification burden (heavy):** correct frame-boundary semantics per the Vulkan spec (writes must not race with in-flight reads — use the existing `dead_zombie`/retirement machinery); visual oracle on texture-streaming-heavy transitions (level loads, Corneria entry).
- **Payoff if landed:** re-enable `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` — Metal encoding spreads across recording instead of bursting at submit; the sync-submit problem largely dissolves.
- **Explicit fallback:** if the restructure proves semantically impossible (game streams textures consumed the same frame), document why, keep UpdateAfterBind, and shift this payoff expectation entirely onto P4.

### Out of scope
- GPU-bandwidth work (P3); direct-Metal backend (P4).

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | WS1 safety audit | documented sync-poll analysis before any behavior change; coalescing preserves observed sync semantics or doesn't ship |
| R2 | Encode cost reduction | canonical-scene perf logs: commands+submission CPU ms/frame measurably down vs baseline-p0 (target: −30%+ in heavy frames), P0-protocol verified |
| R3 | texset bind count | instrumentation counters show set-2 binds per frame drop from ~draws-count to ~pass-count |
| R4 | Descriptor alloc rate | counters show `vkAllocateDescriptorSets` calls/frame down ≥80% in gameplay |
| R5 | Zero visual regression | RT-snapshot oracle comparison on canonical frames matches pre-P2 reference |
| R6 | No fps regression | gameplay goodwin%/sp33 ≥ baseline (the point is robustness in the tail, not just mean cost) |
| R7 | WS5 verdict | either landed+validated (with prefill re-enabled arm measured) or documented impossibility with evidence |

## Interfaces produced for later phases

- Binding-model knowledge (what the banks/sets really need) → **direct input to P4's `MTL4ArgumentTable` design**.
- If WS5 lands: the write-before-bind streaming discipline is the same discipline a Metal argument-table backend needs.
- Descriptor-cache machinery is reusable in the RHI abstraction either way.

## Risks

1. **Stale-descriptor corruption** (WS2/WS3) — subtle key misses → wrong textures/UBOs. Mitigation: conservative keys, per-CB reset, RT-snapshot oracle, cache-hit counters.
2. **FenceSync semantics breakage** (WS1) — game logic depends on timely fence signals. Mitigation: R1 audit gate; env fallback.
3. **WS5 same-frame streaming dependency** — if the game writes-and-samples textures mid-frame (e.g. render-to-texture-then-sample within one scene graph), the restructure can't fully apply. Mitigation: partial application still pays (most writes batched); document residual.
4. **MoltenVK dynamic-offset limits** (WS3 stage 2) — cap on dynamic UBOs per layout. Mitigation: query limits first; fall back to persistent cache.
5. **Cross-platform regression** — all code shared. Mitigation: correctness logic cross-platform, only prefill/env tuning mac-gated.

## Open questions

*None at spec time — WS1 audit and WS5 feasibility are execution-time findings, not owner decisions.*
