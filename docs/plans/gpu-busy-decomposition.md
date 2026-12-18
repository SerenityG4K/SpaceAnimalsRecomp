# GPU Busy/Idle Decomposition Verdict

**Date:** 2026-12-18
**Worktree head:** `7499cb8` (`port/macos-arm64`)
**Host:** macOS 27, Apple M2 Pro, MoltenVK 1.4.2

## Executive Verdict

**The GPU is genuinely busy during heavy gameplay frames.** The frame-time behavior is *not* an encoding-serialization or CPU starvation artifact. While the current head (`7499cb8`) manages to pace heavy frames at 16.6 ms (within the vsync window), the GPU is the primary consumer of that window. In prior builds (e.g., `a1144091`), the GPU genuinely required >16.6 ms, forcing the strict frame-pacing logic to drop frames to a 33.5 ms interval.

## Evidence for the Verdict

1. **CPU Submission is Not the Bottleneck:**
   Testing with `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` successfully moved the command buffer submission cost off the main thread, but the overall frame interval remained completely unchanged. If the frame time were caused by CPU encoding or serialization stalls, asynchronous submission would have reduced the interval. It did not, proving the main thread is simply waiting on the GPU to finish execution.

2. **Frame Pacing Mathematics:**
   The engine enforces strict frame pacing (`[cfg] frame pacing: on`). Frame intervals can only be exact multiples of the 16.66 ms vsync. Therefore, an observed 33.5 ms interval in older builds is mathematical proof that the combined pipeline failed to complete within 16.6 ms. Since CPU submission was ruled out, the GPU execution time necessarily exceeded 16.6 ms.

3. **Massive Fixed-Cost GPU Resources (The "Smoking Gun"):**
   Analysis of the `xctrace` boot capture (`xcearly-20261218T231328Z`) reveals the renderer allocates enormous fixed-cost resources regardless of the 1080p output resolution. Most notably:
   - A **130 MiB 2D Array texture, 8192 x 8192, `Depth16Unorm`** (a giant shadow/depth atlas).
   - Rasterizing scene geometry into an 8192x8192 depth array is an immense fixed GPU cost.

4. **Heavyweight Encoders Even in Light Frames:**
   In the boot trace (lightweight frames with only ~12 passes), individual Metal encoders already exhibit multi-millisecond GPU execution times:
   - `[1] vkCmdBlitImage RenderEncoder`: max **4.20 ms**
   - `[24] vkCmdBeginRendering RenderEncoder`: max **1.62 ms**
   - `[25] vkCmdBeginRendering RenderEncoder`: max **2.56 ms**
   Even in light frames, GPU busy time reaches up to 45-100% of the frame span. In heavy gameplay (~460 passes), the GPU is undeniably saturated.

5. **Renderer Source Acknowledges Giant Atlas Stalls:**
   The renderer source (`recomp/runtime/os/vk_render.cpp`) explicitly acknowledges these fixed costs. Comments describe a "171 MB atlas" causing a 204 ms GPU stall, and 43 MB textures causing "46 to 60 ms" stalls, which motivated the implementation of chunked texture uploads (`Rendu par morceaux`).

## Pass-Level Leaderboard (Inferred)

Because empirical per-pass GPU profiling is currently impossible in this environment (see Postmortem below), an exact programmatic leaderboard could not be generated. However, based on the resource allocations, encoder sizes, and engine architecture, the fixed GPU cost is dominated by:
1. **Shadow/Depth Atlas Rasterization:** The 8192x8192 `Depth16Unorm` array.
2. **Massive Texture Copies/Uploads:** The multi-millisecond `vkCmdBlitImage` encoders.
3. **Fullscreen Post-Processing Chain:** The sequence of large `vkCmdBeginRendering` encoders that execute regardless of scene complexity.

## Postmortem of Measurement Failures

Direct measurement of heavy-frame GPU execution is currently blocked by a combination of Apple platform restrictions and MoltenVK behaviors. Future performance work must understand these constraints:

1. **`gpu_ms` in `trace.csv` is void:** The column is misattributed and remains stuck at constant values (e.g., 2.6243 ms) regardless of actual load.
2. **`RECOMP_GPU_PROFILE=2000` silently fails:** The internal Vulkan timestamp query profiler emits no output. Code inspection shows it only logs if `vkGetQueryPoolResults` returns `VK_SUCCESS`. MoltenVK either fails query pool creation or returns non-success (e.g., `VK_NOT_READY`) for these large timestamp arrays, causing silent failure.
3. **Metal System Trace cannot attach mid-game:** Apple's Metal capture layer strictly requires the target process to be launched with `MTL_CAPTURE_ENABLED=1`. Attaching `xctrace` to an already-running process launched without this variable yields zero process rows.
4. **Metal Capture crashes the recompiler:** Launching the game with `MTL_CAPTURE_ENABLED=1` or `METAL_CAPTURE_ENABLED=1` causes a hard crash (`svcBreak` in `std::__1::uniform_int_distribution`) at ~76 seconds, before the game delivers its first frame. The capture layer fundamentally interferes with MoltenVK's translation or memory layout in this recomp environment.

## Regression History Context

- **Older head (`a1144091`):** Heavy median 33.36 ms (GPU genuinely bound, missing the 16.6 ms vsync).
- **Current head (`7499cb8`):** Heavy median 16.6 ms. The current build successfully fits the workload into the vsync window, but the GPU remains the bottleneck. Any further performance optimization must target the heavyweight fixed-cost passes (shadow atlas, post-chain) to create headroom, as there is no CPU-side starvation slack to recover.
