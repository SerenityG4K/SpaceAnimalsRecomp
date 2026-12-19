# Shadow/big-depth pass fragmentation analysis

Date: 2026-12-18  
Worktree: `port/macos-arm64`, instrumented build at the commit introducing `RECOMP_PASSLOG`/`RECOMP_PASS_MERGE`  
Evidence run: `work/perf/runs/passdiag-20261219T000703Z` (`RECOMP_PASSLOG=1995`, canon.ks, 100 s, 1080)

## Question

Why do ~282 big-depth draws per heavy frame become ~272 GPU passes (near one encoder pass
per draw), and is that fragmentation imposed by the game's submission structure or by the
renderer? Companion to `docs/plans/shadow-cost-probe.md`, which measured the big-depth
system at ≈14.65 ms GPU/frame.

## Method

A diagnostic-only, default-off pass segment tracer (`RECOMP_PASSLOG=N`) was added to
`vk_render.cpp`. Every dynamic-rendering pass opened in the draw path emits one log line
when closed: frame, draws inside the pass, end cause, depth-target key/dimensions/format/
level/layer, color-target count. End causes are tagged at the call sites of
`end_render(int why)`:

| why | cause | call site |
|---|---|---|
| 1 | render-target key (`rtkey`) changed between draws | `vk_render.cpp:9123` |
| 2 | `need_vs_sync` — VS samples an image written as a target in the current epoch | `vk_render.cpp:9085` |
| 3 | game NVN barrier (`OpType::Barrier` → `vkr::barrier`) | `vk_render.cpp:10473` |
| 4 | compute dispatch | dispatch path |
| 5 | texture copy/clear | copy paths |
| 6 | Vulkan submission boundary (`submit_locked`) | `vk_render.cpp:7044` |
| 7 | first-use image initialization (`image_to_general`) | — |
| 8 | sampler translation publication | `bind_samp_id` |
| 9 | image destruction (`drop_images`) | — |
| 0 | other/untagged | — |

Frames 1995–2024 (30 consecutive heavy frames inside the mandated 1900–2100 window) were
captured. The pattern is identical in every frame — the numbers below are exact, not noisy.

## Frame anatomy (every heavy frame)

- **456 passes total per frame.**
- The big-depth system is **one contiguous run of 274 passes / 282 draws at the very start
  of the frame** (segments 122381..122654 in frame 2000), before the main-scene G-buffer
  passes.
- Every big-depth pass targets **the same single texture**: key `8000000000008300`,
  4096×4096, format 50 (D16_UNORM), level 0, layer 0, zero color targets. There is no
  per-cascade layer or target alternation within the frame — no ping-pong, no mip/layer
  switching.
- End causes inside the big-depth run: **272 × why=2 (`need_vs_sync`), 2 × why=3 (game
  NVN barrier)**. Zero rtkey changes, zero submission boundaries, zero copies/dispatches
  inside the run.
- Draws per big-depth pass: exactly 1 (one pass carries the depth clear, hence 274 passes
  for 282 draws + the zero-draw clear pass).
- The same `need_vs_sync` fragmentation — milder — also hits the main-scene 2193×918
  G-buffer passes later in the frame (1–7 draws per pass, mostly why=2). Out of scope here
  but the same defect class.

## (a) Game-imposed? — No

The game does **not** submit each cascade as separate small command lists in a way that
forces fragmentation, and does not switch render targets per draw:

- All 282 draws target the identical depth texture/view. The rtkey memcmp at
  `vk_render.cpp:9123` never fires inside the run — if the game alternated cascades or
  layers, it would.
- No Vulkan submission boundary (`why=6`) intersects the run: mid-frame `FenceSync`
  flushes happen outside it, so cross-submission merging is irrelevant here.
- The only game-visible synchronization inside the run is **2 NVN barriers per frame**
  (`OpType::Barrier` → `vkr::barrier`, `vk_render.cpp:10473`) — plausibly real cascade
  dependency points. Two barriers can split the run into at most 3 genuinely required
  passes, not 274.

## (b) Renderer-imposed — Yes, mechanism fully identified

The pass-per-draw fragmentation is a self-sustaining artifact of the renderer's
vertex-shader RAW-hazard guard:

1. The shadow depth vertex shaders have the shadow depth texture **itself** bound as a
   texture (vestigially or genuinely — either way the game never synchronizes per draw).
2. `note_tex` (`vk_render.cpp:9062-9076`) flags `need_vs_sync` for any VS-bound image with
   `im->rt_epoch == g.vs_rt_epoch` (`vk_render.cpp:9068`).
3. The hazard resolution ends the pass, emits a VS barrier and increments `g.vs_rt_epoch`
   (`vk_render.cpp:9085-9097`).
4. The pass immediately reopens on the same target, and the pass-begin path re-stamps
   `ds->rt_epoch = g.vs_rt_epoch` (`vk_render.cpp:9205`) with the fresh epoch.
5. The next draw binds the same texture, whose `rt_epoch` now equals the current epoch
   again — the condition re-fires. Every iteration re-establishes its own trigger:
   **the loop cannot settle**, producing exactly one pass per draw.

Proof that the hazard texture is the depth target itself: the trigger condition must be
re-established 272 times per frame, and the only images re-stamped every iteration are the
targets of the reopened pass — a single depth-only target. Any other texture's `rt_epoch`
would lag behind the sprinting epoch counter after one increment and the hazard would die.

Why this is renderer-invented rather than load-bearing: on the console there are no render
passes at all, and the game inserts no per-draw NVN barriers (only 2 per frame). It
therefore cannot depend on per-draw freshness of the data the VS samples — the end+barrier
the renderer invents for every draw buys semantic visibility nothing consumes.

## (c) Consolidation ceiling

If consecutive same-target draws within the run share one encoder, splitting only at the
two game NVN barriers (which are kept as real dependency points):

**274 big-depth passes → 3 passes** (1 initial + 2 barrier splits), a reduction of 271
passes per heavy frame — matching the 272-pass median reduction the skip-probe measured
almost exactly. Total frame passes would fall 456 → ~185.

A secondary observation for the cost model: each pass end currently also emits the
end-of-pass barrier set (1 memory barrier + up to 9 image barriers, `vk_render.cpp:3511+`)
and each reopen pays a tile reload of a
4096×4096 D16 target. Corrected 2026-12-19 (`docs/plans/agy-review-2026-12-19.md` §5): the
original text here attributed part of the cost to "GENERAL→optimal layout transitions" —
that is false under defaults, because `optimal_layouts = false` in `settings.h`, so render
targets stay in `VK_IMAGE_LAYOUT_GENERAL` throughout (GENERAL→GENERAL, no transition cost).
The ≈54 µs/pass cost implied by the probe's
14.65 ms / 272 passes is therefore attributable to the end-of-pass barrier set itself plus
the TBDR tile store/reload round trip on the 4096×4096 D16 target, not to layout transitions.

## Verdict

Fragmentation is **substantially renderer-imposed** (case b). Implementation of pass
consolidation is justified: suppress `need_vs_sync` when the hazard image is the depth
target of the depth-only draw itself, gated behind `RECOMP_PASS_MERGE=1` (default off).
Measurement and oracle verdict: `docs/plans/pass-merge-verdict.md`.
