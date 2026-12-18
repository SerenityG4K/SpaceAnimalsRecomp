# Master Plan — macOS Metal-Targeted Performance Program

**Date:** 2026-12-18 · **Branch:** `port/macos-arm64` (worktree `.worktrees/SpaceAnimalsRecomp-macos`)
**Status:** OWNER-SETTLED 2026-12-18 (4/4 master decisions) — phase specs in progress
**Inputs:** helium consult (`work/perf/metal-consult-2026-12-18.md`, all load-bearing claims verified against code + upstream docs), fif3 evidence matrix, native-res measurement arm.

---

## 1. Goal

Locked, robust 60 fps at the owner's native panel (3440×1440 ultrawide) in heavy gameplay — eliminating the residual bistable bad-regime tail — by attacking the CPU-side encode bottleneck with Metal-targeted optimizations, escalating to a direct NVN→Metal backend only if cheaper moves prove insufficient.

## 2. Evidence base (verified, not assumed)

| Fact | Evidence |
|---|---|
| GPU is **not** the bottleneck, even at internal 3440×1440 | `native.csv` arm: `GPU wait 0.00` throughout, gameplay window fps 60.0, zero frames >25 ms, full-run >20 ms frames only 1.33% |
| All Metal encoding is deferred into `vkQueueSubmit` | MoltenVK doc verbatim: any `UpdateAfterBind` flag → `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS` "ignored and treated as if it is `0`"; `vk_render.cpp:1487-1488` enables two such flags |
| Encoding runs synchronously on the gpu thread | `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS` default `1` (doc-verified) |
| Per-draw descriptor churn | `vk_render.cpp:9545-9546` — `all[3] = {sets[0], sets[1], g.texset}` rebinds the 212,992-slot texture set on **every draw**; 1-entry bank-set cache; `dispatch()` allocates fresh sets per dispatch |
| Mid-frame submission splits | `nvn_exec.cpp:339-347` — every `OpType::FenceSync` calls `vkr::flush_async()` → `vkQueueSubmit` + next-CB `barrier_all()` |
| Frame structure | 100% dynamic rendering (zero `VkRenderPass`); ~35–50 passes/frame, ~500–3,000 draws in heavy scenes; no MSAA (TAA) |
| GPU-bandwidth hygiene gaps | unconditional `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` (`vk_render.cpp:4935`) disables AGX lossless compression; `nvnCommandBufferDiscard*` stubbed no-ops; unconditional storeOp=STORE |
| Driver alternative exists | KosmicKrisp: Vulkan 1.4-conformant, Metal 4, ships in LunarG SDK ≥1.4.363, requires macOS 26+ (host: macOS 27.0.1, M2 Pro) — drop-in ICD test |
| Already landed (do not redo) | fif3 default on macOS (`nvn_gpu.cpp:74-84`); lazy `promote_storage`; LOAD_OP_CLEAR fusion; batch PSO precompile; MoltenVK 1.4.2 (the 1.4.1 perf rewrite already included; 1.4.3 has no perf rewrite) |
| Measurement traps | bistable regime → single runs are luck; keyscript is walltime-based → use goodwin%/sp33 over gameplay window 8200–12500, multiple repetitions |

## 3. Phases

| # | Phase | Contents | Milestone (testable gate) | Est. effort |
|---|---|---|---|---|
| **P0** | Measurement foundation | Heavy-gameplay capture protocol (Corneria), multi-run statistics, optional Instruments Metal System Trace split of submit-time CPU cost; freeze the comparison protocol | Documented baseline table for the canonical scene, repeatable by one command | 1 day |
| **P1** | Driver-level quick wins (zero/low code) | A/B `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`; A/B `MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE=0`; A/B `RECOMP_TEX_WRITE_BATCH=1`; KosmicKrisp ICD spike | Decision per item: adopt/reject with numbers; know whether driver moves alone close the gap | 1–2 days |
| **P2** | Encode-cost surgery in `vk_render.cpp` / `nvn_exec.cpp` (cross-platform, helps all OSes) | (a) FenceSync submit coalescing with guest-sync safety analysis + fallback env var; (b) texset bind-once tracking; (c) bank-set descriptor cache or dynamic-offset UBOs, incl. compute path; (d) TEX_WRITE_BATCH default-on if P1 validates; (e) barrier narrowing + honor `NVNbarrierBits` | Encode cost per frame measurably down in canonical scene; zero regressions in gameplay oracle; no vblank-miss increase | 3–5 days |
| **P3** | GPU-bandwidth hygiene (mac-focused, low risk) | Drop unconditional mutable-format bit / use `VkImageFormatListCreateInfo`; wire discard hints → storeOp DONT_CARE; audit same-res pass chains for `VK_KHR_dynamic_rendering_local_read` merging | Measured GPU frame-time headroom gain (Metal System Trace or proxy); no visual regression in oracle captures | 2–4 days |
| **P4** | **Gated** — direct NVN→Metal 4 backend | Only if post-P1/P2 encode overhead still >3–4 ms/frame in heavy scenes. Metal 4: `MTL4CommandBuffer` + parallel pass encoding + `MTL4ArgumentTable` + `MTLResidencySet` + spirv-cross MSL; clean RHI split first | Boot+title prototype, then gameplay parity judged against oracle | 6–14 weeks (escalation only) |

