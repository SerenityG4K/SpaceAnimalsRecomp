# Ultrawide (Hor+) + live FOV slider — design

Date: 2026-12-10. Status: design approved-pending. Target: macOS ARM64 port (`port/macos-arm64`),
Apple M2 Pro, the owner's 3440×1440 (43:18 ≈ 21:9) display. Keep Windows/Linux behavior intact.

## Intent and why

The game renders a fixed 16:9 image pillarboxed on the owner's ultrawide screen (black bars left/right).
The owner wants the game to **fill the ultrawide screen natively** and a **field-of-view slider usable
live (no restart)** so they can adjust the view and immediately see the difference.

Chosen experience (owner): **Hor+** — keep the vertical view, extend horizontally so you see more on the
sides, no distortion. The FOV slider adjusts the **vertical FOV** live; the ultrawide aspect extends the
horizontal view automatically.

## Goals

- Native ultrawide rendering at the screen's shape (`auto` → 3440×1440 / 43:18), Hor+ (see wider, not stretched).
- Aspect-ratio setting: `16:9` | `21:9` | `32:9` | `auto`; `RECOMP_ASPECT` env. **Default `auto` on macOS**
  (fills the owner's screen out-of-box); **`16:9` default on Windows/Linux** (behavior intact). Applies at launch.
- A live **FOV slider** in F1 › Graphics: a **multiplier on each camera's native vertical FOV** (default 1.0×,
  range ~0.5×–2.0×), applied to all cameras so cutscenes keep their relative framing; no restart.
- HUD/menus stay 16:9 centered (not stretched); the 3D scene fills the width.
- macOS-first; the runtime mechanism stays platform-neutral so Windows/Linux can adopt it.

## Non-goals / anti-goals

