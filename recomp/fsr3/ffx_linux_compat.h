// Inclus avant chaque source du SDK FidelityFX 1.1.4 (option -include) pour le construire sous Linux : fonctions de
// Windows que le code d'AMD appelle (copies et formats de chaînes larges sûres, _countof), et l'export des fonctions
// de l'API (__declspec(dllexport) sous Windows).
#pragma once
#ifndef _WIN32
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cstdarg>
#include <locale>   // std::wstring_convert (ffx_vk.cpp, branche non Windows d'AMD ; MSVC l'inclut de lui-même)
#include <codecvt>

#define __declspec(x) __attribute__((visibility("default")))
#define FFX_UNUSED(x) ((void)(x))   // ffx_message.cpp s'en sert sans inclure ffx_util.h (même définition)

inline int sprintf_s(char* dst, size_t n, const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    const int r = vsnprintf(dst, n, fmt, a);
    va_end(a);
    return r;
}
template <size_t N> inline int sprintf_s(char (&dst)[N], const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    const int r = vsnprintf(dst, N, fmt, a);
    va_end(a);
    return r;
}

#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#endif

inline int wcscpy_s(wchar_t* dst, size_t n, const wchar_t* src) {
    if (!dst || !n) return 22;
    if (!src) { dst[0] = 0; return 22; }
    size_t i = 0;
    for (; i + 1 < n && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}
template <size_t N> inline int wcscpy_s(wchar_t (&dst)[N], const wchar_t* src) { return wcscpy_s(dst, N, src); }

inline int strcpy_s(char* dst, size_t n, const char* src) {
    if (!dst || !n) return 22;
    if (!src) { dst[0] = 0; return 22; }
    size_t i = 0;
    for (; i + 1 < n && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}
template <size_t N> inline int strcpy_s(char (&dst)[N], const char* src) { return strcpy_s(dst, N, src); }

inline int swprintf_s(wchar_t* dst, size_t n, const wchar_t* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    const int r = vswprintf(dst, n, fmt, a);
    va_end(a);
    return r;
}
template <size_t N> inline int swprintf_s(wchar_t (&dst)[N], const wchar_t* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    const int r = vswprintf(dst, N, fmt, a);
    va_end(a);
    return r;
}
#endif
