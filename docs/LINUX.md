# Linux port

> Merged in 1.2.0 (PR 39, Elenedeath). Since then there is also a `.deb` package (`recomp/launcher/paquet_deb.py`), and
> the in-game menu (F1) is available on Linux (ported in 1.2.0, little tested so far); the mouse mode is still Windows only.

> English translation of [LINUX-fr.md](LINUX-fr.md). Both files are updated together; if they differ, the French text
> is the reference.

Same game, same launcher as on Windows, built for Linux and shipped as an **AppImage** (Steam Deck, Linux PCs). As on
Windows, nothing from the game is distributed: the AppImage contains the launcher, the recompiler sources and the build
tools; the game is recompiled on the player's machine from their own copy (`.nup`).

Windows does not change: all Linux-specific code is behind `#ifdef _WIN32 … #else … #endif`. Checked by compiling both
branches with the bundled GCC: launcher and runtime objects are byte-for-byte identical, except `vk_render.o`, where only
the line numbers quoted by Vulkan error messages (`VKCHK`, `__LINE__`) differ.

## What changes on Linux

| Windows | Linux |
|---|---|
| `VirtualAlloc` (commit on demand) | `mmap(PROT_NONE)` + `mprotect` (the kernel provides RAM on first access) — `memory.cpp` |
| vectored exception handler | `sigaction(SIGSEGV…)` — `host_main.cpp` |
| threads, events, fibers | pthreads, futex, `ucontext` — `kernel.cpp`, `plat_linux.h` |
| Win32 window, `vkCreateWin32SurfaceKHR` | SDL3 window, SDL Vulkan surface (main thread: `gfx_boucle_principale`) — `present.cpp` |
| Win32 keyboard, XInput | SDL3 keyboard and controllers (`recomp.ini` scancodes unchanged: `scancodes.h`) — `input.cpp` |
| WASAPI | SDL3 audio stream — `audio_out.cpp` |
| DLSS: driver's `_nvngx.dll`, `nvngx_dlss.dll` | NVIDIA driver's `libnvidia-ngx.so.1`, `libnvidia-ngx-dlss.so` from the same SDK (outils/dlss) |
| FSR: AMD's signed DLLs (FidelityFX SDK 2.4, outils/fsr) | FSR 3.1 built with the game from the FidelityFX SDK 1.1.4 sources (`recomp/fsr3`); FSR 4: Linux library supplied by the player (Graphics page) — `fsr.cpp` |
| Media Foundation recording | not available |
| WinLibs GCC + Clang | zig 0.17 (clang, libc++, glibc 2.31 headers) — `plateforme.py` |
| launcher: Win32, Direct2D, DirectWrite, Media Foundation | **same code**: Win32 implemented on POSIX/SDL3 (`win32_linux.cpp`), Direct2D/DirectWrite on cairo/pango (`d2d_cairo.h`), MPEG-1 background videos played by pl_mpeg |
| saves in `%APPDATA%\SpaceAnimalsRecomp` | `${XDG_DATA_HOME:-~/.local/share}/SpaceAnimalsRecomp` |

Memory the game gives back (`UnmapPhysicalMemory`) is made inaccessible again, except the pages a Vulkan import still
covers: the Linux driver re-reads the pages of a host memory import at every submission while the import exists, and an
inaccessible range makes the submission fail (DEVICE LOST when going back to the menu). Those pages are only emptied
(`MADV_DONTNEED`, they read back as zero). `RECOMP_UNMAP_PINNED_OLD=1`: old behaviour (the whole range inaccessible).

