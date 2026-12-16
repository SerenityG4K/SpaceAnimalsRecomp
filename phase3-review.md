# Exact-Resolution Implementation — Contrarian Review (Round 3)

Scope: read-only forensic review of the design v3 implementation (`port/macos-arm64`, 11 modified files + `docs/plans/2026-12-11-exact-resolution-design.md`).

---

## Verdicts (worst first)

1. **#9 (`present.cpp` `mesurer_ecran` ordering & concurrency) — BLOCKER (C++ data race / UB + guaranteed wakeup race):** `gfx_boucle_principale()` sets `g_video = true` and calls `g_cv.notify_all()` ([present.cpp:681-687](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L681-L687)) **before** calling `mesurer_ecran()` ([present.cpp:693](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L693)). Worse than an int tear: `mesurer_ecran()` pre-writes `1920x1080` / `1.0f` to the five non-atomic globals at line 550 and **then** makes three SDL/Cocoa/Wayland display queries, opening a millisecond-wide window where any reader waking from `g_cv.wait()` reads valid-looking `1920x1080` / `1.0f` (or mixed pixels + stale `1.0f` density) and permanently poisons `wide_display()`'s static cache. Win32 also hardcodes `density = 1.0f`.
2. **#6 (`menu.cpp` `valeur_changee` + `enregistrer`) — BLOCKER (breaks reverting ANY of the 22 menu settings on a 2nd F1 open + fake write error on every revert-tap):** The 22-key `Choix` map and `g_volume_change` ordering are right, **but** comparing against immutable boot-time `g_depart` ([menu.cpp:615-636](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L615-L636), only assigned at [menu.cpp:944](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L944)) means changing any setting in F1 open #1 (saved to disk) and changing it back to its boot value in F1 open #2 silently writes **nothing** (stale value resurrected on next launch). Worse, every revert-tap builds an empty `lignes`, passes it to `settings_enregistrer({})` which returns `false` ([settings_ecrire.cpp:128](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings_ecrire.cpp#L128)), logs `"0 setting(s) could NOT be written"`, and skips `g_cles.clear()` so `g_cles` stays dirty forever.
3. **#7 (`menu.cpp` `vers()` + `enregistrer`) — BLOCKER (genuine resolution changes fail to write + `1440p` unreachable from `3440x1440`):** Directly broken by #6: with `3840x1600` or `3440x1440`, opening F1 → `2160p` → close (writes `2160`) → reopen → `1440p` → close writes nothing, trapping `recomp.ini` on `2160` for the whole session. Even once disk state is tracked separately from `g_depart`, `vers()` ([menu.cpp:387](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L387)) tests `kResolutions[c.resolution] != s.resolution` against immutable `settings()`, so booting with `3440x1440` makes plain `resolution = 1440` impossible to write via F1 in the same session.
4. **#1 (`hle_gfx.cpp` widen path) — HIGH (deleted `16:9 + 0.01` widening hysteresis + points-rounding auto-aspect drift):** The only-widen rule itself cannot shrink below `kDisplayW[mode]` (`4:3` at 1440p stays `2560x1440`). However, replacing `if (r > 16.0 / 9 + 0.01)` with `if (aw > dw)` ([hle_gfx.cpp:150-153](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L150-L153)) breaks sub-threshold ratios: `1366:768` at 1440p/2160p caps to `2560x1436`/`3840x2156` (`0xC72`, 4 black rows); `1785:1000` caps at every class; `1787:1000` at 1080p caps to `1920x1072` (`1.7910`) and **flips the wide camera ON**. Reading rounded points via `gfx_screen_size` for auto-aspect ([hle_gfx.cpp:147](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L147)) also distorts scaled 16:9 screens (`1920x1080` at 133% → `1444x812` → `2160p+auto` caps to `1920x1076`).
5. **#8 (`settings.cpp` `parse_resolution`) — HIGH (violates design v3 lower bound, rejects `1364x768` & probe's `1921x1081`, test bug, stale `*out_w`, Unicode `×` misparse):** Enforces strict `w * 9 >= h * 16` ([settings.cpp:343](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L343)) instead of design v3's `16:9 - 0.01`, rejecting the engine's own `1364x768`, real `1360x768`, and `1921x1081` (which the wide-display probe falsely calls `"Odd hand-written dims"`). `"03440x01440"` is placed in `test_resolution_invalide()` and only passes because the prior sentinel is also `"3440x1440"`. The 3-arg parser forgets `*out_w = 0` on height-class fallthrough ([settings.cpp:350](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L350)), the dead 2-arg overload accepts `"1080x600"` as `1080` and `"1440x1440"` as `1440`, and Unicode `"1440×900"` or `"1440:900"` silently fall through to `parse_int` as height-class `1440`.
6. **#3 (`present.cpp`/`hle_gfx.cpp` density gate) — HIGH (fails OPEN on broken reads + bypassed on Windows, Linux X11, and `RECOMP_DPI`):** Mapping `pixel_density <= 0.5f` to `1.0f` ([present.cpp:554](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L554), [present.cpp:861](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L861)) fails **open** into exact-fit instead of failing safe to the conservative table pick. Windows hardcodes `return 1.0f;` ([present.cpp:264-268](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L264-L268)), and SDL3 ignores `SDL_GetDisplayContentScale` and `RECOMP_DPI` for `g_ecran_densite` — breaking the conservative laptop default on Windows scaled screens (`aspect=auto`), Linux X11 HiDPI (`pixel_density == 1.0f`), and `RECOMP_DPI=144` tests.
7. **#10 (scans & probes in both test files) — HIGH (5 broken/tautological checks masked real bugs + 4 refactor-hostile scans):** `"03440x01440"` in `test_resolution_invalide` passes by sentinel collision; `test_menu_enregistrer_skips_rows_back_at_their_session_start` matches `"g_depart"` **only inside a C++ comment** in `enregistrer()`; `test_auto_host_screen_ratio_stays_clamped_at_four_to_one` literally checks `assertIn("4", body)`; `test_present_defines_pixels_and_density_for_both_platforms` scans the **Win32** branch of `gfx_screen_pixels` for `SDL_GetDisplayContentScale` (triple tautology); `test_hatch_parsed_but_never_templated_nor_migrated` checks `kCleFormat` instead of `kTemplate`; plus an unreachable `1921x1081` probe, a duplicate `3024x1964` test, and overly syntactic scans.
8. **Also hunt (design v3 omissions, `DEV-NOTES.md`, misleading logs) — MEDIUM-HIGH:** Quietly omitted from design v3: startup log `resolution_w` ([settings.cpp:907](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L907)), `[16:9 - 0.01 .. 4:1]` parse bound ([settings.cpp:343](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L343)), and unified provenance `(exact) / (capped from AxB) / (table mode m)` ([hle_gfx.cpp:167-182](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L167-L182)). `DEV-NOTES.md:3168-3182` is contradicted on Windows scaled screens (`aspect=auto`), Linux X11 HiDPI, and `RECOMP_DPI=144` (`auto+auto`). Logs emit misleading `display mode: 1280x720` for `1600x900`, pre-alignment `-> 2560x1097` then `2560x1096`, and false `0 setting(s) could NOT be written`.
9. **#2 (`hle_gfx.cpp` cap branch) — MEDIUM (math sound on normal grids, zero-height div-by-zero on tiny valid grids + pre-align log):** Cross-multiplication is exact (`2240x960` and `3312` verified, never exceeds grid, strict `>`). However, `n.valide = n.w >= 4 && n.h >= 4` ([hle_gfx.cpp:123](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L123)) lets `aligne4(sh)` reach **`0`** on tiny grids (`7x4` for 16:9, `15x4` for 4:1), causing `(double)sw / 0.0 = +inf`, `DisplayInfo` height `0`, and `render.aspect_ratio_y = 0`. Cap log prints pre-`aligne4` dimensions.
10. **#4 (`hle_gfx.cpp` `auto+auto` exact-fit gate) — MEDIUM (vertical fit proved, tiny-grid zero-height + `1080x1920` portrait flip + bad provenance):** Vertical fit is mathematically guaranteed (`n.w * 9 < n.h * 16` implies `floor(n.w * 9 / 16) <= n.h - 1 < n.h`) and `1366x768 -> 1364x768` works. However, `n.w` in `4..7` (`n.h >= 4`) hits the same `aligne4(sh) == 0` div-by-zero bug; a `1080x1920` portrait panel floors to `1080x604` (`1.7881 > 1.7878`), flipping `wide = true` on a supposed 16:9 frame; and provenance logs `"requested"` instead of `"exact"`.
11. **#5 (`hle_gfx.cpp` `vi_max_resolution` & `display_mode()`) — LOW (engine-safe, log-misleading):** `vi_max_resolution` is sound and `display_mode()` is file-local with a single call site ([hle_gfx.cpp:129](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L129)), so any mode-index disagreement is invisible to the engine. Calling `display_mode()` unconditionally before checking `s.resolution_w > 0` or `auto+auto` exact-fit still emits a bogus `display mode: 1280x720 at 60 Hz` log for `1600x900`.