- **HDR10 is out of scope** for this feature — documented as future work (PR #52 bundles it; we take only aspect-ratio).
- No stretched ("scale to fill") or Vert- (crop) ultrawide — the owner rejected both.
- No change to the default 16:9 experience when aspect_ratio = 16:9.
- Anti-goal: a FOV change that requires a restart, distorts the image, or breaks the HUD/cutscenes.
  (Aspect ratio is launch-time by design — PR #52's mechanism; only the FOV slider must be live.)
- Anti-goal: publishing any ROM-derived data, generated code, shaders, caches, or saves.

## Constraints

- The engine clamps its swapchain to a 16:9 max-resolution table (`nn::vi::QueryDisplayBufferMaxResolution`).
- The virtual display is a fixed 16:9 table: `kDisplayW/H[4]` in `runtime/os/hle_gfx.cpp:77`;
  `display_mode()` (`hle_gfx.cpp:78`) auto-picks the largest 16:9 mode fitting the host screen
  (3440×1440 → mode 2 → 2560×1440, the pillarbox source). `vi_list_displays` (`:93`) and
  `vi_max_resolution` (`:188`) report it to the game.
- The view-projection matrix is captured in the prepass fragment bank 7, words 32-47 (column-major);
  the vertex shader reads the same. FOV/near/far are derivable from it (`dlss_plans_camera`,
  DEV-NOTES ~3272; ~35° in cutscenes).
- The menu already has a continuous slider control `curseur(vue, nom, &Choix::v, pas, tx, cle, ap)`
  (`runtime/os/menu.cpp:434`) with a live apply callback (`ap_vib`, `ap_nettete`); render-scale uses
  discrete `choix`. A FOV slider uses `curseur` + a live `ap_fov`.
- Some backdrops are 16:9 images (the title Earth ends before the left edge in 32:9) — known limit.
- Two screens needed centering in upstream testing (post-mission report, Tactical Advice loading) — verify on macOS.

## Approaches considered

- **A. Adapt upstream PR #52's aspect-ratio mechanism + add a live FOV slider. (CHOSEN)**
  PR #52 (sKuhLight, "HDR10 + native ultrawide 21:9/32:9") is rebased onto our exact base `c2b720d`
  (Liam-Newell:hdr-ultrawide-rebased) and independently tested at 3440×1440 / 5120×1440 (MrDoubleJJ).
  Mechanism: wider than 16:9, the virtual display keeps the mode height and takes the chosen width;
  `QueryDisplayBufferMaxResolution` reports "not supported" so the engine keeps the wide size and
  recreates its own window textures there; `render.aspect_ratio_x/_y` cvars give the camera the wider
  ratio (Hor+); HUD/menus stay 16:9 centered. Pro: proven, tested at the owner's resolution, minimal
  reinvention. Con: Windows-tested, needs macOS adaptation; the FOV slider is new (not in PR #52).
- **B. Implement ultrawide from scratch + FOV slider.** Full control but reinvents what PR #52 solved
  and tested; more risk. Rejected.
- **C. FOV slider only (widen FOV, keep 16:9 RT pillarboxed).** Does not fill the screen. Rejected
  (fails the owner's core ask).

## The how (decided)

- **Decisions (owner):** Hor+ ultrawide; **aspect launch-time** (PR #52 mechanism), **FOV slider live**;
  **macOS default `auto`** (Windows/Linux keep `16:9`); FOV = **multiplier on each camera's native vertical FOV**
  (default 1.0×, all cameras incl. cutscenes); `auto` uses the **primary display** (owner's 3440×1440), launch-time
  snapshot; HDR excluded (future work).
- **Ultrawide mechanism (adapt PR #52 commit `9d405ca2d`; its runtime is platform-neutral — the maintainer
  confirmed "nothing here is Windows-only in the runtime" — so it applies to macOS nearly directly):**
  1. `aspect_ratio` setting: `settings.h` adds `aspect_x/aspect_y` (int); `settings.cpp` parses
     `16:9|21:9|32:9|auto|l:h` (4:3..4:1), adds the `kCleFormat` ini block + `RECOMP_ASPECT`. `auto`/`screen`
     → 0,0 (use the host screen's pixel ratio); **default `auto` on macOS, `16:9` on Windows/Linux**. `auto` snaps
     to the screen's exact ratio
     (3440×1440 → 43:18) measured in real pixels.
  2. `hle_gfx.cpp` `wide_display(w,h)` (exported as `gfx_virtual_display`, declared in `gfx.h`): height =
     `kDisplayH[display_mode()]`, width = height × ratio rounded to even, only when wider than 16:9.
     `vi_list_displays` reports it; `vi_max_resolution` returns **0xC72 (not supported)** when wide, so the
     engine keeps the wide size and recreates its own window textures; `nvnWindowInitialize` opens the host
     window at the wide size (`gfx_open_window(vw,vh)`).
  3. `svc_fs.cpp recomp_cvars` injects `render.aspect_ratio_x/_y` (the reduced ratio) so the camera renders
     Hor+ — without them the engine keeps a 16:9 camera and stretches the image.
  4. HUD/menus stay 16:9 centered (the engine keeps its 16:9 canvas; nothing to do). Present fills the window.
  5. macOS-specific verify: `present.cpp gfx_screen_size` already reports the host display; confirm the host
     window + swapchain + present copy fill the wide ratio (no ≤2px bars). Add the F1 menu aspect row.
- **Live FOV slider (new) — multiplier on native FOV, all cameras:**
  1. `fov` setting = a multiplier on each camera's native vertical FOV (default 1.0×, range ~0.5×–2.0×,
     step 0.05×). 1.0× = the game's native framing; >1 = wider (see more), <1 = tighter (zoom in).
  2. `curseur(V_GRAPHISMES, "fov", &Choix::fov, pas, tx_fov, "fov", ap_fov)`; `ap_fov` applies live.
  3. Each frame, read the camera's native vertical FOV from its VP matrix (`dlss_plans_camera` math,
     `vk_render.cpp:7210`: `fovY = 2·atan(l/ly)`, `l=√(v[3]²+v[7]²+v[11]²)`, `ly=√(v[1]²+v[5]²+v[9]²)`),
     compute `fovY_new = mult × fovY_native`, and scale the VP y row `(v[1],v[5],v[9])` by
     `tan(fovY_native/2)/tan(fovY_new/2)`. Applied to every camera (gameplay, cutscene, PiP) so cutscenes keep
     their relative framing. The matrix is the prepass bank 7 words 32-47 (current VP) and 96-111 (previous-frame
     VP — `vk_render.cpp:7142 memcpy(k.vp_jeu_prec, f+96, …)`). **Critical (grill): scale BOTH the current and
     previous VP y-rows by the same factor in the UBO copy** (guest memory untouched, like the fog fix) — the
     prepass computes motion vectors from current-vs-previous VP, so patching only the current VP smears TAA every
     frame. Builder confirms the exact UBO/words, combined VP vs separate projection, and near/far handling.
     Horizontal FOV follows via the aspect (Hor+).
  4. No restart: the patch reads the live multiplier each frame; the slider's apply callback updates it.

## What's left to the builder

- Exact PR #52 aspect-ratio diff to adapt (fetch Liam-Newell:hdr-ultrawide-rebased, isolate the
  "Aspect ratio" commit; exclude HDR commits).
- The precise projection-matrix patch for live vertical FOV (which UBO/words; how to separate the
  projection from the view-projection; near/far handling; cutscene vs gameplay FOV).
- FOV range/default and slider step; persistence in recomp.ini.
- macOS verification: title, training, Corneria combat, cutscenes, the two centering screens;
  HUD/menu placement at 21:9; the 16:9-backdrop limit; snapshot/readback oracles.
- Guard tests (tamper-verified) for the aspect setting + cvar injection + FOV patch wiring.
- Document HDR as future work in DARWIN-DEFERRED.md / the plan.

## Verification

- `aspect_ratio=auto` on 3440×1440 renders natively at 3440×1440, Hor+ (see wider), HUD centered, no bars.
- FOV slider changes the view live (no restart); default matches native; range clamps.
- `aspect_ratio=16:9` is bit-identical to today (no regression).
- Full `verif/` suite green; new guard tests fail on regression.
- Measure via the .app (LaunchServices) for true fps; confirm no perf regression at the wider resolution.

## Risks / known limits

- 16:9 backdrop images don't extend to the edges (title Earth) — accepted, documented.
- Cutscene framing at 21:9 (FOV ~35°) — verify; the FOV slider must not break cutscenes.
- Wider resolution = more pixels = GPU cost; verify 60 fps holds at 3440×1440 on M2 Pro.
- The live FOV projection patch must not corrupt TAA/motion vectors (the VP matrix is also used for
  camera cuts / DLSS-FSR); verify no ghosting at cuts.