That re-read costs, at every submission, in proportion to all the imported memory (`hmm_range_fault` in the kernel;
RADV puts every import in every submission), whether the frame reads it or not. With `memory_saver = false`, pools were
imported whole as in 1.0.2: 10.1 GB in gameplay, 45 fps instead of 165 in Corneria (RX 9070 XT, Mesa 26.3.1, kernel
7.3.6), the GPU thread 90 % in the kernel (issue #67). On Linux, they are now imported by 32 MB windows in both modes
(0.6 GB, same fps as with `memory_saver = true`); `memory_saver = false` keeps the rest (everything committed up front,
nothing given back). `RECOMP_IMPORT_WHOLE=1`: whole pools (old behaviour).

Numbers always use a decimal point. On a system that is not in English (`fr_FR`…), SDL briefly switches the process
locale to the system's under X11, and the render scale was then written as `1,0000` in the engine settings, which the
engine cannot read: black 3D scene, HUD only. The game sets `LC_NUMERIC=C` at start (before SDL), and the render scale is
written with integers. `RECOMP_NUMERIC_LOCALE=1`: old behaviour (the system's locale).

`memcmp` and `bcmp` come from the runtime (`memcmp_linux.cpp`, AVX2): the ones from zig's compiler_rt, linked instead of
glibc's, compare byte by byte. In scenes with 3,700 draws per frame they took 39 % of the GPU thread (the `draw` cache
comparisons), which then went past the display period at 165 Hz.

On every platform, a frame waiting for its virtual vblank (`frame_pacing`) and then its present was counted twice by the
window acquisition (`nvn_gpu.cpp`): with two frames in flight the game could not start the next one before that vblank,
and could stay in a rhythm where every other frame lasted two periods. It is now counted once, and the default stays at
two frames in flight (`RECOMP_FRAMES_IN_FLIGHT`). Measured in Meteo at 165 Hz with both fixes: 162.0 → 164.6 fps on
average, worst 10 s slice 151.7 → 163.8, late frames 1.9 → 0.3 %. Three frames in flight cost about 10 % at 120 Hz for
a tester (slower CPU, `memory_saver`).

## Building the AppImage

On Linux (or WSL), with clang/ld.lld, cmake, ninja, readelf and ffmpeg (background clips), after preparing the system
root (`sysroot_linux.py`: Steam Runtime "sniper", glibc 2.31, SDL3, cairo, pango):

```sh
python3 recomp/launcher/sysroot_linux.py build/sysroot     # once: ~1.2 GB download
python3 recomp/launcher/paquet_linux.py build/release --sysroot build/sysroot \
    --extraits SpaceAnimalsRecomp-1.1.0-update.zip     # or a folder of extrait_*.mp4
```

Produces `SpaceAnimalsRecomp-<version>-x86_64.AppImage`. On launch, `AppRun` keeps a copy of `app/` (launcher and
sources) in `${XDG_DATA_HOME:-~/.local/share}/SpaceAnimalsRecomp/app`: the built game, `recomp.ini` and the caches stay
there; the tools (Python, zig, glslang, SDL3) stay in the mounted image.

Desktop: `AppRun` installs the launcher's menu entry and icon (`spaceanimalsrecomp`). The game installs its own hidden
entry (`spaceanimalsrecomp-game`, `NoDisplay`) with the game icon taken from your copy (`build/full/icone_jeu.jpg`,
decoded by stb_image): the game window shows the game icon and the launcher keeps its own, as on Windows, and the dock
shows the icon of the active application. UNINSTALL removes both.

Launcher only: `python3 recomp/launcher/construire.py --sysroot <sysroot>` (writes `lanceur` at the root).

### From the repository (development)

Without the AppImage, the same system root provides SDL3 (headers and `libSDL3.so`), which `outils.py --sysroot` copies
into `recomp/outils/sdl3`; without it, linking the game fails (`'SDL3/SDL.h' file not found`):

```sh
python3 recomp/launcher/sysroot_linux.py build/sysroot      # once
python3 recomp/launcher/outils.py --sysroot build/sysroot   # Python, zig, glslang, DLSS and SDL3 in recomp/outils
python3 recomp/launcher/construire.py --sysroot build/sysroot
recomp/outils/python/bin/python3 -u recomp/launcher/preparer.py --copie "<your copy>.nup"   # bundled Python (zstandard)
```

Checks before a pull request: `recomp/outils/python/bin/python3 recomp/verif/verifier.py rapide` (bundled Python: the
system's doesn't always have `zstandard`), plus `--sysroot` if the system root isn't `build/sysroot`. On Linux they
check what the Linux version does: `recomp_main` and `lanceur` (built against the system root, SDL3 next to it as in
the AppImage), saves in `$XDG_DATA_HOME`, `desinstaller_linux.py` on fake installs (test XDG folders), the bug report
with Linux paths, the AppImage (contents, sources up to date, libraries asked for by each ELF), and the `.deb` if
`dpkg-deb` is there. `complet` installs the AppImage like a player (its `AppRun`, a test `XDG_DATA_HOME` with spaces
and brackets), builds it with its own Python and zig, then runs the installed game and launcher. Skipped on Linux:
`deplacement` and `maj` (the Linux launcher doesn't move the game or update itself), `depot` (maintainer's tree). The
launcher and game windows open briefly during the tests.

## Known limitations

- Updating and moving from the launcher: disabled (the AppImage is replaced as a whole). Uninstalling goes through
  `desinstaller_linux.py` (UNINSTALL button).
- Steam Deck (RADV VANGOGH): the game runs, 60 fps on the title screen. In the prologue cutscene, the volumetric fog
  (`volumetric_fog_light.comp`) takes 25 ms per frame, 82 % of the GPU: turning it off (Graphics page,
  `volumetric_fog = false`) raises it from 13-22 to 45-60 fps. The rest depends on the screen area covered by the
  characters (pixel shaders): 3D rendering at 75 % recommended.
- Fonts: Barlow (OFL) replaces Bahnschrift, which Linux lacks.
- DLSS: works since 1.2.0 on NVIDIA RTX cards with NVIDIA's driver (`libnvidia-ngx.so.1`), chosen in the Graphics
  page or the in-game menu. On Linux the DLSS library answers "not implemented" when asked which Vulkan extensions it
  needs; the game now asks the driver's older function instead, and a crash at start with DLSS chosen (one start in
  two) is fixed. `RECOMP_DLSS_LINUX` no longer exists. Tried with DLAA and Quality, DLSS 4 and DLSS 4.5 models, on an RTX
  3060 Laptop (driver 595.99, X11). On RTX 20 and 30 cards the DLSS 4.5 model costs more (no native FP8: about 42 fps
  in DLAA there, 60 in Quality), so DLSS 4, the default, is the better choice on them. Balanced to Ultra performance,
  Wayland and older drivers are untried.
