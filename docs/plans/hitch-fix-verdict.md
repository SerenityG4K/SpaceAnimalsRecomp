# Hitch fix verdict — cutscene→gameplay hole and materialization storm

Date: 2026-12-19
Branch/worktree: `port/macos-arm64` in `.worktrees/SpaceAnimalsRecomp-macos`
Status: **investigation proof advanced substantially; no runtime fix has been implemented yet**. This document is a budget-stop checkpoint, not a completed fix verdict.

## Evidence base

Canonical/instrumented runs used:

| run | purpose | result |
|---|---|---|
| `work/perf/runs/hitch-proof1-20261219T125331Z` | first combined sampler/GPU/fs proof | hole shifted earlier because tracing overhead changes frame alignment; still established fs silence during the hole |
| `work/perf/runs/hitch-proof2-20261219T125759Z` | aggregate sampler with correct trigger | hole frame 1771, 652.66 ms; upload storm frame 1777, 519.4 MiB / 134.57 ms upload time |
| `work/perf/runs/hitch-proof3-timeline-20261219T130744Z` | 40 ms time-bucketed sampler | decisive negative proof below |

The third run is the canonical proof cited here.

## Proven facts about the hole

In `hitch-proof3`:

- hole: **frame 1773, interval 672.19 ms**
- hole frame attribution: `tex_upload_bytes=0`, `tex_upload_ms=0`, `pso_compile_ms=0`
- storm after the hole: frame 1778 interval 124.21 ms with 178.6 MiB uploads / 47.97 ms upload time; frame 1779 interval 203.43 ms with 440.3 MiB / 140.42 ms upload time
- GPU phase watcher: GPU executor enters `idle, waiting for graphics commands from the game` at trigger-relative **t+0.448 s** and leaves it at **t+1.119 s**, an explicit **671.5 ms empty-producer interval**
- sampler trigger at wall 39.346; frame 1772 presents at wall 39.745 (t+399 ms), frame 1773 at wall 40.464 (t+1118 ms)
- fs tracing in the same wall window shows no sustained RomFS/NUP read stream: only cumulative status before the hole and a small 6.6 ms read after frame production resumes
- time-bucketed sampling shows guest worker threads 261–264 are essentially asleep through the hole: only isolated single samples in scattered functions, not sustained compute. Their first sustained activity appears only around t+1.12–1.20 s, **after the hole ends**, overlapping the start of gameplay/materialization work.

## Negative conclusions now proven

These are no longer merely unsupported hypotheses:

1. **The hole is not GPU saturation.** The GPU executor is explicitly idle and starved for ~671.5 ms.
2. **The hole is not texture upload/deswizzle work.** The hole frame itself has zero upload bytes/time; deswizzle threads only become active after production resumes.
3. **The hole is not shader/pipeline compilation in the measured frame.** `pso_compile_ms=0`; gpuwatch only reports compile phases after the empty interval, in the storm window.
4. **The hole is not sustained RomFS disk I/O.** FS timing does not show a read stream during the empty interval.
5. **The hole is not sustained guest CPU decoding/copying.** The worker-thread aggregate in proof2 was misleading because it mixed hole and post-hole work. The proof3 40 ms timeline separates them: worker activity is post-hole, not causal.

## Current best-supported positive hypothesis

The hole is now best modeled as **starvation by synchronization/scheduling**: the game stops feeding the GPU, but its worker threads are also asleep rather than busy. Either:

- work is never submitted to the streaming/materialization pipeline until some delayed event/timer fires, or
- required work completed or became ready but a wakeup/signal was lost or misdirected, or
- a guest timeout/pacing wait is being honored too literally by the emulated kernel/HLE layer.

The exact primitive is **not yet proven**. The next instrumentation must record, during the empty interval, per-thread kernel wait kind/object/timeout plus signal/wake events:

- svc 0x18 `WaitSynchronization` object handles and timeout values
- svc 0x1C `WaitProcessWideKeyAtomic` key/mutex/timeout
- svc 0x1D `SignalProcessWideKey`
- svc 0x1A/0x1B arbitrate lock/unlock
- sleep SVCs and timeout expirations
- thread id, guest caller PC/LR, object identity, wait begin/end, result

This is the missing positive proof. Do **not** implement a memcpy/decompression optimization as the hole fix on the current evidence: main+0xbb57440 is indeed an internal memory-copy implementation and may be a valid general optimization target, but its activity is post-hole and therefore cannot explain the starvation.

## Materialization storm facts

The upload storm remains real and independently worth fixing:

- proof2 frame 1777: 519.4 MiB upload bytes, 134.57 ms upload time in one frame
- proof3 frame 1778+1779: 618.9 MiB combined upload bytes, 188.39 ms combined upload time
- gpuwatch confirms deswizzle/upload phases after the hole, with multiple parallel `tex-deswizzle` host threads active
- heavy cutscene GPU occupancy was previously verified near the full observed GPU budget, so pre-upload there has no safe headroom
- the intervening light window exists, but the earlier lead probe showed first-upload textures are not known more than ~1 frame ahead; naive prewarm/pre-materialization remains unsupported/dead unless asset discovery is changed

## What was changed so far

Committed and pushed to fork:

