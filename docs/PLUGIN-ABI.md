# Native plugins (mods with code): design

Status: **API version 1, implemented** (`recomp/runtime/plugin/sar_plugin.h`, `recomp/runtime/os/plugin.cpp`); what
is done is listed at the end. First user: SpaceAnimalsMP (online play), the way MKWMP plugs into mkw-recomp.

**A plugin is native code** (a `.dll` or `.so`) run with the player's rights: it can read and write all of the game's
memory and replace any of its functions. Nothing checks or signs it. Install mods only from people you trust.

## Why this shape

Star Fox's online modes run the same client stack as Mario Kart World's: Nintendo's NPLN services over gRPC (auth,
matchmaking, gamesync, friends, appconfig) plus the game engine's own `vonline` layer, with grpc-core and OpenSSL
built into `main`. MKWMP already brings MKW online with a lobby server that speaks this protocol, and on mkw-recomp it
does that from a native plugin that **replaces SDK functions by name** (nn::socket, nn::nifm, nn::account, nn::ssl,
nn::nsd, nn::time, nn::friends, nn::err...) and a few game functions by address. So this API is mkw-recomp's plugin
API (`runtime/plugin/mkw_plugin.h`, version 7) cut down to what a networking mod needs, with the same names and
rules, plus what is specific to an ahead-of-time recompilation. A plugin ported from mkw-recomp keeps most of its code.

It stays generic: the runtime names no game service and ships nothing of any mod.

## Mods on disk

```
<game folder>/mods/<mod>/
    mod.json            {"id": "starfoxmp", "name": "StarFoxMP", "version": "1.0.0", "api": 1,
                         "game": ["2.0.0"], "has_plugin": true, "hooks": "hooks.txt"}
    hooks.txt           optional: functions whose direct calls must reach an override (below)
    plugin/*.dll|*.so   every library here is loaded; those exporting sar_plugin_init are plugins
    ...                 the mod's own files (api->mod_dir)
```

