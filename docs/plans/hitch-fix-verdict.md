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

## Honest residual

The deterministic half-second hole is **not fixed**. The materialization storm is **not fixed**. The investigation has however falsified the previously plausible CPU decode/copy explanation and narrowed the hole to a starvation/wait problem with strong direct evidence.