1. `6abb663022` — original hitch instrumentation: Darwin task-wide sampler, GPU phase watcher, frame attribution columns, fs timing, flexible frame trace
2. `3e40976` — `perf: bucket hitch sampler attribution`: 40 ms time-bucketed sampler output that separated hole-time inactivity from post-hole work

No gameplay/runtime behavior fix has been committed.

## Exact next implementation step

Add env-gated kernel synchronization tracing around `kernel.cpp` waits/wakes, then run one aligned arm. The trace must be dense enough to answer:

1. which thread is the graphics producer/main thread waiting on during t+0.448–1.119;
2. whether the dominant wait is finite-timeout vs infinite;
3. whether a matching signal/wake occurs before, during, or only after the empty interval;
4. whether the wakeup target object/key is consistent or whether this is a lost-wakeup/mis-keyed condition variable bug;
5. whether the empty interval ends because of timeout expiry rather than a signal.

Only after that positive proof should a fix be implemented. Candidate classes are kernel wake correctness, condition-variable/arbitrate semantics, sleep/timer scaling, or a deliberate game pacing wait — not texture upload scheduling and not memcpy acceleration.

## Honest residual at that stage (superseded — see final verdict below)

The deterministic half-second hole is **not fixed**. The materialization storm is **not fixed**. The investigation has however falsified the previously plausible CPU decode/copy explanation and narrowed the hole to a starvation/wait problem with strong direct evidence.

---

## Final verdict (2026-12-19) — hole root-caused, fixed, and verified

### Root cause

**Darwin `makecontext` zero-fills the entire fiber stack at creation.** Each recomp fiber carries a 64 MiB stack; on an M2 Pro the measured cost is ≈ 4.2 ms per fiber creation. The cutscene→gameplay transition creates on the order of 100 fibers on the thread that is also supposed to be producing graphics work — ≈ 420 ms of serialized page-touching, which *is* the hole almost to the millisecond (observed holes: 399–705 ms across runs, scaling with fiber count).

The mmap backing the stacks is anonymous and therefore already zero-fill-on-demand: the pre-zeroing is purely parasitic work. Linux `makecontext` does not pre-fault, which is why upstream never saw this.

### Why the wait-graph looked like a lost wakeup

Every detective dead-end is explained by this single cause. Thread 269 was observed waiting infinitely on a futex-like address (`0x…5e0df0`, expected value `0x10001`) for 408.94 ms until worker 263 finally wrote `1` and signalled. The kernel never lost a wakeup — **the workers had not been created yet** because their 64 MiB stacks were being zeroed one fiber at a time. NVN-internal hidden waits, hwait/gpuq/gsync paths: all falsified (zero activity during the hole). Nobody was producing work because the producer threads did not yet exist.

### The fix

Commit `8d87d6d` (`recomp/runtime/os/plat_linux.h`): on Darwin/arm64, initialize the `ucontext` directly instead of calling `makecontext`, reproducing the observed makecontext representation (`pc = 0`, `lr = entry`, `fp = stack top`, `sp = top−0x20` aligned, fiber pointer in `x19`). `RECOMP_SLOW_FIBER_MAKECONTEXT` retains the old path as a comparison fallback. Standalone oracle: 100 fiber creations **418 ms → 0.24 ms**.

### Verification measurements (aligned canon arms)

| run | hole window f1765–1805 | heavy f1900–2100 |
|---|---|---|
| pre-fix (earlier arms) | 399–705 ms deterministic hole at f1773/1790 | — |
| `hitch-fiberfix-20261219T150350Z` | **max interval 20.8 ms — hole gone** | gpu med 8.77 ms, interval med 16.53 ms |
| `hitch-fiberfix-aligned-20261219T150758Z` | hole proper eliminated; 133.8+167.4 ms at f1775–1776 = **materialization storm residual**, not the hole | gpu med 9.27 ms, interval med 16.60 ms |

No heavy-gameplay regression: the merge default-on win (60 fps floor) is intact.

### Entry-assembly correctness — verified in the shipping binary

The direct-init path passes the fiber pointer in `x19` (Darwin arm64 `setcontext` restores callee-saved x19–x28 and `ret`s through `lr`; it does not restore x0/x1, so argument registers cannot be used). `plat_fibre_depart_fast` must read `x19` before the compiler clobbers it. Disassembly of the shipped build (`recomp_main` @ `0x1274ed470`):

```
stp x29, x30, [sp, #-0x10]!   ; frame prologue — does not write x19
mov x29, sp                   ; frame setup — does not write x19
mov x8, x19                   ; first read — fiber pointer intact
ldr x9, [x8, #0x380]          ; fn
ldr x0, [x8, #0x388]          ; arg
blr x9
bl  plat_fin_fil
```

Correct as compiled. **Residual fragility:** this ordering is compiler-dependent — a future compiler/libc combination could theoretically use x19 in the prologue. Hardening candidates if the platform matrix grows: a naked-asm entry stub, or a one-time self-check fiber that verifies the pointer round-trips. Not a blocker; the current binary is verified.

### What remains unfixed

The **materialization storm** (519–619 MiB uploads + deswizzle over f1777–1779, ~130–190 ms hitching) is a separate, still-open defect — see storm facts above. The cutscene 26 ms steady-state is content-bound (PCF op count) and documented as intrinsic.
