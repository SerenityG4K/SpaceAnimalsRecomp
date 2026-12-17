# Modding SpaceAnimalsRecomp

Welcome! Since version 1.3.0, SpaceAnimalsRecomp loads **native mods**: small libraries you write in C (or any
language that can export a C function) that the game loads when it starts. A mod can change how the game plays,
add options to the launcher and to the F1 menu, watch or change the game's memory, rework the controls, or, like
the community mod [SpaceAnimalsMP](https://github.com/InfinityMP/SpaceAnimalsMP), bring the game online.

This guide takes you from an empty folder to a published mod. It follows the code of the plugin API (version 1):
when something is not supported yet, it says so. You do not need to know the recompiler to start: a first mod is
about thirty lines of C and one command to compile.

> Mod support is **experimental**. The API is built to last: the runtime's tables only grow, so a plugin built today
> keeps loading on later versions of SpaceAnimalsRecomp. The look of the menus can still change.

**In a hurry?**

1. Copy `tools/plugin/probe_plugin.c` or the `hello.c` below; it exports one function, `sar_plugin_init`.
2. Compile it into `plugin/hello.dll` (Windows) or `plugin/libhello.so` (Linux).
3. Put `mod.json` and `plugin/` in `mods/hello/` of the game folder, enable the mod on the launcher's **MODS** page,
   press **PLAY**.
4. Read `recomp/build/full/recomp_run.log`: your lines start with `[mod   ] [hello]`.

## Contents

1. [What a mod can do](#1-what-a-mod-can-do)
2. [Anatomy of a mod](#2-anatomy-of-a-mod)
3. [Your first mod, step by step](#3-your-first-mod-step-by-step)
4. [Changing the game: overrides and hooks](#4-changing-the-game-overrides-and-hooks)
5. [Menus, settings and translations](#5-menus-settings-and-translations)
6. [Logs and debugging](#6-logs-and-debugging)
7. [Packaging, publishing and updates](#7-packaging-publishing-and-updates)
8. [Rules and good citizenship](#8-rules-and-good-citizenship)
9. [FAQ](#9-faq)
10. [Getting help](#10-getting-help)
11. [Reference: where things are](#11-reference-where-things-are)

---

## 1. What a mod can do

A mod is a folder in `mods/`. Its code is a **native plugin**: a shared library (`.dll` on Windows, `.so` on Linux)
that the game loads at start when the player has enabled the mod. The plugin receives a table of functions
(`SarPluginApi`, in `recomp/runtime/plugin/sar_plugin.h`) and with it can:

- **replace any function** of the game or of the Nintendo SDK built into it, by exported name (`override_symbol`)
  or by address (`override_address`), and still run the original (`call_original`);
- **read and write all of the game's memory**: guest addresses are host addresses, so a pointer is a cast;
- **call game functions** (`call`) from the game's own threads;
- **run code once per frame** on the game's thread, just before the frame is shown (`on_guest_frame`);
- **read, change or replace the controller input** just before the game reads it (`input_filter`);
- **talk to the player**: a notice at the top of the picture, toasts, questions, popups, its own pages and tabs in
  the F1 menu, and pages, chips and welcome steps on the launcher's start screen (the "ui" extension,
  `recomp/runtime/plugin/sar_ui.h`);
- **remember things**: settings and files per player, texts in several languages, its own files in its folder.

### Two kinds of change

| | Native plugin | Build-time hooks |
|---|---|---|
| File | `plugin/*.dll`, `plugin/*.so` | `hooks.txt` |
| Takes effect | at each game start, when the mod is enabled | when the game is built |
| Rebuild needed | never | yes, when the file is added, changed or removed |
| What it is for | all of your mod's code | lets an override see the game's **direct** calls |

Why the second kind exists: the game is recompiled ahead of time into C++. A direct call (`bl`, `b`) from one game
function to another function of the **same module** is compiled as a plain C++ call, so it never looks at the
dispatch table where overrides live. An override always sees indirect calls (virtual functions, function pointers)
and every call from one module to another (`main` calling the SDK goes through a PLT stub). For a direct call
inside one module, the target must be listed in the mod's `hooks.txt`; the launcher then compiles the game so that
calls to it go through the dispatch table. A `hooks.txt` does nothing on its own: it only makes your override
reachable. Details in [section 4](#4-changing-the-game-overrides-and-hooks).

The hooks of every **installed** mod are built in, enabled or not, so turning a mod on or off never needs a
rebuild.

### Ideas to get you going

- **Controls**: invert an axis, remap buttons, turbo fire, a recorded-input replay
  ([section 5](#5-menus-settings-and-translations) has a complete "Invert Y" mod).
- **Practice and challenge tools**: watch or change values in memory every frame (a timer, a counter, a position)
  once you have found where the game keeps them; a split timer with `game_clock`.
- **Behaviour changes**: replace a game function with your own, or wrap it and change its arguments or its result.
- **Online play**: SpaceAnimalsMP replaces the SDK's `nn::socket`, `nn::nifm`, `nn::account`... with its own code
  on the PC's network. The runtime itself stays offline.
- **Research tools**: log every call to an SDK function, write the game's symbols for a disassembler.
- **Options for everyone**: an Options page in the launcher and in F1, translated through simple JSON files.

### Not supported today

Better to know before you start:

- **Asset replacement** (textures, models, music, the game's text files): there is no layer for it, and nothing in
  the runtime redirects the game's files for a mod.
- **A HUD drawn over gameplay**: a plugin can show a notice (one line at the top), toasts, questions and popups
  (the game takes no input while a popup shows). Free drawing (canvases) works only inside the mod's own pages, in
  the F1 menu.
- **Scripting languages**: plugins are native code; there is no Lua or similar.
- **Overrides added after start**: only from `sar_plugin_init` or an `on_game_loaded` callback.
- **Calling game code from your own threads**: hand the work to `on_guest_frame` or to an override instead.
- **Checks from mod.json**: the launcher and the game do not check dependencies, conflicts, the API version or the
  game version from `mod.json`. Your plugin checks what it needs in code
  ([section 2](#versions-and-the-checks-your-code-does)).
- **Downloading mods from the launcher**: the MODS page can download and update SpaceAnimalsMP only. Players install
  every other mod from a zip.
- **macOS**: SpaceAnimalsRecomp runs on Windows and Linux.

---

## 2. Anatomy of a mod

### Where mods live

In the `mods` folder of the game folder: the folder that holds `lanceur.exe` and `recomp/` on Windows. On Linux the
launcher keeps the game folder in `${XDG_DATA_HOME:-~/.local/share}/SpaceAnimalsRecomp/app`. In both cases the
**OPEN THE FOLDER** button of the launcher's **MODS** page opens the right place.

```
mods/
  hello/                    the mod's id: its folder name, also the name "mods =" lists in recomp.ini
    mod.json                its name, version and description, shown by the launcher
    plugin/
      hello.dll             Windows: every .dll in this folder is loaded
      libhello.so           Linux: every .so in this folder is loaded
    hooks.txt               optional: build-time hooks (a rebuild is needed when it changes)
    i18n/
      en.json               optional: the texts of your pages, one file per language
      fr.json
    assets/                 optional: anything else your code reads (api->mod_dir is this folder)
```

How the game treats this folder (`recomp/runtime/os/plugin.cpp`):

- Folders whose name starts with a dot are ignored (the installer uses them while it works).
- For each enabled mod, in the order of the `mods =` list, every library of `plugin/` with the system's extension is
  loaded, in alphabetical order. Its own start-up code (`DllMain`, C++ constructors) runs at once. Libraries that
  export `sar_plugin_init` are plugins; the others stay loaded as the plugins' own dependencies.
- A library stays loaded until the game exits, even when its plugin declines to load.
- On Windows, the DLLs a plugin depends on are also looked for in its `plugin/` folder. On Linux libraries are opened
  with `dlopen(RTLD_NOW | RTLD_LOCAL)`: if you ship extra `.so` files, link your plugin with
  `-Wl,-rpath,'$ORIGIN'` so it finds them.
- Put **both** `hello.dll` and `libhello.so` in `plugin/` and one zip works for every player: each system loads
  only its own extension.
- At most **16 plugin libraries** load in the game (all mods together), and at most **1024 addresses** can be
  overridden.

The launcher (the start screen) is a separate program. For each enabled mod it loads only the libraries that export
`sar_ui_init`, to show the mod's pages there; it unloads the others at once and never calls `sar_plugin_init`.

### mod.json

```json
{
  "id": "hello",
  "name": "Hello",
  "version": "1.0.0",
  "api": 1,
  "game": ["2.0.0"],
  "description": "Says hello in the game's log and on screen.",
  "homepage": "https://github.com/you/hello-mod"
}
```

`mod.json` is optional for the game, but every mod should have one: it is what players see.

| Field | Read by | Meaning |
|---|---|---|
| `id` | the zip installer | The folder the mod is installed into (see below) |
| `name` | MODS page, game log, bug report | The name players see. Default: the folder name |
| `version` | MODS page, "replace?" question, game log, bug report | Free text; `1.2.3` is clearest |
| `description` | MODS page | One or two sentences (the first 300 characters show) |
| `api` | nothing yet | The plugin API you built against: `1`. Check it in code |
| `game` | nothing yet | The game versions you support: `["2.0.0"]`. Check it in code |
| `has_plugin` | nothing | A convention; the launcher looks for `plugin/` itself |
| `hooks` | nothing | A convention; the hooks file is always `hooks.txt` at the mod's root |
| `homepage` | nothing | Where players find your source code and updates. Recommended |

- `id`: letters, digits, `_`, `.` and `-`, up to 64 characters; any other character becomes `_`. Without an `id`,
  the installer uses the name of the archive folder that holds the mod, else the zip's own name. Pick it once: it is
  the folder name, the name in `mods =`, and the name of the settings file.
- `api`, `game`, `has_plugin` and `hooks` come from the example in `docs/PLUGIN-ABI.md`; SpaceAnimalsMP fills them
  in. Nothing reads them today, but they tell people what your mod expects.
- Keep the file valid JSON in UTF-8 (the installer refuses a broken `mod.json`) and keep values plain strings
  without escapes: the launcher's and the game's own readers only look for simple `"key": "value"` pairs.

### Versions and the checks your code does

The runtime does not read `api` or `game` from `mod.json`. Your plugin checks, in `sar_plugin_init`:

- **The API.** `api_version` is the runtime's `SAR_PLUGIN_API_VERSION` (1 today), and `api->size` is the size of the
  runtime's table: an entry exists when its offset is below `size`. The table only grows, so test the entries you use
  (`hello.c` below shows how). For the UI table, entries marked "added within version 1" in `sar_ui.h` are tested
  with `SAR_UI_HAS(ui, SarUiApi, popup)` or `SAR_UI_HAS(b, SarUiBuilder, column)`.
- **The game.** `api->game_version` is `"2.0.0"`: the runtime's name for the game update that the launcher shows as
  "update 1.2.0" (it is the same update). `api->game_id` is the SHA-256 of the game's `main` module. Addresses and
  data layouts belong to one build of the game: pick your address table by these values and decline the others.
- **The port.** `api->port_version` is SpaceAnimalsRecomp's version, for example `"1.3.1"`.

To decline, return a non-zero value and point `*message` at a static UTF-8 string. The player sees the message at the
top of the picture for 15 seconds, the log keeps it, the F1 menu's Mods tab shows the mod as **Not loaded**, and
nothing your plugin registered stays.

### Where a mod keeps its things

| What | Where | After an update of the mod |
|---|---|---|
| Files you ship | `api->mod_dir` (`mods/<id>`) | replaced by the new version's |
| Settings (`key=value`) | `setting_get` / `setting_set`: `mod-settings/<id>.ini` | kept, also when the mod is removed |
| Your own files | `data_dir` of the UI table: `mod-data/<id>/` | kept |

`mod-settings` and `mod-data` sit next to the save folder: `%APPDATA%\SpaceAnimalsRecomp\` on Windows,
`${XDG_DATA_HOME:-~/.local/share}/SpaceAnimalsRecomp/` on Linux.

Installing a new version from a zip replaces the mod's whole folder: files your mod wrote there are gone. Write logs,
caches and saves in `data_dir` (in the game, get the UI table with `sar_ui_get(api)`). Bug reports include each mod's
`mod.json` and `hooks.txt`, never `mod-settings` or `mod-data`: that is the place for anything private, like an
account.

---

## 3. Your first mod, step by step

### What you need

- **SpaceAnimalsRecomp 1.3.0 or later**, installed and built: the game must start.
- **A C compiler** that makes 64-bit shared libraries:
  - Windows: GCC or Clang for MinGW-w64 (for example [WinLibs](https://winlibs.com)). Your install already has one:
    the GCC that builds the game, `outils\gcc\bin\gcc.exe` in the game folder.
  - Linux: your distribution's `gcc` or `clang`, or [zig](https://ziglang.org).
- **The headers**: `recomp/runtime/plugin/sar_plugin.h` and `sar_ui.h`, from the
  [GitHub repository](https://github.com/SerenityG4K/SpaceAnimalsRecomp) or from your install (the same path in the
  game folder). A plugin links against nothing of SpaceAnimalsRecomp.

### Step 1: make the folder

Create `mods/hello/` in the game folder, with a `plugin/` folder inside and the `mod.json` above.

### Step 2: write the code

`hello.c` writes a line in the game's log when it loads and shows a notice after about five seconds:

```c
// hello.c: the smallest useful SpaceAnimalsRecomp plugin.
#include "plugin/sar_plugin.h"

#include <string.h>

static const SarPluginApi *api;   // valid for the whole process: keep the pointer
static int said_hello;

// Runs on the game's thread once per frame, just before the frame is shown. Keep it short.
static void on_frame(SarCpu *c, uint64_t frame, void *user) {
    (void)c, (void)user;
    if (!said_hello && frame >= 300) {   // about five seconds at 60 frames per second
        said_hello = 1;
        api->notice("Hello from my first mod!", 5);
        api->log("said hello at frame %llu", (unsigned long long)frame);
    }
}

SAR_PLUGIN_EXPORT int sar_plugin_init(const SarPluginApi *a, uint32_t api_version, const char **message) {
    api = a;
    // The runtime's table only grows: check that the entries you use are there.
    if (api_version < 1 || a->size < offsetof(SarPluginApi, on_guest_frame) + sizeof a->on_guest_frame) {
        *message = "Hello: this SpaceAnimalsRecomp is too old for this mod";
        return 1;   // declined: the player sees the message, the game goes on without the mod
    }
    // Addresses and data layouts belong to one build of the game: refuse the others.
    if (strcmp(a->game_version, "2.0.0") != 0) {
        *message = "Hello: made for game version 2.0.0";
        return 1;
    }
    a->log("loaded: SpaceAnimalsRecomp %s, game %s, mod folder %s", a->port_version, a->game_version, a->mod_dir);
    a->on_guest_frame(on_frame, NULL);
    return 0;   // 0: load
}
```

`SAR_PLUGIN_EXPORT` exports the function with C linkage on both systems. `sar_plugin_init` runs after the game's
modules are loaded and before any game code runs.

### Step 3: compile it

The headers are included as `"plugin/sar_plugin.h"`, so `-I` points at the folder that **contains** `plugin/`:
`recomp/runtime` in the repository or in the game folder.

**Windows**, with the GCC of your install (adapt both paths; quotes are needed when they contain spaces):

```
"<game folder>\outils\gcc\bin\gcc.exe" -std=c11 -O2 -Wall -Wextra -shared ^
    -I "<game folder>\recomp\runtime" -o hello.dll hello.c
```

or with your own MinGW-w64 GCC or Clang:

```
gcc   -std=c11 -O2 -Wall -Wextra -shared -I <repo>/recomp/runtime -o hello.dll hello.c
clang -std=c11 -O2 -Wall -Wextra -shared -I <repo>/recomp/runtime -o hello.dll hello.c
```

(These were tried with the GCC 16.2 and Clang 23 of the build tools. The resulting DLL needs only Windows' own
libraries.)

**Linux**:

```
gcc -std=c11 -O2 -Wall -Wextra -shared -fPIC -I <repo>/recomp/runtime -o libhello.so hello.c
```

With zig you choose the oldest glibc you support (the game itself is built for glibc 2.31; the Linux version as a
whole needs 2.34 or newer):

```
zig cc -target x86_64-linux-gnu.2.31 -std=c11 -O2 -shared -fPIC -I <repo>/recomp/runtime -o libhello.so hello.c
```

**Both from one machine**: `zig cc -target x86_64-windows-gnu ... -o hello.dll` makes the Windows DLL from Linux,
and a MinGW cross-compiler (`x86_64-w64-mingw32-gcc`) does too. The project has not tried these two.

**C++**: the same commands with `g++` or `clang++`; `SAR_PLUGIN_EXPORT` already adds `extern "C"`. On Windows add
`-static` (or ship `libstdc++-6.dll` and its friends in `plugin/`); on Linux `-static-libstdc++ -static-libgcc` saves
your players from a missing library. Never let a C++ exception leave one of your callbacks.

Check the export: `objdump -p hello.dll` lists `sar_plugin_init` in its export table; on Linux,
`nm -D libhello.so | grep sar_` shows it.

### Step 4: install it

Either copy `hello.dll` (and `libhello.so`) into `mods/hello/plugin/`, or zip the `hello` folder and use **INSTALL A
MOD (ZIP)** on the MODS page, as a player would ([section 7](#7-packaging-publishing-and-updates) has the zip
commands). After a zip install the launcher asks whether to enable the mod.

### Step 5: enable it

On the **MODS** page, press the mod's **DISABLED** button: it turns to **ENABLED**. The launcher writes the list in
`recomp/build/full/recomp.ini`, section `[game]`:

```ini
[game]
mods = hello
```

Two other ways add to that list, handy while developing: the environment variable `RECOMP_MODS=hello,other` and the
game's command-line option `--mod hello` (repeatable). Mods are read when the game starts; the launcher does not let
you change them while the game runs.

### Step 6: play and look

Press **PLAY**. About five seconds after the window opens, "Hello from my first mod!" shows at the top of the picture.
Open `recomp/build/full/recomp_run.log`; near the start you will find something like (times and sizes vary):

```
[    0.412] [mod   ] mod hello: "Hello" version 1.0.0; plugin/: hello.dll (88 KB); hooks.txt: none
[    0.413] [mod   ] [hello] loaded: SpaceAnimalsRecomp 1.3.1, game 2.0.0, mod folder ...\mods\hello
[    0.413] [mod   ] hello: hello.dll loaded (plugin API 1)
[    0.415] [mod   ] 1 plugin(s) loaded, 0 not loaded, 0 override(s) at 0 address(es), 5 hooked function(s) in the build
...
[    9.871] [mod   ] [hello] said hello at frame 300
```

In the game, **F1** (Insert, or the Guide button, or Back and Start together) opens the menu: its **Mods** tab lists
"hello" as **Loaded**. Congratulations, you have a mod!

### When it does not work

| What you see in `recomp_run.log` | Why | What to do |
|---|---|---|
| `no mod enabled` | The mod is not in the list | Enable it (step 5) |
| `hello: no plugin library in ...` | No `.dll` (Windows) or `.so` (Linux) in `plugin/` | Check the folder |
| `... cannot be loaded (Windows error 126)` | A DLL it depends on is missing | Link statically, or ship it |
| `... cannot be loaded (Windows error 193)` | Not a 64-bit DLL | Build for x86-64 |
| `hello: hello.dll has no sar_plugin_init` | The function is not exported | `SAR_PLUGIN_EXPORT`; `extern "C"` in C++ |
| `1 mod(s) enabled but not loaded (RECOMP_NO_MODS)` | `RECOMP_NO_MODS` is set | Remove it from the environment |
| `plugin not loaded: hello: <your message>` | Your plugin declined | That is your own check |

If the mod is missing from the MODS page itself, its folder is not directly in `mods/`, or its name starts with a
dot.

---

## 4. Changing the game: overrides and hooks

### Which calls reach an override

| Call | Seen by an override? |
|---|---|
| Virtual call, function pointer | always |
| From one module to another (`main` calling an `nn::` function of `sdk`, through the PLT) | always |
| Direct call (`bl`, `b`) inside one module | only when the target is hooked at build time |
| A call your plugin makes with `call` | yes (it goes through the dispatch) |

`api->is_hooked(addr)` says whether direct calls to `addr` go through the dispatch in the build the player has.

### Replacing a function by name: `override_symbol`

Every module's export of that name is replaced. Calls from `main` to the SDK always arrive, so overriding an `nn::`
function needs no `hooks.txt` as long as its callers are in `main`:

```c
#include "plugin/sar_plugin.h"

#include <stdatomic.h>

static const SarPluginApi *api;
static atomic_long g_ticks;

#define GET_SYSTEM_TICK "_ZN2nn2os13GetSystemTickEv"   // nn::os::GetSystemTick(), exported by the sdk module

// An override gets the SarCpu of the call it replaces: arguments in c->x[0..7], the caller's address in c->x[30].
static void my_get_system_tick(SarCpu *c) {
    long n = atomic_fetch_add(&g_ticks, 1) + 1;   // overrides run on many game threads at once
    uint64_t result = api->call_original(c);    // what would have run without us; its result is in c->x[0] too
    if (n == 1 || n % 100000 == 0)
        api->log("GetSystemTick call %ld returned 0x%llx (called from 0x%llx)", n, (unsigned long long)result,
                 (unsigned long long)c->x[30]);
    // c->x[0] is what the caller gets: change it here to change the result.
}

SAR_PLUGIN_EXPORT int sar_plugin_init(const SarPluginApi *a, uint32_t api_version, const char **message) {
    api = a;
    if (api_version < 1) {
        *message = "plugin API 1 needed";
        return 1;
    }
    if (!a->override_symbol(GET_SYSTEM_TICK, my_get_system_tick)) {
        *message = "nn::os::GetSystemTick not found";
        return 1;
    }
    return 0;
}
```

Names are the exported, mangled C++ names. `stock(name)` returns the runtime's own replacement of a function when it
has one (NULL when the game's code is underneath); `call_original` reaches it anyway.

**Chains.** Several plugins may override the same function. The one loaded later runs first; its `call_original`
runs the earlier one, then the runtime's replacement, then the game's code. If you do not call `call_original`, the
original does not run at all: set `c->x[0]` to the result the caller expects.

### Replacing a function by address: `override_address`

Most of the game's own functions have no exported name. Override them by address; the address must be a function
start the recompiler emitted (anything else is refused, never fatal):

```c
#define MY_FUNC_OFFSET 0x123450   // PLACEHOLDER: the offset of a function in main, for game 2.0.0

static void my_game_function(SarCpu *c) {
    uint64_t first_arg = c->x[0];   // save what you need: the original may change the registers
    api->call_original(c);
    (void)first_arg;
}

// in sar_plugin_init:
    uint64_t addr = a->module_base("main") + MY_FUNC_OFFSET;
    if (!a->override_address(addr, my_game_function))
        a->log("main+0x%x is not a function start", MY_FUNC_OFFSET);
    else if (!a->is_hooked(addr))
        a->log("main+0x%x is not in the build's hooks: only indirect calls reach the override", MY_FUNC_OFFSET);
```

Game functions mostly call each other directly inside `main`, so such an override usually needs the function in
your `hooks.txt` too:

```
main 0x123450
```

### Registers, arguments and results

- `SarCpu` holds `x[0]` to `x[30]`, `sp` and `pc`: integer and pointer arguments in `x[0..7]`, the result in `x[0]`,
  the return address in `x[30]`, and in an override `pc` is the address being called. Use the field names, never
  byte offsets (`sp` is at byte 248, not 256 as in mkw-recomp).
- Floating-point and vector values are not in `SarCpu`: read and write `v0` to `v31` with `vreg_get` / `vreg_set`
  (16 bytes each; `s<n>` and `d<n>` are their first 4 and 8 bytes).
- Your override returns to the caller when your C function returns: you do not touch `pc`.
- To change arguments, write `c->x[i]` before `call_original`. Save anything you need afterwards first: the
  original may change the registers.

### Calling the game and using its memory

- `api->call(c, fn, n, ...)` calls guest code at `fn` with up to 8 integer arguments and returns `x0`. Only on a game
  thread: inside an override or in `on_guest_frame`.
- `sar_guest_ptr(addr)` turns a guest address into a pointer. Memory can be read and written from any thread.
- `guest_alloc(size)` / `guest_free(addr)` give zeroed, 16-byte-aligned memory the game and its system services can
  address (64 MiB shared by all plugins). Use it for anything you hand to the game: a pointer to your own heap does
  not fit the 39-bit addresses of a service buffer. Never mix it with the game's `free()`.

### hooks.txt

Same format as the runtime's own `recomp/hooks.txt`:

```
# Comments start with #, anywhere on a line.
# <module> <exported symbol>
sdk _ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE
# <module> 0x<offset from the module's base>
main 0xb7bf280
```

- Modules: `main`, `subsdk0` to `subsdk3`, `sdk`.
- An offset is counted from the module's base (`module_base`), not an absolute address, and must be the start of a
  function.
- A symbol must be exported by that module.
- A bad line (unknown symbol, offset outside the module) is written to the build log (`preparation.log`) and
  skipped: a mod never breaks the build. A line whose module name is misspelled is skipped **silently**.

**When the game is rebuilt.** Installing or removing a mod with a `hooks.txt` from the MODS page asks to rebuild;
an update that changes it does too. A `hooks.txt` you edit by hand counts as well: the launcher notices that the build
is out of date and offers a rebuild. Only the batches of code that call a newly hooked function are compiled again,
but the recompiler regenerates the module's C++, so expect a few minutes or more. After the build,
`recomp/build/full/<module>/hooks_built.txt` lists every hooked address. Until then the game still starts: your
override only sees indirect calls, and the log says so.

**What it costs.** Every call to a hooked function costs one table lookup, mod enabled or not. Keep the list short:
a function called a few times per frame is fine, a helper called in an inner loop is not.

**Mods kept outside `mods/`.** `RECOMP_MODS_DIR=<folder>` makes the game (and the launcher) load mods from another
folder, which is handy while developing. The hooks of mods there are **not** built: a mod that needs hooks must be
in the game folder's `mods/`.

### Finding functions

- **Symbols for your disassembler.** Start the game once with `RECOMP_DUMP_SYMBOLS=<absolute path of a file>`: it
  writes every export (`export <module> <address> <name>`) and every function start the recompiler emitted
  (`func <module> <address> <hooked 0/1>`). This works with or without mods. In a plugin, `guest_exports` and
  `function_starts` give the same lists.
- **The code itself.** Disassemble the modules of **your own** copy of the game. `tools/nup.py` reads your `.nup`
  (`python tools/nup.py <copy.nup> list`, then `extract`); `tools/nso.py unpack <module> <out.bin>` turns an NSO
  module into a flat memory image. The code that runs is that of the game update (the one the API calls 2.0.0).
- **Load it at the recompiler's bases** so that addresses match the log, the symbol dump and `module_base`
  (`recomp/a64/module.py`):

  | Module | Base |
  |---|---|
  | `main` | `0x7104000000` |
  | `subsdk0` | `0x7120000000` |
  | `subsdk1` | `0x7122000000` |
  | `subsdk2` | `0x7126000000` |
  | `subsdk3` | `0x7130000000` |
  | `sdk` | `0x7140000000` |

  So a function at `0x710f7bf280` is `main 0xb7bf280` in `hooks.txt`, and `module_base("main") + 0xb7bf280` in code.
- **Watching calls.** An override that only logs and calls `call_original` is a good probe: who calls this, how often,
  with what. `tools/plugin/probe_plugin.c` touches every entry of the API and logs what it sees.
- **Learn from a real mod.** SpaceAnimalsMP's `hooks.txt` explains each line it needs; read it next to its source.

### Other entry points

| Entry | What it does | When you may call it |
|---|---|---|
| `on_game_loaded(cb, user)` | `cb` after every plugin's init, before game code; may override | `sar_plugin_init` |
| `on_guest_frame(cb, user)` | `cb(c, frame, user)` on the game thread, before each frame | `sar_plugin_init` |
| `input_filter(fn, user)` | `fn(pad, user)` on the input thread, 60 times a second, per pad | `sar_plugin_init` |
| `on_exit(cb, user)` | `cb` once when the game ends normally; return within two seconds | any time |
| `notice(text, seconds)` | a line at the top middle of the picture; a newer one replaces it | any thread |
| `game_clock(&frames, &ns)` | frames shown so far and the PC's monotonic clock, read together | any thread |
| `quit()` | ends the game as the window's close button does | any thread |
| `session_lock(1 / 0)` | stops scripted and recorded input while held; warns if not at 60 Hz | any time |
| `cfg_get("RECOMP_...")` | a setting from the environment, then from `recomp.ini` (see below) | any time |
| `fiber_to_thread(c)` | what `SwitchToFiber(0)` means, for a mod that overrides it | game thread |

`cfg_get("RECOMP_SHOW_FPS")` reads the environment variable, then the `show_fps` key of `recomp.ini`. Two names
have no key: `RECOMP_LOG_PATH` (the absolute path of this run's `recomp_run.log`) and `RECOMP_SAVE_DIR` (the save
folder), for a mod that writes its own bug report.

An input filter that swaps A and B (only player 1's controller is fed today; sticks run from -32767 to 32767, up
and right positive; buttons are `1ull << SAR_PAD_*`):

```c
static void swap_a_b(SarPad *pad, void *user) {
    (void)user;
    const uint64_t a = (pad->buttons >> SAR_PAD_A) & 1, b = (pad->buttons >> SAR_PAD_B) & 1;
    pad->buttons &= ~((1ull << SAR_PAD_A) | (1ull << SAR_PAD_B));
    pad->buttons |= (b << SAR_PAD_A) | (a << SAR_PAD_B);
}
// in sar_plugin_init: a->input_filter(swap_a_b, NULL);
```

### Threads, in short

- Game threads are ordinary PC threads with no global lock: an override may block (on a socket, a download), but the
  game thread that called it waits, and a frame waits for `on_guest_frame`.
- Your own threads never call game code. They read and write memory, and leave the work that calls game code to
  `on_guest_frame` or to an override the game calls often.
- Overrides may run on several game threads at once: protect shared state (atomics, locks).

### Pitfalls

- Overrides, `on_game_loaded`, `on_guest_frame` and `input_filter` are accepted only while plugins load
  (`sar_plugin_init`, `on_game_loaded`). Later calls are refused: they return 0, and the overrides and
  `on_game_loaded` also say why in the log. Check the return values.
- An override of a function that is not hooked misses its direct callers. Check `is_hooked` and the log line
  `... is not hooked at build time: only its indirect calls reach the plugin`.
- A crash inside an override, an input filter or a frame callback is a crash of the game: those are not guarded
  (only UI callbacks are, see [section 5](#when-a-callback-crashes)). The crash log names your library
  ([section 6](#6-logs-and-debugging)).
- Addresses are valid for one build of the game. Check `api->game_version` and `api->game_id` and decline
  otherwise; a wrong address writes into the wrong place.
- Do not keep a pointer into game memory longer than the game keeps that object.
- Porting from mkw-recomp: `sar_plugin.h` and `sar_ui.h` follow mkw-recomp's `mkw_plugin.h` and `mkw_ui.h` with the
  same names spelled `Sar`/`SAR_`/`sar_`; `hacks_lock` is `session_lock`; `core_away` / `core_back` do nothing here;
  code that names `SarCpu` fields compiles unchanged, code that uses byte offsets does not. Differences are marked
  "SAR:" in `sar_plugin.h`.

---

## 5. Menus, settings and translations

The "ui" extension (`recomp/runtime/plugin/sar_ui.h`) lets a mod show its own pages, built from descriptors the
runtime draws in its own look: rows with toggles, choices, ranges and text fields, buttons, lists, cards, progress
bars, documents, images and canvases. Your code says **what** is on a page; the runtime handles layout, focus,
controller, mouse, touch, scaling and the on-screen keyboard.

### Two hosts, one library

| | Start screen (launcher) | In the game (F1 menu) |
|---|---|---|
| Your library is loaded | if enabled and it exports `sar_ui_init` | if enabled |
| Called | `sar_ui_init` only (`SAR_UI_HOST_LAUNCHER`) | `sar_plugin_init`, then `sar_ui_init` (same table) |
| `SarPluginApi` | none | yes |
| Page `"options"` opens from | the mod's **OPTIONS** button, MODS page | F1 › **Mods** › the mod's **Options** |
| `ui->log` writes to | `lanceur.log` | `recomp_run.log` |
| Settings and `data_dir` | the same files in both | the same files in both |

The simplest pattern: register your pages in `sar_ui_init`, which runs in both hosts. The launcher closes your UI
(`on_close`) when the game starts, when the player quits or disables the mod; stop your threads there. It calls
`sar_ui_init` again when the game exits or the mod is enabled again. In the game, `sar_ui_get(api)` also gives the
table from `sar_plugin_init` on.

### A complete small mod: Invert Y

An input filter, a setting, and an Options page that works in the launcher and in F1:

```c
// invert_y.c: inverts the left stick's vertical axis, with an Options page in the launcher and in F1.
#include "plugin/sar_ui.h"   // brings sar_plugin.h along

#include <string.h>

static const SarUiApi *ui;          // both hosts
static volatile int g_invert = 1;   // read by the input thread, written by the UI thread

// The game's input thread, 60 times a second, for each controller just before the game reads it.
static void pad_filter(SarPad *pad, void *user) {
    (void)user;
    if (g_invert) pad->ly = -pad->ly;
}

// The Options page. Built again every frame it is shown: it only describes rows.
static void options_page(const SarUiBuilder *b, void *user) {
    (void)user;
    int on = g_invert;
    b->section(b, b->tr(b, "invert.section", "Controls"));
    if (b->row_toggle(b, "invert", b->tr(b, "invert.label", "Invert vertical axis"),
                      b->tr(b, "invert.desc", "Pushing the stick up points the ship down."), &on)) {
        g_invert = on;   // the player changed it: keep it for the next start too
        ui->setting_set(ui->ctx, "invert", on ? "1" : "0");
    }
}

// Called in the launcher (start screen) and in the game (right after sar_plugin_init).
SAR_PLUGIN_EXPORT int sar_ui_init(const SarUiApi *u, uint32_t ui_version, const char **message) {
    (void)ui_version;
    ui = u;
    char v[8];
    if (ui->setting_get(ui->ctx, "invert", v, sizeof v)) g_invert = v[0] == '1';
    SarUiPage page = {.size = sizeof page, .layout = SAR_UI_LAYOUT_CONTENT, .id = "options", .title = "Invert Y",
                      .build = options_page, .title_key = "invert.title"};
    if (!ui->page(ui->ctx, &page)) {
        *message = "the options page was refused (see the log)";
        return 1;   // the plugin goes on without its UI
    }
    return 0;
}

// Called in the game only, before any game code runs.
SAR_PLUGIN_EXPORT int sar_plugin_init(const SarPluginApi *api, uint32_t api_version, const char **message) {
    if (api_version < 1 || api->size < offsetof(SarPluginApi, input_filter) + sizeof api->input_filter) {
        *message = "Invert Y: this SpaceAnimalsRecomp is too old for this mod";
        return 1;
    }
    char v[8];
    if (api->setting_get("invert", v, sizeof v)) g_invert = v[0] == '1';
    api->input_filter(pad_filter, NULL);
    api->log("input filter installed, invert = %d", g_invert);
    return 0;
}
```

And its texts, `mods/invert_y/i18n/fr.json`:

```json
{
  "invert.title": "Inverser l'axe Y",
  "invert.section": "Commandes",
  "invert.label": "Inverser l'axe vertical",
  "invert.desc": "Pousser le stick vers le haut fait piquer le vaisseau."
}
```

The page id `"options"` is what gives the mod its **OPTIONS** button and its F1 **Options** entry. A row function
returns 1 in the build after the player changed the row, having written the new value into your variable; buttons
and actions return 1 when pressed. What the player did always comes back in the next build: no callback per widget.

### What you can show, and where

| Element | Start screen | F1 menu |
|---|---|---|
| Page (`page`, `open`), layouts CONTENT and SIDEBAR_CONTENT | in the launcher's panel | over the tab, Back returns |
| DRAWER page (`present`) | panel at the right | frame over the menu |
| POPUP page (`popup`) | card in the middle | over the menu, or over the game (the game waits) |
| Tabs (`tab`, 4 per plugin) | not shown | after Graphics, Controls, Game and Mods; Q/E or L/R switch |
| Home items (`home_item`): DOCK, CARD, SIDEBAR | chips of the top bar | kept, not shown |
| Home item SHORTCUT | a hint above the bottom band (Y and X on a controller, F and X on a keyboard) | kept, not shown |
| Welcome steps (`welcome`) | open by themselves; a REQUIRED step holds PLAY until done | kept, not shown |
| Toasts (`toast`) | bottom right; F2 or View presses the newest | top right, over anything |
| Questions (`ask`, `SarUiBuilder.ask`) | modal card | modal card; waits for the menu unless `SAR_UI_ASK_SHOW_NOW` |
| Canvases (your own triangles) | not drawn (the box stays empty) | drawn |
| Images and texture icons (`texture_create`) | yes | yes |
| `NAMED` icons | draw nothing (no icon set yet) | draw nothing |
| Columns | one under the other | one under the other |
| `open("core:...")` | see below | `core:mods` only |

`open("core:...")` opens one of the host's own pages. On the start screen: `core:mods`, `core:settings`,
`core:settings/game`, `core:settings/graphics`, `core:settings/controls` and `core:setup`; another `core:` page is
logged and ignored. In the game only `core:mods` (the F1 Mods tab) does something.

Rows: `row_toggle`, `row_choice`, `row_range`, `row_text` / `row_text2` (password, digits, name or code fields with
a minimum and maximum length), `row_action`; also `button` (normal, primary, danger), `card`, lists
(`list_begin`, `list_item` / `list_item2` with avatar, subtitle, tone and up to 4 actions, `list_end`), `progress`
(a bar, or a spinner for an unknown length), `busy`, `text`, `section`, `heading`, `spacer`, `image`, `canvas` and
`document` (Markdown: headings, bullets, `**bold**`, links shown as text). A row's `desc` is its tooltip, shown while
it has the focus. Services: `open_url` (http and https, in the player's browser), `clipboard_set`, `invalidate` (a
thread of yours changed what a page shows), `remove`.

`tools/plugin/probe_ui.c` registers one of everything and logs what comes back: the best tour of the UI.

### Settings

- `setting_get(key, out, cap)` returns 1 and fills `out` when the key is set; `setting_set(key, value)` writes the
  whole file at once, so a crash never leaves it half written. The same file serves the launcher and the game.
- A key cannot contain `=` or a line break, a value cannot contain a line break; spaces around both are trimmed.
  Keys starting with `sar.` belong to the runtime (a welcome step remembers itself as `sar.welcome.<id>`).
- Settings stay when the mod is updated or removed.

### Translations

A mod ships its texts as catalogs; the runtime picks the text, so a translator edits a file and no code changes.

- Files: `mods/<id>/i18n/<language>.json`, one flat JSON object of strings in UTF-8 (a byte order mark is accepted):
  `{ "hello.title": "Hello", "hello.saved": "{n} saved" }`.
- Keys: 1 to 63 characters of letters, digits and `. _ - : /`. Texts: up to 4095 bytes; `""` means "not
  translated". A file: at most 1 MiB and 8192 entries.
- Use them with `b->tr(b, key, fallback)` and `b->trf(...)` in a build, `ui->text` and `ui->format` anywhere, and
  the `title_key`, `label_key` and `subtitle_key` fields of pages, entries, tabs and home items. `{name}` is replaced
  by `trf` and `format`. Plurals are yours: two keys and your own choice.
- Toasts and questions take finished text: pass them the result of `text` or `format`.
- **Which file**: the menu language, then its base language (`pt-BR` → `pt.json`, `es-419` → `es.json`, `fr-CA` →
  `fr.json`, `zh-Hans` and `zh-Hant` → `zh.json`), then `en.json`, then the fallback you passed. In the game the menu
  language is the game's language: `en` (for en-US and en-GB), `ja`, `fr`, `fr-CA`, `de`, `it`, `es`, `es-419`,
  `nl`, `pt`, `pt-BR`, `ru`, `ko`, `zh-Hans`, `zh-Hant`. In the launcher it is the launcher's language: `fr`, `en`,
  `es`, `de`, `it` or `pt-BR`.
- Files are read the first time a text is asked for in a language, once per opening of your UI: after editing one,
  turn the mod off and on, or restart.
- `ui->i18n(ctx, "back")` gives the runtime's own wording for its keys, when you want to match it exactly.

### Limits

Calls past a limit are refused and logged, never fatal. Ids: 1 to 63 characters of letters, digits and
`. _ - : /`, and a page id must not start with `core:`. Per plugin: 32 pages, 48 sidebar entries, 4 tabs, 8 home
items, 4 toasts at once, 2 welcome steps, 2 questions waiting, 4 documents of 256 KiB, 128 textures (1 to 4096
pixels a side; 256 MiB of pixels for all plugins). Per build: 512 descriptors, 64 KiB of text, 64 choices in a row,
8 canvases.

### UI threads and rules

- Every `SarUiApi` entry can be called from any thread; strings are copied before the call returns.
- `build`, canvas `draw`, `activate` and question `answer` run on the runtime's UI thread: they must not wait and
  never call game code.
- `popup` returns at once and the popup shows a frame later: never wait for the player's answer inside a game hook.
  Act on it in the next build or in a callback.
- A REQUIRED welcome step makes **PLAY** wait until your plugin marks it done. Keep it for what truly must be settled
  first (a consent); the player can always leave it and disable your mod.

### When a callback crashes

UI callbacks run guarded. An access violation, an illegal instruction or a division by zero in `build`, a canvas,
`activate`, `answer`, `on_fault` or `on_close` ends that callback instead of the program. Your UI is then removed
until the next start (your other code keeps running), the player sees a notice, the F1 Mods tab shows **Menu
stopped**, your `on_fault` callback runs once, and the log names the fault and the place:

```
[mod   ] [invert_y] ui: access violation at host 0x... (invert_y.dll+0x1a2b) in its build callback: the mod's UI
is removed until the next start
```

(one line in the log, cut here to fit).

Not covered by the guard: a stack overflow, a wait that never ends, a C++ exception, and your own threads.

---

## 6. Logs and debugging

### Where to look

All paths are in the game folder (on Linux, `${XDG_DATA_HOME:-~/.local/share}/SpaceAnimalsRecomp/app`):

| File | What |
|---|---|
| `recomp/build/full/recomp_run.log` | The last game: mods loaded, your log lines, refusals, the crash report |
| `recomp/build/full/recomp_run_precedent.log` | The game before |
| `lanceur.log` | The launcher: installed mods when the list changes, your start-screen log lines |
| `recomp/build/full/preparation.log` | The build: lines about the mods' `hooks.txt` |
| `recomp/build/full/<module>/hooks_built.txt` | The hooked addresses of the current build |

In the game your lines read `[mod   ] [<id>] ...`; in `lanceur.log`, `mod [<id>] ...`. The runtime gives your mod
no log file of its own: `api->log` and `ui->log` write into the host's log. If you want your own file, write it in
`data_dir`.

### Useful switches

- `RECOMP_NO_MODS=1`: start the game (and the launcher) with no mod library loaded, whatever `recomp.ini` says.
  The fastest way to know whether a problem comes from a mod. (The game ignores mods whenever the variable is set,
  even to `0`; the launcher only when it is set to something other than `0`: use `1`.)
- `RECOMP_MODS=a,b` and `--mod <id>`: enable mods for one run, on top of `recomp.ini`.
- `RECOMP_MODS_DIR=<folder>`: load mods from your development folder (their `hooks.txt` is not built).
- `RECOMP_DUMP_SYMBOLS=<file>`: write the game's exports and function starts at start-up.

### When something goes wrong

- **Your plugin declined**: your message shows on screen for 15 seconds and in the log
  (`plugin not loaded: <id>: <message>`); F1 › Mods shows **Not loaded**.
- **A UI callback faulted**: see [When a callback crashes](#when-a-callback-crashes).
- **The game crashed in your code**: the crash report in `recomp_run.log` names the file at fault and the offset in
  it, for example `host 0x23e991a2b (hello.dll+0x1a2b)`. Keep a copy of your library built with `-g`; to turn the
  offset into a line of source with `addr2line`, add the library's image base (`objdump -p hello.dll`, line
  `ImageBase`) on Windows. If you attach a debugger to the game, expect access violations that the runtime handles
  itself (guest memory): let them through.
- **The launcher froze or crashed while loading your library** (its start-up code runs outside any guard, and
  `sar_ui_init` could wait forever): at its next start the launcher sets that library aside, shows a notice and stops
  loading it on the start screen, until the file changes (size or date): rebuilding it is enough to try again. The
  list is `mods_lanceur_ecartes.txt` in the game folder. The game itself still loads the library.
- **The game hangs**: a frame waits for `on_guest_frame`, a game thread waits for your override. Look for a wait.

### Bug reports

The launcher's **BUG REPORT** button makes `SpaceAnimalsRecomp-bug-report.zip`. Its `report.txt` has a **Mods**
section (installed mods, enabled or not, their libraries with size and date, their `hooks.txt` line count, mods
enabled but missing, libraries the launcher set aside, and the last game's summary), and the zip includes each mod's
`mod.json` and `hooks.txt`. Never `mod-settings` or `mod-data`. When players report a problem with your mod, ask for
this zip; when a problem goes away with `RECOMP_NO_MODS=1`, report it to the mod's author first.

---

## 7. Packaging, publishing and updates

### The zip the launcher accepts

**INSTALL A MOD (ZIP)** (`recomp/launcher/mods.py`) finds the mod's root: the least deep folder of the archive that
holds `mod.json` (or `hooks.txt`, or the folder that holds `plugin/`). Both of these work:

```
hello-mod-1.0.0.zip                 hello-mod-1.0.0.zip
  hello/                              mod.json
    mod.json                          plugin/
    plugin/                             hello.dll
      hello.dll                         libhello.so
      libhello.so
```

It is refused, with nothing written, when: it is not a zip, or is damaged or encrypted; it has no `mod.json`,
`plugin/` or `hooks.txt`; an entry has an absolute path, `..`, a backslash, a drive letter, a link, a name Windows
refuses (`CON`, `NUL`..., a trailing dot or space, `:` and other reserved characters); it holds more than 20,000 files
or more than 2 GiB once extracted. Extraction goes to a temporary folder first, so a failure never leaves half a mod.

Making the zip:

```
tar -a -c -f hello-mod-1.0.0.zip hello                                  (Windows 10 and later)
powershell Compress-Archive -Path hello -DestinationPath hello-mod-1.0.0.zip
zip -r hello-mod-1.0.0.zip hello                                        (Linux)
```

### Versions and updates

- Give every release a new `version` in `mod.json`. When a player installs a zip of a mod already installed, the
  launcher shows both versions and asks before replacing it.
- An update from a zip replaces the mod's folder entirely: anything your mod wrote there is gone (use `data_dir`).
  Settings in `mod-settings` stay.
- On Windows a loaded DLL cannot be replaced: installing over a mod fails while the game runs ("is the game
  running?"), and the launcher unloads its own copy of the library before it installs. If your mod updates itself,
  replace its files after the game has exited (`on_exit` runs just before).
- If your update adds, changes or removes `hooks.txt`, players will be asked to rebuild: say so in your release
  notes.

### Publishing on GitHub

A public repository with releases is the easiest home for a mod, and what SpaceAnimalsMP does: each release has a zip
(`starfoxmp-mod-<version>.zip`) and a `SHA256SUMS` file, so anyone can check that the archive arrived whole and is
the one of the release. Do the same:

```
sha256sum hello-mod-1.0.0.zip > SHA256SUMS                                          (Linux)
(Get-FileHash hello-mod-1.0.0.zip -Algorithm SHA256).Hash.ToLower() + "  hello-mod-1.0.0.zip" |
    Out-File -Encoding ascii SHA256SUMS                                             (Windows PowerShell)

gh release create v1.0.0 hello-mod-1.0.0.zip SHA256SUMS --title "Hello 1.0.0" --notes "First release"
```

A checksum proves the file is intact, not who made it: releases are not signed. Link your repository in `homepage`,
and put in its README what the mod does, which SpaceAnimalsRecomp and game versions it needs, whether it changes the
game's code (`hooks.txt`), whether it connects to the internet, and how to report a problem.

Today the launcher's MODS page downloads and updates **SpaceAnimalsMP only** (its address and file names are fixed in
`recomp/launcher/mods_en_ligne.py`). Your players download your zip and use **INSTALL A MOD (ZIP)**.

---

## 8. Rules and good citizenship

### Never distribute anything from the game

The project exists because every player supplies their own copy. A mod must not contain or link to the game's code,
assets, text, the `.nup`, extracted files, the C++ the recompiler generates, shaders, keys or firmware. Ship your code
and your own files only. Addresses and function names you found are fine to use; game data is not yours to share.
The same rules apply to issues and pull requests (`CONTRIBUTING.md`).

### Your code runs with the player's rights

A plugin is native code: it can read and write the game's memory, files, the network, anything the player's account
can. Nothing checks or signs it. Players are told to install only mods they trust, so earn that trust:

- **Publish your source code**, and build your releases from it.
- **Say what your mod does**, especially anything that touches the network or files outside its own folders.
- **Ask before going online** or collecting anything, and say where data goes (a welcome step or a question is the
  place for that). No hidden telemetry.
- **Stay in your lane**: write only in your mod's folder, its settings and `data_dir`.
- **Keep secrets out of `mod.json` and `hooks.txt`**: bug reports include them.
- **Fail gently**: decline with a clear message on a game version you do not know, rather than crash.

### Online mods

The runtime stays offline; going online is entirely the mod's work. Hold `session_lock(1)` during a match (scripted
and recorded input stop), and ask players to play at 60 Hz: peers must step at the console's rate, and the refresh
rate changes only at the next start. Respect the people who run servers, and other players.

### Licences

- SpaceAnimalsRecomp is free software under the **GNU GPL v3.0** (`LICENSE`).
- `sar_plugin.h` and `sar_ui.h` follow mkw-recomp's plugin headers (`mkw_plugin.h`, `mkw_ui.h`; MIT licence,
  Copyright (c) 2026 Adrià, `recomp/licences/mkw-recomp-LICENSE.txt`); SpaceAnimalsRecomp's changes to them are
  under the GPL v3. See section 7 of `recomp/licences/THIRD_PARTY_NOTICES.txt`.
- The project has not published a rule yet on which licences plugins may use. An open-source licence compatible with
  the GPL v3 (SpaceAnimalsMP is GPL-3.0) is the simplest choice; if you have doubts, ask in an issue.
- Credit what you reuse (code from other mods, from mkw-recomp mods you port).

---

## 9. FAQ

**Do I need to rebuild the game for my mod?**
Only if it has a `hooks.txt`: when the mod (with that file) is installed, removed, or the file changes. Enabling and
disabling never rebuild.

**Does one zip work on Windows and Linux?**
Yes, if `plugin/` holds both `<name>.dll` and `lib<name>.so` (any `.so` name works; `lib<name>.so` is the habit).

**Can I write my mod in C++, Rust or Zig?**
Any language that makes a shared library exporting `sar_plugin_init` (and `sar_ui_init`) with C linkage and the
system's C calling convention. The project's examples are C; C++ works with the same headers. Do not let exceptions
or panics cross into the runtime.

**Can my mod replace textures, models or music?**
Not today: there is no asset-replacement layer.

**Can I draw on top of the game while it plays?**
Not freely: notices, toasts, questions and popups are what shows over gameplay. Canvases draw inside your pages in
the F1 menu.

**Why does my plugin see game version "2.0.0" when the launcher says "update 1.2.0"?**
Same update, two names: the launcher shows the console's name, the API keeps the runtime's (from the update's
internal number). Check `game_version == "2.0.0"`, or `game_id`.

**Can two mods override the same function?**
Yes, they chain: the later one runs first and reaches the earlier one through `call_original`. Load order follows the
`mods =` list, then libraries by name.

**Will my mod break when SpaceAnimalsRecomp updates?**
The API's tables only grow, so a version 1 plugin keeps loading. A new update of the **game** would move addresses:
that is what the `game_version` and `game_id` checks are for.

**Does my mod work with SpaceAnimalsMP?**
Usually: overrides chain, and the limits (16 libraries, 1024 overridden addresses) are shared. Test the two
together if you touch the same functions.

**Where are my mod's settings?**
`%APPDATA%\SpaceAnimalsRecomp\mod-settings\<id>.ini` on Windows, `~/.local/share/SpaceAnimalsRecomp/mod-settings/`
on Linux. Removing the mod keeps them.

**My library froze the launcher once and now its options are gone from the start screen.**
The launcher set it aside. Fix the cause and rebuild the library (its size or date changes): it is loaded again.

**Can the launcher download my mod like it does SpaceAnimalsMP?**
Not today: that feature knows SpaceAnimalsMP only. Players install other mods from a zip.

---

## 10. Getting help

- **Questions, bugs in the API, ideas**: open an issue on
  [github.com/SerenityG4K/SpaceAnimalsRecomp](https://github.com/SerenityG4K/SpaceAnimalsRecomp/issues). Say what you
  are building, attach the relevant part of `recomp_run.log`, and never game files.
- **Problems with SpaceAnimalsMP**: it is a separate project with its own repository,
  [InfinityMP/SpaceAnimalsMP](https://github.com/InfinityMP/SpaceAnimalsMP).
- **Changing the API itself**: pull requests are welcome; open an issue first for anything big (`CONTRIBUTING.md`).
- **Reading**: `docs/PLUGIN-ABI.md` explains the design and the rules in depth; the comments in `sar_plugin.h` and
  `sar_ui.h` are the reference for every entry; `docs/DEV-NOTES.md` has the developer notes.

Show us what you make: mods are how this project grows. Have fun!

---

## 11. Reference: where things are

Paths in the [GitHub repository](https://github.com/SerenityG4K/SpaceAnimalsRecomp):

| Path | What |
|---|---|
| `docs/PLUGIN-ABI.md` | Design of the plugin API: loading, build-time hooks, chains, threads, the UI |
| `recomp/runtime/plugin/sar_plugin.h` | The plugin API (version 1): the one header a plugin includes |
| `recomp/runtime/plugin/sar_ui.h` | The "ui" extension: pages, rows, tabs, toasts, questions, translations |
| `tools/plugin/probe_plugin.c` | Test plugin that uses every API entry and logs what it sees |
| `tools/plugin/probe_ui.c` | Test plugin that registers one of every UI element |
| `recomp/runtime/os/plugin.cpp` | How the game finds, loads and runs plugins; settings files |
| `recomp/runtime/os/ui_mods.cpp`, `ui_coeur.cpp` | The UI in the F1 menu, and the part both hosts share |
| `recomp/runtime/os/garde.h` | The guard around UI callbacks |
| `recomp/launcher/greffons.cpp` | Mods' UI on the start screen; libraries set aside |
| `recomp/launcher/mods.py` | Installing a mod from a zip |
| `recomp/launcher/crochets_mods.py` | Mods' `hooks.txt` merged into the build |
| `recomp/launcher/mods_en_ligne.py` | Download and update of SpaceAnimalsMP from its GitHub releases |
| `recomp/launcher/rapport.py` | Bug report, with its Mods section |
| `recomp/hooks.txt` | The runtime's own hooked functions (same format as a mod's) |
| `recomp/a64/module.py` | Module bases (`DEFAULT_BASES`) |
| `tools/nup.py`, `tools/nso.py` | Reading your own copy, unpacking NSO modules |
| `recomp/licences/THIRD_PARTY_NOTICES.txt` | Third-party notices, mkw-recomp's in section 7 |
