# Brutal Sanity Check — Prefill, Starvation Math, and P2.1 Dynamic-Offset Device Loss

**Date:** 2026-12-18  
**Scope:** Read-only audit of `p2-1-verdict.md`, `long-horizon-metal-program.md`, `measurement-protocol.md`, `p0-first-heavy-trace-analysis.md`, `p0-scale-sweep-discriminator.md`, `p0-oracle-lanes.md`, `vk_render.cpp` (at `7499cb8`), and raw evidence under `work/perf/runs/` (`rs100`, `rs67`, `sq0rs100`, `prefillrs100`, `snapprefill`, `mutprefill`, `p21-contentkey-stats`, `p21-final-oracle`, `p21-dynamic-oracle`). Zero repo files modified.

---

## Bottom Line

**Your gut is right, and the situation is worse than both docs say:**

1. **The "2× prefill prize (16.66 ms, identical work)" is fake.** `prefill=1` did **not** run 454 real passes and just draw black from stale argument buffers. It produced **zero timestamps from frame 2 (`gpu_ms=0.00, gpu_frame=0` on boot's 12-pass frame)** and **106/106 all-zero RT PNGs + 10/10 all-zero swapchain PNGs**, including every shadow/depth buffer (`+FLT_MAX / -FLT_MAX`). The headline strategic conclusion in `long-horizon-metal-program.md` and `measurement-protocol.md` §4a-revised rests on a broken no-op run.
2. **`submit_call_ms = 31.4 ms` is almost certainly NOT 31 ms of CPU descriptor encoding — the program's own CSVs already falsify it.** It moves **1:1 with `gpu_ms`** across resolution (`rs100 → rs67`), stays **~30 ms** across an **8× pass jump** (`cutscene` vs `heavy`) and even on a **28-pass / 145-write** frame, and **trades off** against added CPU hashing inside a fixed ~33 ms ceiling. Both the earlier consult and P2's framing were aiming at a hypothesis that was never profiled on heavy frames.
3. **You have a real GPU-side ~33 ms problem (or Metal queue backpressure tracking a real 33 ms GPU frame) — not just a descriptor-encoding problem.** `ft_collect()` sums `ts[1] - ts[0]` *per command buffer*, so inter-CB CPU encode gaps **cannot** show up in `gpu_ms = 33.1 ms`. And you still have **zero** heavy-frame profiler captures (`sample1.txt`/`sample2.txt` are from 03:46 AM).
4. **The frame-399 device loss in `0b97067538` was investigated backwards.** Eight blind standalone probes were burned without capturing `MTLCommandBuffer.error` / `MVK_CONFIG_LOG_LEVEL=4` / `MTL_DEBUG_LAYER=1` / `VK_LAYER_KHRONOS_validation`, and the one "correctness concern" flagged in `p2-1-verdict.md:96` (ring-copy aliasing) is actually **false** on the code as written.

*(Self-correction on our earlier `/tmp/metal-consult.md`: before `rs100`/`sq0` existed, we inferred `OpType::FenceSync` coalescing and CPU encode bursts from a 10-draw boot log. Heavy-frame CSVs show `fence_flushes = 0` inside `nvn_execute` — the mid-frame submit is `Item::Fence` in `nvn_gpu.cpp:137` — and put the "31 ms CPU encode" model in serious doubt.)*

---

## 1. Punching Holes in the `prefill=1` "16.66 ms Proof"

### What the docs claim (`long-horizon-metal-program.md:11-12, 98`; `measurement-protocol.md:68-83`)
- *"Heavy intervals drop to 16.66 ms with identical workload (454 passes, 3,753 desc_writes, 2 submits). Real GPU work is plausibly ≤16 ms; the GPU was starving between encode bursts."*
- *"prefill produced exactly 1 capture (first submission's first RT) and it is uniformly black... The capture pipeline itself barely executes under prefill — subsequent submissions never produce capturable readbacks."*

### What the raw evidence actually shows

1. **The "1 capture" claim is factually false.**
   - `mutprefill-20261218T210904Z/oracle-verdict.json` records **`n_rt_captures: 106, n_sc_captures: 10`** (53 captures on f2050 + 53 on f2051 — **every** submission ran and completed its readback).
   - The `40 missing / 40 extra` keys in `lane_a` are **submission-index drift** (`s02..s10` shifted to `s07..s11` because `mutprefill` ran at 16.66 ms instead of 33.4 ms). Tellingly, `p21-dynamic-oracle` (which also ran at 16.66 ms after device loss!) produced the **exact same `40 missing / 40 extra` keys**. `s01_op3_rt0_f56_3840x2160` was only the one key whose label stayed aligned with the 30 fps golden.
2. **Every single pixel of every single capture is zero — including depth.**
   - Direct zlib scan of `mutprefill-20261218T210904Z/oracle/rt/*.png`: **106 / 106 PNGs are all-zero (`max == 0`), 0 non-zero**.
   - Direct zlib scan of `oracle/sc/*.png`: **10 / 10 swapchain PNGs are all-zero (`max == 0`)** (`1025` through `5125`).
   - All 18 depth captures in `mutprefill` (and `snapprefill`) print `min 1000000015047466219876688855040.000000 max -1000000015047466219876688855040.000000 (excluding 0 and 1)` — i.e., **zero non-{0,1} depth values anywhere, even on `1024x1024` shadow maps and `2580x1080` depth prepasses**. A depth-only shadow pass doesn't even read `g.texset` in many cases, yet wrote nothing.
3. **`gpu_ms` is `0.0000` (`gpu_frame = 0`) starting at frame 2 — not just heavy frames.**
   - `prefillrs100` `trace.csv`: frames `2, 3, 4, ..., 50, 100, 399, 1025, 2050, 6176` all report `gpu_ms = 0.0000, gpu_frame = 0`.
   - Under `ft_collect()` (`vk_render.cpp:3124-3137`), `g_ft_last_frame` only updates when `ts[1] > ts[0]`. Zero GPU timestamps ever succeeded even on the 12-pass boot frame.
4. **The CPU timing math under `prefill=1` contradicts "same work, just encoded earlier."**
   - `rs100` heavy (`[perf]` line 1304–1313): `FenceSync` = **5.00 ms** (mid-frame CB), `present submission` = **26.54 ms** (present CB), total **31.54 ms**; `nvn_execute` non-submit = `6.74 − 5.00 = 1.74 ms`.
   - `prefillrs100` heavy (`[perf]` line 1490–1497): `FenceSync` (which wraps `vkEndCommandBuffer()` + `vkQueueSubmit()`) = **2.09 ms**, `submission` = **0.01 ms**, `commands` (`nvn_execute`) = **3.68 ms**, and `present` = **12.90 ms**. Since the frame interval is `16.64 ms` (`16.64 − 3.68 = 12.96 ms`) and the game thread's `acquire` simultaneously sleeps `12.54 ms` on the virtual vblank (`nvn_gpu.cpp:198, 405`), nearly all of that `12.90 ms` inside `Item::Present` is the virtual-vblank sleep — leaving **< 0.5 ms** for the entire present CB's `vkEndCommandBuffer()` + `vkQueueSubmit()` + blit!
   - In `MVKCommandBuffer::end()` (`MVKCommandBuffer.mm`), `prefill=1` (`DEFERRED_ENCODING`) calls `checkDeferredEncoding()`, allocating a **disconnected local `MVKCommandEncodingContext`** and encoding outside `MVKQueue`. Worse, **both `vkEndCommandBuffer(g.cb)` calls in `vk_render.cpp` (lines `7046` and `11254`) ignore the return value!** (No `check_vk()`.) If encoding fails or drops draws, or emits invalid/empty command buffers, you get zero warning — just `gpu_ms = 0`, 106 black PNGs, and a fake 60 fps lock on the virtual vblank pacer.
5. **Even `measurement-protocol.md` hazard #5 waves this away casually** (*"GPU timestamps do not survive prefilled command buffers"*). Maybe — *or* the command buffers aren't executing valid GPU work at all. You have zero proof it's the former and overwhelming evidence of the latter.

**Verdict:** Throw out `prefill=1` as a performance proof point. It proves **nothing** about real GPU frame time or what P2 unlocks.

---

## 2. Punching Holes in the "31 ms CPU Encode / Starvation" Math

Look at the existing CSV numbers side by side — **every single row contradicts `submit_call_ms = 31 ms of CPU descriptor encoding`:**

| Run / Segment | `passes` | `desc_allocs` | `desc_writes` | `submit_call_ms` | `gpu_ms` | `interval_ms` |
|---|---:|---:|---:|---:|---:|---:|
| `rs100` title (f1000–1050) | 27 | 55 | 121 | **0.90** | **9.29** | 16.71 |
| `p21-final-oracle` f408 (3D load) | **28** | 61 | **145** | **29.86** | *(26.94 f407)* | 30.50 |
| `rs100` cutscene (n=106) | **~55** | 611 | 2,347 | **30.56** | **31.01** | 32.30 |
| `rs100` heavy (n=2034) | **454** | 852 | 3,753 | **31.43** | **33.13** | 33.38 |
| `rs67` heavy (n=2223) | 455 | 853 | 3,755 | **29.23** (×0.930) | **30.87** (×0.932) | 31.16 (×0.933) |
| `sq0rs100` cutscene (n=104) | ~55 | 613 | 2,353 | **0.00** | **31.27** | 31.30 |
| `sq0rs100` heavy (n=2013) | 454 | 852 | 3,753 | **0.00** | **33.10** | 33.41 |
| `p21-contentkey` heavy (f1900–2100) | 458 | 814 | 3,659 | **28.39** | **32.36** | 32.51 |

### Four fatal contradictions in the current narrative

1. **8× more passes and +60% more writes added only +0.87 ms (+2.8%) to `submit_call_ms`.**
   - `cutscene` (~55 passes, 2,347 writes, 611 allocs): `sub = 30.56 ms`.
   - `heavy` (454 passes, 3,753 writes, 852 allocs): `sub = 31.43 ms`.
   - Worse: `p21-final-oracle` **frame 408** (28 passes, 61 allocs, 145 writes) hit **`sub = 29.86 ms`**! You cannot claim 31 ms is proportional to `desc_writes`/`passes` when 145 writes and 3,753 writes hit the exact same ~30 ms wall.
2. **Resolution (`rs100 → rs67`) moved `submit_call_ms` by the EXACT same milliseconds as `gpu_ms`.**
   - `Δ interval_ms = 33.38 − 31.16 = −2.22 ms` (×0.933)
   - `Δ gpu_ms      = 33.13 − 30.87 = −2.26 ms` (×0.932)
   - `Δ submit_call = 31.43 − 29.23 = −2.20 ms` (×0.930)
   - Passes (`454` vs `455`), allocs (`852` vs `853`), and writes (`3,753` vs `3,755`) were **identical**. `p0-scale-sweep-discriminator.md:13` literally printed `submit_call_ms ratio 0.93` next to `fragment-bound expectation: ≈1.0` and walked straight past it! Changing render scale cannot shave 2.20 ms off CPU descriptor encoding — **it shaves 2.20 ms off a wait/backpressure that tracks GPU frame time.**
3. **Adding ~2 ms of CPU hashing *shrank* `submit_call_ms` by ~2–3 ms inside the fixed ~33 ms frame.**
   - `rs100`: `med(int − sub) = 1.96 ms`, `med(gpu − sub) = 1.68 ms`, `int = 33.38`, `gpu = 33.13`.
   - `p21-contentkey`: `med(int − sub) = 3.96 ms`, `med(gpu − sub) = 3.71 ms`, `int = 32.51`, `gpu = 32.36`.
   - If `submit_call_ms` were fixed CPU encode work inside `vkQueueSubmit`, adding 2 ms of hashing *outside* `vkQueueSubmit` would **raise `interval_ms` by +2 ms** and leave `sub` unchanged. Instead, `sub` **dropped** to absorb it! That is the textbook signature of **blocking/backpressure pacing to a ~33 ms GPU/queue ceiling**.
4. **`gpu_ms = 33.1 ms` mathematically *cannot* include inter-CB CPU gaps.**
   - `ft_collect()` (`vk_render.cpp:3133`) computes `F.sum += (ts[1] - ts[0]) * ts_period * 1e-6` **per command buffer**, not `end_of_present_CB − start_of_midframe_CB`.
   - In `sq0rs100`, `gpu_thread` is only busy **1.79 ms/frame**, `submit_call_ms = 0.00 ms`, `syncs awaited = 63.76 ms/frame` (3 syncs/frame — the GPU pipeline is *full*, not starving!), yet **`gpu_ms = 33.10 ms`** and **`interval_ms = 33.41 ms`**.
   - **What is the GPU actually doing for 33.1 ms?** Look at `rs100` cutscene (`47–55` passes, `gpu_ms = 31.01 ms`) AND `p21-contentkey` f409 (`38` passes, `gpu_ms = 35.38 ms`)! That kills the simplistic "454 passes × barrier drain" theory too! Something fixed-resolution (or a GPU-side stall, `4096x4096`/`8192x4096` shadow, 3D volume/compute, `barrier_all()`, Metal `MTLResidencySet`/AGX commit throttling, or **real thermal/clock throttling**) is costing **~30–33 ms** even at **38–55 passes** — and **nobody has actually checked `RECOMP_GPU_PROFILE` or taken a Metal System Trace / Instruments GPU trace on frames 1900–2100!**

### What *actually* blocks inside `vkQueueSubmit`?
In upstream `MVKQueue.mm`, `MVKQueueCommandBufferSubmission::execute()` does **not** call `waitUntilCompleted`. So one of two things must be checked directly with a 10-second `sample <pid>` during heavy frames (f1900–2100) — **not guessed from CSV correlations**:
- **Most likely:** Metal/IOGPU kernel backpressure inside `[mtlCmdBuff commit]` or `getMTLCommandBuffer` (macOS queue-depth throttling while the GPU is saturated at ~33 ms/frame across `max_in_flight = 3`), OR MoltenVK semaphore/fence/pool waiting. Notice `r(submit_call_ms, gpu_ms) = 0.460` vs `r(submit_call_ms, desc_writes) = 0.449`, `r(gpu_ms, desc_writes) = 0.644`, `r(submit, passes) = 0.293` across 2,032 heavy frames — `desc_writes` correlates *more strongly* with `gpu_ms` than with `submit_call_ms` (both track scene heaviness)!
- **Still possible (partially):** Real CPU encoding inside `MVKCommandEncoder::encode()` + `syncFences` — **but** if it were 31 ms of pure CPU encode, `rs100 → rs67` could not drop `submit_call_ms` by 2.20 ms and `p21-contentkey` could not shrink `submit_call_ms` by ~2–3 ms while keeping `interval_ms` flat!

### Also: `p21-contentkey` / `draw` CPU cost is tiny
In `rs100` heavy (`[perf]` line 1331), *all* CPU work inside `draw_verrouille` is **`1.3 ms/frame`**, of which `descriptors` is **`0.43 ms/frame`**. Calling the bank-set cache "the critical path to unlock 2× fps" without first proving whether `vkQueueSubmit` is CPU-bound or GPU-backpressure-bound is putting the cart three miles ahead of the horse.

### Doc hygiene bug worth noting
- `long-horizon-metal-program.md:57` correctly demotes `OpType::FenceSync` coalescing (`fence_flushes = 0` in heavy gameplay — `submits_midframe = 1` comes from `Item::Fence` in `nvn_gpu.cpp:137`, not `OpType::FenceSync`), **yet lines 65 and 103 of the exact same doc still tell you to implement FenceSync coalescing as #1.**

---

## 3. Harsh Check of the Frame-399 Device Loss (`0b97067538`)

### What the log actually shows (`p21-dynamic-oracle-20261218T221807Z/recomp_run.log:871-880`)
```
[13.137] CopyBufferToTexture -> 512x512x128 fmt 77 level 0 layer 0
[13.148] promoted 4096x11264 fmt 1 to STORAGE_BIT (was_init=1, frame 396)
[13.153..13.193] import #3..#8 (210 MB total in 8 windows, flags 0x64)
[13.312] DEVICE LOST (reuse of a slot, frame 399); shaders in the batch (* = never completed before):
```
- **Timeline:** Frame **396** is the very first 3D title frame (`passes` jumps `12 → 37`, `gpu_ms` jumps `2.2 → 17.21 ms`). **Frame 399 is exactly 3 frames later** (`NSLOT = 6` submits = 3 frames with 2 submits/frame). Wait: `reuse of a slot` at `vk_render.cpp:3290` waited on slot `(g.slot+1) % 6` = **frame 396's submission**, and received `VK_ERROR_DEVICE_LOST`. (Notice `f399` itself spent **89.69 ms** inside `submit_call_ms` — consistent with a Metal GPU hang/timeout/recovery firing right on that transition!)
- **The batch shader list is empty** and `report_lost()` (`vk_render.cpp:2519`) printed nothing because `checkpoints`/`device_fault` are off on macOS — **you literally threw away the actual Metal `NSError` (`GPU Address Fault` vs `Invalid Resource` vs `Timeout` vs `MTLCommandBufferErrorDomain`).**

### Corrections & blind spots in `p2-1-verdict.md`

1. **The "ring-copy aliasing" concern (`p2-1-verdict.md:96`) is FALSE for `bank < 31`.**
   - In `vk_render.cpp:9624-9665` and `2082-2101`, `bank 2`, `bank 0x18`, fog-patch copy (`bank 6`), FOV-patch copy (`bank 7`), and misaligned/over-4GiB copies (`bank_from_guest`) all allocate a fresh `off` in `g.ring`, set `bi = {g.ring, off, range}`, and then lines `9662-9665` copy `dynoff[si][bank] = (uint32_t)bi.offset; bi.offset = 0;`.
   - Every draw supplies its own `off` via `pDynamicOffsets`, so two ring copies with the same `range` share `{g.ring, 0, range}` **safely without aliasing**. (The only exception would be `bank >= BANK_UBOS`, i.e., debug SSBO binding 31.)
   - Stop spending brainpower on a non-bug — *unless* `bi.offset + bi.range` overflows `g.ring` (unlikely here: `ring_peak` was `0.1 MB` of `16 MB`) or `ring_take` returns a non-aligned offset (it aligns to 256, and `ubo_align` is 16).
2. **Your 8 standalone probes missed the exact conditions that actually appear at frame 396.**
   - **No `fs == nullptr` (0-write!) dynamic descriptor set:** Depth-only/shadow passes start at frame 396. When `fs == nullptr` (`vk_render.cpp:9522-9529`), `sets[1]` can be a freshly allocated, **completely unwritten** `PARTIALLY_BOUND` `UNIFORM_BUFFER_DYNAMIC` set bound with **31 zero dynamic offsets** alongside populated `set 0` and `g.texset`! Your sparse probe only tested `{2,4,5,6,7}` (`p2-1-verdict.md:85`).
   - **No `g.texset` (`UpdateAfterBind`, 212,992 slots) mixed with dynamic bank sets** in the same pipeline layout and `vkCmdBindDescriptorSets` call.
   - **No 6-slot `vkResetDescriptorPool` ring** or partial-range rebinds (`firstSet=1, count=1` via `bind_desc_tracked` while `set 0` stays bound!).
   - **No `dispatch()` with `bank 0` (`B0 = 0x1000`, `GTAB` BDA raw pointers) pointing into freshly imported `210 MB` `VK_EXT_external_memory_host` pools** (`f396` literally promotes `4096x11264` to `STORAGE_BIT` and runs imports `#3–#8` right before the crash!).
   - **No `VK_LAYER_KHRONOS_validation`, no `MTL_DEBUG_LAYER=1`, no `MVK_CONFIG_LOG_LEVEL=4`!** Standalone probes without validation on the failing app are guesswork.
3. **You didn't even verify reproducibility** (single run of `0b97067538`!). Running `0b97067538` once with `MVK_CONFIG_LOG_LEVEL=4` + `MTL_DEBUG_LAYER=1` (plus capturing stderr to a file!) costs zero arm budget and takes ~30 seconds to reach frame 400.

*(Also minor bug spotted in `0b97067538`: `vk_render.cpp:2089` checks `o <= 0xffffffffull`, fine — wait, it doesn't check `o % g.ubo_align == 0` when `g.ring` wraps? No, `ring_take` aligns to 256. And check `bind_desc_tracked` lines 132–135: clean. One subtle check for MoltenVK: in `MVKDescriptorSet.mm`, `BufferAuxSize` stores `range` in `meta.buffer`, and `dynamicOffset` is added at bind time — test `offset + range` near the end of an imported `MTLBuffer`, AND test a **0-write** set 1, AND test `firstSet = 1` partial rebind with dynamic offsets!)*

---

## 4. What I Would Actually Do Next (Strict Order, Zero Speculation)

Stop coding optimizations and stop burning blind oracle/probe runs until steps 1–2 give you ground truth (total time: **< 2 hours**):

1. **Run `sample <pid> 5` (and/or Xcode Instruments Time Profiler + Metal System Trace) on `rs100` during heavy frames `1900–2100` (and `cutscene` `1302–1401`).**
   - This settles the #1 question in the entire program in 5 minutes: **what stack frame owns the 31 ms inside `vkQueueSubmit`?** Is `gpu_thread` spinning/encoding inside `MVKCommandEncoder::encode()` + `MTLArgumentEncoder` + `MTLResidencySet`, OR sleeping in the kernel inside `[mtlCmdBuff commit]` / IOGPU command-queue backpressure waiting on a genuinely busy 33 ms GPU?
   - Simultaneously capture **`RECOMP_GPU_PROFILE=2000`** (and `1350` for cutscene!) so you see **which exact passes / shaders / dispatches / copies** sum to `31–33 ms` of `gpu_ms`! (If `gpu_ms` in cutscene with 47 passes is really 31 ms, a single pass or barrier/shadow/fog shader will jump straight off the screen!)
2. **Instrument `vk_render.cpp` properly (small, safe patch):**
   - Check return value of `vkEndCommandBuffer(g.cb)` at lines `7046` and `11254` (log any non-`VK_SUCCESS`!).
   - Run `0b97067538` once to frame 420 with **`MVK_CONFIG_LOG_LEVEL=4` + `MTL_DEBUG_LAYER=1` + stderr redirected** (and `VK_LAYER_KHRONOS_validation` if installed) — get the actual Metal `NSError` / validation message for the frame-399 device loss instead of writing probe #9. (If it stops reproducing, you know it's a race/timing bug in imports or `MTLResidencySet`.)
   - Split CSV `submit_call_ms` into **`end_cb_ms`** vs **`queue_submit_mid_ms`** vs **`queue_submit_pres_ms`**, and add **`MVK_CONFIG_PERFORMANCE_TRACKING=1` + `MVK_CONFIG_PERFORMANCE_LOGGING_FRAME_COUNT=120`** (MoltenVK's built-in tracker separates `encodeCommandBuffer`, `commitCommandBuffer`, `waitSubmitCommandBuffers`, and `MTLCommandBuffer` GPU execution time!).
3. **Update the docs to stop steering off a mirage:**
   - Retract `long-horizon-metal-program.md:11-12, 98` and `measurement-protocol.md:68-83` (prefill `16.66 ms` = invalid black no-op; `mutprefill` wrote 106/106 all-zero RT captures, not 1).
   - Retract `p2-1-verdict.md:96` (ring-copy aliasing for `bank < 31` is false).
   - Remove the stale FenceSync `#1` lines from `long-horizon-metal-program.md:65, 103`.
4. **Branch on what step 1 actually prints (don't pre-commit!):**
   - **If `sample` shows ~25+ ms inside `MVKCommandEncoder::encode()` (actual CPU burn):** *then* finish fixing `0b97067538` (using step 2's real `NSError`), test **KosmicKrisp** (1–2 days — real Metal 4 encoding without rewriting `vk_render.cpp`), and gate direct NVN → Metal 4 on remaining encode ms.
   - **If `sample` shows `gpu_thread` blocked in IOGPU/Metal commit (GPU/queue backpressure) and `RECOMP_GPU_PROFILE` shows real ~31–33 ms GPU passes:** **stop chasing descriptor caches immediately** — P2.1 won't buy you 60 fps! Attack the top GPU passes from `RECOMP_GPU_PROFILE` (plus `end_render()` / `barrier_all()` scoping, `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` lossless compression, `Discard*` → `DONT_CARE`, shadow atlas/volumetric fog/compute cost, and KosmicKrisp's Metal 4 backend).
   - **Only test `prefill` again if MoltenVK can actually pass `vkEndCommandBuffer` + produce non-zero depth/color pixels** (which requires removing `UpdateAfterBind` first, since MoltenVK explicitly does not support `prefill != 0` with `UpdateAfterBind`).