---

## Detailed Analysis by Attack Point

### 9. `present.cpp`: `mesurer_ecran` race, ordering, and Win32 branch — **BLOCKER**

Look at [present.cpp:680-693](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L680-L693):
```cpp
    const bool ok = SDL_InitSubSystem(SDL_INIT_VIDEO) && SDL_Vulkan_LoadLibrary(nullptr);
    {
        std::lock_guard<std::mutex> lk(g_lk);
        g_video = ok;
        g_video_echec = !ok;
        if (ok) g_ev_reveil = SDL_RegisterEvents(1);
    }
    g_cv.notify_all();
    if (!ok) { ... return; }
    mesurer_ecran();   // fil principal, dès la vidéo prête : les getters ne touchent plus SDL
```
And the three readers at [present.cpp:833-862](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L833-L862) wait on `g_cv` for `g_video || g_video_echec`, unlock `g_lk`, and read plain non-atomic `g_ecran_pt_w/h`, `g_ecran_px_w/h`, `g_ecran_densite` ([present.cpp:547-548](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L547-L548)).

- **Formal C++ data race (UB under `[intro.races]`):** There is zero happens-before relationship between the writes in `mesurer_ecran()` and the reads in `gfx_screen_size`/`gfx_screen_pixels`/`gfx_screen_density`.
- **Far worse than an int tear — three live failure windows:**
  1. **Pre-line-550:** Reader wakes on `g_cv.notify_all()` before `mesurer_ecran()` starts, sees `g_ecran_* == 0` and `g_ecran_densite == 1.0f`, falls back to `1920x1080` at `1.0f`, and **permanently caches** it inside `display_mode()` / `wide_display()`'s function-local `static`.
  2. **Lines 550-557 (millisecond-wide window!):** Line 550 writes `1920, 1080, 1920, 1080, 1.0f` to the globals **before** calling `SDL_GetPrimaryDisplay()`, `SDL_GetDesktopDisplayMode()`, and `SDL_GetDisplayContentScale()` (OS/WindowServer/Wayland IPC). Any thread waking while `mesurer_ecran()` is inside SDL reads valid-looking `1920x1080` / `1.0f`!
  3. **Lines 555-565 (cross-field tear):** `g_ecran_px_w/h` (`3024x1964`) and `g_ecran_pt_w/h` (`1512x982`) are written **before** `g_ecran_densite = dens` at line 565. A Retina reader seeing new pixels + old `g_ecran_densite == 1.0f` silently enters `auto+auto` exact-fit (`3024x1700`) instead of conservative `720p`.
