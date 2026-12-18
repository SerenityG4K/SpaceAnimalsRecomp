# Long-Horizon Metal Performance Program — P1→P5

**Written:** 2026-12-18 · **Parent:** P0 measurement foundation (subplan `p0-subplan.md`)
**Inputs:** `work/perf/metal-consult-2026-12-18.md` (helium consult), empirical arm-run evidence (rs100, sq0rs100, prefillrs100, scale sweep)
**Owner directives encoded:** biggest wins even if difficult (direct Metal path stays on the table); macOS-specific optimization priority; measure only via `.app` LaunchServices launches.

---

## Strategic picture (what P0 evidence changed)

1. **The 33 ms "GPU floor" was an encoding-timing artifact, not GPU-intrinsic.** `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` (env override) produces heavy-segment intervals of **16.66 ms** with identical pass counts (454) and descriptor writes (3753). The GPU can plausibly sustain 60 fps at internal 1080p-class load.
2. **Prefill correctness is broken (or suspect).** Screen captures during a prefill run are uniformly black (0/10720 non-zero pixels, two independent captures) while the Vulkan-level pipeline executes fully. Mechanistic hypothesis: MoltenVK force-disables prefill when `UpdateAfterBind` is enabled *because* record-time encoding captures incomplete/stale argument-buffer state — our override bypasses that guard. **The speed is real (identical shading work per pass); the output is wrong.** Verification: RT_SNAPSHOT A/B frame 2050 (snapref vs snapprefill) — verdict slots into Gate G0 below.
3. **Async submits alone do NOT fix it.** `sq0rs100` (`MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`): submit cost moved but frame interval unchanged. Overlapping encode is insufficient — the deferred-encoding starvation pattern (mid-frame FenceSync splits + descriptor churn at submit time) is the structural problem.
4. **Therefore the critical path runs through the descriptor architecture** (consult Move #1). UpdateAfterBind removal/bounding is both a direct encode-cost win AND the enabler for correct prefill encoding. This raises Move #1 from "high win" to **program-critical**.
5. **Correctness oracles are now the gating evidence for everything.** Every optimization claim must survive Lane A/B/C verification; a fast-black frame is the canonical falsification trap. P0's oracle lanes (T10–T13) promote from "remaining work" to **blocking prerequisite for all P1+ verdicts**.

---

## Phase structure

```
P0 (in flight) ──► P1 config wins ──► P2 descriptor rework ──► P3 KosmicKrisp ──► G4 gate ──► P4 direct Metal?
     │                  │                    │                      │                            │
   T5,T8,T10-13,     hours each          2–4 days              1–2 days                      6–14 weeks
   T16-18
```

### P0 completion (blocking — nothing below ships without it)

| Task | What | Acceptance |
|---|---|---|
| T5-revised | Calibration table incl. prefill column semantics (gpu_ms reads 0 under prefill — measurement hazard documented) | `measurement-protocol.md` §calibration honest about which columns survive which config |
| T8-verify | Confirm scene-matching acceptance check actually rejects wrong-scene runs | dummy negative test evidence |
| T10–T13 | Oracle lanes A (deterministic fixture), B (black-box screenshot compare), C (no-snapshot soak), mutation-control matrix | lanes fail on injected mutations, pass on clean runs |
| T16–T18 | A/A noise floor → protocol freeze → baseline capture | `baseline-p0.md` published — **P0 gate** |
| protocol repair | Fix duplicated §4 header structure bug in measurement-protocol.md; revise 4a verdicts with prefill evidence | doc reads clean end-to-end |

**Baseline-config decision (open, owner-visible):** prefill-off remains the reference (correct output); prefill-on is an experimental arm, never the reference, until oracles prove it correct.

### P1 — Fast config experiments (each < 1 day, strictly one variable at a time)

| Arm | Hypothesis | Status |
|---|---|---|
| `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` | overlap encode | **DONE — negative** (interval unchanged) |
| `MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE=0` | legacy semaphore path cheapens submit | todo |
| `RECOMP_TEX_WRITE_BATCH=1` | batch texset descriptor writes | todo |
| `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` | encode-at-record | **DONE — 2× intervals but BLACK output** → correctness investigation folded into P2 |
| combo matrix | interactions of the above | after singles |

**P1 exit:** calibration-style table of what moved what; every row oracle-verified for correctness, not just intervals.

### P2 — Descriptor architecture rework (consult Move #1) — **the critical path** (2–4 days)

**EVIDENCE-BASED REORDERING 2026-12-18** (rs100 heavy-segment trace, frames 1900-2100, internal 1080p):
- Frame anatomy: interval 33.5ms med, **submit_call_ms 31.3ms med — the entire frame is spent inside vkQueueSubmit**; exactly 2 submits/frame (1 mid + 1 present); gpu_wait ~0.
- Per frame: 458 passes, **832 desc_allocs (p90 1149), 3702 desc_writes (p90 5534), 585-966 desc_binds**.
- **`fence_flushes` = 0 in heavy gameplay** — the consult's hotspot #1 (FenceSync coalescing) is boot-frame-only noise for this game. DEMOTED to opportunistic/low.
- New priority order: (1) multi-entry bank-set cache or dynamic offsets — attacks the 832 allocs + 3702 writes directly; (2) texset bind elision — attacks 585-966 binds of the 212,992-slot set; (3) TEX_WRITE_BATCH; (4) barrier scoping.
- Existing structure: 1-entry `CacheEtage cache[2]` at vk_render.cpp:9386-9399 keyed on exact shader+bank match per recording (`g_banques_gen`); misses whenever draws alternate shaders. Design: direct-mapped hash cache ~512 entries/stage keyed on (shader, bank handles+offsets), still scoped per-recording — est. desc_allocs 832→~50, desc_writes 3700→~200 per frame.
- **Orchestration constraint:** implementation builds must wait for OracleLanes golden freeze — the runner snapshots Recomp.app per run, so already-launched runs are safe, but golden comparisons must use one consistent binary.


Five hotspots, in dependency order:

1. **FenceSync submit coalescing** (`nvn_exec.cpp:339-347`) — defer non-waited fence flushes; batch to one submit per frame or per actual WaitSync/Present. Kills mid-frame `barrier_all()` encoder resets. Safety: audit `nvnSyncWait(sync,0)` polling patterns first; keep `RECOMP_OLD_FENCE_SUBMIT=1` fallback.
2. **texset bind elision** (`vk_render.cpp:9545-9546`, `10140`) — track per-CB bind state; never rebind the 212,992-slot set per draw.
3. **Bank-set descriptor cache** (`vk_render.cpp:9327-9547` + dispatch `10035-10140`) — N-entry hash cache short-term; dynamic-offset UBOs or persistent per-frame cache as the real fix. **This is where UpdateAfterBind pressure disappears** — with stable descriptor lifecycle, prefill's record-time snapshot becomes correct.
4. **`RECOMP_TEX_WRITE_BATCH` default-on** with dead_zombie ordering verified.
5. **Barrier scoping** — honor NVNbarrierBits; drop redundant ALL_COMMANDS barriers + unconditional end_render.

**P2 exit gates:** oracle lanes green; heavy-segment interval at internal 3440×1440; then re-test prefill — **if output now correct at 16.66 ms, the program's headline win is achieved without a backend rewrite.**

### P3 — KosmicKrisp spike (1–2 days, timeboxed)

LunarG Vulkan SDK ICD (Mesa NIR → Metal 4, full Vulkan 1.4) as drop-in replacement for MoltenVK on macOS 27. Same canon.ks heavy scene, same protocol. Driver-proof plumbing (T15) already distinguishes rows. Win condition: encode overhead drops without code changes; risk: shader corpus quirks on NIR path.

### G4 — Decision gate: direct NVN → Metal backend

Green-light the 6–14 week rewrite **only if** Metal System Trace / Instruments shows **> 3–4 ms/frame CPU encode overhead** after P2+P3. The consult's effort breakdown: boot+swapchain prototype 2–3 wks; full parity 6–10 (Metal 3/4) to 10–14 wks (RHI + Metal 4: MTL4CommandBuffer/Allocator/ArgumentTable/ResidencySet, parallel encoding, spirv-cross MSL for 2,380 cached shaders). If P2 delivers correct 60 fps, this gate likely closes — document the honest ceiling comparison either way.

### P5 — GPU-side bandwidth & pass structure (deferred, lower value)

Moves #5–7 from consult: mutable-format-bit discipline + storeOp DONT_CARE wiring + barrier scoping (partial overlap with P2.5); dynamic-rendering local-read pass merging; memoryless attachments (low value — no MSAA, most RTs sampled). Schedule only if GPU-side becomes the binding constraint after P2/P3 (measure via gpu_interval vs cpu interval split).

---

## Measurement & governance invariants

- Every verdict per frozen `measurement-protocol.md`: counterbalanced A/B, A/A-noise-derived margins, scene-match acceptance, fail-closed rows.
- `.app` LaunchServices launches only (owner directive — precise timers).
- One variable per arm; combos only after singles.
- Oracle correctness green is a precondition for any performance claim — **fast-black is the canonical trap**.
- MoltenVK fork is **off the table** (consult: deprecated portability path, permanent rebase debt).
- KosmicKrisp is a spike, not a commitment — production shipping decision is separate and owner-visible.

## Immediate next actions (ordered)

1. ~~**G0 verdict:**~~ **CLOSED 2026-12-18 — prefill output is BROKEN AT THE RT LEVEL.** Frame-2050 A/B: reference produced 47 RT captures with real content (brightest mean 79, only 8/47 black and those are legitimate shadow/depth scratch targets); prefill produced exactly **1 capture** (first submission's first RT) and it is uniformly black (max pixel 0). The capture pipeline itself barely executes under prefill — subsequent submissions never produce capturable readbacks. Screen captures uniformly black as well (0/10720 non-zero pixels). Interpretation: record-time Metal encoding captures incomplete/stale argument-buffer state under `UpdateAfterBind`; intervals of 16.66 ms are real pacing but output is non-functional. **This closes G0 and hard-confirms P2 (descriptor rework) as the critical path** — the 2× prize is proven available; correctness is what P2 unlocks.
2. Repair `measurement-protocol.md` structure + revise §4a verdicts with prefill evidence.
3. T10–T13 oracle lanes (now blocking).
4. T16–T18 freeze + baseline → P0 gate.
5. P1 remaining config arms.
6. P2.1 FenceSync coalescing (first code move — biggest encode-structure win per both consult and prefill evidence).