A mod is enabled by recomp.ini `mods = starfoxmp, ...` (section `[game]`), `--mod starfoxmp` (repeatable) or
`RECOMP_MODS=starfoxmp,...`; the three add up. The launcher's Mods page writes that recomp.ini line. Version 1 of the
runtime does not read mod.json yet: it loads every library in `mods/<mod>/plugin/` of an enabled mod, so each one's own
initialisation code (`DllMain`, constructors) runs at once; those that export `sar_plugin_init` are plugins, the others
stay loaded as the plugins' own libraries. A library stays loaded until the game exits, even when its plugin declines (a
thread it started must not lose its code). Settings per mod: `mod-settings/<mod>.ini` next to the save folder
(`%APPDATA%\SpaceAnimalsRecomp\mod-settings\` on Windows), outside `mods/` so an update keeps them. Libraries are loaded
in place: Windows keeps a loaded DLL from being overwritten (renaming it works), so a mod's updater replaces it once the
game process has exited (`on_exit` runs just before).

Other switches: `RECOMP_MODS_DIR=<dir>` (mods somewhere else, for development), `RECOMP_NO_MODS=1` (start the game
with no plugin whatever recomp.ini says), `RECOMP_DUMP_SYMBOLS=<file>` (below). The shader survey of a build runs with
a hidden window and never loads plugins. With no mod enabled the loader returns at once: players without mods pay
nothing.

### Launcher Mods page

The launcher lists the folders of `mods/` (name, version and description from mod.json when there is one), turns each
mod on or off (the `mods =` line of recomp.ini, read when the game starts) and removes a mod (its folder is deleted,
to the Recycle Bin on Windows; its settings stay). **Install a mod (zip)** extracts an archive with
`recomp/launcher/mods.py`: the mod's root is the archive folder that holds mod.json (or plugin/, or hooks.txt), its id
comes from mod.json `id`, else that folder's name, else the archive's name. A mod already installed under that id is
replaced (an update). Entries with absolute paths, `..` or links are refused, and nothing is written if extraction
fails. Installing or removing a mod with a hooks.txt asks to rebuild the game, since every installed mod's hooks are
compiled in. A mod whose plugin has a page `"options"` (see "UI", on the start screen) gets an **Options** button
that opens it; the game's F1 Mods tab opens the same page.

## Build-time hooks (what differs from mkw-recomp)

mkw-recomp loads the game code from a library and redirects calls at the dispatch table; a direct call between two
game functions never sees an override there either (its README says so). Here every guest function is a C++ function
`f_<addr>` and the recompiler (`a64/codegen.py`) emits a call to a known function as a direct host call:

```
bl target   ->  f_target(ctx);              target not hooked
            ->  rt_call(ctx, target);       target hooked: dispatch table, where an override sits
b  target   ->  MUSTTAIL return f_target(ctx);  /  rt_tailcall(ctx, target)
```

`recomp/hooks.txt` already holds the runtime's own hooked functions (fibers, the engine's coroutine switch). The
plugin design extends it:

1. **What is always seen.** Indirect calls: virtual calls, function pointers, and every call from one module to
   another, since those go through a PLT stub ending in `br x17`. Every nn:: function `main` calls is one of these, so
   the whole MKWMP override list works with **no hooks file** as long as the callers are in `main`.
2. **What needs a hooks file.** A direct call inside one module: an sdk function calling another sdk function
   (nn::ssl calling nn::socket inside the sdk), or a `main` function calling another `main` function (the game's frame
   tick, its error dialog). The mod lists them in `mods/<mod>/hooks.txt`, same format as recomp/hooks.txt:
   `<module> <exported symbol>` or `<module> 0x<offset>`.
3. **Build.** The launcher's build (`preparer.py --fullbuild`) adds to `fullbuild.py`'s `hooked_addrs(m)`, which
   reads recomp/hooks.txt, **the hooks.txt of every mod installed in mods/** (`recomp/launcher/crochets_mods.py`;
   installed, not enabled: enabling or disabling a mod never needs a rebuild; folders whose name starts with a dot
   are skipped). `fullbuild.py` itself is unchanged, so that players without mods do not redo the recompile step.
   The launcher's build writes the final set per module to `build/full/<module>/hooks_built.txt`, which the runtime
   reads for `is_hooked`. A bad line in a mod's hooks.txt is logged and skipped: a mod never breaks the build. Mods
   found through `RECOMP_MODS_DIR` are loaded by the game but their hooks.txt is not built. Only the batches
   containing a caller of a new hooked function change text, so the launcher's incremental rebuild redoes only those
   (lots.txt keeps the batch boundaries fixed).
4. **Launcher.** `preparer.py` counts `mods/*/hooks.txt` among the recompiler's inputs, so installing a mod with a
   hooks file triggers the incremental rebuild at the next launch. On an older build (or one made before any mod
   with a hooks file was installed: no `hooks_built.txt`) the runtime still starts: the plugin sees
   `is_hooked(addr) == 0`, and the log names every overridden function that is not hooked.
5. **Cost.** A hooked function costs one dispatch lookup per call (the 16 384-entry cache answers first), mod enabled
   or not. Hooks files should stay short; a per-frame function is fine, an inner-loop helper is not.

## Overrides and chaining

- **When.** `sar_plugin_init` runs after the guest modules are loaded and the runtime's HLE replacements are
  registered (`gfx_init`, `hle_os_init`, ...), so `guest_modules()`, `guest_symbol`, `module_base` and `stock` already
  answer in init. Then every plugin's `on_game_loaded` callbacks run, then the overrides are applied.
- `override_symbol(name, fn)` takes every module's export of that name (main, subsdk*, sdk). `stock(name)` returns
  the runtime's HLE replacement when there is one, NULL when the game's own code is underneath (`call_original`
  reaches either).
- `override_address(addr, fn)` takes any function start the recompiler emitted (`rt_lookup(addr)` non-null before
  overrides; `function_starts` lists them). Anything else is refused, never fatal.
- **Chain.** Per overridden address the runtime keeps `[game's f_addr or HLE] <- plugin A <- plugin B`. The dispatch
  entry is a runtime trampoline for that address; it records the chain position for that `SarCpu` (not per host
  thread: guest fibers switch CPU states on one thread) and calls the top link. `call_original(c)` calls the next link
  down with the same `SarCpu`; several plugins, or several libraries of one mod, chain on one address. Trampolines are
  a fixed array of `template<int N> void tramp(CPUState*)` (1024 addresses), each knowing its address by index: no
  code generation at run time, no W^X issue. At most 16 plugin libraries are loaded.
- All overrides go into the dispatch table **before** `rt_dispatch_finalize()` (host_main.cpp). After it, the table is
  read lock-free by guest threads, so later overrides are refused. This is why `override_address` is allowed only in
  `sar_plugin_init` and `on_game_loaded`, as in mkw-recomp.

## Threads, memory, CPU state

- Guest memory is mapped 1:1 (`loader.cpp` reads each module at its manifest base, `mem_commit` maps guest pages at
  their own address): `sar_guest_ptr(a)` is a cast.
- `SarCpu` is the prefix of `CPUState` (`runtime/cpu.h`): `x[31]`, `sp` at 248, `pc` at 256. mkw-recomp's `MkwCpu` has
  `x[32]`; code that uses the field names compiles unchanged, code with offsets does not. The runtime
  `static_assert`s the prefix.
- Guest threads are host threads with no virtual-core lock (`kernel.cpp`): an override may block on a socket or HTTP.
  `core_away`/`core_back` are no-ops for mkw-recomp sources.
- A plugin's own threads never call guest code. They queue work for `on_guest_frame`, which runs on the guest thread
  inside `nvnQueuePresentTexture` (hle_gfx.cpp) once per frame, or for an override the game calls often.
- `vreg_get` / `vreg_set` read and write `v0`-`v31` (16 bytes each), which `SarCpu` leaves out: an override of a
  function that takes or returns floating-point or vector values goes through them, never through `CPUState`'s
  offsets.
- `fiber_to_thread(c)` is `SwitchToFiber(0)`: the guest thread leaves its current nn::os fiber for its own context,
  on the runtime's fiber implementation (`hle_os.cpp`), so a mod that overrides SwitchToFiber can handle 0 itself.
- `guest_alloc` / `guest_free`: zeroed, 16-byte-aligned guest memory from any thread (64 MiB shared by all plugins,
  in the kernel area, committed on use). Use it for what a plugin hands to the game or to a system service: a host
  pointer from the plugin's own heap does not fit an IPC buffer descriptor (39 bits). The game's `free()` never sees
  these blocks.

## Network

The runtime has no network and this API adds none: `svc_bsd.cpp` keeps the game offline (sockets exist, loopback TCP
between the game's own sockets works, any other destination is unreachable) and nifm reports no connection. Going
online is entirely the mod's work, done with the generic entries above, as MKWMP does on mkw-recomp:

- `override_symbol` on the SDK's nn::socket functions (or their `nnsocket*` C forms) and nn::nifm: the mod answers
  them from its own library, on the host's sockets. `main` reaches them through the PLT, so no hooks file is needed
  for its callers; an sdk-internal caller (nn::ssl calling nn::socket) needs the callee in the mod's hooks.txt.
- nn::account, nn::friends, nn::nsd, nn::ssl the same way (a signed-in account, the lobby's address, its CA).
- A game or SDK function the recompiled code cannot run as is (an instruction the recompiler does not translate,
  for instance) can be replaced whole with `override_address` and the address in hooks.txt.
- A runtime replacement the mod must correct is chained, not patched: `override_symbol` on the same name, then
  `stock(name)` or `call_original` for the cases it leaves alone.

Memory a plugin hands to the runtime's services as a guest buffer must be guest memory (`guest_alloc`, or room on
the guest stack): an IPC buffer descriptor holds 39 bits of address.

## Input and the session lock

`input_filter` runs in `svc_hid.cpp input_thread` between `host_poll_input()` and `push_npad()`: a filter can read,
change or replace each pad (replays, a remote player as a local controller in a future co-op mode). Only player 1 is
pushed today; players 2-8 follow "several controllers at once" on the roadmap and get the same filter.

`session_lock(1)` stops RECOMP_KEY_SCRIPT, RECOMP_INPUT_RECORD and autopress while held (mkw-recomp's `hacks_lock`)
and logs a warning when the virtual screen is not at 60 Hz: online peers must step at the console's rate, and the
refresh rate changes only at the next launch, so the mod should tell the player.

## UI (extension "ui", version 1)

`runtime/plugin/sar_ui.h` is mkw-recomp's `runtime/plugin/mkw_ui.h` with every name spelled Sar instead of Mkw: the
same structs, fields, order and rules, so MKWMP's pages port by renaming. A plugin gets the table with
`sar_ui_get(api)` (which asks `extension("ui", 1)`) from `sar_plugin_init` on, or through the optional export
`sar_ui_init(ui, version, &message)`, called right after a successful `sar_plugin_init` in the game, and alone on the
start screen (below). Declarative: the plugin
registers pages, sidebar entries, tabs, toasts, questions and documents by id; each page's `build` only appends
descriptors, and what the player did comes back by id in the next build.

In the game (`runtime/os/ui_mods.cpp`), the in-game menu (F1) is the overlay:

- **Tabs.** After the runtime's Graphics, Controls and Game: **Mods**, then the plugins' tabs (`SarUiApi.tab`, 4 per
  plugin, in `order`). Q/E (L/R) go through all of them; a tab with a badge shows a dot.
- **Mods tab.** One row per enabled mod: *Options* opens the mod's page `"options"` (register a page with that id),
  *Loaded* when it has none, *Not loaded* when the plugin declined, *Menu stopped* after a fault in one of its
  callbacks. The row's help is the mod's folder.
- **Pages.** `CONTENT` and `SIDEBAR_CONTENT` (the sidebar at the left, `start_entry` honoured); `open` pushes a page
  over the tab's, Back returns. `DRAWER` and `POPUP` pages show in a frame over the menu; `popup` (or `open` while the
  menu is closed) opens the menu for that frame alone, and the game waits for no input while it shows. `open_entry`
  opens a `SIDEBAR_CONTENT` page on one of its entries.
- **Columns.** `column` / `columns_end`: side by side, by weight, where the content is at least 900 units wide (a
  popup whose page has columns is wider for that), else one under another. Left and Right go to the column beside.
- **Shortcuts.** `SHORTCUT` home items show in the menu's bottom bar, before its own hints, with their badge as a
  count: Y and X on a controller, F and X on a keyboard, or a click, while nothing is open over the menu.
- **Rows.** toggle, choice, range, text (`SAR_INPUT_PASSWORD`, `DIGITS`, `CODE`, `NAME`, `min_chars`/`max_chars`), action,
  button (normal, primary, danger), card, list items with badge, tone, subtitle and up to 4 actions (Left/Right
  select one), progress (a bar, or the spinner with NaN), busy, text, heading, section, spacer, documents (Markdown:
  `#` headings, `-` bullets, `**bold**` and `[links](url)` shown as text).
- **Tooltips.** A row's description (`desc`, the `help` text of a row) is shown in the menu's help pane while the row
  has the focus.
- **Questions.** `SarUiApi.ask` (a queue, answered through the callback) and `SarUiBuilder.ask` (answered in the next
  build) show as a modal card with the runtime's Cancel; Back answers -1. A queued question waits for the menu, unless
  it has `SAR_UI_ASK_SHOW_NOW` (`SarUiAsk.flags`): the menu then opens for it alone, as for a popup, and closes once
  it is answered (a first-run prompt).
- **Toasts.** At the top right over anything, menu open or not; F2 (the View button) presses the newest one that has a
  `page` or `activate`. With `hold_button` or `dismiss_button`, a toast is answered during play: those buttons are kept
  from the game while its card shows, a ring fills while the first is held, and `dismissed` tells the plugin when the
  toast went without being pressed.
- **Text.** A text row being edited shows an on-screen keyboard at the bottom of the picture, its keys after the
  row's flags (digits; capitals and digits for `CODE`; letters, digits, `_` and `-` for `NAME`; else letters,
  digits, Shift and a page of signs), with the row's rule and a count. A controller's directions choose a key and the
  confirm button presses it (OK keeps the text once `min_chars` is reached, Back drops it); a click presses a key. The
  PC's keyboard types at the same time (WM_CHAR, SDL text input on Linux): Enter keeps, Esc drops.
- **Images.** `texture_create` / `texture_update` / `texture_destroy` (RGBA8, straight alpha, copied; 128 per
  plugin, 1 to 4096 a side, 256 MiB of pixels for all plugins), drawn by `image`, by canvases and as the `TEXTURE`
  and `AVATAR` icons of cards and list items (an avatar without a texture is a coloured disc with the name's first
  letter). The runtime has no set of `NAMED` icons: those draw nothing. A texture is uploaded to the GPU in the
  frame's own command buffer, before the menu's render pass.
- **Canvases.** `canvas`'s `draw` runs each frame the box is on screen; the lists given to `triangles` are copied
  and checked (a command outside its list, or naming no texture of the plugin's, is left out; 32768 vertices, 98304
  indices, 256 commands a frame), then drawn clipped to the box.
- **Faults.** Every callback (`build`, a canvas's `draw`, a toast's `activate`, a question's `answer`, `on_fault`,
  `on_close`) runs guarded (`runtime/os/garde.h`): an access violation, an illegal instruction or a division by zero
  ends that callback, not the game. The plugin's registrations, textures and open pages go, it can register nothing
  until the next start, the player sees a notice and the log names the fault and its module offset; `on_fault`'s
  callback runs once, `on_close` still runs at the end. The runtime reads a plugin's strings and buffers before
  taking any lock, so a fault there leaves none held. Not covered: a stack overflow, a wait that never ends, a C++
  exception, the plugin's own threads.
- **Languages.** `<mod>/i18n/<lang>.json`, a flat JSON object of strings, read once per language: the menu's
  language, then its base (`pt-BR` → `pt`), then `en`. `tr`/`trf`/`text`/`format` and every `*_key` field use it.
- **Services.** `setting_get/set` (the mod's settings file), `data_dir` (`%APPDATA%\SpaceAnimalsRecomp\mod-data\<mod>`),
  `open_url` (http/https in the player's browser), `clipboard_set`, `on_close` (runs before `on_exit`).

On the start screen (`recomp/launcher/greffons.cpp` for the host, `dessin.cpp` for the drawing; the registry, the
builder and the keyboard are the game's, `runtime/os/ui_coeur.cpp`):

- **Loading.** For each enabled mod, the launcher loads `<mod>/plugin/*.dll` (`.so` on Linux) that exports
  `sar_ui_init` and calls it with `SarUiApi.host == SAR_UI_HOST_LAUNCHER`; a library without that export is unloaded
  at once, and `sar_plugin_init` is never called there (no game, no `SarPluginApi`). `log` writes to `lanceur.log`;
  `setting_get/set` and `data_dir` are the same files as in the game, so a choice made on the start screen is seen
  by the game.
- **Closing.** Every plugin's UI closes (`on_close`) when the game starts, when the player quits and when its mod is
  disabled; `sar_ui_init` runs again when the game exits or the mod is enabled again. Before a mod is removed or a
  zip installed, the libraries are unloaded (Windows) so their files can be replaced.
- **Pages.** `PAGE` pages in the launcher's panel (title, close button, the focused row's description under the
  rows, the sidebar at the left of a `SIDEBAR_CONTENT` page); `DRAWER` pages at the right of the window, `POPUP`
  pages in a card in the middle, both over the home. `open` with `NULL` (or Back, Esc, B) goes back. `core:mods`,
  `core:settings`, `core:settings/game`, `core:settings/graphics`, `core:settings/controls` and `core:setup` open the
  launcher's pages; another `core:` page is logged and ignored.
- **Home items.** `DOCK`, `CARD` and `SIDEBAR` items are chips of the top bar (icon, title, badge), in order, as many
  as fit. `SHORTCUT` items are hints above the bottom band, right-aligned: Y and X on a controller, F and X on a
  keyboard, a click on the hint too, only while nothing is open over the home.
- **Welcome.** Steps open by themselves, one at a time, once the game copy is recognised and nothing else is open
  (no page, question or build). A `REQUIRED` step opens at every start and when the player presses Play, which then
  waits; the other kind opens once per player (`sar.welcome.<id>` in the mod's settings file).
- **Input.** Mouse and touch on every row, selector, button and list action; the controller moves between them as
  between the launcher's own buttons (A presses, B goes back, Start plays unless a drawer, popup, question or the
  keyboard is open); the wheel scrolls a page. Text rows use the game's on-screen keyboard (above), drawn in the
  launcher's look; the PC's keyboard types into it.
- **Toasts and questions.** Toasts at the bottom right (F2 or the View button presses the newest), questions in a
  modal card as in the game.
- **Not drawn there.** Tabs (the in-game menu's), canvases (their box stays empty), `NAMED` icons.

In the game, the other home items and welcome steps are kept and not shown. Not drawn yet: `NAMED` icons.

`tools/plugin/probe_ui.c` registers one of everything and logs what comes back (build line at its top);
`PROBE_UI_FAULT=build`, `canvas` or `answer` makes that callback read address 0, to try the guard.

## What MKWMP needs, and where it is

| MKWMP on mkw-recomp | Here |
|---|---|
| `override_symbol` nn::socket / nifm / account / ssl / nsd / time / friends / err / swkbd / fs / os | `override_symbol` (PLT calls from main always seen; sdk-internal callers via the mod's hooks.txt) |
| `stock(name)` to chain to the runtime | `stock`, plus real chaining with `call_original` |
| `override_address` + `call_original` on game functions | same; direct callers need the address in hooks.txt |
| `on_game_loaded`, `module_base`, `guest_symbol`, `game_version`, `game_id` | same |
| `call`, `current_cpu`, `core_away/back` | same (core_* no-ops) |
| `log`, `cfg_get`, `notice`, `setting_get/set`, `on_exit`, `quit`, `game_clock` | same |
| `hacks_lock` | `session_lock` |
| `input_filter` | same |
| overlay, settings tab, mod page, popups, toasts | extension "ui" (`sar_ui.h`, `ui_mods.cpp`) |
| sockets reaching the internet | override nn::socket / nn::nifm (the runtime stays offline) |
| (SAR additions) vector registers, SwitchToFiber(0), guest memory for service buffers | `vreg_get/set`, `fiber_to_thread`, `guest_alloc/free` |
| symbol import for Ghidra | `guest_exports`, `function_starts`; `RECOMP_DUMP_SYMBOLS=<file>` writes both as text at startup |

## Status

Version 1, this document's first implementation:

- `runtime/os/plugin.cpp` (+ `plugin.h`): mod discovery, library loading (`LoadLibraryEx` / `dlopen(RTLD_LOCAL)`),
  the API table, override records, the chain trampolines, `hooks_built.txt`, per-mod log and settings, refusal
  notices (a plugin that declines is named in a notice at the top of the screen for 15 s, and in the log).
- `host_main.cpp`: plugins load after the HLE inits, before `rt_dispatch_finalize()`. `on_exit` runs from the window
  close, the menu's Quit and the guest's ExitProcess: once, 2 s at most.
- `launcher/crochets_mods.py`, called by `preparer.py`: mods' hooks.txt, `hooks_built.txt` (`fullbuild.py` unchanged).
- `settings.cpp`: `mods =`. `svc_hid.cpp`: the input filter. `hle_gfx.cpp`: `on_guest_frame`.
  `input.cpp`: the session lock.
- `cfg_get("RECOMP_LOG_PATH")`, `cfg_get("RECOMP_SAVE_DIR")` for a mod's bug report.
- `tools/plugin/probe_plugin.c`: a test plugin that touches every entry and logs what it sees (build lines at its top).

- `runtime/plugin/sar_ui.h`, `runtime/os/ui_coeur.cpp` (+ `ui_coeur.h`, `ui_hote.h`): extension "ui", the part both
  hosts share; `runtime/os/ui_mods.cpp` (+ `ui_mods.h`): the in-game menu; `recomp/launcher/greffons.cpp` (+
  `greffons.h`) and `dessin.cpp`: the start screen (see "UI").

The game-specific work (the network, NPLN redirection, which addresses to hook) is the mod's,
in its own repository.