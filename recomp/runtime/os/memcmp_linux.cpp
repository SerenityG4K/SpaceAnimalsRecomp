// memcmp et bcmp rapides pour Linux.
//
// Sous Linux, l'exécutable est lié par zig (link.py), dont le compiler_rt fournit ses propres memcmp et bcmp, faibles,
// qui passent avant ceux de la glibc : une boucle octet par octet (zig 0.17.1, désassemblée). Tout memcmp de
// l'exécutable y passe, en particulier les comparaisons des caches du fil du GPU (vk_render.cpp, draw_verrouille :
// clé de pipeline, étage de textures sauté, bloc de la banque 2, cible de rendu), ≈ 5 Ko par dessin. Mesuré le
// 2026-11-30 (Meteo, 165 Hz, i5-13600KF) : dans les scènes à 3 700 dessins par image, bcmp prenait 39 % du fil du GPU,
// qui passait au-delà de la période d'écran (6,06 ms). Les définitions fortes ci-dessous remplacent celles de zig.
// Windows (g++ et sa bibliothèque C) n'est pas concerné : rien n'est compilé ici pour lui. Darwin non plus à ce
// stade : le plan macOS impose le memcmp système jusqu'à ce qu'un profilage démontre qu'un remplacement est utile.
#if !defined(_WIN32) && !defined(__APPLE__)
#include <immintrin.h>
#include <cstddef>
#include <cstdint>

namespace {

typedef uint64_t u64_na __attribute__((aligned(1), may_alias));
typedef uint32_t u32_na __attribute__((aligned(1), may_alias));

// premier octet différent d'un bloc (masque : bit i à 1 si les octets i diffèrent)
inline int ecart(const unsigned char* a, const unsigned char* b, uint32_t diff) {
    const unsigned i = (unsigned)__builtin_ctz(diff);
    return (int)a[i] - (int)b[i];
}

inline int bloc32(const unsigned char* a, const unsigned char* b) {
    const __m256i x = _mm256_loadu_si256((const __m256i*)a), y = _mm256_loadu_si256((const __m256i*)b);
    const uint32_t diff = ~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y));
    return diff ? ecart(a, b, diff) : 0;
}

inline int bloc16(const unsigned char* a, const unsigned char* b) {
    const __m128i x = _mm_loadu_si128((const __m128i*)a), y = _mm_loadu_si128((const __m128i*)b);
    const uint32_t diff = ~(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(x, y)) & 0xffffu;
    return diff ? ecart(a, b, diff) : 0;
}

// mots lus en gros-boutiste : l'ordre des entiers est celui des octets
inline int mot64(const unsigned char* a, const unsigned char* b) {
    const uint64_t x = __builtin_bswap64(*(const u64_na*)a), y = __builtin_bswap64(*(const u64_na*)b);
    return x == y ? 0 : x < y ? -1 : 1;
}

inline int mot32(const unsigned char* a, const unsigned char* b) {
    const uint32_t x = __builtin_bswap32(*(const u32_na*)a), y = __builtin_bswap32(*(const u32_na*)b);
    return x == y ? 0 : x < y ? -1 : 1;
}

}  // namespace

// no_builtin : le compilateur ne doit pas reconnaître ici un memcmp et l'appeler (récursion sans fin).
// Les derniers blocs chevauchent les précédents au lieu de lire au-delà de n : les octets déjà comparés sont égaux,
// le premier écart trouvé est donc bien le premier des n octets.
extern "C" __attribute__((no_builtin)) int memcmp(const void* pa, const void* pb, size_t n) noexcept {
    const unsigned char* a = (const unsigned char*)pa;
    const unsigned char* b = (const unsigned char*)pb;
    if (n >= 32) {
        size_t i = 0;
        for (; i + 32 < n; i += 32)
            if (int r = bloc32(a + i, b + i)) return r;
        return bloc32(a + n - 32, b + n - 32);
    }
    if (n >= 16) {
        if (int r = bloc16(a, b)) return r;
        return bloc16(a + n - 16, b + n - 16);
    }
    if (n >= 8) {
        if (int r = mot64(a, b)) return r;
        return mot64(a + n - 8, b + n - 8);
    }
    if (n >= 4) {
        if (int r = mot32(a, b)) return r;
        return mot32(a + n - 4, b + n - 4);
    }
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    return 0;
}

// bcmp : seule l'égalité compte (clang appelle bcmp pour « memcmp(...) == 0 »)
extern "C" __attribute__((no_builtin)) int bcmp(const void* a, const void* b, size_t n) noexcept {
    return memcmp(a, b, n);
}
#endif
