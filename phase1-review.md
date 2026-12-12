# Phase 1 Contrarian Design Review: Exact-Resolution Virtual Display

**Target docs:** `docs/plans/2026-12-11-exact-resolution-design.md`, `agy-phase1-request.txt`
**Scope:** Read-only forensic audit against the live worktree (`hle_gfx.cpp`, `present.cpp`, `vk_render.cpp`, `svc_fs.cpp`, `menu.cpp`, `settings.h`, `settings.cpp`, `settings_ecrire.cpp`, `dlss.cpp`, `fsr.cpp`, `launcher/lanceur.cpp`, `launcher/dessin.cpp`, `DARWIN-DEFERRED.md`, `recomp/verif/test_darwin_*.py`, and runtime logs `recomp/build/full/recomp_run.log` & `boot-final.log`).

**Overall verdict: DO NOT BUILD AS DESIGNED.**
There are **two showstopper architectural defects** (HiDPI points-vs-pixels capping breaks 4K on every Retina Mac and scaled Windows 4K panel; keeping `vi_max_resolution` gated on wide shape silently clamps every non-table `<= 16:9` exact/auto resolution back down), **four high-severity design/spec failures** (disproved equivalence claim, `WxH` unbounded aspect/launcher corruption/F1 clobber, misdiagnosed swapchain downscale + windowed oversampling, broken even-rounding bounds & odd/non-multiple-of-4 heights), plus multiple edge-case and documentation drift bugs.

---

## Executive Verdicts (Worst First)

