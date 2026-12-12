# Exact-resolution virtual display (no oversampling)

Status: design v5, 2026-12-11. Reviewed in four agy rounds (phase1-3-
review.md on the design, phase4-review.md verifying the landed fixes
against the code); every load-bearing finding from all four was verified
against the code and integrated. Corrections of earlier claims are marked
[vN wrong or caught]. Owner decision 2026-12-11: auto+auto exact-fit gated
to density-1x displays (recorded under Size selection).

## Intent

The game should render at the exact resolution it will be shown at. Picking a
resolution class larger than the host display (for example 2160p on a 3440x1440
panel) must not render a bigger image that the present path then shrinks. UHD
stays selectable for 4K-class displays, and the defaults (auto) keep working.

## Why (mechanism, verified)

There is no oversized host swapchain and no OS downscaling [v1 wrong: v1 blamed
macOS downscaling a 5160x2160 swapchain]. Verified in vk_render.cpp and
recomp_run.log:

- the host Vulkan swapchain is always created at the window/panel size
  (`caps.currentExtent` / `gfx_window_pixels`, create_swapchain);
- the game engine's internal NVN render targets are built at the virtual display
  size (e.g. 5160x2160 for a 2160p+auto pick on a 3440x1440 panel);
- `present()` blits the frame onto the swapchain with single-tap
  `VK_FILTER_LINEAR` when sizes differ.

So the waste is inside our own pipeline: ~2.25x pixels in every 3D/TAA/post-FX
pass plus VRAM, then a blurry/aliasing single-tap bilinear downscale at present.
Capping the virtual display removes exactly that cost.

## Goals

- Never render more pixels than the host display presents (unless explicitly
  opted in), measured in backing pixels, not points [v1 wrong: v1 capped against
  logical points, which on a Retina/HiDPI panel is half the real grid and would
  have crushed 2160p to 1080p on every 4K Retina Mac].
- `resolution = auto` + `aspect = auto`: exact-fit frame, zero resampling, on
  every density-1x panel shape (wider AND taller than 16:9; taller panels get
  an exact full-width 16:9 frame — Size selection, step 2, third bullet).
- Exact `WxH` values accepted in recomp.ini / RECOMP_RESOLUTION, aspect-bounded.
- Escape hatch `resolution_oversample` (env RECOMP_RESOLUTION_OVERSAMPLE, or a
  hand-written ini key) preserves the old supersampling behavior. Deliberately
  NOT in the ini template, NOT migrated, NOT emitted by settings_lignes
  [v1 wrong: v1 auto-migrated it into every player's ini as boilerplate; the
  menu write path filters by g_cles so the emission was dead code anyway].

## Non-goals / accepted limitations

- No live switching: resolution is read at launch.
- Ver+ camera: rendering taller-than-16:9 camera height is not attempted. What
  IS done: on density-1x displays taller panels get an exact-fit 16:9 frame
  instead of a table snap, which needs no camera change.
