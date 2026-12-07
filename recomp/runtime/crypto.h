// Extension cryptographique d'AArch64 (FEAT_AES, FEAT_SHA1, FEAT_SHA256, FEAT_PMULL) pour le code généré (inclus
// par simd.h). Le pseudo-code de l'ARM ARM, en C portable : un appel par instruction, sur les copies des registres
// (Vd peut être aussi Vn ou Vm). Le jeu s'en sert dans nn::crypto (SHA-1, SHA-256, AES, GCM) et son TLS.
#pragma once
#include <cstdint>

namespace a64c {

inline constexpr uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59,
    0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1,
    0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83,
    0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
    0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c,
    0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee,
    0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6,
    0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9,
    0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1,
    0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

// l'inverse de kSbox, calculée une fois à la compilation
struct InvSbox {
    uint8_t t[256];
    constexpr InvSbox() : t() {
        for (int i = 0; i < 256; i++) t[kSbox[i]] = (uint8_t)i;
    }
};
inline constexpr InvSbox kInv{};

constexpr uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }
constexpr uint8_t gmul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}
constexpr uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
constexpr uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

}  // namespace a64c

// ---- AES : l'état est la colonne c = octets 4c..4c+3 (ligne r = octet 4c+r)
static inline V128 a64_aese(V128 d, V128 n) {   // AESE : SubBytes(ShiftRows(Vd ^ Vn))
    V128 s, r;
    s.u64[0] = d.u64[0] ^ n.u64[0], s.u64[1] = d.u64[1] ^ n.u64[1];
    for (int c = 0; c < 4; c++)
        for (int k = 0; k < 4; k++) r.u8[4 * c + k] = a64c::kSbox[s.u8[4 * ((c + k) & 3) + k]];
    return r;
}
static inline V128 a64_aesd(V128 d, V128 n) {   // AESD : InvSubBytes(InvShiftRows(Vd ^ Vn))
    V128 s, r;
    s.u64[0] = d.u64[0] ^ n.u64[0], s.u64[1] = d.u64[1] ^ n.u64[1];
    for (int c = 0; c < 4; c++)
        for (int k = 0; k < 4; k++) r.u8[4 * c + k] = a64c::kInv.t[s.u8[4 * ((c - k + 4) & 3) + k]];
    return r;
}
static inline V128 a64_aesmc(V128 n) {   // AESMC : MixColumns
    V128 r;
    for (int c = 0; c < 4; c++) {
        const uint8_t a0 = n.u8[4 * c], a1 = n.u8[4 * c + 1], a2 = n.u8[4 * c + 2], a3 = n.u8[4 * c + 3];
        using a64c::xtime;
        r.u8[4 * c] = (uint8_t)(xtime(a0) ^ xtime(a1) ^ a1 ^ a2 ^ a3);
        r.u8[4 * c + 1] = (uint8_t)(a0 ^ xtime(a1) ^ xtime(a2) ^ a2 ^ a3);
        r.u8[4 * c + 2] = (uint8_t)(a0 ^ a1 ^ xtime(a2) ^ xtime(a3) ^ a3);
        r.u8[4 * c + 3] = (uint8_t)(xtime(a0) ^ a0 ^ a1 ^ a2 ^ xtime(a3));
    }
    return r;
}
static inline V128 a64_aesimc(V128 n) {   // AESIMC : InvMixColumns
    V128 r;
    for (int c = 0; c < 4; c++) {
        const uint8_t a0 = n.u8[4 * c], a1 = n.u8[4 * c + 1], a2 = n.u8[4 * c + 2], a3 = n.u8[4 * c + 3];
        using a64c::gmul;
        r.u8[4 * c] = (uint8_t)(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
        r.u8[4 * c + 1] = (uint8_t)(gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
        r.u8[4 * c + 2] = (uint8_t)(gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11));
        r.u8[4 * c + 3] = (uint8_t)(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14));
    }
    return r;
}

