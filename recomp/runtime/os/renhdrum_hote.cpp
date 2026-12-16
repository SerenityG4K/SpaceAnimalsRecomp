// Fonctions hôtes attendues par le pont RenHDrum (renhdrum_recomp_bridge.c) sous Windows.
// Compilé automatiquement avec runtime/os/*.cpp par link.py ; rien sous Linux (le pont n'y est pas compilé).
#ifdef _WIN32

#include "hos.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>

namespace {

int64_t qpc_freq() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart > 0 ? f.QuadPart : 1;
}

}  // namespace

extern "C" void hos_log(const char* fmt, ...) {
    if (!fmt) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';
    HLOG("renhdrum", "%s", buf);
}

extern "C" int64_t hos_now_ns(void) {
    static const int64_t freq = qpc_freq();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    // Division + reste pour éviter tout débordement d'entier 64 bits à long terme
    return (c.QuadPart / freq) * 1000000000LL + (c.QuadPart % freq) * 1000000000LL / freq;
}

extern "C" int hos_sdl_init(uint32_t sub) {
    if ((sub & 0x10u) == 0) return 1;
    HMODULE m = GetModuleHandleA("SDL3.dll");
    if (!m) return 0;
    auto init_sub = reinterpret_cast<bool (*)(uint32_t)>((void*)GetProcAddress(m, "SDL_InitSubSystem"));
    if (!init_sub) return 0;
    return init_sub(0x00000010u) ? 1 : 0;
}

#endif  // _WIN32