- Multi-monitor: the cap reference is the PRIMARY display's backing grid,
  snapshotted at launch (same seam the auto-aspect measurement already uses).
  A laptop-primary + larger-external-secondary setup UNDERSAMPLES on the
  external (renders only the primary's grid); the hatch restores uncapped
  behavior for that setup [v2 caught: v2 claimed an exact WxH could work
  around it too, but exact picks are fit-capped to the same primary grid;
  only the hatch actually escapes it]. Recorded in DARWIN-DEFERRED.md.
- Windowed mode: the window is smaller than the panel, so windowed still
  presents with scaling. The user-facing feature targets borderless (the
  default); recorded in DARWIN-DEFERRED.md with the 2293x960 1px bottom-bar bug.
- Launcher (lanceur.cpp, Windows/Linux): its `atoi` parse reads `3440x1440` as
  3440 and a launcher save rewrites the key corrupted. The macOS port does not
  use the launcher; fix deferred, recorded in DARWIN-DEFERRED.md.

## Design (launch-time, hle_gfx.cpp)

### Inputs

- `gfx_screen_pixels(&N.w, &N.h)` and NEW `gfx_screen_density()` (float), both in
  present.cpp, backed by ONE main-thread snapshot taken right after video init
  into globals [v1 missed: the existing readers call Cocoa display APIs from the
  guest thread]. Both functions only read the snapshot; readers never call SDL.
  - Ordering [v3 caught: v3's code took the lock and set g_video=true BEFORE
    measuring, so a guest thread woken by the notify could cache the 1920x1080
    fallback forever]: the snapshot is computed fully into locals and published
    BEFORE the lock/notify that wakes the readers. Nobody can observe a
    half-measured or fallback state that was later replaced.
  - pixels: `mode.w * mode.pixel_density`, no division by content scale.
  - density: `max(mode.pixel_density, content_scale)` [v3 caught: v3 read
    pixel_density alone, which fails open twice — Windows reports it as 1.0
    while the scaling lives in echelle_ecran(), and X11 leaves it 1.0 while
    putting the scale in the content scale; and a garbage <= 0.5 reading
    enabled exact-fit on a display whose grid was unknown]. Fail-closed on
    garbage: an unreadable density is treated as 4.0 (conservative, no
    exact-fit) with a log line; a failed mode measurement falls back to
    1920x1080 with the density kept UNKNOWN (4.0, no exact-fit), and the
    log suffix names its own cause [v4 caught: v4 left the !m fallback at
    density 1.0, letting auto+auto exact-fit engage on the fallback grid
    while the comment claimed conservative, and one shared suffix claimed
    "fallback 1920x1080" even when only the density was garbage]. Density
    > 1 means the OS presents through a scaling stage, where "exact"
    rendering is ambiguous.
  - Windows branch: `gfx_screen_density()` returns `echelle_ecran()`
    (GetDpiForSystem/96, RECOMP_DPI-aware) [v3 caught: it hardcoded 1.0, so a
    150% Windows display took the exact-fit path]. RECOMP_DPI (test-only)
    overrides the scale k, which both the points AND the density gate read, so
    the DEV-NOTES 2026-11-12 contract (RECOMP_DPI=144 -> conservative 720p
    table pick) holds on every platform.
  - `#else` SDL3 branch feeds the rest; `gfx_screen_size()` (points) stays for
    the auto height-class pick and reads the same snapshot [v2 caught: its old
    implementation called SDL from the guest thread]. RECOMP_DPI values are
    guarded against <= 0.5 [v2 caught: `atoi` of `0` divided by zero].
  - The cap therefore always has a reference; there is no 0x0 skip path
    [v1 wrong: v1 tested a 0x0 skip-cap path that present.cpp never produces].
    Defensive only: `hle_gfx` still treats degenerate grids (either dim <= 0,
    or < 16, where floor-4 could yield a zero column) as no-cap/no-exact-fit
    [v2 caught: div-by-zero and 0-size window; v3 raised the floor from 4 to 16
    — a 7x4 grid made aligne4 produce 0 and the widen test divide by it].

### Size selection (static-cached, replacing wide_display internals)

1. Requested size S0:
   - exact `WxH` (resolution_w set): S0 = (W, H), aspect-bounded at parse time
     to [16:9 - 0,01 .. 4:1] (int64: `900*W >= 1591*H`, `W <= 4*H`; see
     Settings) so shapes the camera cannot present geometrically, degenerate
     or not, never reach the engine [v2 caught: v2's 4:3 lower bound let a
     4:3 WxH reach the engine, where the 16:9-only camera cvar mechanism
     squishes the image 11-33% vertically. v3 caught: v3's strict `W*9 >= H*16`
     lower bound rejected the engine's own floor-4 outputs — 1364x768,
     1360x768, 1921x1081 are all legal picks at their nearest class].
   - height-class H (720/1080/1440/2160): width = H widened by the aspect
     ratio when wider than 16:9 + hysteresis (int64: `900*ax > 1609*ay`,
     the same 0.01 band as the camera predicate) and never narrowed
     [v3 caught: v3's plain `aw > dw` widened at ratios that merely touch
     16:9 — 1366:768 at 1440p widened to 2561, the cap floored it to
     2560x1436, four black rows; 1787:1000 at 1080p widened to 1929 ->
     1928x1072, flipping the wide camera on]. The auto aspect ratio is read
     from PIXELS (n.w/n.h), not points [v3 caught: points are lround-rounded;
     at 133% the ratio drifts across the threshold], clamped to 4:1.
   - auto resolution: height class auto-picked as today from POINTS
     (`gfx_screen_size`, the deliberate conservative default documented in
     DEV-NOTES 2026-11-12: "switching to the real size would make the game
     heavier after an update, on laptops above all") [v2 caught: v2 measured
     the auto pick in backing pixels, a 4x-7x out-of-box GPU load jump on
     Retina laptops, inverting the feature's own goal].
2. auto+auto exact-fit (both resolution AND aspect auto), gated to density 1x
   (OWNER DECISION 2026-12-11):
   - `gfx_screen_density() > 1.0`: NO exact-fit; fall back to the conservative
     table pick from points (unchanged laptop/scaled-mode behavior; exact
     sharpness there needs an explicit WxH or class, never the default).
     Scaled macOS modes would otherwise render their backing grid (e.g. 4K-as-
     2560x1440 presents a 5120x2880 backing) and oversample the physical panel
     through WindowServer: the exact thing this feature removes [v2 caught].
   - density 1x, native aspect >= 16:9 up to 4:1: S0 = N exactly (the auto
     ratio is clamped at 4:1 like every auto ratio, so a spanned 5.33:1 grid
     widens to 4320x1080 via the table path rather than an exact-fit; exact
     native fits only happen inside 16:9..4:1).
   - density 1x, native aspect taller than 16:9: S0 = exact full-width 16:9
     frame (w = N.w, h = N.w * 9/16), always inside N. Pixel-perfect instead
     of a blurry table snap on 16:10 panels [v1 deferred this; unnecessary,
     the frame stays 16:9 and needs no Ver+ work; the aspect-preserving
     present blit letterboxes it, vk_render.cpp ~10956, never stretches].
     Accepted edge (v3): a PORTRAIT panel (1080x1920) floors its frame to
     1080x604, which reads 1.78808 — just over the 1.78778 wide threshold —
     so the camera cvars engage as if wide. The letterboxed frame is still
     pixel-perfect and the FOV gain is ~0.03%; accepted and pinned by probe.
   - Owner's 3440x1440 (density 1x): identical to pre-feature in every
     observable (proved by review round 2 from recomp_run.log).
3. Cap (hatch off), ALL INTEGER (int64 cross-multiplication, no double
   anywhere in the size path) [v2 caught: `s0w * (nw/s0w)` in IEEE doubles
   drops 4px on exact multiples, e.g. 3360 * (1720/3360) = 1719.999...8 ->
   floor4 = 1716]:
   - if S0 fits inside N (s0w <= Nw && s0h <= Nh): S = S0.
   - else: S = the larger of the two axis-exact fits: if (int64)Nw * s0h <=
     (int64)Nh * s0w, S = (Nw, (int64)Nw * s0h / s0w); else S =
     ((int64)Nh * s0w / s0h, Nh). Same result as uniform scale, exact.
   - Hatch on: S = S0.
4. Alignment: every final dimension is floored to a multiple of 4, applied
   ALWAYS, including s == 1 and exact inputs [v1 wrong: lround-even could round
   above N on odd panels, skipped rounding entirely at s == 1, and allowed odd
   half-res heights; floor-4 guarantees <= N when capped and even half-res].
   Documented tradeoff (kept deliberately): on non-multiple-of-4 inputs it can
   shave up to 3px (1366x768 -> 1364x768, two 1px black columns on the panel)
   and can shift the final shape across the 16:9 + 0.01 camera hysteresis or
   the 4:1 clamp by under 1% (e.g. 1788:1000 at 1080p -> 1928x1080 reads
   1.7852, just under 1.7878); the parse bounds keep a safety margin from
   both edges so no accepted input flips INTO degenerate territory, and all
   four table entries are multiples of 8 so exact table matches are preserved.
5. Logging, one FINAL line per launch [v3 caught: v3 kept a pre-alignment
   "capped to the screen grid" line whose numbers disagreed with the final
   line, and logged the uncapped display_mode size before exact picks]:
   `virtual display: WxH (origin)( (capped from AxB))?(, wider than 16:9)?`
   with origin `exact` (auto+auto exact-fit), `exact WxH`, or `table mode`
   [v3 caught: v3 printed "(capped (capped from ...))" — the word twice; the
   origin provenance is kept and the trace says "capped" once]. display_mode()
   logs its `display table mode:` line ONLY in the table branch, after the
   branch is taken [v1 wrong: display_mode() logged the uncapped table size
   and wide_display only logged a misleading "widened" line].

### Engine interface (decoupled predicates) [v1 wrong: conflated]

v1 used one width-vs-table predicate for three different decisions, and the
planned shape replacement provably disagreed with it on valid pre-feature
inputs (e.g. aspect 59:33 at 1080p). v2 separates them:

- Camera cvars (`render.aspect_ratio_x/_y`, svc_fs.cpp): injected when the FINAL
  shape is wider than 16:9 + 0.01, values gcd-reduced from the final size.
  Unchanged mechanism, fed the capped size.
- `vi_max_resolution`: return success with mode m ONLY when the final size is
  exactly `kDisplayW[m] x kDisplayH[m]` (the clamp is then the identity); return
  0xC72 for every non-table size, narrow or wide. The engine's documented
  fallback keeps the ListDisplays size unclamped, so nothing is ever silently
  reduced or per-component distorted. Narrow 0xC72 is only ever geometrically
  correct because the parse bound (see Settings) guarantees every WxH shape is
  >= 16:9 - hysteresis [v2 caught: v2 allowed 4:3 WxH, where the engine's
  16:9-only camera cvar mechanism squished the image 11-33% vertically];
  density-gated auto exact-fit (16:9 frames) and fit-capped picks inherit the
  same guarantee. The 0xC72 path is already production-proven for wide sizes
  since 2026-12-10; extending it to narrow non-table sizes is the same
  mechanism and is live-verified in the boot test on a narrow non-table size
  (RECOMP_RESOLUTION=1600x900), not only on table-capped sizes
  [v2 caught: the v2 boot check only ever hit vmax=0].
- `gfx_virtual_display()` keeps its export contract for svc_fs.cpp: it reports
  the final size and whether the shape is wide (camera predicate above).
- `nvnWindowInitialize`: open the host window at the final virtual size in ALL
  cases [v1 missed: the else branch opened it at the engine's initial texture
  size, e.g. 3840x2160, for narrow/capped sizes]. Units are unchanged:
  gfx_open_window takes the render size in pixels exactly as the wide path has
  passed it since 2026-12-10; the windowed 2/3-scale + usable-bounds fit in
  present.cpp (points, SDL_WINDOW_HIGH_PIXEL_DENSITY) is untouched, so windowed
  presentation keeps its existing scaling behavior (deferred) while borderless
  fullscreen, the case this feature targets, presents 1:1 when the virtual size
  equals the backing grid. Keep the degenerate-size guard at the call site
  (`vw > 1 ? vw : 1280, vh > 1 ? vh : 720`) [v2 caught: deleting it exposed a
  0-size SDL_CreateWindow]; the 2/3-scale windowed odd-height rounding
  (2560x1440 -> 1706x960 -> one black row) is the same class as the deferred
  2293x960 windowed bar and stays deferred with it.

### Settings

- `Settings::resolution_w` (int, 0 = height-class). `resolution` carries the
  height of an exact pick. [v1 note: long was pointless, max is 7680]
- parse: strict digits `WxH` (only the ASCII `x` separates; a value that
  contains ANY separator-looking character (x, ×, :) but is not a valid WxH
  is rejected outright [v3 caught: "1440×900" and "1440:900" fell through to
  the lenient parse_int, which took the prefix and silently accepted 1440]),
  each dimension 360..7680, aspect within [16:9 - 0,01 .. 4:1] in int64
  (`900*W >= 1591*H` lower, `W <= 4*H` upper; the 0.01 hysteresis on the
  lower bound is one-sided on purpose — it must ACCEPT the engine's own
  floor-4 outputs like 1364x768, while the widen threshold stays the
  camera's `900*ax > 1609*ay` [v3 caught: a strict W*9 >= H*16 lower bound
  rejected 1364x768, 1360x768 and 1921x1081, all shapes the engine itself
  produces]), full token, parse-then-commit so invalid input keeps the prior
  value [v2 caught: bounds 240..8192 admitted sub-720p oddities and
  8192x6144 (50MP, OOM bait)]. strtol with errno ERANGE checked before
  narrowing to int (huge digit strings, 32-bit wraps); leading zeros parse
  as decimal (base 10), signs, whitespace and trailing junk rejected by
  isdigit scanning before strtol (the lenient parse_int suffix behavior
  stays for height classes only: "1080p" keeps working [v2 caught:
  untested backward compat]). Height-class picks ALWAYS reset resolution_w
  to 0 — including the plain-class parse path [v3 caught: the class path
  left a stale out_w behind, resurrecting an exact width the caller never
  asked for]. One overload only (the 3-arg with nullable out_w); the
  dead 2-arg wrapper is deleted [v3 caught. v4 caught: the nullable call
  is class-only — a value carrying a separator (WxH form) is REJECTED for
  a null out_w instead of crashing on the unguarded width write].
- settings_lignes emits `resolution` as `WxH` when resolution_w is set.
  This is the serialization contract for exact sizes, pinned by the
  lignes probe; the MENU path never exercises it [v4 caught: v4 claimed
  a "menu save round-trips" the exact size, but vers() always clears the
  width before settings_lignes runs — an exact size survives a menu save
  by NOT being written, which is the whole point of valeur_changee's skip].
- startup settings log includes the exact width when set.
- The hatch stays parseable from env and hand-written ini keys ONLY, never
  in the template, never migrated. Verified fact (round 2): a hand-written
  `resolution_oversample = true` SURVIVES every F1 menu save byte-for-byte,
  because ini_remplacer only rewrites keys the menu owns
  (settings_ecrire.cpp ~line 89) [v2 caught: v2's rationale claimed menu
  saves drop it]. No data loss; nothing to round-trip.


### Menu (F1)
- enregistrer(), the real fix for the revert-tap clobber [v2 caught: the v2
  vers() height-comparison only protected heights in the class table; a
  non-table exact size (3840x1600) was STILL clobbered by a Right-then-Left
  tap, because choix_de() snaps 1600 to the 1440 class and the final Left
  looks like a genuine change. v3 caught: comparing against g_depart
  (session-start) breaks the SECOND menu visit — boot 3440x1440, F1 writes
  2160, F1#2 writes 1440: no change vs boot, so nothing is written and the
  ini keeps 2160 forever; and an all-reverted close called
  settings_enregistrer with an EMPTY line list, whose false return logged a
  fake failure and leaked the g_cles dirty set]: the row is written when its
  value differs from the WRITTEN state (`g_ecrit`, a third Choix: g_depart =
  boot value, never touched, for the "next launch" badge; g_ecrit = what the
  ini says NOW, initialized at menu init and updated PER WRITTEN LINE after
  every successful write — sync_ecrit(groupe) copies only the fields whose
  rows actually went to disk [v4 caught: v4's blanket `g_ecrit = g_c` also
  copied fields changed outside the menu (Alt+Enter/F11 flip window_mode
  live without touching g_cles), desyncing the written state from the ini
  so a later genuine window_mode change looked already-written and was
  lost; g_c = the live rows). A tap sequence that returns a row
  to its written value writes nothing for it (an exact WxH or a hand-written
  aspect ratio survives a browse); a row returned to its BOOT value on a
  second visit IS rewritten (g_ecrit moved when the first visit wrote). An
  empty line list clears g_cles and returns without calling
  settings_enregistrer (no fake error log, no leak).
- vers() always writes the plain class: `s.resolution = kResolutions[c]`,
  `s.resolution_w = 0` [v3 caught: v3's preserve rule compared against the
  immutable settings() snapshot, so from a 3440x1440 boot the plain class
  1440 was UNREACHABLE — vers saw "no height change" and resurrected the
  boot width]. The exact size's survival across a browse is entirely
  valeur_changee's skip; picking a different class writes the class alone
  (help text says so).
- Exact sizes are width-pinned by design: an exact pick implies its own
  shape, so the aspect row has no width effect while resolution_w is set
  (help text says so).
- res_aide FR/EN help text: explains the cap (picks larger than the screen
  are reduced to fit), exact ini sizes, browse-keeps / change-drops for the
  exact width, and the aspect-row interaction.
- The row label keeps height-class entries; no dynamic labels (the choix row
  machinery is static). Accepted UX limitation: the row shows the nearest
  height class for an exact ini size; the exact size is visible in the log and
  the ini.

## Approaches considered

- A: per-component clamp. Rejected: silently changes shape, can flip the wide
  camera on.
- B: fit-inside uniform scale, shape preserved (chosen).
- C: cap heights only. Rejected: 32:9 still oversamples horizontally.
- D: physical-panel pixels via CGDisplayMode instead of backing pixels.
  Rejected: backing pixels are what the swapchain presents.
- E: exact-fit auto+auto everywhere. Rejected (OWNER DECISION 2026-12-11,
  review round 2): a deliberate reversal of the documented conservative
  laptop default (DEV-NOTES 2026-11-12), a 4x-7x out-of-box GPU jump on
  Retina machines and OS-level oversampling on scaled modes; auto+auto
  exact-fit is gated to density-1x displays, where the backing grid IS the
  physical panel.

## Verification

Probe test (test_darwin_wide_display.py, one fresh process per case, density
now a probe argument so 1x and Retina cases are both pinned) plus settings
parse cases (including the strictness battery: signs, whitespace, trailing
junk, ERANGE, 32-bit wraps, "1080p" compat; v3 additions: the engine's own
floor-4 shapes 1364x768 / 1360x768 / 1921x1081 VALID, 03440x01440 VALID
(leading zeros are decimal), 1350x768 INVALID, the Unicode/colon forms
1440×900 and 1440:900 INVALID [v3 caught: they parsed as the class 1440])
and menu source scans (v3 hardened: the scans match real code, not comments
or loose substrings — valeur_changee vs g_ecrit asserted in code, the empty-
lines early return, vers()'s `resolution_w = 0` always-write, the snapshot
ordering (mesurer_ecran before the g_video publish) inside the boucle
principale body, the 900/1609 widen hysteresis and its depasse_16_9 gate,
the grille floor 16, both
platform getters with the scan split at #else, the hatch template keys
(kTemplate too, not only kCleFormat), and the DPI floor guard pinned to the
code's own spelling); full `pytest verif/`;
`link.py`; hidden-window boots checked against the single final launch log
line reporting the size with provenance:
- RECOMP_RESOLUTION=2160 on a capped screen: the capped size, provenance and
  the "(capped from AxB)" trace in the ONE final line.
- RECOMP_RESOLUTION=1600x900: narrow non-table 0xC72 live (vmax path, engine
  keeps display size) plus a 4-mod-8 height through the half-res passes
  [v2 caught: the v2 boot only ever produced vmax=0 on a table size].
- RECOMP_DPI=144: the conservative table pick holds (DEV-NOTES contract —
  density now reads the RECOMP_DPI-driven scale, not raw pixel_density).
- Default auto+auto on the owner's 3440x1440 (density 1x): exact native.
- A density-2x probe case pins the conservative auto fallback; present.cpp
  scans pin the main-thread snapshot, the no-content-scale-division, the
  Win32 branch, and the RECOMP_DPI<=0 guard.
