# Phase 2 Contrarian Review: Design v2 + Red-State Tests

**Targets reviewed:**
- `docs/plans/2026-12-11-exact-resolution-design.md` (design v2)
- `recomp/verif/test_darwin_wide_display.py` (35 probe cases + source scans)
- `recomp/verif/test_darwin_aspect_fov_settings.py` (settings probe + source scans)
- `recomp/DARWIN-DEFERRED.md`, `recomp/runtime/os/{present.cpp,hle_gfx.cpp,vk_render.cpp,svc_fs.cpp,menu.cpp,settings.h,settings.cpp,settings_ecrire.cpp,gfx.h}`
- `git diff HEAD` on both test files, `recomp/build/full/recomp_run.log`, `phase1-review.md`

**Overall verdict: NOT READY TO IMPLEMENT AS WRITTEN — 2 CRITICAL DESIGN REGRESSIONS, 4 HIGH-SEVERITY BUGS, AND 5 BROKEN/HOLLOW TESTS.**
v2 genuinely fixed Round 1's biggest mistakes (backing pixels vs points for the cap, decoupling `vi_max_resolution` `0xC72` from the Hor+ camera predicate, eliminating `lround` overflow past `N`, bounding `WxH` aspect, removing `resolution_oversample` INI migration spam). However, it overcorrected in two critical places — **creating a 5×–16× default performance regression / macOS-scaled oversampling cliff on `auto`** and **introducing 11%–33% anamorphic vertical stretching on every `< 16:9` exact `WxH`** — while failing to actually fix the F1 revert-tap clobber on non-table `WxH`, shipping a verification command that doesn't test what it claims, and introducing several broken or hollow tests.

---

## Executive Verdicts (Worst First)

1. **[CRITICAL — DECISION #1 & #2] Backing pixels as the SINGLE grid for BOTH cap AND `auto` destroys playable laptop defaults and OVERSAMPLES scaled macOS monitors on `auto+auto`:**
   - Using `m->w * m->pixel_density` for `auto` breaks `DEV-NOTES.md:3168-3170`'s deliberate points-based `auto` protection AND `RECOMP_DPI` (`DEV-NOTES.md:3181`). Out-of-box `auto+auto` jumps **5.58×** on a 14" MacBook Pro (`1280×720` → `3024×1700` = 5.14M px, heavier than the owner's 3440×1440!), **7.29×** on a 16" MBP (`3456×1944` = 6.72M px), and **4×** on a 5K Studio Display (`5120×2880` = 14.75M px — untested `h > 2160`!).
   - On macOS scaled HiDPI modes — including the **default** M2/M3 MacBook Air 13" mode ("Looks like `1470×956`" → backing `2940×1912`, physical `2560×1664`), 14" MBP "Looks like `1920×1200`" (backing `3840×2400` → renders 4K `3840×2160` on a 3024-wide panel), and 4K monitors set to "Looks like `2560×1440`" (backing `5120×2880` → renders **5K** on a 4K panel!) — v2 **oversamples the physical panel by 1.32×–1.78× on default `auto+auto`**, directly defeating the feature's stated goal.
   - Also: `gfx_screen_pixels` is unspecified for `#ifdef _WIN32` (`present.cpp:252-258`) — calling it from platform-neutral `hle_gfx.cpp` will break Windows builds!
2. **[CRITICAL — DECISION #5 & #7] `4:3..16:9` exact `WxH` + `vi_max_resolution 0xC72` causes 11%–33% anamorphic vertical stretching:**
   - Design v2 boasts *"1600x1200 -> 1600x1080 can no longer happen"* (`design:120`), and `test_darwin_aspect_fov_settings.py:169` explicitly accepts `320×240` (`4:3`).
   - Because `vi_max_resolution` now returns `0xC72` for non-table sizes (`1600×1200`, `2560×1600`, `1280×800`, `320×240`), the engine renders a `4:3` or `16:10` framebuffer — **while `wide_display()` returns `false`, so `svc_fs.cpp:73` does NOT inject `render.aspect_ratio_x/_y` and the engine keeps its hardcoded 16:9 camera!** Every `< 16:9` `WxH` is vertically squished by **11.1% (`16:10`) to 33.3% (`4:3`)**!
   - Furthermore, the design's live verification boot (`RECOMP_RESOLUTION=2160` on the owner's `3440×1440` panel) **never exercises narrow `0xC72` OR a `4 mod 8` height**: with `aspect=auto` it's wide (`3440×1440`), and with `aspect=16:9` it lands on exact table mode 2 (`2560×1440`, `vmax=0`), never hitting `0xC72`!