// ---- SHA-1. kind : 0 SHA1C (choose), 1 SHA1P (parity), 2 SHA1M (majority) ; Vd = abcd, e = Sn, Vm = 4 mots
static inline V128 a64_sha1_hash(V128 d, uint32_t y, V128 w, int kind) {
    uint32_t x[4] = {d.u32[0], d.u32[1], d.u32[2], d.u32[3]};
    for (int e = 0; e < 4; e++) {
        uint32_t t;
        if (kind == 0) t = ((x[2] ^ x[3]) & x[1]) ^ x[3];
        else if (kind == 1) t = x[1] ^ x[2] ^ x[3];
        else t = (x[1] & x[2]) | ((x[1] | x[2]) & x[3]);
        y = y + a64c::rol(x[0], 5) + t + w.u32[e];
        x[1] = a64c::rol(x[1], 30);
        const uint32_t haut = x[3];   // <Y, X> = ROL(Y:X, 32)
        x[3] = x[2], x[2] = x[1], x[1] = x[0], x[0] = y;
        y = haut;
    }
    V128 r;
    r.u32[0] = x[0], r.u32[1] = x[1], r.u32[2] = x[2], r.u32[3] = x[3];
    return r;
}
static inline V128 a64_sha1h(V128 n) {   // SHA1H : Sd = ROL(Sn, 30)
    V128 r{};
    r.u32[0] = a64c::rol(n.u32[0], 30);
    return r;
}
static inline V128 a64_sha1su0(V128 d, V128 n, V128 m) {   // (Vn<63:0> : Vd<127:64>) ^ Vd ^ Vm
    V128 r;
    r.u64[0] = d.u64[1] ^ d.u64[0] ^ m.u64[0];
    r.u64[1] = n.u64[0] ^ d.u64[1] ^ m.u64[1];
    return r;
}
static inline V128 a64_sha1su1(V128 d, V128 n) {
    const uint32_t t0 = d.u32[0] ^ n.u32[1], t1 = d.u32[1] ^ n.u32[2], t2 = d.u32[2] ^ n.u32[3], t3 = d.u32[3];
    V128 r;
    r.u32[0] = a64c::rol(t0, 1);
    r.u32[1] = a64c::rol(t1, 1);
    r.u32[2] = a64c::rol(t2, 1);
    r.u32[3] = a64c::rol(t3, 1) ^ a64c::rol(t0, 2);
    return r;
}

// ---- SHA-256. SHA256H : a64_sha256_hash(Vd, Vn, Vm, true) ; SHA256H2 : a64_sha256_hash(Vn, Vd, Vm, false)
static inline V128 a64_sha256_hash(V128 xv, V128 yv, V128 w, bool part1) {
    using a64c::ror;
    uint32_t x[4] = {xv.u32[0], xv.u32[1], xv.u32[2], xv.u32[3]};
    uint32_t y[4] = {yv.u32[0], yv.u32[1], yv.u32[2], yv.u32[3]};
    for (int e = 0; e < 4; e++) {
        const uint32_t chs = (y[0] & y[1]) ^ (~y[0] & y[2]);
        const uint32_t maj = (x[0] & x[1]) | ((x[0] | x[1]) & x[2]);
        const uint32_t t = y[3] + (ror(y[0], 6) ^ ror(y[0], 11) ^ ror(y[0], 25)) + chs + w.u32[e];
        x[3] = t + x[3];
        y[3] = t + (ror(x[0], 2) ^ ror(x[0], 13) ^ ror(x[0], 22)) + maj;
        // <Y, X> = ROL(Y:X, 32)
        const uint32_t x3 = x[3], y3 = y[3];
        x[3] = x[2], x[2] = x[1], x[1] = x[0], x[0] = y3;
        y[3] = y[2], y[2] = y[1], y[1] = y[0], y[0] = x3;
    }
    const uint32_t* o = part1 ? x : y;
    V128 r;
    r.u32[0] = o[0], r.u32[1] = o[1], r.u32[2] = o[2], r.u32[3] = o[3];
    return r;
}
static inline V128 a64_sha256su0(V128 d, V128 n) {
    using a64c::ror;
    const uint32_t t[4] = {d.u32[1], d.u32[2], d.u32[3], n.u32[0]};
    V128 r;
    for (int e = 0; e < 4; e++) r.u32[e] = (ror(t[e], 7) ^ ror(t[e], 18) ^ (t[e] >> 3)) + d.u32[e];
    return r;
}
static inline V128 a64_sha256su1(V128 d, V128 n, V128 m) {
    using a64c::ror;
    const uint32_t t0[4] = {n.u32[1], n.u32[2], n.u32[3], m.u32[0]};
    auto s1 = [](uint32_t v) { return ror(v, 17) ^ ror(v, 19) ^ (v >> 10); };
    V128 r;
    r.u32[0] = s1(m.u32[2]) + d.u32[0] + t0[0];
    r.u32[1] = s1(m.u32[3]) + d.u32[1] + t0[1];
    r.u32[2] = s1(r.u32[0]) + d.u32[2] + t0[2];
    r.u32[3] = s1(r.u32[1]) + d.u32[3] + t0[3];
    return r;
}

// ---- PMULL/PMULL2 : produit sans retenue. 64 × 64 → 128 (moitié h de chaque source) ; 8 × 8 → 16 sur 8 lanes
static inline V128 a64_pmull64(V128 n, V128 m, int h) {
    const uint64_t a = n.u64[h], b = m.u64[h];
    uint64_t lo = 0, hi = 0;
    for (int i = 0; i < 64; i++)
        if ((b >> i) & 1) {
            lo ^= a << i;
            if (i) hi ^= a >> (64 - i);
        }
    V128 r;
    r.u64[0] = lo, r.u64[1] = hi;
    return r;
}
static inline V128 a64_pmull8(V128 n, V128 m, int h) {
    V128 r;
    for (int e = 0; e < 8; e++) {
        const uint16_t a = n.u8[8 * h + e], b = m.u8[8 * h + e];
        uint16_t p = 0;
        for (int i = 0; i < 8; i++)
            if ((b >> i) & 1) p ^= (uint16_t)(a << i);
        r.u16[e] = p;
    }
    return r;
}
