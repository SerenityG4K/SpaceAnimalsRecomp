# Native plugins (mods with code): design

Status: **design, API version 1 drafted** (`recomp/runtime/plugin/sar_plugin.h`). Nothing loads plugins yet; the
implementation plan is at the end. First user: StarFoxMP (online play), the way MKWMP plugs into mkw-recomp.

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
    plugin/*.dll|*.so   every library here exporting sar_plugin_init is loaded
    ...                 the mod's own files (api->mod_dir)
```

A mod is enabled by recomp.ini `mods = starfoxmp, ...` (section `[game]`), `--mod starfoxmp` (repeatable) or
`RECOMP_MODS=starfoxmp,...`; the three add up. A later launcher Mods page will write recomp.ini. Version 1 of the
runtime does not read mod.json yet: it loads every library in `mods/<mod>/plugin/` that exports `sar_plugin_init`
(others are logged and ignored). Settings per mod: `mod-settings/<mod>.ini` next to the save folder
(`%APPDATA%\SpaceAnimalsRecomp\mod-settings\` on Windows), outside `mods/` so an update keeps them. Libraries are
loaded in place: Windows keeps a loaded DLL from being overwritten (renaming it works), so a mod's updater replaces
it once the game process has exited (`on_exit` runs just before).

Other switches: `RECOMP_MODS_DIR=<dir>` (mods somewhere else, for development), `RECOMP_NO_MODS=1` (start the game
with no plugin whatever recomp.ini says), `RECOMP_DUMP_SYMBOLS=<file>` (below). The shader survey of a build runs with
a hidden window and never loads plugins. With no mod enabled the loader returns at once: players without mods pay
nothing.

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
3. **Build.** `fullbuild.py hooked_addrs(m)` reads recomp/hooks.txt **and the hooks.txt of every mod installed in
   mods/** (installed, not enabled: enabling or disabling a mod never needs a rebuild). It writes the final set per
   module to `build/full/<module>/hooks_built.txt`, which the runtime reads for `is_hooked`. A bad line in a mod's
   hooks.txt is logged and skipped: a mod never breaks the build. Only the batches containing a caller of a new
   hooked function change text, so the launcher's incremental rebuild redoes only those (lots.txt keeps the batch
   boundaries fixed).
4. **Launcher.** `preparer.py` counts `mods/*/hooks.txt` among the recompiler's inputs, so installing a mod with a
   hooks file triggers the incremental rebuild at the next launch. On an older build the runtime still starts: the
   plugin sees `is_hooked(addr) == 0`, and the log names every overridden function that is not hooked.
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

## UI (extension "ui", after version 1)

Version 1 has `notice` only. The overlay comes as the named extension `"ui"` with mkw-recomp's version 5 shapes
(`MkwOverlay`, `MkwDrawList` of ImGui-layout triangles, `texture_create/update/destroy`, `overlay_capture`,
`key_state`) and version 2's `MkwPage` for a settings tab in the in-game menu (menu.cpp, F1) and an options page in the
launcher. Drawing goes into `menu_vk.cpp`'s frame, under the menu. As an extension it never bumps the API version.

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
| overlay, settings tab, mod page | extension "ui" (next) |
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
- `fullbuild.py`, `preparer.py`: mods' hooks.txt, `hooks_built.txt`.
- `settings.cpp`: `mods =`. `svc_hid.cpp`: the input filter. `hle_gfx.cpp`: `on_guest_frame`.
  `input.cpp`: the session lock.
- `cfg_get("RECOMP_LOG_PATH")`, `cfg_get("RECOMP_SAVE_DIR")` for a mod's bug report.
- `tools/plugin/probe_plugin.c`: a test plugin that touches every entry and logs what it sees (build lines at its top).

Next, in separate changes: extension "ui" (overlay, popups, tooltips, toasts, a settings page per mod in the in-game
menu) and the launcher's Mods page (install from a zip, enable, options, the rebuild prompt). The game-specific work
(the network, NPLN redirection, which addresses to hook) is the mod's,
in its own repository.