- **When it triggers:** Any time the guest thread (or `carte_prevue` on Linux at [vk_render.cpp:1065](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/vk_render.cpp#L1065)) reaches `g_cv.wait()` before `SDL_InitSubSystem` finishes — the exact reason `g_cv.wait()` exists — the OS wakes the waiter at line 687 before line 693 even begins.
- **Additional `mesurer_ecran()` / Win32 issues:**
  - If `!m` ([present.cpp:553](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L553)), `mesurer_ecran()` returns silently without logging `primary display: ... (fallback)`.
  - If `m->w <= 0 || m->h <= 0`, `g_ecran_px_w/h` become `0` and `primary display: 0x0 px` is logged, while `g_ecran_densite` is still overwritten with `dens`.
  - `RECOMP_DPI` zero-guard (`dpi >= 0.5f`, [present.cpp:561](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L561)) prevents divide-by-zero, but only adjusts `k` (points), never `g_ecran_densite`.
  - Win32 `gfx_screen_density()` ([present.cpp:264-268](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L264-L268)) hardcodes `return 1.0f;` regardless of `echelle_ecran()` or `RECOMP_DPI` (see #3).
- **Fix:** Call `if (ok) mesurer_ecran();` **before** taking `g_lk` to set `g_video = ok` and calling `g_cv.notify_all()`. Compute into locals and publish once (or before the mutex release). The `g_lk` lock/unlock pair then establishes a strict release-acquire happens-before edge with zero atomics needed.

---

### 6. Menu `valeur_changee` and `enregistrer()` — **BLOCKER**

- **Key-to-`Choix` audit:** Every one of the 22 scalar keys in `settings_lignes()` ([settings_ecrire.cpp:34-63](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings_ecrire.cpp#L34-L63)) and `lignes_init()` ([menu.cpp:495-534](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L495-L534)) is present in `valeur_changee()` ([menu.cpp:613-638](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L613-L638)) and mapped to the matching `Choix` member (`key_`/`pad_` return `true`). `g_volume_change` is handled before `if (g_cles.empty()) return;` ([menu.cpp:640-644](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L640-L644)) and `volume` is not in `settings_lignes`, so volume is unaffected.
- **Catastrophic Bug A — `g_depart` is immutable after `init()` ([menu.cpp:944](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L944)), breaking revert-to-boot-value on a 2nd F1 open for ALL 22 settings:**
  1. Launch with `show_fps = false` (or `fov = 100`, or `window_mode = borderless`, or `resolution = 1080`). `g_depart` records that value once at `init()`.
  2. Open F1 #1 → toggle `show_fps = On` (or `fov = 120`, or `window_mode = windowed`, or `resolution = 1440p`) → close F1. `enregistrer()` writes the new value to `recomp.ini` and clears `g_cles`. `g_depart` is NOT updated (and **cannot** be overwritten directly, because [menu.cpp:997](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L997) uses `g_depart` for the amber `"at the next launch"` badge).
  3. Open F1 #2 → player changes `show_fps` back to `Off` (or `fov = 100`, or `Full screen`, or `1080p`) → close F1.
  4. `valeur_changee()` compares `g_c` against `g_depart` → **identical → returns `false`!** `lignes` is empty; **`recomp.ini` is NEVER updated** and stays stuck on the F1 #1 value! On next launch, the player's reverted setting silently comes back.
  5. Same failure with `Alt+Enter`/`F11` live toggling ([menu.cpp:663, 1263](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L663)): save `windowed` in F1 #1, switch back to `Full screen` in F1 #2 → `g_c.plein_ecran == g_depart.plein_ecran` → `recomp.ini` stays `windowed`.
- **Catastrophic Bug B — Empty `lignes` calls `settings_enregistrer({})`, logs a fake error, and leaks `g_cles` forever:**
  - Look at [menu.cpp:652-659](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L652-L659) and [settings_ecrire.cpp:126-128](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings_ecrire.cpp#L126-L128):
    - On **every** revert-tap (even F1 #1: `3840x1600`, Right → Left → close), `g_cles` is `{"resolution"}`, `valeur_changee("resolution")` is `false`, so `lignes` is **empty**.
    - `settings_enregistrer({})` immediately hits `if (chemin.empty() || cles.empty()) return false;`!
    - Line 658 logs `[menu] 0 setting(s) could NOT be written to recomp.ini`.
    - Line 659 `if (ok) g_cles.clear();` **does not execute**, leaving `"resolution"` in `g_cles` permanently so every subsequent F1 open/close repeats the error log.
- **Note:** Design v3 itself specified `g_c.resolution != g_depart.resolution` ([design v3:229](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/docs/plans/2026-12-11-exact-resolution-design.md#L229)), so **both design v3 and the implementation are wrong here**.
- **Fix:** Track disk-persisted state in a separate `Choix g_ecrit` (initialized to `g_depart` at `init()`, updated only for the keys written when `settings_enregistrer()` succeeds), compare `valeur_changee()` against `g_ecrit`, and short-circuit `if (lignes.empty()) { g_cles.clear(); return; }` before calling `settings_enregistrer()`.

---

### 7. Menu `vers()` + `enregistrer()` tap sequences — **BLOCKER**

- **Single-open revert-tap (does not clobber, but triggers Bug 6B):** Launch with `3840x1600` (`g_depart.resolution = 3`). Open F1 → Right (`2160p`) → Left (`1440p`) → close. `lignes` is empty so `recomp.ini` is NOT clobbered, **but** `settings_enregistrer({})` returns `false`, logs `"0 setting(s) could NOT be written"`, and leaks `"resolution"` in `g_cles`.
- **Two-open revert fails to write a genuine change (Bug 6A):**
  1. Launch with `3840x1600` (or `3440x1440`), `g_depart.resolution = 3`.
  2. Open F1 #1 → Right (`2160p`) → close → writes `resolution = 2160` to `recomp.ini` (exact size is now gone on disk).
  3. Open F1 #2 → Left (`1440p`) → close → `g_c.resolution (3) == g_depart.resolution (3)` → **nothing written**, `recomp.ini` stays stuck on `2160`!
- **`vers()` traps `3440x1440` even AFTER fixing `g_depart`:**
  - Look at [menu.cpp:387](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L387):
    `if (kResolutions[c.resolution] != s.resolution) s.resolution = kResolutions[c.resolution], s.resolution_w = 0;`
  - Launch with `3440x1440` (`settings().resolution == 1440`, `resolution_w == 3440`). F1 #1 saves `2160`. F1 #2 picks `1440p` (wanting plain `1440` so `aspect_ratio` works). Because `enregistrer()` copies `Settings s = settings();` (which still has `s.resolution == 1440, s.resolution_w == 3440`!), `kResolutions[3] != s.resolution` is **false**, so `vers()` preserves `s.resolution_w = 3440` and writes `3440x1440` instead of `1440`! A player booting with `3440x1440` can never write plain `resolution = 1440` in F1 without saving a different class and restarting.

---

### 1. The widen path (`hle_gfx.cpp:134-153`) — **HIGH**

- **Does anything shrink below `kDisplayW[mode]`?** No. At [hle_gfx.cpp:150-153](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L150-L153), `dw = kDisplayW[mode]`, `aw = min(aw, 4 * sh)`, and `if (aw > dw) dw = (int)aw;`. So `4:3` at `1440p` gives `aw = 1920 <= 2560`, keeping `2560x1440`.
- **Regression 1A — Deleted `16:9 + 0.01` widening hysteresis:**
  - Pre-feature code had `if (r > 16.0 / 9 + 0.01) dw = ...`. The new code widens on **any** `aw > dw` (`aw > kDisplayW[mode]`) with zero hysteresis!
  - Concrete failures verified by exact arithmetic:
    - `resolution = 1440`, `aspect_ratio = 1366:768` (`1.77865 < 1.78778`) on `2560x1440`: `aw = 1366 * 1440 / 768 = 2561 > 2560` → cap fires (`2561 > 2560`) → `sh = 2560 * 1440 / 2561 = 1439` → `aligne4` = **`2560x1436`** (`vmax = 0xC72`, `provenance = "capped"`, **4 black pixel rows**!).
    - `resolution = 2160`, `aspect_ratio = 1366:768` on `3840x2160`: `aw = 3841 > 3840` → capped to **`3840x2156`** (`vmax = 0xC72`, 4 black rows).
    - `aspect_ratio = 1785:1000` (`1.785 < 1.78778`) on native 16:9 screens: `1280x716` (720p), `1920x1076` (1080p), `2560x1432` (1440p), `3840x2148` (2160p). Uncapped at 1080p: `1924x1080` (`wide = false`, no camera cvar, yet `0xC72`).
    - `aspect_ratio = 1787:1000` (`1.787 < 1.78778`) at `1080p` on `1920x1080`: `aw = 1929` → capped + `aligne4` to **`1920x1072`** (`1.7910 > 1.7878`), **flipping the wide camera ON (`wide = true`)** for a sub-threshold aspect!
  - `test_threshold_lower_side_stays_at_the_mode_size` ([test_darwin_wide_display.py:336-339](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L336-L339)) only passed by integer-truncation coincidence (`1366 * 1080 / 768 = 1920.9375 → 1920 == 1920`).
- **Regression 1B — Auto-ratio reads rounded points (`gfx_screen_size`) instead of exact pixels (`n.w, n.h`):**
  - Comment at [hle_gfx.cpp:139](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L139) claims `(points : même ratio que les pixels)`, which is **false** after `lround(px / k)`.
  - Example: `1920x1080` (exact 16:9) at `133%` scaling rounds to `1444x812` points (`1.7783 > 16/9`). With `resolution = 2160, aspect = auto`, `aw = 1444 * 2160 / 812 = 3841 > 3840`, then capping to `1920x1080` produces **`1920x1076`** (4 black rows on a native 1080p 16:9 screen!). Using `n.w, n.h` (already loaded into `n`) eliminates point-rounding drift completely, and restoring the `16:9 + 0.01` hysteresis (`(int64_t)ax * 900 > (int64_t)ay * 1609` or equivalent) prevents all sub-threshold widening.

---

### 8. Parser (`settings.cpp:304-352, 416-424`) — **HIGH**

- **8A — Violates design v3 lower bound (`16:9` strict vs `16:9 - 0.01`):** Design v3 ([lines 98-99, 170, 198-200](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/docs/plans/2026-12-11-exact-resolution-design.md#L198-L200)) specifies `[16:9 - hysteresis .. 4:1]`. [settings.cpp:343](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L343) enforces strict `n[0] * 9 < n[1] * 16`, rejecting:
  - **`1364x768`** (`1364*9 = 12276 < 12288`) — the exact size `wide_display` outputs and logs on a `1366x768` screen!
  - **`1360x768`** (real WXGA panels, `1.7708`) and **`852x480`** (`aligne4` of `854x480`).
  - **`1921x1081`** (`1921*9 = 17289 < 17296`) — which `test_darwin_wide_display.py:442-445` tests as `"Odd hand-written dims 1921x1081"`, bypassing `parse_resolution` on an input players can never actually configure!
- **8B — `"03440x01440"` test bug:** In [test_darwin_aspect_fov_settings.py:210](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_aspect_fov_settings.py#L210), `"03440x01440"` is inside `test_resolution_invalide()`'s `mauvais` list with assertion `"invalid resolution '03440x01440' ignored"`. `parse_resolution` actually **accepts** it as decimal `3440x1440`, and the test only passed because line 215 seeds the prior value to `"3440x1440"`!
- **8C — Stale `*out_w` on height-class fallthrough:** [settings.cpp:317, 322](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L317-L322) clear `*out_w = 0` for `auto`/`0`/`4k`/`uhd`, but line 350 (`720`/`1080`/`1440`/`2160`) **forgets `if (out_w) *out_w = 0;`**. Only masked because `apply()` initializes `w = 0`.
- **8D — Strings parsing differently across branches or falling through `parse_int`:**
  - The dead 2-arg overload `parse_resolution(v0, out)` ([settings.cpp:304](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L304)) passes `out_w = nullptr`, skipping the `'x'` gate and falling into `parse_int`: `"1080x600"` parses as `1080x600` (3-arg) vs `1080` height-class (2-arg), and invalid `"1440x1440"` is rejected (3-arg) vs accepted as `1440` (2-arg). Delete the dead overload or gate `'x'` regardless of `out_w`.
  - Any separator other than ASCII `'x'` bypasses the strict branch and falls into lenient `parse_int`: **`"1440×900"`** (Unicode multiplication sign `×`, used across the repo's own docs!), **`"1080×720"`**, **`"1440:900"`**, `"1080.5"`, and `"1080foo"` are all **silently accepted as height-class `1440`/`1080`**, while `"3440×1440"` is rejected.
- **8E — Missing startup log update:** Design v3 ([line 213](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/docs/plans/2026-12-11-exact-resolution-design.md#L213)) requires logging the exact width at startup; [settings.cpp:907](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L907) was never updated and still prints `resolution 1440` for `3440x1440` (and `resolution 900` for `1600x900`).

---

### 3. The density gate (`present.cpp` & `hle_gfx.cpp:154`) — **HIGH**

- **Fails OPEN on broken reads (not acceptable):** [present.cpp:554](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L554) and [present.cpp:861](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L861) map `pixel_density <= 0.5f` (including `0.0f` or `NaN` from a broken/unreported mode) to **`1.0f`**, which passes `gfx_screen_density() <= 1.0f` and silently enables exact-fit! The density gate exists specifically to be **fail-safe conservative** (owner decision 2026-12-11); an unreadable density should fail **closed** (e.g. skip exact-fit, not pretend to be verified 1×). Worse, if `m->pixel_density == 0` on a Retina mode, `g_ecran_px` is computed as `m->w * 1.0` (points!) and exact-fit then renders a non-table `0xC72` point-sized frame instead of the conservative table mode.
- **Windows hardcoded `1.0f` ([present.cpp:264-268](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L264-L268)):** Ignores `echelle_ecran()` (`GetDpiForSystem() / 96.0`) and `RECOMP_DPI`. Any Windows laptop at 150%/200% scaling whose user switches `aspect_ratio` to `auto` jumps from conservative 720p/1080p straight to native 1440p/4K (up to 4× GPU load), violating `DEV-NOTES.md` 2026-11-12.
- **Linux X11 & `RECOMP_DPI` on SDL3 ([present.cpp:554-565](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L554-L565)):** On X11, `SDL_DisplayMode::pixel_density` is always `1.0f` while desktop scaling lives in `SDL_GetDisplayContentScale(d)` (`k`). Likewise, `RECOMP_DPI=144` only mutates `k`, never `g_ecran_densite`. So both X11 HiDPI laptops and `RECOMP_DPI=144` tests report `gfx_screen_density() == 1.0f` and bypass the conservative `auto+auto` fallback (`std::max(dens, k)` would close both gaps).

---

### 10. Scans and probes in both test files — **HIGH**

#### Broken / tautological tests
1. **`test_resolution_invalide()` ([test_darwin_aspect_fov_settings.py:210](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_aspect_fov_settings.py#L210)):** `"03440x01440"` is valid decimal `3440x1440`, placed in the invalid list, passing solely because the loop's prior sentinel is also `"3440x1440"`.
2. **`test_menu_enregistrer_skips_rows_back_at_their_session_start()` ([test_darwin_aspect_fov_settings.py:598-608](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_aspect_fov_settings.py#L598-L608)):** Asserts `"g_depart"` in `void enregistrer`. In `menu.cpp:639-660`, `"g_depart"` appears **only inside a C++ comment** (line 647)! Deleting `&& valeur_changee(groupe)` while keeping the comment still passes; editing the comment breaks the test.
3. **`test_auto_host_screen_ratio_stays_clamped_at_four_to_one()` ([test_darwin_wide_display.py:586-591](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L586-L591)):** Literally `self.assertIn("4", body)` — satisfied by `aligne4`, `1440`, or any comment containing digit `4`. Deleting both 4:1 clamps leaves this scan green.
4. **`test_present_defines_pixels_and_density_for_both_platforms()` ([test_darwin_wide_display.py:527-535](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L527-L535)):** Triple tautology: (a) `assertIn("gfx_screen_pixels", src)` + `assertIn("#ifdef _WIN32", src)` passes even if one platform branch deletes the function; (b) `function_body(src, "gfx_screen_pixels")` matches the **first** definition (Win32, line 259), never scanning the SDL3 branch at all; (c) the SDL3 computation lives in `mesurer_ecran()`, not `gfx_screen_pixels()`.
5. **`test_hatch_parsed_but_never_templated_nor_migrated()` ([test_darwin_aspect_fov_settings.py:575-578](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_aspect_fov_settings.py#L575-L578)):** Checks `kCleFormat` for `resolution_oversample` instead of `kTemplate` (where `resolution = auto` lives).
6. **`test_menu_vers_preserves_the_exact_width_on_same_height()` ([test_darwin_aspect_fov_settings.py:610-617](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_aspect_fov_settings.py#L610-L617)):** `assertIn("resolution_w", body)` passes even on unconditional `s.resolution_w = 0;`.
7. **`test_present_snapshots_on_the_main_thread()` ([test_darwin_wide_display.py:537-541](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L537-L541)):** Only greps for a global variable name; checks neither main-thread placement nor synchronization before `g_cv.notify_all()`.
8. **Unreachable probe & duplicate probe:** [test_darwin_wide_display.py:442-445](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L442-L445) tests `1921x1081`, which `parse_resolution()` rejects. Lines [377-382](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L377-L382) and [463-467](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L463-L467) run the exact same argv `(0, 0, 0, 3024, 1964, 0, 0, 1.0)`. Meanwhile, zero probes test `menu.cpp`, `ini_remplacer` preserving `resolution_oversample`, `RECOMP_RESOLUTION` / `RECOMP_RESOLUTION_OVERSAMPLE` end-to-end in `settings_init`, `density=1.5` or `density=0`, tiny grids (`4x4`), or `1366:768` at 1440p.

#### Over-constrained / refactor-fragile scans
- `test_present_dpi_guard` ([test_darwin_wide_display.py:548-550](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L548-L550)): pins exact variable name `dpi`, `0.5f`, and braced `if (const char* e = getenv("RECOMP_DPI")) { ... }`.
- `test_wide_display_uses_the_backing_pixel_grid_for_the_cap` ([test_darwin_wide_display.py:607](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L607)): pins private helper `TailleEcran grille_presentation`.
- `test_nvn_window_initialize_always_opens_the_virtual_size` ([test_darwin_wide_display.py:568-569](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_wide_display.py#L568-L569)): pins exact ternary `vw > 1 ? vw : 1280, vh > 1 ? vh : 720` within 120 chars.
- `test_ecrire_emits_exact_width_form_but_never_the_hatch` ([test_darwin_aspect_fov_settings.py:585](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/verif/test_darwin_aspect_fov_settings.py#L585)): fails if any comment in `settings_ecrire.cpp` writes the identifier `resolution_oversample`.
- `function_body()` in both files uses naive `source.find(name)` + raw `{`/`}` counting without ignoring comments or strings.

---

### 2. The cap branch (`hle_gfx.cpp:120-126, 168-183`) — **MEDIUM**

- **Math verified on real grids:**
  - `3360x1440` into `2240x960`: `2240 * 1440 == 960 * 3360` → `sw = 2240, sh = 2240 * 1440 / 3360 = 960` → **`2240x960`** exact.
  - `230:100` at `1440p`: `230 * 1440 / 100 = 3312` → **`3312x1440`** exact.
  - **Never exceeds grid:** If `n.w * s0h <= n.h * s0w`, `sw = n.w` and `sh = floor(n.w * s0h / s0w) <= n.h`; else `sh = n.h` and `sw = floor(n.h * s0w / s0h) <= n.w`. `aligne4` only floors down, and `int64_t` cannot overflow (`s0 <= 8640`, `n <= INT_MAX`).
  - **No unnecessary shrink on exact fit:** Trigger is strict `sw > n.w || sh > n.h` (the spurious shrink on `1366:768` at 1440p comes from #1's deleted widening hysteresis feeding `sw = 2561` into the cap).
- **Bug 2A — `n.valide = n.w >= 4 && n.h >= 4` does NOT prevent `aligne4(sh) == 0`:**
  - Counter-proof: `S0 = 7680x1920` (4:1) into `n = 15x4` (`n.valide == true`), or `S0 = 3840x2160` (16:9) into `n = 7x4` (`n.valide == true`).
  - Width binds → `sh = 15 * 1920 / 7680 = 3` (or `7 * 2160 / 3840 = 3`) → `aligne4(3) = 0`!
  - [hle_gfx.cpp:180, 187](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L180) then compute `(double)12 / 0.0 = +inf > 1.7878` (`elargi = true`), `vi_list_displays` writes **`12x0`**, and [svc_fs.cpp:74-76](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/svc_fs.cpp#L74-L76) injects `render.aspect_ratio_x = 1`, **`render.aspect_ratio_y = 0`**!
  - Fix: guard post-cap/post-align `if (sw < 4 || sh < 4)` (or require `n.w >= 16 && n.h >= 16` and still defend against `sh == 0`).
- **Bug 2B — Pre-alignment cap log contradicts final log:** [hle_gfx.cpp:174](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L174) logs `3360x1440 -> 2560x1097` right before line 181 logs `virtual display: 2560x1096 (capped, wider than 16:9)`.

---

### 4. `auto+auto` exact-fit gate (`hle_gfx.cpp:154-165`) — **MEDIUM**

- **Vertical fit guaranteed:** The `else` branch executes only when `n.w * 9 < n.h * 16`, so `n.w * 9 <= n.h * 16 - 1`, hence `sh = floor(n.w * 9 / 16) <= n.h - 1 < n.h`, and `aligne4(sh) < n.h`. It can never exceed `n.h`. `1366x768` enters the `>= 16:9` branch and floors to `1364x768`.
- **Bug 4A — Tiny-grid zero-height div-by-zero:** For any `n.w` in `4..7` and `n.h >= 4` (passes `n.valide`), `sh = n.w * 9 / 16` is `2..3`, so `aligne4(sh) == 0` → `(double)4 / 0.0 = +inf` (`elargi = true`, `DisplayInfo = 4x0`, `render.aspect_ratio_y = 0`).
- **Bug 4B — `1080x1920` portrait flips `wide = true`:** `1080 * 9 / 16 = 607 → aligne4 = 604`, giving `1080 / 604 = 1.78808 > 16/9 + 0.01 = 1.78778`, which flips `elargi = true` and injects `270:151` cvars on what design v3 calls a 16:9 frame.
- **Bug 4C — Provenance mislabeled:** `auto+auto` exact-fit logs `(requested)` instead of `(exact)` ([hle_gfx.cpp:167](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L167)).

---

### 5. `vi_max_resolution` and `display_mode()` (`hle_gfx.cpp:82-95, 288-302`) — **LOW**

- **Engine observability:** `display_mode()` is in an anonymous namespace inside `hle_gfx.cpp` and has **only one caller** ([hle_gfx.cpp:129](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L129)). Every engine-facing call (`vi_list_displays`, `vi_max_resolution`, `nvnWindowInitialize`, `gfx_virtual_display` → `svc_fs.cpp:recomp_cvars`) reads `wide_display()`. Thus a disagreement between `display_mode()` and the table mode returned by `vi_max_resolution` is **not observable by the engine**.
- **Spurious log:** Because line 129 calls `display_mode()` unconditionally before branching on `s.resolution_w > 0` or `auto+auto` exact-fit, `RECOMP_RESOLUTION=1600x900` logs `display mode: 1280x720 at 60 Hz` right before `virtual display: 1600x900 (exact WxH)`, and `auto+auto` on `3840x1600` logs `display mode: 2560x1440 at 60 Hz` before discarding `mode`. Move `display_mode()` inside the table-path branch (or drop its log and include refresh rate on the single `virtual display:` line).

---

## Also Hunt: Design v3 Diff, `DEV-NOTES.md`, and Misleading Logs — **MEDIUM-HIGH**

### Quietly omitted or diverged from `docs/plans/2026-12-11-exact-resolution-design.md` (v3)
| Design v3 requirement | Actual implementation |
|---|---|
| §Settings (line 213): *"startup settings log includes the exact width when set"* | **Omitted.** [settings.cpp:907](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L907) still prints `%d` (`resolution 1440` for `3440x1440`, `resolution 900` for `1600x900`). |
| §Settings (lines 98-99, 170, 198-200): aspect bound `[16:9 - hysteresis .. 4:1]` | **Diverged.** [settings.cpp:343](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L343) uses strict `16:9..4:1`, rejecting `1364x768`, `1360x768`, `1921x1081`. |
| §Size selection step 5 (lines 150-153): single provenance log `(exact) / (capped from AxB) / (table mode m)` replacing `display_mode()`'s uncapped log | **Diverged.** Keeps `display_mode()`'s uncapped `display mode:` log (even for `WxH`), emits a separate pre-`aligne4` cap log, drops `from AxB`, and collapses table pick + `auto+auto` exact-fit both into `(requested)`. |
| §Inputs (lines 72-75): *"backed by ONE main-thread snapshot taken right after video init"* | **Broken ordering.** `g_video = true; g_cv.notify_all()` runs before `mesurer_ecran()` (#9). |
| §Size selection step 1 (lines 103-104): *"existing logic"* for widening | **Regressed.** Dropped `16:9 + 0.01` widening hysteresis (#1). |
| §Goals (lines 39-40, doc-only bug): *"on every panel shape ... (see step 4)"* | Self-contradicts density-1x gate and cites step 4 (alignment) instead of step 2 (exact-fit). Same density-1x omission in [DARWIN-DEFERRED.md:344](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/DARWIN-DEFERRED.md#L344). |

### `DEV-NOTES.md` contradictions
- [docs/DEV-NOTES.md:3168-3182](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/docs/DEV-NOTES.md#L3168-L3182) states: *"`resolution = auto` still chooses from the size in points ... 720p for a 1440p screen at 150 %, 1440p for a 4K screen at 150 %"* and *"`RECOMP_DPI=144` (150 % simulated): `resolution = auto` → 1280×720"*.
- **Contradicted in three shipped paths:**
  1. **Windows scaled screens with `aspect_ratio = auto`** (or `RECOMP_DPI=144` + `aspect=auto`): `gfx_screen_density()` hardcodes `1.0f`, so a 1440p@150% laptop renders `2560x1440` and a 4K@150%/200% laptop renders `3840x2160` instead of 720p/1440p/1080p.
  2. **Linux X11 HiDPI screens** (`pixel_density == 1.0f`, `content_scale > 1`) with `aspect_ratio = auto`: same bypass.
  3. **`RECOMP_DPI=144` on macOS/Linux 1× screens with `aspect_ratio = auto` (the macOS default!)**: `g_ecran_densite` ignores `RECOMP_DPI`, so `RECOMP_DPI=144` no longer yields `1280x720`.
- On density-1x non-table displays (`1366x768`, `1680x1050`, `3840x1600`) with `aspect_ratio = auto`, `resolution = auto` also intentionally no longer picks a table mode from points; `DEV-NOTES.md` is historical, so no edit is required there, **except** the Windows/X11/`RECOMP_DPI` bugs actually violate the intended policy.

### Misleading logs & minor doc drift
- `display mode: 1280x720 at 60 Hz` logged before `virtual display: 1600x900 (exact WxH)` ([hle_gfx.cpp:91, 129](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L91)).
- `virtual display capped to the screen grid: 3360x1440 -> 2560x1097` immediately followed by `virtual display: 2560x1096 (capped, wider than 16:9)` ([hle_gfx.cpp:174-182](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/hle_gfx.cpp#L174-L182)).
- `virtual display: WxH (requested)` fails to distinguish `auto+auto` exact-fit, density>1 fallback, and explicit height-class picks.
- `settings: ... resolution 1440 [recomp.ini]` drops `3440x` for exact picks ([settings.cpp:907](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.cpp#L907)).
- `[menu] 0 setting(s) could NOT be written to recomp.ini` logged on every revert-tap and every subsequent F1 close ([menu.cpp:657-659](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/menu.cpp#L657-L659)).
- Silent fallback (no `primary display:` log) when `SDL_GetDesktopDisplayMode` returns `nullptr` ([present.cpp:553](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/present.cpp#L553)).
- [settings.h:8](file:///Users/fabzter/src/MySpaceAnimalsRecomp/.worktrees/SpaceAnimalsRecomp-macos/recomp/runtime/os/settings.h#L8) CLI comment still lists `--resolution <auto|720|1080|1440|2160>` without `WxH`.
