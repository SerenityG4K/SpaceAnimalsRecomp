# Ultrawide (Hor+) + live FOV slider — design

Date: 2026-12-10. Status: design approved and implemented on `port/macos-arm64` (final review READY).
Target: macOS ARM64 port (`port/macos-arm64`), Apple M2 Pro, the owner's 3440×1440 (43:18 ≈ 21:9) display.
Keep Windows/Linux behavior intact.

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
- **Live FOV slider (landed) — multiplier on native FOV, all cameras:**
  1. `fov` is a percent multiplier on each camera's native vertical FOV (default `100` = 1.0×, range 50–200,
     step 5 in F1). Above 100 the view widens; below 100 it zooms in.
  2. `g_lignes` uses a custom `Ligne{V_GRAPHISMES, G_CURSEUR, "fov", &Choix::fov, 50, 200, 5, …, ap_fov}`
     because `curseur()` hardcodes 0–100; `ap_fov` updates the live setting. `begin_frame()` clamps and latches
     `settings().fov` once per `g.cur_frame`; `draw_verrouille()` snapshots `g.fov`, so partial submissions of
     one frame use one multiplier.
  3. Each bank-7 UBO bind in both vertex and fragment stages is intercepted when `fov != 100` and
     `mem_valid(addr, range)` covers the whole descriptor. The renderer copies the bank into a ring-buffer slice
     (guest memory is untouched) and scales complete column-major Y rows, translation included:
     - split-projection words 17/21/25/29 and current-VP words 33/37/41/45 by one per-binding `factor` derived
       from the current VP's own native vertical FOV;
     - previous-VP words 97/101/105/109 by an independent `prev_factor` derived from the previous VP's own
       native vertical FOV.
     Invalid, orthographic, or tangent-pole-crossing matrices stay native; an unusable previous VP does not block
     the current one.
  4. Patched slices use a 2-entry cache keyed by bank generation, guest address, byte range, FOV, and the full
     original bytes, so alternating stage bindings and in-place guest updates do not re-copy every draw.
     Horizontal FOV follows the aspect ratio (Hor+).

## Implementation notes (landed)

- The PR #52 aspect-ratio adaptation, F1 persistence, aspect-cvar injection, live FOV patch, and guard tests are
  implemented on `port/macos-arm64`.
- HDR remains future work in `recomp/DARWIN-DEFERRED.md`.
- `volumetric_fog` defaults to `true`; toggling it in F1 is restart-applied (`relance = true`). Its compute is not
  yet FOV-aligned, so when `fov != 100` users should turn Fog off in F1 Graphics or set `volumetric_fog = false`.
  On Windows the F1 Fog row is hidden, so the INI setting is the only workaround there.
- Remaining interactive/runtime verification and cosmetic follow-ups are tracked in `recomp/DARWIN-DEFERRED.md`.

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

## Follow-up (2026-12-11)

- Exact-resolution cap: the virtual display no longer exceeds the host panel's native grid; a 2160p
  pick on a smaller panel renders at most the panel size. See `2026-12-11-exact-resolution-design.md`.