1. **[CRITICAL — MISSED / BREAKS GOAL #3] HiDPI points vs backing pixels (`gfx_screen_size()`):** `present.cpp` returns **logical points**, while the host Vulkan swapchain (`SDL_WINDOW_HIGH_PIXEL_DENSITY` / Windows DPI-aware `caps.currentExtent`) is **already in backing pixels**. Capping against points crushes explicit `2160p (4K)` picks to `1080p` on macOS 4K Retina (2x) and `1440p` on Windows 4K (150%) and 5K Studio Displays, and crushes `1080p` to `1512×850` on a 14" MacBook Pro. `DARWIN-DEFERRED.md`'s claim ("Revisit if the present path moves to backing pixels") is factually false — the present path is already in backing pixels.
2. **[CRITICAL — ASSUMPTIONS #10 & #5] `vi_max_resolution` narrow path silently breaks both `auto+auto` and exact `WxH` for every non-table `<= 16:9` resolution:** Because `wide_display()` conflates "wide camera" (`w/h > 16/9 + 0.01`) with "suppress `vi_max_resolution` clamp (`0xC72`)", any non-table `<= 16:9` size (`1366×768`, `1600×900`, `2048×1152`, `2880×1620`, `3200×1800`, `5120×2880`, `1920×1200`, `2560×1600`, `1280×800`, `1600×1200`) returns `wide = false`, causing `vi_max_resolution` to succeed with a lower snapped-down `display_mode()`. The engine then min-clamps it right back down to the table — and per-component distorts `1600×1200` into `1600×1080` (40:27). Even `resolution_oversample = true` cannot oversample 16:9 past 4K (`5120×2880` gets clamped to `3840×2160`).
3. **[HIGH — ASSUMPTION #8] Exact `WxH` (`240..8192`) + menu/launcher round-trip is broken in five places:** (a) No aspect-ratio guard or post-cap minimum allows `8192×240` (34:1) and `240×8192` → fit-capped to **`42×1440`** (`22×720` on 720p!), blowing past the `4:1` camera cap and `< 32px` DLSS/FSR floors; (b) `s == 1` skips even-rounding, passing odd `W`/`H` (`1921×1081`) straight to the engine; (c) `launcher/lanceur.cpp:661` parses `"3440x1440"` with `atoi()` as **`3440`** and rewrites invalid `resolution = 3440` to `recomp.ini`; (d) F1 menu displays `3840×1600` as `"1440p"`, destroys it on a Right→Left revert tap (`g_cles` never clears, `1440 != 1600`), and lets hidden `resolution_w = 3440` silently override F1 `aspect_ratio = 16:9`; (e) `long resolution_w` mismatches `int resolution`, startup log omits `resolution_w`, and `settings_lignes` emitting `resolution_oversample` is dead code.
4. **[HIGH — ASSUMPTION #5] Equivalence claim is mathematically FALSE + design doc contradicts its own tests:** Pre-feature valid input **`aspect_ratio = 59:33`** (`1.78788 > 16/9 + 0.01`) disagrees at **1080p** (`dw = 1930`: old `true`, new `1930/1080 = 1.78704` → `false`) and **1440p** (`dw = 2574`: old `true`, new `2574/1440 = 1.7875` → `false`), leaving `vi_list_displays` widened while `vi_max_resolution` clamps it back. Meanwhile, design doc Step 5 still specifies the old table-width predicate while the uncommitted test `test_darwin_wide_display.py:476` forbids it.
5. **[HIGH — ASSUMPTION #9] Downscale mechanism is misdiagnosed, and windowed mode STILL oversamples by 2.25×:** There is **no `5160×2160` host Vulkan swapchain** and **macOS does not downscale it** (`recomp_run.log:653,776` proves the host swapchain is always `3440×1440` in borderless; the game's internal NVN RTs are `5160×2160` and `vk_render.cpp::present()` downscales via single-tap `VK_FILTER_LINEAR`). The ~2.25× GPU/VRAM perf cliff is real, **but** capping to the panel still leaves windowed mode (`2293×960` via `present.cpp:727`) oversampling `3440×1440` by 2.25× AND still triggers the 1px bottom black bar (`959/960`).
6. **[HIGH — ASSUMPTION #6] "At most 1px shape error" is false, `lround` violates "never exceed N", and odd / `2 mod 4` heights are unverified in the engine:** On odd-dimensioned panels (MacBook Pro 16" `1728×1117`, MBP 14" `1800×1169`, 3440×1440@150% `2293×960`), `lround(v/2)*2` rounds **above** `N`; floor-to-even gives up to `< 2px` per axis (up to `1 + r` ≈ 5px horizontal shape error at 4:1 when axes round oppositely); `s == 1` (`auto+auto` / `WxH`) skips even-rounding completely; and arbitrary even heights like `822` or `850` (`2 mod 4`) produce **odd half-res heights** (`411`, `425`) unlike every pre-feature height (`{720,1080,1440,2160}` are all multiples of 8).
7. **[MEDIUM-HIGH — ASSUMPTION #3] `auto+auto` bypasses the `4:1` aspect clamp, fails on non-table 16:9, and skips even-rounding:** Setting `S = N` directly on `5760×1080` (5.33:1) defeats commit `3c9de70`'s `4:1` safety clamp; on `1366×768`/`1600×900`/`3200×1800`/`5120×2880` it gets silently undone by `vi_max_resolution`; on odd-width screens (`2293×960`) it hands an odd width to the engine.
8. **[MEDIUM — ASSUMPTION #1] Cap intent is right, but silent-no-op F1 UX is confusing:** Offering `Auto`, `1440p`, and `2160p (4K)` in F1 with `"at the next launch"` amber restart prompts when all three silently resolve to `3440×1440` (with zero live display of the effective resolution) looks broken to the user.
9. **[MEDIUM — ASSUMPTION #4] Taller-than-16:9 deferral is sensible for Ver+ aspect, but leaves every MacBook blurry and breaks 16:10 `WxH`:** Every modern MacBook is taller than 16:9 (`1512×982`, `1728×1117` points; `3024×1964`, `3456×2234` physical). Keeping the table path forces 720p/1440p snap instead of exact 16:9 letterboxed fit (`3024×1700` physical), while `2560×1600` `WxH` is accepted by the parser and then silently truncated to `2560×1440`.
10. **[MEDIUM — ASSUMPTION #7] Hidden escape hatch is over-wired as user INI boilerplate and acts as a crutch for Finding #1:** Auto-migrating `resolution_oversample = false` into every user's `recomp.ini` (and dead-emitting it in `settings_lignes`) is clutter once the HiDPI cap bug is fixed; keep it env-only or optional-INI-only (no migration spam), and note it doesn't even work past 4K for 16:9 today.
11. **[LOW-MEDIUM — ASSUMPTION #2] Fit-inside uniform scale is the right geometry (not per-component clamp), with two caveats:** (a) On 43:18 panels, 16:9 is **pillarboxed**, not letterboxed; (b) wide picks like `32:9` on `1280×720` or `1920×1080` shrink virtual height to `360px`–`540px` (untested in this Switch 2 engine, especially combined with `render_scale = 67%` → `241px`).
12. **[MISSED — MEDIUM TO HIGH] Additional unaddressed landmines:** Multi-monitor laptop+external regression (primary-display cap crushes explicit resolution picks on a larger secondary display); off-main-thread SDL3 Cocoa display calls in `present.cpp:803-806`; headless `gfx_screen_size` returning `1920×1080` (making the `0×0` skip-cap test dead in production); `RECOMP_DPI=0` div-by-zero (`present.cpp:808`); `nvnWindowInitialize` still opening `3840×2160`-derived window on narrow exact/capped sizes; and broken verification logging (`display_mode()` logs the uncapped table size, `wide_display()` only logs `"widened"` when `dw != kDisplayW[mode]`).

---

## Detailed Verdicts on Assumptions 1–10

### Assumption 1 — *User intent: never render more pixels than the panel shows*
**Verdict: PARTIALLY RIGHT on semantics, FLAWED on UX & definition of "panel".**
- The owner's second quote (*"make it more intelligent such that the exact resolution is used so we avoid oversampling"*) does clearly commit to avoiding oversampling rather than wanting supersampling.
- **Where it goes wrong:**
  1. It equates "what the panel shows" with `gfx_screen_size()` (points), which on Retina/HiDPI panels is **half** the pixels the panel actually shows (see Missed #1).
  2. In F1 (`recomp/runtime/os/menu.cpp:401-404, 483, 951`), `Auto (screen)`, `1440p`, and `2160p (4K)` remain selectable on a `3440×1440` panel, and changing between them lights up the amber `"at the next launch"` restart banner even though all three resolve to the exact same `3440×1440` render. A player who selects `2160p (4K)`, restarts, and sees zero change (with no effective `WxH` shown in the menu) will assume the option is broken. At minimum, display the effective launch size (or annotate capped entries in `tx_res` / help note).

### Assumption 2 — *Fit-inside uniform scale beats per-component clamp*
**Verdict: SOUND CORE CHOICE, FLAWED AT LOW-HEIGHT EXTREMES (and terminology slip).**
- Uniform fit-inside strictly beats per-component clamp: clamping `3840×2160` (16:9) per-axis to `3440×1440` would silently distort the user's requested 16:9 shape into `43:18` and even flip the Hor+ camera on. (Minor doc fix: 16:9 on a 43:18 panel is **pillarboxed**, not letterboxed.)
- **Two real caveats:**
  1. Legal F1 combinations can now shrink the virtual display **far below 720p**: `aspect = 32:9` + any resolution on `1920×1080` → `1920×540`; on `1280×720` → `1280×360`; on a 14" MacBook Pro (`1512×982` points) → `1512×426`. With `render_scale = 67%`, internal 3D height drops to `241px`–`362px`. Nothing in this repo has verified the Switch 2 engine's 720p-minimum UI, shadow/fog grids, or TAA at 360p–540p.
  2. Per-component clamping STILL happens inside the game engine whenever `wide_display()` returns `false` and `vi_max_resolution` returns a smaller mode (e.g. `1600×1200` → `1600×1080`, see Assumption #10).

### Assumption 3 — *`auto+auto` uses exact native grid on aspects `>= 16:9`*
**Verdict: FLAWED — three concrete bugs in the `>= 16:9` fast path.**
- Using native `3840×1600` instead of snapping to `3456×1440` (+23.5% pixels, zero scaling blur) is a legitimate improvement on `3840×1600` panels (and note Windows/Linux default `aspect_ratio` is `16:9` per `settings.h:46-47`, so their out-of-box default doesn't even hit `auto+auto`).
- **Three bugs in Design Step 4 (`S = N` when native aspect `>= 16:9`):**
  1. **Silently undone on every non-table `16:9` display:** For `1366×768` (`1.7786 >= 16/9`), `1600×900`, `2048×1152`, `2880×1620`, `3200×1800`, and `5120×2880`, aspect is `>= 16/9` but `<= 16/9 + 0.01`. `wide_display()` returns `false`, so `vi_max_resolution()` returns the snapped-down `display_mode()` (`720p`/`1080p`/`1440p`/`2160p`), and the engine clamps it right back down! `auto+auto` only actually works when aspect is **strictly `> 16/9 + 0.01`**.
  2. **Bypasses the `4:1` aspect clamp (`hle_gfx.cpp:110`, commit `3c9de70`):** On a `5760×1080` (5.33:1) spanned display, `S = N` emits `5760×1080` instead of clamping to `4320×1080`. (`test_darwin_wide_display.py:301` only tested `resolution = 1080`, not `resolution = 0`.)
  3. **Bypasses even-rounding:** Since `S = N` gives `s = 1`, Design Step 3 (`if s < 1`) does not run, so an odd-width display (e.g., `2293×960` at 150% DPI on 3440×1440) passes an **odd width** directly to the engine.

### Assumption 4 — *Taller-than-16:9 (`16:10`, `3:2`) keeps the old table path*
**Verdict: ACCEPTABLE FOR VER+ ASPECT, FLAWED FOR RESOLUTION & MACBOOKS.**
- Deferring Ver+ (actually rendering `16:10`/`3:2` camera height) is completely justified — the engine only exposes Hor+ aspect extension.
- **Where the deferral hurts unnecessarily:**
  1. Every modern MacBook (`3024×1964` / `1512×982`, `3456×2234` / `1728×1117`, `2560×1664` / `1470×956`) and `1680×1050` / `2560×1600` panel is taller than `16:9`. Keeping the table snap means `auto+auto` on a `1680×1050` panel renders `1280×720` (and on a 14" MBP in points renders `1280×720`; even in physical pixels `3024×1964` snaps to `2560×1440`) instead of an exact **16:9 letterboxed fit** (`1680×944` or `3024×1700`) with zero horizontal resampling. You don't need Ver+ to avoid table snapping on 16:10 — you just fit a 16:9 frame to `N.w`!
  2. Meanwhile, `WxH` allows a user to type `resolution = 2560x1600`, which the parser accepts and `vi_max_resolution` silently truncates to `2560×1440` (contradicting the deferral).

### Assumption 5 — *Shape-based wide predicate (`w/h > 16/9 + 0.01`) agrees with old table-width predicate on all pre-feature inputs*
**Verdict: MATHEMATICALLY FALSE + ARCHITECTURALLY CONFLATED + DOC OUT OF SYNC.**
1. **Disproof of the equivalence claim on pre-feature inputs:**
   In `hle_gfx.cpp:113`, pre-feature widening runs when `r > T` (`T = 16.0/9.0 + 0.01 = 1609/900 ≈ 1.7877778`), producing `dw = lround(dh * r / 2.0) * 2`.
   - At `dh = 1080`, `dh * T = 1930.8`, which is **below** the rounding midpoint `1931.0` between `1930` and `1932`.
   - At `dh = 1440`, `dh * T = 2574.4`, which is **below** the rounding midpoint `2575.0` between `2574` and `2576`.
   - **Concrete valid pre-feature counterexample (`parse_ratio` accepts `4:3..4:1`): `aspect_ratio = 59:33`** (`59/33 = 1.7878788 > 1609/900`):
     - At `1080p`: `1080 * 59 / 33 = 1930.909...` → `dw = 1930`. Old predicate (`1930 != 1920`) = **`true`**; new predicate (`1930.0 / 1080.0 = 1.787037 <= 1.787778`) = **`false`**!
     - At `1440p`: `1440 * 59 / 33 = 2574.545...` → `dw = 2574`. Old predicate (`2574 != 2560`) = **`true`**; new predicate (`2574.0 / 1440.0 = 1.787500 <= 1.787778`) = **`false`**!
     - Failure intervals: `r ∈ (1609/900, 1931/1080)` at 1080p and `r ∈ (1609/900, 2575/1440)` at 1440p. (720p `1287.2 > 1287.0` and 2160p `3861.6 > 3861.0` happen to agree.)
     - Worse, on disagreement `vi_list_displays` still outputs `1930×1080`, `hle_gfx.cpp:114` still logs `"virtual display widened: 1930x1080"`, yet `wide_display()` returns `false` and `vi_max_resolution` clamps it back to `1920×1080`!
2. **Post-cap threshold flip:** Under the new feature, an input above `T` (e.g. `179:100` at 1440p → `2578×1440`) can round across `T` after fit-capping to a smaller panel, silently turning Hor+ camera off.
3. **Conflating two unrelated invariants:** Shape (`w/h > 16/9 + 0.01`) should ONLY gate **Hor+ camera cvars** (`render.aspect_ratio_x/_y` in `svc_fs.cpp:73`). It must NOT gate `vi_max_resolution` (`0xC72`) — see Assumption #10.
4. **Doc drift:** `docs/plans/2026-12-11-exact-resolution-design.md:53-54` still says *"Everything downstream is unchanged: the wide predicate (render size differs from the 16:9 table mode)"*, directly contradicting both this assumption and the already-edited `recomp/verif/test_darwin_wide_display.py:476-482`.

### Assumption 6 — *Even-rounding after scaling causes at most 1px shape error*
**Verdict: FALSE MATH, VIOLATES "NEVER EXCEED N", AND LEAVES ODD / `2 MOD 4` HEIGHTS UNEXAMINED.**
1. **Nearest-even violates "never exceeding N":** Using `lround(x / 2.0) * 2` (as in `hle_gfx.cpp:113`) on any odd panel dimension — common on macOS (`1728×1117` MBP 16", `1800×1169` MBP 14" More Space, `1710×1107` MBA 13" More Space) and at 150% DPI (`2293×960`, `1707×960`) — rounds **up** past `N` (`1117 → 1118`, `2293 → 2294`).
2. **Error is NOT "at most 1px":**
   - Floor-to-even (`floor(x / 2.0) * 2`) guarantees `<= N`, but has per-axis error up to **`< 2.0 px`** (e.g. `1097.99 → 1096`).
   - Even with nearest-even (`<= 1.0 px` per axis), if width and height round in opposite directions, horizontal aspect error `|w' - h' * (S.w / S.h)|` reaches `1 + r` pixels (up to **5px at 4:1**).
   - Note: `render.aspect_ratio_x/_y` is computed from the final `(w', h')` (`svc_fs.cpp:74-76`), so the 3D camera won't look geometrically stretched, **except** at narrow shapes (`w'/h' <= 16/9 + 0.01`) where no aspect cvar is injected, leaving a small aspect mismatch on the 16:9 camera (or when `w'`/`h'` rounds to `0` if `N` is tiny).
3. **`s == 1` bypasses even-rounding entirely:** Design Step 3 only rounds when `s < 1`, leaving odd `WxH` (`1921×1081`) and odd `auto+auto` (`2293×960`) unrounded.
4. **Engine alignment assumptions:** Every pre-feature height `{720, 1080, 1440, 2160}` was a **multiple of 8**. Fit-capping `21:9` onto `1920×1080` produces `1920×822` (`822 / 2 = 411`, **odd half-res height**); `1080p` onto MBP 14" points `1512×982` produces `1512×850` (`850 / 2 = 425`, **odd half-res height**). Rounding to a **multiple of 4 or 8** (or explicitly live-verifying `2 mod 4` heights in the Switch 2 engine's half/quarter-res SSAO, bloom, fog, and TAA passes) is much safer than blind even-rounding.

### Assumption 7 — *Escape hatch `resolution_oversample` ini/env only, default false, no menu row*
**Verdict: OVER-ENGINEERED AS DEFAULT INI BOILERPLATE; WRONG FIX FOR HIDPI.**
- Having a dev/power-user env/INI override is fine in principle, **if** it's truly only for deliberate SSAA/benchmarking.
- **Problems with the current plan (`test_darwin_aspect_fov_settings.py:229, 432-450, 520-531`):**
  1. Right now it acts as an unannounced workaround for Finding #1 (4K Retina Macs need `resolution_oversample = true` just to get 1:1 native 4K!). Fix the cap to use physical/backing pixels first.
  2. Auto-writing `resolution_oversample = false` into every created `recomp.ini` and auto-appending it during migration clutters every player's config with a hidden flag that has no F1 menu row and no launcher control.
  3. Requiring `settings_lignes()` to emit `resolution_oversample` is **dead code**: `menu.cpp:607-610` is the only caller of `settings_lignes()` in the entire codebase, and it filters by `g_cles`, which can never contain `"resolution_oversample"`.
  4. Even with `resolution_oversample = true`, 16:9 oversampling past `3840×2160` (`5120×2880`) is STILL blocked by `vi_max_resolution` returning `mode = 3` (Finding #2).

### Assumption 8 — *Exact `WxH` syntax ini-only, `240..8192`, menu round-trip via `settings_lignes`, `vers()` clears width only when height changes*
**Verdict: BROKEN IN FIVE DISTINCT WAYS.**
1. **Unbounded aspect ratio & post-cap collapse:** Independent `240..8192` bounds accept `8192×240` (34.1:1, 8.5× past `parse_ratio`'s `4:1` ceiling) and `240×8192` (1:34 portrait). Fit-capping `240×8192` onto `3440×1440` produces **`42×1440`** (onto `1280×720`: **`22×720`**); `8192×240` onto `1280×720` produces **`1280×38`**. At `render_scale = 67%` or DLSS/FSR `33%`, dimensions drop below `32px`, tripping `vk_render.cpp:7506` / `dlss.cpp:586` / `fsr.cpp:540` and risking engine compute/mip crashes. `WxH` MUST enforce at least the `4:3..4:1` (or `16:9..4:1`) aspect constraint AND a post-cap minimum dimension.
2. **Launcher corruption (`recomp/launcher/lanceur.cpp:661, 724`, `dessin.cpp:828`):**
   ```cpp
   else if (k == "resolution") g.reglages.resolution = v == "auto" ? 0 : atoi(v.c_str());
   ```
   Opening the launcher with `resolution = 3440x1440` parses `3440` (the width!), shows `"3440p"` in the UI, and saving any setting rewrites `resolution = 3440` into `recomp.ini`, which the game then rejects as invalid.
3. **F1 menu lies, clobbers on revert, and hides an `aspect_ratio` trap (`menu.cpp:347, 375, 604-610, 634-639`):**
   - `resolution = 3840x1600`: `choix_de()` snaps `1600` to `"1440p"` (`plus_proche`). Tapping Right → Left (returning to `"1440p"`) leaves `"resolution"` in `g_cles`; on menu close `vers()` sees `1440 != 1600` and **clobbers `3840x1600` to `1440`** even though the user reverted their change!
   - `resolution = 3440x1440`: F1 displays `"1440p"`. If the user changes **Aspect ratio** in F1 to `16:9` expecting `2560×1440`, `resolution_w = 3440` remains set and **silently overrides `aspect_ratio = 16:9`** on next launch! Nor can the user switch from `3440x1440` to height-class `1440p` in F1 without a two-step save-and-reopen dance.
4. **Odd `WxH` passes unrounded:** When `s == 1`, `resolution = 1921x1081` skips Design Step 3's even-rounding completely.
5. **Type & log sloppiness:** `settings.h:26` declares `long resolution_w = 0;` alongside `int resolution = 0;` (32-bit on Windows vs 64-bit on macOS/Linux for a `240..8192` value), and `settings.cpp:856-861` startup logging prints only `s.resolution` (ignoring `resolution_w`).

### Assumption 9 — *Oversampling premise: borderless fullscreen with a 5160×2160 swapchain on 3440×1440 downscaled by macOS (~2.2× perf cost)*
**Verdict: REAL PERF PROBLEM, WRONG MECHANISM DIAGNOSIS, BLIND TO WINDOWED MODE.**
- **What is factually wrong in both the design doc (line 18) and Assumption #9:**
  - There is **no `5160×2160` host Vulkan swapchain**, and **macOS does not downscale it**.
  - `recomp/build/full/recomp_run.log:653, 776` proves it directly on the owner's machine:
    - `swapchain 3440x1440, 2 images, format 50`
    - `presentation: frame 1720x720 → window 3440x1440 (area 3440x1440 at 0,0, linear scaling)`
  - `vk_render.cpp:757` always creates the host Vulkan swapchain at `caps.currentExtent` (`3440×1440` in borderless fullscreen). What actually runs at `5160×2160` is the **game engine's internal NVN render targets and NVN window textures**, which **`vk_render.cpp:10979 present()`** downscales onto the `3440×1440` host swapchain via single-tap `vkCmdBlitImage(..., VK_FILTER_LINEAR)`.
- **What is right:** The GPU cost IS real and very noticeable — `(5160×2160) / (3440×1440) = 2.25×` pixels in every 3D/TAA/post-FX pass plus ~2.25× VRAM for screen-sized RTs (note the owner's `recomp/build/full/recomp.ini` already uses `render_scale = 85`, `fp16 = true`, `volumetric_fog = false` to hold framerate on M2 Pro). Moreover, single-tap bilinear `VK_FILTER_LINEAR` aliases badly at >2× downscale.
- **What the misdiagnosis hid:** In **windowed mode**, `gfx_open_window(3440, 1440)` (`present.cpp:727-728`) opens a `2293×960` swapchain, so capping to the panel (`3440×1440`) **still oversamples by 2.25× in windowed mode**!

### Assumption 10 — *`vi_max_resolution` narrow path stays as-is: engine min-clamps per component, harmless for fit sizes*
**Verdict: BROKEN — DIRECTLY BREAKS NON-TABLE `<= 16:9` RESOLUTIONS AND MISLEADS MODE LOGGING/STATE.**
- `display_mode()` (`hle_gfx.cpp:85-87`) snaps `v` **down** to `{0: 1280×720, 1: 1920×1080, 2: 2560×1440, 3: 3840×2160}`.
- Whenever `wide_display()` returns `false` (any aspect `<= 16/9 + 0.01`), `vi_max_resolution()` returns **success (`0`) with `display_mode()`**:
  - `auto+auto` on `1366×768` → `mode = 0` (`1280×720`) → **engine clamps `1366×768` to `1280×720`!**
  - `auto+auto` on `1600×900` → `mode = 0` → **clamped to `1280×720`!**
  - `auto+auto` on `3200×1800` → `mode = 2` → **clamped to `2560×1440`!**
  - `auto+auto` on `5120×2880` → `mode = 3` → **clamped to `3840×2160`!**
  - Exact `WxH`: `1600x900` → `1280×720`; `3200x1800` → `2560×1440`; `1920x1200` → `1920×1080`; `2560x1600` → `2560×1440`; `1280x800` → `1280×720`; **`1600x1200` → `min(1600,1920) × min(1200,1080) = 1600×1080` (aspect-distorted!)**.
  - Even `5120x2880` with `resolution_oversample = true` → `mode = 3` → **clamped to `3840×2160`!**
- Even for `2160p` + `16:9` fit-capped to `2560×1440`, returning `mode = 3` (2160p) while `ListDisplays` reports `2560×1440` is an unverified gamble that the engine never uses `BufferMaxResolution` for anything other than `min()` (e.g. RT pool allocation or LOD tier), AND `display_mode()` logs the false `"virtual display: 3840x2160"`.
- **Fix:** Decouple `vi_max_resolution` from the Hor+ camera flag. Return the smallest table mode `m` with `kDisplayW[m] >= w && kDisplayH[m] >= h` **only if** `(w, h) == (kDisplayW[m], kDisplayH[m])` (or at least `kDisplayW[m] >= w && kDisplayH[m] >= h` and verify the engine accepts non-table `ListDisplays` under `0xC72`); when `w > kDisplayW[m] || h > kDisplayH[m]` (or for any non-table size), return `0xC72`!

---

## Everything Else You Missed ("Also Hunt" + Newly Discovered Bugs)

### 1. HiDPI Points vs Backing Pixels — **CRITICAL SHOWSTOPPER**
- `present.cpp:802-810` (macOS/Linux): `m->w * m->pixel_density / k`. On macOS Cocoa, `m->w, m->h` are points and `m->pixel_density == SDL_GetDisplayContentScale(d)` (`2.0` on Retina), so they cancel out and `gfx_screen_size()` returns **logical points**. On Windows (`present.cpp:252-258`), `GetSystemMetrics / echelle_ecran()` also returns **logical points**.
- Meanwhile, the presentation pipeline ALREADY renders to **backing/physical pixels**: `SDL_WINDOW_HIGH_PIXEL_DENSITY` (`present.cpp:589`), `SDL_GetWindowSizeInPixels` (`present.cpp:781`), `caps.currentExtent` (`vk_render.cpp:757`), and `DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2` (`host_main.cpp:711`, `DEV-NOTES.md:3166`).
- Therefore **`recomp/DARWIN-DEFERRED.md:337-339` ("Revisit if the present path moves to backing pixels") is factually wrong.**
- **Impact:**
  - **macOS 4K Retina (3840×2160, default 2x = 1920×1080 pts):** Picking `2160p (4K)` is silently crushed to `1920×1080`, then 2×2 upscaled onto the `3840×2160` Metal swapchain.
  - **Windows 4K @ 150% DPI (2560×1440 pts):** Picking `2160p (4K)` is silently crushed to `2560×1440` onto a `3840×2160` swapchain.
  - **Apple 5K Studio Display (5120×2880, 2560×1440 pts):** Picking `2160p (4K)` is crushed to `2560×1440`.
  - **MacBook Pro 14" (3024×1964, 1512×982 pts) / 16" (3456×2234, 1728×1117 pts):** Picking `1080p` is crushed to `1512×850` / `1728×972` (<25% of panel pixels!).
  - **Subtle macOS non-integer scaled HiDPI trap:** On a 4K display set to macOS "Looks like 2560×1440", `m->w * m->pixel_density = 5120×2880` (virtual backing drawable, downscaled by WindowServer to `3840×2160`), whereas `m->w = 2560×1440` (points). Neither points (`2560×1440`) nor naive backing (`5120×2880`) equals the physical panel (`3840×2160`) — on macOS, querying the physical panel pixel dimensions (e.g., native `CGDisplayMode` or highest-pixel non-scaled mode, capped by backing drawable size) is needed if you truly mean "physical panel pixels", whereas backing pixels (`m->w * m->pixel_density`) match the swapchain `caps.currentExtent`. At minimum, separate `gfx_screen_size()` (points, if `auto` wants conservative laptop defaults per `DEV-NOTES.md:3168`) from `gfx_screen_pixels()` (physical/backing pixels for the oversampling cap!).

### 2. `render_scale`, `native_resolution = false`, and DLSS/FSR Interactions
- **`render_scale` (`svc_fs.cpp:54-62`):** Applied relative to virtual display size. Compounds with the HiDPI points bug (4K Retina @ `85%` → `1632×918` on a 4K panel; MBP 14" @ `67%` → `1013×570` on a `3024×1964` panel) and with low fit-capped heights (`1280×360` @ `67%` → `858×241`).
- **`native_resolution = false` (`settings.cpp:854`):** Equivalent to `render_scale = 67` when `render_scale` is unset; same compounding risk.
- **DLSS / FSR (`vk_render.cpp:7450-7784`, `dlss.cpp:586`, `fsr.cpp:540`):**
  - On Windows 4K @ 150% scaling (`2560×1440` pts), a user choosing `2160p` + **DLSS Quality** (expecting `1440p → 4K` AI upscale) gets capped to `2560×1440` output, so DLSS renders at **`1707×960`**, upscales to `1440p`, and then `vkCmdBlitImage` bilinearly stretches `1440p → 4K`!
  - Both DLSS (`dlss.cpp:586`) and FSR (`fsr.cpp:540`) plus `vk_render.cpp:7506` hard-fail when `rw < 32 || rh < 32`. Extreme `WxH` fit-caps (e.g. `240×8192` → `42×1440`) with Ultra Performance (`33%` → `rw = 14`) silently kill DLSS/FSR.

### 3. The `2293×960` Windowed Case
- `gfx_open_window(3440, 1440)` (`present.cpp:727-728`) truncates `3440 * 2 / 3 = 2293` (odd) and `1440 * 2 / 3 = 960`.
- In `vk_render.cpp:10960-10964`, `2293 * 1440 < 960 * 3440`, so `dh = (2293 * 1440) / 3440 = 959`, `dy = 0` → **1px black row at the bottom** (`DARWIN-DEFERRED.md:330`).
- This design does not fix `2293×960` (fix is even-rounding in `gfx_open_window` or rounding `dh` instead of truncating in `vk_render.cpp:10962`), AND windowed mode still oversamples `3440×1440 → 2293×960` (2.25×).

### 4. Multi-Monitor Regression
- `present.cpp:803` (`SDL_GetPrimaryDisplay()`) and `present.cpp:256` (`GetSystemMetrics(SM_CXSCREEN)`) always measure the **primary** monitor.
- On a MacBook (`1512×982` pts primary) connected to an external 3440×1440 or 4K monitor as secondary display, this design **regresses** an existing working setup: before, setting `resolution = 1440` or `2160` let the user play natively on the external monitor; now, the primary-display cap crushes it to `1512×850`!

### 5. Display Hotplug, Static Cache, Thread Safety & Dead `0×0` Guard
- **Static cache (`hle_gfx.cpp:80, 102`):** Launch-time caching matches "no live switching", but moving the window across monitors or changing macOS display scaling mid-run recreates the Vulkan swapchain (`vk_render.cpp:10888-10920`) without changing the game's render resolution — meaning "never oversample" only holds on the primary display at launch time.
- **Off-main-thread SDL3 Cocoa calls (`present.cpp:803-806`):** `gfx_screen_size()` is called from the guest/FS thread (`svc_fs.cpp:73`, `hle_gfx.cpp:84`) and calls `SDL_GetPrimaryDisplay()` / `SDL_GetDesktopDisplayMode()` / `SDL_GetDisplayContentScale()` off the main thread while `gfx_boucle_principale()` runs on the main thread. A display change during boot races SDL3's display list. Snapshot the display geometry once on the main thread right after `SDL_InitSubSystem(SDL_INIT_VIDEO)` before signaling `g_cv`.
- **Dead `0×0` skip-cap path:** `present.cpp:796` initializes `*w = 1920, *h = 1080` and returns that on `!g_video || !m`, NOT `0, 0`. So `test_darwin_wide_display.py:388` (`0, 0` skips cap) tests a fallback that `present.cpp` doesn't actually return on headless/video-init failure (where everything gets silently capped to `1920×1080`).
- **Pre-existing div-by-zero:** `present.cpp:808` reads `RECOMP_DPI` into `k` *after* the `if (!(k >= 0.5f)) k = 1.0f;` guard — `RECOMP_DPI=0` divides by zero.

### 6. `nvnWindowInitialize` Window Sizing & Verification Logging Drift
- **`nvnWindowInitialize` (`hle_gfx.cpp:577-578`):** When `wide_display()` returns `false` (all `<= 16:9` sizes, including fit-capped `2560×1440` or exact `1280×720` / `1600×900`), it falls into the `else` branch and opens the window from the engine's initial `3840×2160` texture (`boot-final.log:398`), not `(vw, vh)`.
- **Broken verification target (`docs/plans/2026-12-11-exact-resolution-design.md:72`):** The plan says verification checks *"the launch log line reporting the capped size"*. Today:
  - `display_mode()` (`hle_gfx.cpp:88`) logs the **uncapped** table mode (`virtual display: 3840x2160`) before `wide_display()` caps it.
  - `wide_display()` (`hle_gfx.cpp:114`) only logs `"virtual display widened: ..."` when `dw != kDisplayW[mode]`, which is misleading when a size was *shrunk* by the cap and completely silent for `2560×1440` if compared against mode 2 (or misleadingly calls a capped `2560×1440` from `2160p` "widened"!).
  - `settings.cpp:860` logs only `s.resolution`, dropping `s.resolution_w`.
- **Unverified engine invariants:** Live-verify `0xC72` for non-table `<= 16:9` sizes, large coprime `render.aspect_ratio_x/_y` (`1280:549` from `2560×1098`), `2 mod 4` heights (odd half-res), and sub-720p heights (`1920×540`, `1280×360`).

---

## Minimum Redesign Checklist Before Building

1. **Cap against physical/backing pixels, not points:** Add `gfx_screen_pixels(int* w, int* h)` (snapshotted on the SDL main thread at video init; physical panel mode / backing drawable pixels on macOS, real pixels on DPI-aware Windows). Keep `gfx_screen_size()` (points) ONLY if you intentionally want `resolution = auto` to stay conservative on laptops, never as the hard ceiling for explicit `2160p`/`WxH`.
2. **Decouple the two predicates in `hle_gfx.cpp`:**
   - `is_wide_aspect(w, h)` (`w/h > 16/9 + 0.01`, or better: evaluate from the *intended* aspect before even-rounding so `59:33` and boundary caps can't flip) → gates `render.aspect_ratio_x/_y` in `svc_fs.cpp`.
   - `vi_max_resolution` → return `0xC72` whenever `(w, h)` is NOT an exact `kDisplayW[m] × kDisplayH[m]` match (live-verify non-table 16:9 with `0xC72` first!), and when it IS an exact table match, return THAT mode `m` (not the uncapped `display_mode()`).
3. **Harden rounding & bounds:**
   - Floor-to-multiple-of-4 (or multiple-of-8) `<= N` (or floor-to-even with explicit `<= N` clamp AND live verification of `2 mod 4` heights) applied to **every** final output including `s == 1` (`auto+auto` and `WxH`).
   - Enforce aspect bounds (`4:3..4:1`, or `16:9..4:1`) on both `WxH` and `auto+auto` (`5760×1080` → `4:1`), and enforce a post-cap minimum height (e.g. `>= 360` or `>= 480`, live-verified).
4. **Fix `WxH` + menu/launcher cohesion:**
   - Use `int resolution_w = 0;`.
   - Fix `launcher/lanceur.cpp:661,724` so it doesn't corrupt `WxH` into `3440`.
   - In `menu.cpp`, display exact `WxH` (or effective capped size) so F1 doesn't lie, don't clobber `WxH` on a revert tap, and clear `resolution_w` if the user explicitly changes `aspect_ratio` or picks a height class intentionally.
5. **Fix logging & doc sync:** Log the final virtual display size unconditionally after capping (and note when capped), update `docs/plans/2026-12-11-exact-resolution-design.md` Step 5 & Why (NVN RT + `vkCmdBlitImage`, not macOS downscaling a 5160×2160 swapchain) and fix the false backing-pixel claim in `recomp/DARWIN-DEFERRED.md`.
