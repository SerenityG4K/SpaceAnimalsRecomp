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
| **P0** | Measurement foundation | Scene-landmark-indexed capture protocol (not wall-clock), trace schema separating translate/encode/enqueue/GPU/display-proxy timing, non-perturbing oracle, safe one-command arm runner | Protocol doc + validated baseline at internal 3440×1440 incl. proven bad-regime occupancy in a stress scene | 1–2 days |
| **P1** | Driver-level quick wins (zero/low code) | Loader-proven driver arms (the game dlopens MoltenVK directly — ICD env vars don't apply); `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`; semaphore style; `RECOMP_TEX_WRITE_BATCH`; KosmicKrisp spike with loader/ICD proof + negative control | Per-item adopt/reject/blocked/inconclusive verdicts with proof-of-active-driver rows; KK verdict document | 1–2 days |
| **P2** | Encode-cost surgery in `vk_render.cpp` / `nvn_exec.cpp` (cross-platform, helps all OSes) | Feasibility-spike-first ordering: (a) FenceSync generation-aware coalescing design; (b) texset bind tracking with correct layout-compatibility keys; (c) bank-set cache with backing-range safety; (d) WS5-lite: descriptor-write epoch design validated by a same-frame-use spike BEFORE any commitment | Encode CPU per frame measurably down under the P0 trace schema; zero oracle regressions | 3–5 days core, spikes may extend |
| **P3** | GPU-bandwidth hygiene (mac-focused) | Compression restoration with bandwidth proof (mutable-format audit incl. promote_storage); discard hints via pass-construction lookahead (storeOp is begin-time — no end_render retrofit); local-read as timeboxed audit-only probe; barrier hazard contract single-owner | GPU bandwidth/frame-time improvement proven by measurement, not flag metadata; no oracle regression | 2–4 days |
| **P4** | Direct NVN→Metal 4 backend — pre-authorized, starts after P1 | Contracts-first: hazard/epoch model, binding-ABI proof with GPU readbacks, no-copy memory feasibility gate, RHI seam incl. startup/present/services; then boot → parity → Metal-4-native parallelism | Stage gates P4a contracts → P4b boot → P4c parity → P4d verdict | 6–14 weeks staged |

### Dependency graph

```
Track A (compound wins):  P0 ──► P1 ──► P2 ──► P3
Track B (direct Metal):        P4a groundwork starts after P1 lands ──► P4b ──► P4c ──► P4d
```

Single authoritative DAG (owner decisions 1/3, 2026-12-18): P4 is **pre-authorized and starts after P1** — measurements inform prioritization and the stage-gate reviews; they do not veto the track. The ">3–4 ms encode" figure from the consult is historical guidance, not a gate. P3 may begin audits/spikes once P0 exists, but final integration rebaselines after P2 and after the P1 driver verdict (its extension/barrier assumptions depend on which driver ships). Explicit handoffs: P2's descriptor/fence binding-model findings feed P4a's ABI contract; P3's image/discard audits feed P4c. Neither track waits on the other mid-flight.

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

## 9. Revision log

- 2026-12-18 v1: initial owner-settled plan (`bbcb64b`).
- 2026-12-18 v2: adversarial review integrated (23 findings, `work/perf/plan-review-2026-12-18.md`) — single authoritative DAG; P0 rewritten around trace-schema/oracle-validity; P1 around loader-proven driver proof; P2 feasibility-spike-first with fence-generation and backing-safety redesign; P3 storeOp-timing/ownership/proof corrections; P4 contracts-first (hazard model, readback-proven ABI spike, memory feasibility gate, wider RHI seam, parity matrix).
