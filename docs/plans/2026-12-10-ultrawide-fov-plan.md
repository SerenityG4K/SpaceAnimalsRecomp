# Ultrawide (Hor+) + Live FOV Slider — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Render the game natively at the owner's ultrawide shape (Hor+, see wider not stretched) and add a live, no-restart FOV slider (multiplier on each camera's native vertical FOV).

**Architecture:** Adapt upstream PR #52's aspect-ratio mechanism (commit `9d405ca2d`, platform-neutral runtime): a wide virtual display + `vi_max_resolution`→`0xC72` + `render.aspect_ratio_x/_y` cvars make the engine render Hor+ at launch. Add a live FOV slider that scales the view-projection y-row each frame in the UBO ring copy — both current and previous VP — so TAA/motion vectors stay clean. HUD/menus stay 16:9 centered.

**Tech Stack:** C++ recomp runtime (NVN→Vulkan/MoltenVK), SDL3, Python `verif/` guard tests (probe-compile + source-scan), `link.py` build.

**Spec:** `docs/plans/2026-12-10-ultrawide-fov-design.md` (read it first; the plan argues from it).

## Global Constraints

- Worktree `.worktrees/SpaceAnimalsRecomp-macos`, branch `port/macos-arm64`, remote `fork` = fabzter/SpaceAnimalsRecomp (PR #124). Identity `faboster`.
- macOS arm64 first; runtime mechanism stays platform-neutral. Windows/Linux keep `16:9` default and behavior intact.
- Aspect ratio applies at **launch** (`relance=true`); only the FOV slider is live (no restart).
- macOS default aspect `auto` (primary display, launch-time snapshot); Windows/Linux default `16:9`.
- FOV = int percent multiplier on native vertical FOV: `100`=1.0×, range `50`–`200`, step `5`. Applied to **all** cameras (gameplay, cutscene, PiP).
- HDR10 is **out of scope** (future work; PR #52 bundles it — take only the aspect-ratio commit).
- Never publish ROM-derived data, generated code, shaders, caches, or saves. Exclude GuestPtrSweep (another agent's work).
- Build: `cd recomp && python3 link.py` (~3–10 s incremental; rebuilds `build/SpaceAnimalsRecomp.app`). Tests: `cd recomp && python3 -m pytest verif/` (baseline 141 passed, 1 skipped).
- Commit via eval `commit.draft({repo, agents:"self"})` then `d.commit(subject, [...])`; push pre-authorized. Measure fps via the `.app` (LaunchServices), not direct-exec (throttles ~33–50 fps).

## Review Focus

Uncovered failure modes most likely to bite a user, most likely first — each gets a test in its owning task:

1. **TAA smear/ghosting every frame** if only the current VP is FOV-patched while the prepass reprojects against the unpatched previous VP. → Task 5 guard pins that BOTH VP y-rows are scaled.
2. **Stretched (not Hor+) ultrawide** if the wide virtual display is reported but `render.aspect_ratio_x/_y` cvars are not injected (engine keeps a 16:9 camera). → Task 3 probe pins cvar injection when wide.
3. **16:9 regression** — the default experience must be bit-identical to today. → Task 6 bit-identical snapshot check.
4. **Out-of-range / malformed aspect or FOV values** crashing or corrupting the render. → Task 1 parsing/clamp probe.
5. **HUD/menu stretched or off-center at 21:9/32:9** (the engine must keep its 16:9 canvas centered). → Task 6 manual HUD-placement check.

## File Structure

- `recomp/runtime/os/settings.h` / `settings.cpp` — add `aspect_x/aspect_y/fov` fields, parsing, ini block, `RECOMP_ASPECT`, platform default. (Task 1)
- `recomp/runtime/os/gfx.h` / `hle_gfx.cpp` — `gfx_virtual_display`/`wide_display`, `vi_list_displays`, `vi_max_resolution`→`0xC72`, wide host window. (Task 2)
- `recomp/runtime/os/svc_fs.cpp` — `recomp_cvars()` injects `render.aspect_ratio_x/_y`. (Task 3)
- `recomp/runtime/os/menu.cpp` + `settings_ecrire.cpp` — aspect choice row (launch-time) + FOV slider row (live), `Choix` fields, load/save, text keys; `settings_lignes` emits aspect_ratio+fov so F1 menu changes persist. (Task 4)
- `recomp/runtime/os/vk_render.cpp` — live FOV VP y-row patch in the UBO ring-copy intercept (bank 7). (Task 5)
- `recomp/verif/test_darwin_*.py` — guard tests per task. (each task)
- `recomp/DARWIN-DEFERRED.md` — HDR future-work note. (Task 6)

---

### Task 1: Aspect + FOV settings (parse, clamp, platform default)

**Files:**
- Modify: `recomp/runtime/os/settings.h:22-296` (Settings struct)
- Modify: `recomp/runtime/os/settings.cpp` (`apply()`, `kCle*` ini blocks, `load_file()`, `settings_init()`)
- Test: `recomp/verif/test_darwin_aspect_fov_settings.py`

**Interfaces:**
- Produces: `Settings::aspect_x` (int, default 16; 0=auto), `Settings::aspect_y` (int, default 9; 0=auto), `Settings::fov` (int percent, default 100, clamped 50–200). `settings()` / `settings_vivants()` expose them. `RECOMP_ASPECT` env applies `aspect_ratio`.
- Consumes: existing `apply(key,val,src)`, `parse_int`, `lower`, `settings_init` env pattern (`settings.cpp`).

- [ ] **Step 1: Write the failing probe test** `test_darwin_aspect_fov_settings.py` — compile a probe that `#include "settings.cpp"` (pattern: `verif/test_darwin_hle_os.py`), drive `apply("aspect_ratio", …)` and `apply("fov", …)`, assert: `16:9`→(16,9); `21:9`→(21,9); `32:9`→(32,9); `auto`/`screen`→(0,0); `43:18`→(43,18); invalid `foo`/`1:9`/`5:1` ignored (keep prior); `fov=150`→150; `fov=10`→clamp 50; `fov=999`→clamp 200. Also a source-scan guard: `settings.cpp` contains the `aspect_ratio` ini block + `RECOMP_ASPECT`, and `settings.h` default is `auto` under `__APPLE__` else 16:9.
- [ ] **Step 2: Run it to verify it fails** — `cd recomp && python3 -m pytest verif/test_darwin_aspect_fov_settings.py -v`. Expected: FAIL (fields/parse absent).
- [ ] **Step 3: Implement** — add the three fields to `Settings` (platform default: `#ifdef __APPLE__` aspect_x=0,aspect_y=0 `#else` 16,9). In `apply()` add `aspect_ratio` (parse `auto|screen`→0,0; `sscanf("%d:%d")` with `x>0,y>0,x*3>=y*4,x<=y*4`; else ignore) and `fov` (parse_int, clamp 50–200). Add the `kCleFormat` ini block (bilingual comment, `aspect_ratio = 16:9`) + `fov` key; append in `load_file()` create/missing-key paths; add `RECOMP_ASPECT` to `settings_init()`.
- [ ] **Step 4: Run the test to verify it passes** — same command. Expected: PASS.
- [ ] **Step 5: Commit** — eval `commit.draft` → `d.commit("feat(settings): aspect_ratio + fov settings (macOS auto default)", [...])`.

### Task 2: Wide virtual display (Hor+ engine size)

**Files:**
- Modify: `recomp/runtime/os/gfx.h` (declare `gfx_virtual_display`)
- Modify: `recomp/runtime/os/hle_gfx.cpp:77-101,189,540` (`wide_display`, `vi_list_displays`, `vi_max_resolution`, `nvnWindowInitialize`)
- Test: `recomp/verif/test_darwin_wide_display.py`

**Interfaces:**
- Consumes: `Settings::aspect_x/aspect_y` (Task 1), `display_mode()`, `kDisplayW/kDisplayH[4]` (`hle_gfx.cpp:77`), `gfx_screen_size(int*,int*)` (`present.cpp:795`, primary display in points).
- Produces: `bool gfx_virtual_display(int* w, int* h)` (true when wider than 16:9); `wide_display(int*,int*)` internal. `vi_list_displays` reports the wide size; `vi_max_resolution` returns `0xC72` when wide; `nvnWindowInitialize` opens the host window at the wide size.

- [ ] **Step 1: Write the failing probe test** `test_darwin_wide_display.py` — probe `#include "hle_gfx.cpp"`, set aspect + resolution mode, assert `wide_display`: 16:9→(kDisplayW,kDisplayH) false; 21:9 at 1440p→(3360,1440) true (`lround(1440*21/9/2)*2`); auto uses `gfx_screen_size` ratio; width always even; `vi_max_resolution` returns `0xC72` when wide else 0. Source-scan guard: `vi_list_displays` calls `wide_display`, `nvnWindowInitialize` opens the wide window.
- [ ] **Step 2: Run it to verify it fails** — `cd recomp && python3 -m pytest verif/test_darwin_wide_display.py -v`. Expected: FAIL.
- [ ] **Step 3: Implement** — port PR #52 `wide_display` (height=`kDisplayH[mode]`, ratio from aspect or `gfx_screen_size` when auto, width=`lround(dh*r/2)*2` only if `r>16/9+0.01`), export `gfx_virtual_display`, wire `vi_list_displays` (words 0x50/0x58), `vi_max_resolution` (`if wide → R(ctx,0xC72)`), `nvnWindowInitialize` (`if wide → gfx_open_window(vw,vh)`).
- [ ] **Step 4: Run the test to verify it passes** — same command. Expected: PASS.
- [ ] **Step 5: Commit** — `d.commit("feat(gfx): wide virtual display + vi_max_resolution 0xC72 (Hor+)", [...])`.

### Task 3: Aspect cvar injection (Hor+ camera)

**Files:**
- Modify: `recomp/runtime/os/svc_fs.cpp:50-66` (`recomp_cvars()`)
- Test: `recomp/verif/test_darwin_aspect_cvars.py`

**Interfaces:**
- Consumes: `gfx_virtual_display(int*,int*)` (Task 2), `Settings::aspect_x/aspect_y` (Task 1).
- Produces: `recomp_cvars()` returns `render.aspect_ratio_x` / `render.aspect_ratio_y` (the reduced wide ratio) **only when wide**; absent at 16:9 (engine keeps native camera).

- [ ] **Step 1: Write the failing probe test** `test_darwin_aspect_cvars.py` — probe `#include "svc_fs.cpp"` (stub `nup_ouvert`/file deps as in `test_darwin_hle_os.py`), assert: wide (21:9) → cvars present with reduced ratio (21,9); 16:9 → cvars absent; auto wide → screen ratio. Source-scan guard: `recomp_cvars` pushes `render.aspect_ratio_x/_y` gated on `gfx_virtual_display`.
- [ ] **Step 2: Run it to verify it fails** — `cd recomp && python3 -m pytest verif/test_darwin_aspect_cvars.py -v`. Expected: FAIL.
- [ ] **Step 3: Implement** — in `recomp_cvars()`, when `gfx_virtual_display(&w,&h)` is true, push `render.aspect_ratio_x`/`_y` = the reduced ratio (gcd of w,h or aspect_x/y); skip at 16:9.
- [ ] **Step 4: Run the test to verify it passes** — same command. Expected: PASS.
- [ ] **Step 5: Commit** — `d.commit("feat(cvars): inject render.aspect_ratio_x/_y when wide (Hor+ camera)", [...])`.

### Task 4: F1 menu — aspect choice (launch) + FOV slider (live)

**Files:**
- Modify: `recomp/runtime/os/menu.cpp:274-296` (Choix), `:330-362` (load/save), `:428-478` (lignes_init), text table (~50-71); `recomp/runtime/os/settings_ecrire.cpp:33-66` (`settings_lignes` — emit aspect_ratio+fov, else menu changes don't persist)
- Test: `recomp/verif/test_darwin_menu_aspect_fov.py`

**Interfaces:**
- Consumes: `Settings::aspect_x/aspect_y/fov` (Task 1), `settings_vivants()` (live), `pourcent`, `T(key)`, `choix`/`curseur`/`Ligne` (`menu.cpp:429-437,413`).
- Produces: `Choix::aspect` (int 0=16:9,1=21:9,2=32:9,3=auto), `Choix::fov` (int percent). `tx_aspect(int)`, `tx_fov(int)` (e.g. "1.50×"), `ap_fov(int v){ settings_vivants().fov = v; }`. Aspect row `relance=true` cle `aspect_ratio`; FOV row a custom `Ligne{V_GRAPHISMES,G_CURSEUR,"fov",&Choix::fov,50,200,5,tx_fov,false,"fov",ap_fov}` (the `curseur` lambda hardcodes 0–100, so use a custom Ligne like `souris_vitesse` at `menu.cpp:461`). `settings_lignes(s)` (settings_ecrire.cpp) must also emit `{"aspect_ratio", auto-or-W:H}` + `{"fov", percent}` — without them `settings_enregistrer` returns false and F1 changes silently fail to persist (cross-task ruling).

- [ ] **Step 1: Write the failing source-scan guard** `test_darwin_menu_aspect_fov.py` — assert `menu.cpp` has: `Choix::aspect` + `Choix::fov`; load/save maps aspect index↔(x,y) and fov; an aspect `choix(V_GRAPHISMES,…,true,"aspect_ratio")` row (relance); a FOV `G_CURSEUR` row lo=50 hi=200 with `ap_fov` writing `settings_vivants().fov`; text keys `aspect`/`fov` (+`_aide`) in the text table; AND `settings_ecrire.cpp` `settings_lignes` emits `aspect_ratio` + `fov`.
- [ ] **Step 2: Run it to verify it fails** — `cd recomp && python3 -m pytest verif/test_darwin_menu_aspect_fov.py -v`. Expected: FAIL.
- [ ] **Step 3: Implement** — add Choix fields + load/save (aspect index↔ratio, default auto on macOS; fov clamp 50–200), `tx_aspect`/`tx_fov`/`ap_fov`, the two rows in `lignes_init()` (aspect after `res`; fov after `echelle`), text keys + help; add `{"aspect_ratio", (s.aspect_x==0&&s.aspect_y==0)?"auto":std::to_string(s.aspect_x)+":"+std::to_string(s.aspect_y)}` and `{"fov", std::to_string(s.fov)}` to `settings_lignes` (settings_ecrire.cpp).
- [ ] **Step 4: Run the test to verify it passes** — same command. Expected: PASS.
- [ ] **Step 5: Commit** — `d.commit("feat(menu): aspect choice (launch) + live FOV slider in Graphics", [...])`.

### Task 5: Live FOV VP patch (both current + previous VP)

**Files:**
- Modify: `recomp/runtime/os/vk_render.cpp:9259-9390` (UBO ring-copy intercept; fog fix at 9381 is the pattern; bank 7 = `s.ubo[1][4]`, see 7137)
- Test: `recomp/verif/test_darwin_fov_patch.py`

**Interfaces:**
- Consumes: `settings_vivants().fov` (Task 1/4, live percent), the UBO ring-copy intercept (`g.ringptr + off`, `ubo_ok && nvst==1 && bank==…`), `dlss_plans_camera` math (`vk_render.cpp:7210`).
- Produces: when `fov != 100`, scale the bank-7 VP y-row words **33,37,41** (current VP, words 32-47) AND **97,101,105** (previous VP, words 96-111) in the ring copy by `tan(fovY_native/2)/tan(fovY_native*fov/200/2)`, where `fovY_native=2·atan(l/ly)`, `l=√(v[3]²+v[7]²+v[11]²)`, `ly=√(v[1]²+v[5]²+v[9]²)`. Guest memory untouched. `fov==100` → no-op (bit-identical).

- [ ] **Step 1: Write the failing guard** `test_darwin_fov_patch.py` — source-scan: the bank-7 intercept scales BOTH word sets {33,37,41} and {97,101,105} (current+prev VP y-rows), reads live `fov`, gates on `fov!=100`, copies to ring (no guest write). Plus a math probe: factor at fov=100 → 1.0; fov=200 → wider (factor<1); fov=50 → tighter (factor>1); a known VP yields the expected scaled y-row.
- [ ] **Step 2: Run it to verify it fails** — `cd recomp && python3 -m pytest verif/test_darwin_fov_patch.py -v`. Expected: FAIL.
- [ ] **Step 3: Implement** — add the bank-7 FOV intercept beside the fog fix: read live fov; if !=100, compute native fovY from the current VP, factor, scale both VP y-rows in the ring copy. Confirm bank 7 is bound for the 3D render passes (not only the prepass MV pass); if the render VP is a different bank/words, patch that too (builder verifies via `RECOMP_VK_DEBUG` draw labels). Keep prev-VP scaling consistent for TAA; a one-frame transient when the slider moves is acceptable.
- [ ] **Step 4: Run the test to verify it passes** — same command. Expected: PASS.
- [ ] **Step 5: Commit** — `d.commit("feat(render): live FOV multiplier patching current+prev VP y-rows (TAA-safe)", [...])`.

### Task 6: End-to-end verification + guards + HDR future-work doc

**Files:**
- Modify: `recomp/DARWIN-DEFERRED.md` (HDR future work)
- Test: full `verif/` suite + manual `.app` oracle

**Interfaces:**
- Consumes: all prior tasks.
- Produces: green suite + verified ultrawide/FOV behavior + HDR deferred note.

- [ ] **Step 1: Full suite** — `cd recomp && python3 link.py && python3 -m pytest verif/`. Expected: 141+new passed, 1 skipped, 0 failed.
- [ ] **Step 2: 16:9 bit-identical regression** — with `aspect_ratio=16:9` + `fov=100`, capture a title + gameplay frame (`RECOMP_RT_SNAPSHOT`) and compare to the pre-feature baseline (hash-identical). Expected: no change.
- [ ] **Step 3: Ultrawide manual oracle (.app, LaunchServices)** — `aspect_ratio=auto` on the 3440×1440 primary: native wide render, Hor+ (see wider, not stretched), no ≤2px bars, HUD/menus 16:9 centered; check title, training, Corneria combat, a cutscene, the two centering screens. Confirm 60 fps holds at the wider resolution.
- [ ] **Step 4: Live FOV manual oracle** — drag the FOV slider in F1 › Graphics: view widens/tightens live (no restart), default 1.0× matches native, cutscenes keep relative framing, **no TAA ghosting/smear** at cuts or while adjusting (Review Focus #1).
- [ ] **Step 5: HDR future-work note** — add to `DARWIN-DEFERRED.md`: HDR10 (PR #52's other half) deferred; aspect-ratio taken alone.
- [ ] **Step 6: Commit + push** — `d.commit("test+docs: ultrawide/FOV verification, HDR deferred", [...])`; push to `fork port/macos-arm64`.

---

## Self-Review

- **Spec coverage:** ultrawide Hor+ (T2,T3), aspect setting+default (T1), menu aspect (T4), live FOV multiplier all-cameras (T1,T4,T5), TAA-safe both-VP (T5), HUD centered (T6), 16:9 unchanged (T6), HDR deferred (T6), guards (each task). All spec sections map to a task.
- **Type consistency:** `aspect_x/aspect_y/fov` (Settings) ↔ `Choix::aspect/fov` ↔ `gfx_virtual_display(int*,int*)` ↔ `recomp_cvars()` ↔ `settings_vivants().fov` — names match across tasks.
- **Review Focus:** each of the 5 has a test in its owning task (T5,T3,T6,T1,T6).
- **Proportion:** signatures + test assertions + exact values; bodies left to the implementer except the FOV math (algorithm the tests don't determine).