- FSR (2026-12-01): AMD publishes FSR for Windows only. Two options on Linux:
  * FSR 3.1, on any card, built while the game is prepared ("fsr3" step, `recomp/fsr3/fsr3_linux.py`) from the
    FidelityFX SDK 1.1.4 sources (MIT license; 198 MB archive downloaded once from AMD's repository, SHA-256 checked,
    kept in `build/full/fsr3`): `build/full/fsr/amd_fidelityfx_vk.so`. AMD's shader tool (Windows only) is replaced by
    `fsr3_shaders.py` (glslang and SPIR-V reflection); a few fixes to AMD's code are made on a copy (context size,
    4-byte wchar_t; a Vulkan function requested under its extension name; alignment of the scratch memory, without which
    clang crashes at creation). A failure does not stop the build: FSR then stays off;
  * FSR 4, with a Linux library (`amd_fidelityfx_upscaler_vk.so`) the player chooses themselves in the Graphics page
    (`fsr4_library` key), as in Longshot; the launcher does not say where to get it. It needs the older Vulkan device
    description (without it, creation returns code 6) and an exposure image every frame (1×1, 1.0). On cards with
    cooperative matrices and 8-bit floats (RDNA 4), the game enables these extensions and imposes the FP8 model, which
    the library would not pick by itself (INT8): on an RX 9070 XT (RADV, Mesa 26.3, native 2560×1440), 1.21 ms per
    frame instead of 2.06, with no visible difference in game. `RECOMP_FSR_NO_FP8=1`: INT8 model.
  With an FSR 4 library chosen, it is used, unless `fsr_version = fsr3`. Tried in Native and Quality on an RX 9070 XT,
  Wayland (CachyOS).
- Automatic GPU choice: Mesa's software renderer (llvmpipe) is set aside by the game and not listed by the launcher. It
  reports system RAM as video memory and was picked over an integrated GPU on PCs without a discrete card (no picture).
  The `gpu` setting can still name it.
- Swapchain: `B8G8R8A8_SRGB` in the sRGB color space first, then `R8G8B8A8_SRGB`, then any format in sRGB. The format
  list and the choice are written to the log (`swapchain formats`). `RECOMP_SWAPCHAIN_ANY_COLORSPACE=1`: old choice
  (last `B8G8R8A8_SRGB` whatever its color space, else the first format). A too-bright picture (grey blacks) was
  reported once; this is not confirmed as its cause.