3. **[HIGH — DECISION #9] Menu `vers()` STILL clobbers non-table exact `WxH` on a Right-then-Left revert tap, and F1 has zero tests for `vers()`:**
   - The design claims *"a Right-then-Left revert tap can no longer clobber an exact size"* (`design:150-151`). **FALSE** for every `WxH` whose height is not in `{720, 1080, 1440, 2160}` (e.g. `3840×1600`, `1600×900`, `3024×1700`, `1364×768`)!
   - `choix_de()` (`menu.cpp:347`) snaps `1600` to index `3` (`1440`). Right (`2160`) adds `"resolution"` to `g_cles`; Left (`1440`) hides the `relance` badge (`3 == g_depart.resolution`) telling the user nothing changed; close runs `vers()`, sees `1440 != 1600`, clears `resolution_w = 0`, and **overwrites `3840x1600` with `1440`**!
   - Meanwhile, for `3440×1440`, leaving the F1 Aspect row silently inert while the Resolution row says `"1440p"` traps users with no single-step way to switch back to height-class `1440p` — and **no test anywhere** exercises `menu.cpp` `vers()` / `enregistrer()`.
4. **[HIGH — DECISION #8] `nvnWindowInitialize` always opening `vw, vh` creates a brand-new 1px black bottom-bar bug for standard 16:9 1440p windowed mode (plus `width = 1920` discontinuity & Retina window bloat):**
   - Passing `(2560, 1440)` to `gfx_open_window()` (`present.cpp:727-728`) produces `2560 * 2 / 3 = 1706` and `1440 * 2 / 3 = 960`. In `vk_render.cpp:10961-10964`, `1706 * 1440 < 960 * 2560` → `dh = 2,456,640 / 2560 = 959`, `dy = 0` → **row 959 is a 1px black bottom bar on every standard 16:9 1440p windowed launch** (identical to the `2293×960` bug!).
   - Also: `1080p` (`1920 * 2/3 = 1280×720`) now opens the exact same window size as `720p` (`1280×720`), smaller than `1880×1056` (`< 1920`); on 2× Retina Macs, `720p` opens a `1280×720` **point** (`2560×1440` pixel) window; and deleting `t.b.w > 1 ? ... : 1280` removes the `<= 0` guard against `SDL_CreateWindow(0, 0)`.
5. **[HIGH — DECISION #3] `floor4` breaks on IEEE-754 ULP drops, flips the `16:9 + 0.01` wide predicate, violates `4:3..4:1` invariants, and divides by zero on `N < 4`:**
   - Naive `double` scaling `S0 * s` or `dh * r` drops **4 full pixels** on exact multiples of 4: e.g. `3360 * (1720.0 / 3360.0) = 1719.9999999999998 → floor4 = 1716` (`-4px`!), and `1440 * (230.0 / 100.0) = 3311.9999999999995 → 3308` (`-4px`!). Must use 64-bit integer cross-multiplication!
   - `floor4` flips exact `16:9` `480×270` → `480×268` (`1.791 > 1.7878` → **`wide = true`!**), flips wide `1788:1000` at `1080p` → `1928×1080` (`1.785 < 1.7878` → **`wide = false`!**), pushes valid `4:1` `964×241` → `964×240` (**`4.017:1 > 4:1`!**), and pushes valid `327×244` → `324×244` (**`1.328 < 4/3`!**).
   - On `0 < N < 4` (`2×2`), `floor4 = 0` → **div-by-zero** in `w / h` and `SDL_CreateWindow(0, 0)`.
   - On `1366×768` → `1364×768`, `present()` leaves **two** 1px black columns (left AND right, `dx = 1`), though still pixel-for-pixel `VK_FILTER_NEAREST`. Modulus 4 is sufficient for even half-res (`recomp_run.log:770-774` shows the engine already tolerates odd mip levels 3–4 at `1720×720`), but `1080p` table entries are multiples of 8 (quarter-res even), so live-verifying a `4 mod 8` height like `1700` or `1148` is mandatory.
6. **[HIGH — DECISION #10 & #11 & MISSED TESTS] Multiple broken, tautological, and hollow tests in the red-state suite:**
   - **Hollow test (`test_darwin_wide_display.py:445-448`):** `test_oversample_hatch_keeps_alignment_but_drops_the_cap` runs `1921×1081` on a `2560×1440` screen — **the input is already smaller than the screen, so it NEVER tests dropping the cap!**
   - **Tautological source scan (`test_darwin_aspect_fov_settings.py:527-531`):** `assertIn("WxH", m.group(1) + self.cpp)` scans the entire `settings.cpp` file (not the template!) and extracts `kCleFormat` instead of `kTemplate` (where `resolution = auto` actually lives!).
   - **Probe harness blind spots (`test_darwin_wide_display.py:76-89`):** (a) `g_screen_w / 2` silently corrupts ratios for odd screens, so **zero odd-screen tests exist** in all 35 cases; (b) hardcoding `size = pixels / 2` makes it impossible to keep `resolution = auto` conservative on laptops; (c) an implementation that still calls off-main-thread `gfx_screen_size()` for auto-aspect ratio passes 100%; (d) `gfx_screen_pixels()` in `present.cpp` & `gfx.h` has **zero tests or scans** (no main-thread snapshot check, no Windows check, no "no content_scale division" check); (e) `logf()` is a no-op stub, so provenance logging has zero tests; (f) `PROBE_TEXTURE_SIZE` is dead code and `TEXTURE_OBJ` (`1280×720`) collides with the `720p` fallback test.
   - **All 35 probe cases in `test_darwin_wide_display.py` ARE mutually arithmetic-consistent** (verified by independent Python model: 35/35 match) — the problems are what they *omit* and *mis-assert*.
7. **[MEDIUM-HIGH — DECISION #7] `WxH` parse tests miss critical strictness holes & ceiling/floor extremes:**
   - Missing invalid-input tests for `strtol` / `parse_int` traps: `"+3440x1440"`, `"3440x+1440"`, `"3440x-1440"`, `"3440x 1440"`, `"3440x1440p"`, `"3440x1440foo"`, `"1920x1080.5"`, `"3440x8193"`, `"319x240"`, `"999999999999999999999999x1080"`, `"4294968736x1440"` (32-bit wrap), `"03440x01440"` (octal trap if base 0), plus backward-compat check for `"1080p"` (accepted by pre-feature `parse_int` at `settings.cpp:287`).
   - Once clamped to `240..8192`, `w*3 >= h*4 && w <= h*4` cannot overflow (`<= 32768`), **only if** `strtol` checks `errno != ERANGE` before narrowing!
   - `8192×6144` (50.3MP, valid `4:3`!) with `oversample=true` risks GPU OOM, and `320×240` is far below the Switch 2's 720p floor.
8. **[MEDIUM — DECISION #6 & DOC CONTRADICTIONS] Menu save does NOT drop a hand-written hatch, AND docs falsely claim `exact WxH` bypasses the multi-monitor cap:**
   - `agy-phase2-request.txt:57-58` claims omitting `resolution_oversample` from `settings_lignes` makes a menu save drop a hand-written hatch. **FALSE:** `ini_remplacer()` (`settings_ecrire.cpp:89-93`) replaces in-place ONLY keys present in `cles` (`g_cles`); untouched keys in `recomp.ini` survive byte-for-byte! Keeping the hatch undocumented (env + hand-written ini) is actually the RIGHT call (needed for multi-monitor & benchmarking).
   - **Factual contradiction in both `design:54-55` and `DARWIN-DEFERRED.md:335-337`:** Both tell laptop-primary + larger-external users *"use the hatch **or an exact WxH**"* — FALSE, because `exact WxH` IS fit-capped to the primary unless the hatch is ALSO enabled (`test_darwin_wide_display.py:401-404`)! And `DARWIN-DEFERRED.md:336` says *"still oversamples on the external"* when it actually **undersamples**!
9. **[MEDIUM — DECISION #2 (non-Retina / 3440×1440 & non-monotonicity)] Zero regression proved on owner's 3440×1440 (1×), but `auto+auto` vs `auto+16:9` is non-monotonic:**
   - **Proved for owner's `3440×1440` at native 1×:** Pre-v2 (`display_mode=2`, `1440 * 3440/1440 = 3440`, `wide=true`, `0xC72`, `43:18`) and v2 (`3440/1440 >= 16/9`, `floor4(3440×1440) = 3440×1440`, `wide=true`, `0xC72`, `43:18`) produce **bit-identical outputs**.
   - **Inconsistency:** On `3024×1964` or `1366×768`, `resolution=auto` + `aspect=auto` renders `3024×1700` / `1364×768` (16:9), whereas switching `aspect` from `auto` to `16:9` (same shape!) drops resolution to `2560×1440` / `1280×720`! On `3840×1600`, `auto + 21:9` yields `3360×1440`, while `2160 + 21:9` yields a BIGGER `3732×1600`.
10. **[MEDIUM — DECISION #4] Never-upscaling explicit picks is right, but post-cap low-height collapse remains unguarded:**
    - Keeping `720p → 1720×720` on `3440×1440` is correct (explicit low picks exist for GPU headroom).
    - Still no post-cap minimum height: `32:9` on `1280×720` → `1280×360`; `4:1` on `1280×720` → `1280×320` (with `render_scale=67%` → `214px`, DLSS Ultra Perf `33%` → `106px`); `960×240` on `320×240` → `320×80` (below the parser's `240` floor!).
11. **[LOW-MEDIUM — HEAD REGRESSION AUDIT & MISSING COVERAGE]:**
    - No `HEAD` test in `test_darwin_aspect_fov_settings.py` was silently dropped. In `test_darwin_wide_display.py`, the 5 modified `HEAD` cases are deliberate v2 changes, **except** `test_vi_max_resolution_only_answers_exact_table_matches` only scans `kDisplayW[` (not `kDisplayH[`), and `test_auto_host_screen_ratio_is_capped_at_four_to_one` over-constrains exact C++ syntax `if (r > 4.0) r = 4.0;`.
    - Still missing tests for: `present.cpp` `gfx_screen_pixels` (main-thread snapshot + Win32 + no `content_scale` divide), `menu.cpp` `vers()` + `enregistrer()` `WxH` round-trip, `ini_remplacer` preserving `resolution_oversample = true`, `RECOMP_RESOLUTION_OVERSAMPLE` env + `--resolution WxH` CLI end-to-end, launch log provenance, `render_scale` / DLSS / `nvnWindowSetCrop` / `refresh_rate` independence, and `RECOMP_DPI=0` div-by-zero in `present.cpp:808`.

---

## Detailed Analysis: v2 Decisions 1–11

### Decision 1 — *Backing pixels (`SDL_DisplayMode.w * pixel_density`) as single reference grid for cap, exact-fit, and auto height-class*
**Verdict: CRITICAL / OVERCORRECTION — BREAKS LAPTOP `auto` DEFAULTS, OVERSAMPLES SCALED MACOS MODES, AND FORGETS WINDOWS.**
1. **Conflates "ceiling (cap)" with "default (`auto`)":**
   - `present.cpp:253-254` and `docs/DEV-NOTES.md:3168-3170` explicitly kept `resolution = auto` on logical points so laptops and scaled 4K screens wouldn't get crushed by a 4× GPU load jump.
   - Making backing pixels the `auto` target causes massive out-of-box perf regressions on Retina Macs:
     - 14" MBP (`3024×1964`): `1280×720` (0.92M px) → `3024×1700` (5.14M px = **5.58×**; heavier than 3440×1440!).
     - 16" MBP (`3456×2234`): `1280×720` → `3456×1944` (6.72M px = **7.29×**).
     - 5K Studio Display / iMac (`5120×2880`): `2560×1440` (3.69M px) → `5120×2880` (14.75M px = **4.0×**, **1.78× 4K**, untested `h > 2160`!).
   - Also breaks `RECOMP_DPI`'s documented behavior (`DEV-NOTES.md:3178-3182`: `RECOMP_DPI=144` must change `resolution = auto`).
2. **Oversamples macOS non-integer scaled HiDPI displays ON DEFAULT `auto`:**
   - On macOS, "More Space" / scaled HiDPI modes back the window with `2×` the virtual logical size, which WindowServer downscales to the physical panel:
     - **M2/M3 MacBook Air 13" default** ("Looks like `1470×956`" on `2560×1664` panel): `m->w * pixel_density = 2940×1912` → `auto+auto` renders `2940×1652` (**1.32× oversampling** of the panel's `2560×1440` 16:9 area!).
     - **14" MacBook Pro "Looks like `1920×1200`"** (on `3024×1964` panel): backing = `3840×2400` → `auto+auto` renders **4K `3840×2160`** (**1.61× oversampling** of `3024×1700`!).
     - **4K monitor "Looks like `2560×1440`"** (extremely common on 27" 4K Macs!): backing = `5120×2880` → `auto+auto` renders **5K `5120×2880`** (**1.78× oversampling** of the 4K panel!).
   - Design v2's Approach D dismissal (*"macOS WindowServer scaling is the user's OS-level choice"*) misses the point: users choose "Looks like `2560×1440`" for readable macOS UI text, NOT to run 3D games at 5K (`5120×2880`)! Even if you cap against backing pixels (to avoid *pre-WindowServer* oversampling), you must NOT let `auto` default to 5K (`5120×2880`), and on macOS capping against `min(backing, native_panel_pixels)` via `CGDisplayCopyAllDisplayModes` (or at least capping `auto` at `<= 4K` / points-derived default while capping *explicit* picks at backing/panel pixels) avoids turning macOS UI scaling into a 5K trap.
3. **Missing Windows implementation & `gfx_screen_size` off-main-thread hazard:**
   - `design:68-74` specifies `gfx_screen_pixels()` only for SDL3 (`present.cpp` `#else`), omitting `#ifdef _WIN32` (`GetSystemMetrics(SM_CXSCREEN/SM_CYSCREEN)` — real pixels since `dpi_compatible()`).
   - `design:75-76` leaves `gfx_screen_size()` untouched while saying *"the aspect ratio is identical either way"* — if `wide_display()` still calls `gfx_screen_size()`, it still makes off-main-thread Cocoa calls (`present.cpp:803-806`)! Both `gfx_screen_size()` and `gfx_screen_pixels()` should read the main-thread snapshot.
4. **Primary-display-only + static cache:** Acceptable as a documented launch-time limitation (game reads display once at boot), *except* the doc claims `exact WxH` works around a larger secondary monitor — which is false (see Decision #6).

### Decision 2 — *`auto+auto` exact-fit on ALL panels (`>= 16:9` → native; taller → full-width 16:9)*
**Verdict: PROVED ZERO-REGRESSION ON OWNER'S 3440×1440 (1×), BUT PERFORMANCE CLIFF ON RETINA MACBOOKS & NON-MONOTONIC VS `auto + 16:9`.**
1. **Owner's `3440×1440` proof (native 1×, confirmed by `recomp_run.log:653`):**
   - Pre-v2: `display_mode() = 2 (1440p)`, `r = 3440/1440 = 2.3889 > 1.7878`, `dw = lround(1440 * r / 2) * 2 = 3440`, `dh = 1440`, `wide = true`, `vi_max_resolution = 0xC72`, `cvars = 43:18`, `gfx_open_window(3440, 1440)`.
   - v2: `3440/1440 >= 16/9`, `S0 = 3440×1440`, `s = 1`, `floor4(3440, 1440) = 3440×1440`, `wide = true`, `vi_max_resolution = 0xC72`, `cvars = 43:18`, `gfx_open_window(3440, 1440)`.
   - **Identical.** (Caveat: only at native 1×; if virtual HiDPI scaling is ever enabled on the ultrawide, backing pixels double.)
2. **16:10 / 3:2 exact-fit (`3024×1964 → 3024×1700`):**
   - Black bars are NOT new (today's `1280×720` also letterboxes on `3024×1964` via `vk_render.cpp:10956`). Pixel-for-pixel sharpness IS better than blurry `1280×720` upscaled 2.36×.
   - **The real issue is GPU cost (5.58×–7.29× pixel jump on MacBook `auto`!)** — see Decision #1.
3. **Non-monotonicity between `auto+auto` and `auto + explicit aspect`:**
   - On `3024×1964`: `auto + auto` → `3024×1700` (16:9), but `auto + 16:9` → `2560×1440` (same 16:9 shape, suddenly smaller!), while `2160 + 16:9` → `3024×1700` again!
   - On `1366×768`: `auto + auto` → `1364×768`, but `auto + 16:9` → `1280×720`!
   - On `3840×1600`: `auto + 21:9` → `3360×1440`, while `2160 + 21:9` → `3732×1600` (bigger than `auto`!).

### Decision 3 — *`floor4` applied ALWAYS (including `s == 1`, exact fits, hand-written `WxH`)*
**Verdict: HIGH / FLOATING-POINT ULP BUGS, BOUNDARY FLIPS, AND `N < 4` DIV-BY-ZERO.**
1. **Honesty of "exact":** Shaving `1366×768 → 1364×768` leaves **two** 1px black columns (`dx = (1366 - 1364)/2 = 1`, left and right — not one column as the brief says), while keeping `exact == true` (`VK_FILTER_NEAREST`, zero resampling blur). That tradeoff is honest if documented ("aligned down to a multiple of 4, <= 3px black border"), **unlike** claiming literally zero border.
2. **Modulus choice (`4` vs `2` vs `8`):** `recomp_run.log:770-774` proves at `1720×720` the engine's own mip chain already creates odd dimensions at level 3 (`215×90`) and level 4 (`107×45`). Multiple-of-4 guarantees exact even half-res (`level 1`, e.g. `1700/2 = 850`), though quarter-res (`level 2`, `1700/4 = 425`) is odd unlike all four table modes `{720,1080,1440,2160}` (multiples of 8). Live verification of a `4 mod 8` height (like `1700` or `1148`, NOT `1440`!) is still mandatory.
3. **IEEE-754 `double` ULP drop (-4px bug!):**
   - If the cap uses floating-point `s = min(1.0, (double)nw/s0w, (double)nh/s0h); w = floor(s0w * s / 4) * 4`:
     - **`3360 * (1720.0 / 3360.0) = 1719.9999999999998` → `floor4` = `1716` instead of exact `1720` (-4px!)**.
     - **`1440 * (230.0 / 100.0) = 3311.9999999999995` → `floor4` = `3308` instead of exact `3312` (-4px!)**.
   - **Fix:** Use exact 64-bit integer arithmetic for aspect widening (`(int64_t)dh * ax / ay`) and fit-inside scaling (`(int64_t)nw * s0h <= (int64_t)nh * s0w ? (nw, (int64_t)nw * s0h / s0w) : ((int64_t)nh * s0w / s0h, nh)`), THEN `& ~3`!
4. **Threshold and invariant flips caused by `floor4`:**
   - **Exact 16:9 flips to `wide = true`:** `480×270` (`16:9` exact, valid `WxH`) → `floor4` = `480×268` → `480/268 = 1.79104 > 16/9 + 0.01` → injects `render.aspect_ratio_x=120, y=67`! Same for `432×243 → 432×240` (`1.80:1`) and `560×315 → 560×312` (`1.795:1`).
   - **Wide flips to `wide = false`:** `aspect = 1788:1000` at `1080p` → `1080 * 1.788 = 1931.04` → `floor4 = 1928×1080` → `1928/1080 = 1.78519 < 1.78778` → drops Hor+ camera!
   - **Violates `4:3..4:1` parse invariants:** valid `964×241` (`4.000:1`) → `floor4 = 964×240` (**`4.017:1 > 4:1`**); valid `327×244` (`1.340 >= 4/3`) → `floor4 = 324×244` (**`1.328 < 4/3`**).
5. **Fit-inside, table match, and `N < 4` crash:**
   - `floor4(x) <= x` cannot exceed `N`, and all 4 table modes `{1280×720, 1920×1080, 2560×1440, 3840×2160}` are multiples of 8 (so exact table match is preserved, *provided* integer math prevents the ULP drop above).
   - **Zero-crash bug:** If `0 < N.w < 4` or `0 < N.h < 4` (e.g. `2×2`), `floor4` yields `0` → **division by zero** in `(double)w / h` and `SDL_CreateWindow(0, 0)`. Treat `N.w < 4 || N.h < 4` as invalid host dimensions!

### Decision 4 — *Fit-inside uniform cap `s = min(1, Nw/S0w, Nh/S0h)`, never upscales*
**Verdict: SOUND CORE RULE, MISSING POST-CAP MINIMUM HEIGHT GUARD.**
- Never upscaling explicit lower picks (`720p` → `1720×720` on `3440×1440`) is essential — players intentionally pick 720p/1080p for GPU performance (`recomp_run.log:3`).
- Shape preservation over screen coverage (e.g. `21:9` on `16:9` → `2560×1096` letterboxed) is also right — otherwise explicit aspect picks would silently stretch or ignore the user's choice.
- **Unaddressed edge:** Wide-on-narrow fit-caps shrink height below 720p with no lower floor: `32:9` on `1280×720` → `1280×360`; `4:1` on `1280×720` → `1280×320` (with `render_scale=67%` → `214px`, DLSS Ultra Perf `33%` → `106px`); `960×240` on `320×240` → **`320×80`** (violating the `240` floor enforced by the parser!).

### Decision 5 — *`vi_max_resolution` decoupled: success+mode ONLY on exact table match, `0xC72` otherwise*
**Verdict: CRITICAL BUG ON `< 16:9` `WxH` + UNTESTED LIVE VERIFICATION COMMAND.**
1. Decoupling `vi_max_resolution` from the Hor+ camera predicate IS the right architecture and cleanly fixes Round 1's narrow non-table clamping bug for `1364×768`, `1600×900`, `3024×1700`, `3200×1800`.
2. **CRITICAL BUG — `< 16:9` `WxH` anamorphic squish:** Passing `1600×1200` (4:3) or `2560×1600` (16:10) or `320×240` (4:3) through `vi_list_displays` + `vi_max_resolution → 0xC72` tells the engine to render a `4:3`/`16:10` framebuffer, while `wide_display()` returns `false`, so `svc_fs.cpp` omits `render.aspect_ratio_x/_y` and the engine renders a **16:9 camera** into a **4:3 / 16:10 target** — vertically squishing the entire game by **11.1%–33.3%**! (`design:120` literally brags about `1600x1200` without realizing it broke its geometry!)
3. **Unverified engine boundaries on `0xC72`:**
   - **Height > 2160** (e.g., `5120×2880` on a 5K Studio Display or 4K scaled "Looks like `2560×1440`", or `8192×6144` with `oversample`): upstream PR #52 only proved `width > 3840, height <= 2160` (`5120×1440`). Nobody has verified the engine's swapchain texture recreation when `height > 2160` or `height < 720` (`320×240`).
   - **Design doc's live verification (`design:176-179`) does NOT test narrow `0xC72` or a `4 mod 8` height:** On the owner's `3440×1440` panel, `RECOMP_RESOLUTION=2160` with `aspect=auto` is **wide** (`3440×1440`), and with `aspect=16:9` it caps to **`2560×1440` = exact table mode 2 (`vmax = 0`, NOT `0xC72`)**! You MUST run a boot with e.g. `RECOMP_RESOLUTION=1600x900` or `RECOMP_RESOLUTION=2044x1148` (or `1364x768`) to actually test narrow `0xC72` + `4 mod 8` height live!

### Decision 6 — *Oversample escape hatch demoted to undocumented (not templated, not migrated, not in `settings_lignes`)*
**Verdict: RIGHT DESIGN DECISION, TWO FACTUAL ERRORS IN THE RATIONALE & DOCS.**
1. **No data loss on menu save:** Contrary to `agy-phase2-request.txt:57-58` (*"so a menu save silently drops a hand-written hatch"*), `ini_remplacer()` (`settings_ecrire.cpp:89-93`) ONLY rewrites keys present in `cles` (`g_cles`) and preserves every other line in `recomp.ini` untouched. A hand-written `resolution_oversample = true` **survives every F1 menu save intact**!
2. **Keep it (don't delete it):** It is the ONLY workaround for laptop-primary + larger-external-secondary setups and A/B GPU benchmarking.
3. **Fix the false workaround documented in `design:54-55` and `DARWIN-DEFERRED.md:335-337`:** Both claim users can work around a smaller primary display *"with the hatch **or an exact WxH**"* — **FALSE**, because `exact WxH` IS fit-capped to the primary display unless the hatch is ALSO on (`test_darwin_wide_display.py:401-404`)! And `DARWIN-DEFERRED.md:336` says *"still oversamples on the external"* (backwards: it **undersamples**!).

### Decision 7 — *`WxH` parse: strict digits, `240..8192`, aspect `4:3..4:1`, full token, parse-then-commit*
**Verdict: FLAWED LOWER ASPECT BOUND (`4:3` STRETCHES!), EXTREME `240`/`8192` BOUNDS, AND 11 MISSING STRICTNESS TESTS.**
1. **Lower aspect bound `4:3` is wrong while `< 16:9` camera cvars are disabled:** Either restrict `WxH` to `>= 16:9` (with a small rounding tolerance, e.g. `w * 9 >= h * 16 - ...` or `>= 1.76`, matching the non-goal of no Ver+), OR verify and inject `render.aspect_ratio_x/_y` for `< 16:9` too.
2. **Bounds `240..8192` are questionable:** `320×240` is far below the Switch 2's 720p handheld floor (and `960×240` fit-capped drops below `240`); `8192×6144` (`4:3`, valid!) is 50.3MP (6× 4K, severe VRAM OOM risk with `oversample=true`). Something like `min >= 480` (or `>= 360`) and `max <= 7680` (or total pixel cap) is far safer.
3. **Overflow safety:** After verifying `errno != ERANGE && t >= 240 && t <= 8192` BEFORE casting to `int`, `w * 3 <= 24576` and `h * 4 <= 32768` cannot overflow even 16-bit signed math. The danger is unchecked `atoi` or casting before range check (`"4294968736x1440"` wraps mod 2³²!).
4. **Missing strictness / edge tests in `test_darwin_aspect_fov_settings.py:195-200`:**
   - `"+3440x1440"`, `"3440x+1440"`, `"3440x-1440"` (signs accepted by `strtol` without `isdigit(*p)`)
   - `"3440x 1440"` (whitespace after `x` skipped by `strtol` without `isdigit(*p)`)
   - `"3440x1440p"`, `"3440x1440foo"`, `"1920x1080.5"` (trailing chars tolerated if `parse_int` is mistakenly reused!)
   - `"3440x8193"` (height `> 8192` never tested!)
   - `"319x240"` (just below `4:3`, mirror of `"961x240"`, missing!)
   - `"999999999999999999999999x1080"` and `"4294968736x1440"` (`ERANGE` & 32-bit wrap!)
   - `"03440x01440"` (guards against accidental base-0 octal parsing where `01440` becomes `800`!)
   - `"1080p"` / `"720p"` backward compatibility (accepted by pre-feature `parse_int` at `settings.cpp:287`; currently untested whether preserved or intentionally broken).

### Decision 8 — *`nvnWindowInitialize` always opens the host window at the final virtual size*
**Verdict: HIGH / INTRODUCES A NEW 1PX BOTTOM-BAR BUG ON 16:9 1440P WINDOWED MODE + RETINA WINDOW BLOAT + MISSING `<= 0` GUARD.**
1. **New 1px black bottom-bar bug on standard 16:9 `1440p` windowed mode:**
   - Passing `(2560, 1440)` to `gfx_open_window()` (`present.cpp:727-728`) computes `g_w = 2560 * 2 / 3 = 1706`, `g_h = 1440 * 2 / 3 = 960`.
   - In `vk_render.cpp:10960-10964`, `1706 * 1440 = 2,456,640 < 960 * 2560 = 2,457,600`, so `dh = 2,456,640 / 2560 = 959`, `dy = (960 - 959)/2 = 0` → **row 959 is a 1px black bottom bar**! (Exact same integer-truncation bug as `2293×960`, now spread to standard 16:9 1440p!)
2. **Visible, quirky windowed-mode regressions:**
   - `720p` (`1280×720`) and `1080p` (`1920×1080`) both open a `1280×720` window (`width >= 1920` triggers 2/3 scale), while `1880×1056` opens a `1880×1056` window (47% larger than 1080p!).
   - On 2× Retina Macs, `gfx_open_window(1280, 720)` creates a `1280×720` **point** window (`2560×1440` backing pixels — 85% of a 14" MBP screen for a 720p pick!).
   - On Windows at 100% DPI (`present.cpp:194`), `e == 1.0` skips the work-area clamp, so a huge `WxH` (`8192×6144` with `oversample=true`) passes `5461×4096` straight to `CreateWindowW`.
3. **Removed defensive guard:** Deleting `t.b.w > 1 ? t.b.w : 1280` (`test_darwin_wide_display.py:501`) leaves no guard against `vw <= 0 || vh <= 0` (`SDL_CreateWindow(0, 0)` fails and leaves the process windowless!). Keep `vw > 1 ? vw : 1280, vh > 1 ? vh : 720`.

### Decision 9 — *Menu `vers()`: preserve exact width when picked height == current height, clear only on genuine height change*
**Verdict: HIGH / STILL CLOBBERS NON-TABLE `WxH` ON REVERT TAP + SILENTLY INERT ASPECT ROW + ZERO TESTS.**
1. **The Right-then-Left revert-tap clobber is NOT fixed:**
   - For ANY exact `WxH` whose height is not in `{720, 1080, 1440, 2160}` — e.g. `3840×1600`, `1600×900`, `3024×1700`, `1364×768` — `choix_de()` (`menu.cpp:347`) snaps `c.resolution` to the nearest class (`1440` for `1600`).
   - Tapping Right (`2160`) adds `"resolution"` to `g_cles` (`menu.cpp:638`). Tapping Left (`1440`) returns `g_c.resolution == g_depart.resolution` so the `relance` badge disappears (`menu.cpp:951`) — telling the user nothing changed.
   - Closing F1 runs `enregistrer()` → `vers(g_c, s)`: `kResolutions[3] (1440) != s.resolution (1600)` → **clears `s.resolution_w = 0` and overwrites `3840x1600` with `resolution = 1440`!**
   - **Real fix:** In `enregistrer()` (`menu.cpp:604-610`), skip writing any `relance` key whose `g_c.*l.v == g_depart.*l.v` (or in `vers()`, only overwrite `s.resolution` / clear `s.resolution_w` when `c.resolution != g_depart.resolution`). This ALSO fixes the identical latent revert-tap clobber on custom `aspect_ratio` like `43:18`!
2. **"Width pinned while `resolution_w` is set" UX trap:**
   - With `resolution = 3440x1440`, F1 displays `"1440p"` (indistinguishable from height-class `1440`). Changing Aspect ratio to `16:9` silently does nothing on relaunch, and the user cannot even switch from `3440x1440` to height-class `1440p` in one menu visit! At minimum, `tx_res` should display `3440x1440` (or `"1440p*"`) when `resolution_w` is active, OR changing Aspect ratio in F1 should clear `resolution_w` (since the user explicitly asked for a new aspect ratio!).
3. **Zero test coverage:** Neither `test_darwin_menu_aspect_fov.py` nor `test_darwin_aspect_fov_settings.py` tests `menu.cpp` `vers()`, `enregistrer()`, or `res_aide` for `resolution_w`.

### Decision 10 — *Probe harness: `gfx_screen_size` returns HALF of `gfx_screen_pixels` (universal-Retina simulation)*
**Verdict: HIGH / CLEVER IDEA WITH 2 FALSE-FAILURE TRAPS AND 4 FALSE-PASS BLIND SPOTS.**
- **False failures / constraints:**
  1. **Breaks on any odd backing screen:** `g_screen_w / 2` silently mutates the aspect ratio if `g_screen_w` or `g_screen_h` is odd — forcing the comment *"Every probe screen below is even x even"* and resulting in **ZERO odd-screen test cases** in the entire suite!
  2. **Over-constrains `auto` policy:** Hardcoding `size = pixels / 2` in every test makes it impossible to fix Decision #1 by keeping `resolution = auto` on points (conservative laptop default) while capping explicit picks against backing pixels. Better: pass `points_w, points_h` explicitly (or `scale` parameter) to `run_probe` so tests can distinguish 1×, 2× Retina, odd screens, and scaled macOS modes!
- **False passes (broken code that still passes 100% green):**
  1. Calling off-main-thread `gfx_screen_size()` for the auto-aspect ratio in `wide_display()` passes every test because `size` has the exact same ratio as `pixels`.
  2. Any bug in `present.cpp`'s `gfx_screen_pixels()` (dividing by `content_scale`, off-main-thread SDL call, missing Windows `#ifdef _WIN32` implementation, missing `gfx.h` declaration) passes every test because `present.cpp` is never compiled or scanned!
  3. Broken or missing provenance logging (`design:102-105`) passes every test because `logf` is stubbed empty (`line 50`).
  4. `test_oversample_hatch_keeps_alignment_but_drops_the_cap` (`line 447`) passes even if `oversample` is completely broken for exact `WxH` because `1921×1081 < 2560×1440`!

### Decision 11 — *Internal consistency of the 35 pinned probe cases*
**Verdict: 35/35 ARITHMETICALLY CONSISTENT WITH V2 SPEC, BUT 2 BROKEN TESTS & CRITICAL COVERAGE GAPS.**
- Independently verified all 35 `run_probe` / `assert_case` pairs in `test_darwin_wide_display.py` against the v2 rules (`floor4`, `s = min(1, Nw/S0w, Nh/S0h)`, `w/h > 16/9 + 0.01`, exact-table `vi_max_resolution`): **0 arithmetic contradictions** among the 35 cases (all gcd-reduced shapes match too: `3440×1440 → 43:18`, `3360×1440 → 7:3`, `2560×1096 → 320:137`, `3840×1600 → 12:5`, `4320×1080 → 4:1`).
- **Two actively defective tests found:**
  1. `test_darwin_wide_display.py:445-448` (`test_oversample_hatch_keeps_alignment_but_drops_the_cap`): screen `2560×1440` is larger than `1921×1081`, so the cap never engages — does NOT test dropping the cap!
  2. `test_darwin_aspect_fov_settings.py:527-531` (`test_template_documents_exact_resolution`): `assertIn("WxH", m.group(1) + self.cpp)` is a tautology (matches any occurrence of `"WxH"` anywhere in `settings.cpp`, even a code comment!) AND targets `kCleFormat` instead of `kTemplate`.
- **Two sloppy leftovers in `test_darwin_wide_display.py`:**
  - `PROBE_TEXTURE_SIZE = (1280, 720)` (line 197) is unused dead code.
  - `TEXTURE_OBJ` (`1280×720`) equals the `720p` fallback result (`line 420`), so that case doesn't prove `nvnWindowInitialize` used `vw, vh` instead of `t.b.w, t.b.h` (use e.g. `1000×500` or `3840×2160` for `TEXTURE_OBJ`!).

---

## "Also Hunt" Audit (Missing Tests, Interactions & `HEAD` Regressions)

1. **`HEAD` regression audit (`git diff HEAD`):**
   - `test_darwin_aspect_fov_settings.py`: all `HEAD` tests preserved intact.
   - `test_darwin_wide_display.py`: 5 `HEAD` cases updated deliberately for v2 (`21:9`/`32:9` screen widened to isolate from cap, `2296→2292` and `1934→1932` for `floor4`, `nvnWindowInitialize` always `vw, vh`). One slight scan weakening: `test_vi_max_resolution_only_answers_exact_table_matches` checks `kDisplayW[` but not `kDisplayH[` (line 509). One over-constrained scan kept from `HEAD`: `if (r > 4.0) r = 4.0;` pins exact variable naming (`line 517`).
   - Dirty `recomp/runtime/os/settings.h:26` still carries v1's `long resolution_w = 0;` (expected red state, just remember to update it to `int`).
2. **Missing test list (concrete gaps to fill before implementing):**
   - **`present.cpp` & `gfx.h` tests/scans:** `gfx.h` declares `gfx_screen_pixels(int*, int*)`; `present.cpp` defines it for BOTH `#ifdef _WIN32` and `#else` (SDL3); SDL3 snapshots on the main thread before signaling `g_cv`; `gfx_screen_pixels` does NOT divide by `SDL_GetDisplayContentScale`; `RECOMP_DPI=0` doesn't divide by zero in `present.cpp:808`.
   - **Odd backing screens & tiny `N < 4`:** e.g. `1365×768`, `1728×1117`, `2293×960`, and `2×2` (must not div-by-zero!).
   - **IEEE-754 ULP drop guard:** `3360×1440` fit inside `1720×720` → must yield `1720×720` (not `1716×720`!), and `aspect = 230:100` at `1440p` → `3312×1440` (not `3308×1440`!).
   - **`< 16:9` `WxH` decision:** test either rejecting `1600×1200`/`320×240` OR injecting aspect cvars (never silent 33% vertical squish!).
   - **`floor4` boundary cases:** `480×270` (`16:9`), `964×241` (`4:1`), `327×244` (`4:3`), `1788:1000 @ 1080p`.
   - **Menu `vers()` + `enregistrer()` + `ini_remplacer()` round-trip:** exact `3840×1600` surviving a Right→Left revert tap; hand-written `resolution_oversample = true` surviving an unrelated F1 menu save; `resolution = auto` emitting `"auto"` after clearing `resolution_w`.
   - **End-to-end `settings_init()` tests:** `RECOMP_RESOLUTION_OVERSAMPLE=1` env var and `--resolution 3440x1440` CLI arg.
   - **Launch log provenance test:** capture `logf()` in `WIDE_DISPLAY_PROBE` and assert the final size + provenance (`exact` / `capped` / `table mode`) is logged unconditionally.
   - **`render_scale`, DLSS/FSR, `nvnWindowSetCrop`, `refresh_rate` independence:**
     - `render_scale` + `DLSS/FSR`: verify minimum post-cap height keeps `rw, rh >= 32` even at `33%` (DLSS Ultra Perf) and `67%` (`render_scale`).
     - `nvnWindowSetCrop`: live boot check on a **narrow non-table `4 mod 8` size** (e.g. `RECOMP_RESOLUTION=2044x1148` or `1364x768`) verifying the game sets `window: crop 0,0 WxH` without clamping and renders cleanly through half-res/mip passes.
     - `refresh_rate`: assert `refresh_rate` (60/90/120) does not perturb `wide_display()` / `vi_max_resolution()`.
   - **Multi-monitor & runtime move (static cache):** document accurately (remove the false `exact WxH` workaround and fix "oversamples" → "undersamples" in `DARWIN-DEFERRED.md:335-337`).