### Dependency graph

```
P0 ──► P1 ──► P2 ──► P4-gate
         │      │
         └──────┴──► P3 (parallel-ok after P1; independent of P2)
```

P1 and P2 are not exclusive: even if P1 driver moves help, P2 removes real per-draw CPU cost on all platforms. P3 is independent GPU-bandwidth work, valuable for headroom but not required for the 60 fps lock. P4 is strictly gated.

## 4. Risk register (ordered)

1. **FenceSync coalescing breaks guest sync semantics** — the game may poll `nvnSyncWait(sync,0)` for staging-memory reuse or pacing. Mitigation: audit `sync_wait` call sites before changing behavior; ship behind `RECOMP_FENCE_COALESCE` with fallback; oracle-verified.
2. **Descriptor cache staleness** — cached bank sets keyed incompletely → visual corruption/crashes. Mitigation: conservative keys, per-CB reset, tamper-test with cache-hit counters logged.
3. **KosmicKrisp shader-corpus incompatibility** — bespoke SPIR-V contract (`T2DSH` depth mirror, BDA GTAB, `vk_retype` integer inputs, quad-control stripping). Mitigation: timeboxed spike, compatibility checklist before any perf judgment.
4. **Bistable-regime measurement noise** — false accept/reject of optimizations. Mitigation: P0's multi-run protocol is mandatory for every claim.
5. **Cross-platform regression** — `vk_render.cpp` is shared with Windows/Linux. Mitigation: behavior changes behind feature detection or `#ifdef __APPLE__` only where semantically mac-specific; correctness fixes stay cross-platform.
6. **P4 maintenance fork** — renderer still actively patched. Mitigation: RHI split first; P4 only on proven need.

## 5. Global constraints

- Every perf claim requires the P0 protocol: ≥2 independent runs per arm, goodwin% + sp33 + submission-cost stats in the gameplay window, same canonical scene.
- Correctness oracle: keyscript gameplay harness + RT snapshot comparison for visual regressions; existing gates (PSO manifest, shader watchpoints) stay green.
- Commits atomic per fix with evidence in the message body; push per standing owner directive.
- Env-var experiment toggles documented in one place (`docs/plans/experiment-keys.md`) so dead experiments get removed, not fossilized.
- No rebase of `port/macos-arm64` (owner constraint); upstream-sync decisions are owner's.

## 6. Settled decisions (owner, 2026-12-18)

| # | Decision | Answer | Consequence |
|---|---|---|---|
| 1 | Program target | **Maximum scope** — everything including P4 pre-authorized; measurements sequence work, don't gate it out | P3 fully in scope; P4 is part of the program, not an escalation |
| 2 | KosmicKrisp shipping | **May become the required driver** if it wins — drop MoltenVK, macOS 26+ hard floor accepted | KK spike is high-priority in P1; packaging must support ICD selection |
| 3 | P4 start timing | **Right after P1 lands** (~1 week in) — parallel track, measurement-informed | P4 groundwork overlaps P2/P3; RHI-split design starts early |
| 4 | Texture-streaming restructure | **In scope for P2** — attempt dropping `UpdateAfterBind` entirely (all texset writes before bind), the deepest non-P4 encode fix | P2 grows a workstream; feeds P4 argument-table design directly |

## 7. Program restructure after decision 1 (parallel tracks)

```
Track A (compound wins, continuous shipping):
  P0 ──► P1 ──► P2 ──► P3

Track B (direct Metal backend):
  P4 groundwork starts after P1 ──► RHI split ──► prototype ──► parity
  (informed by P1 driver measurements + P2 restructure lessons)
```

## 8. P1 early data point

`sq0` arm (`MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`, default res): goodwin 95% vs fif3-ref 97% — **neutral within bistable variance**. Note: the `submission` perf metric becomes invalid under async submits (0.01 ms — it measures enqueue only; encoding moved to the GCD thread). Interpretation: moving encode off the gpu thread does not reduce encode *cost*; worst-case congestion survives one thread removed. Reinforces P2 (cost reduction) as the meat. Multi-run protocol still required before final adopt/reject.

## 9. Immediate state

- fif3 patch committed+pushed (`4f89017`).
- `sq0` arm complete (see §8).
- Master plan settled; phase specs P0–P4 in progress.
