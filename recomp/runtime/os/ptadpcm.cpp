// Décodeur Platinum ADPCM (Wwise 0x8311) pour le haut-parleur de la manette.
//
// Algorithme et table adaptés de vgmstream (src/coding/ptadpcm_decoder.c,
// https://github.com/vgmstream/vgmstream, révision cd98dc3337de202a7bf641a3e6e718546f1ecb99).
//
// Licence ISC d'origine (vgmstream) :
//
// Copyright (c) 2008-2025 Adam Gashlin, Fastelbja, Ronny Elfert, bnnm,
//                         Christopher Snowhill, NicknineTheEagle, bxaimc,
//                         Thealexbarney, CyberBotX, EdnessP, et al
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

#include "ptadpcm.h"

#include <algorithm>

namespace hos {
namespace {

// Table précalculée [indice][quartet][pas, nouvel_indice] issue de vgmstream (indices 0..11, 12..15 à zéro).
constexpr int32_t kPtadpcmTable[16][16][2] = {
    {
        {   -14,  2},  {   -10,  2},  {    -7,  1},  {    -5,  1},   {   -3,  0},   {   -2,  0},   {   -1,  0},   {    0,  0},
        {     0,  0},  {     1,  0},  {     2,  0},  {     3,  0},   {    5,  1},   {    7,  1},   {   10,  2},   {   14,  2},
    }, {
        {   -28,  3},  {   -20,  3},  {   -14,  2},  {   -10,  2},   {   -7,  1},   {   -5,  1},   {   -3,  1},   {   -1,  0},
        {     1,  0},  {     3,  1},  {     5,  1},  {     7,  1},   {   10,  2},   {   14,  2},   {   20,  3},   {   28,  3},
    }, {
        {   -56,  4},  {   -40,  4},  {   -28,  3},  {   -20,  3},   {  -14,  2},   {  -10,  2},   {   -6,  2},   {   -2,  1},
        {     2,  1},  {     6,  2},  {    10,  2},  {    14,  2},   {   20,  3},   {   28,  3},   {   40,  4},   {   56,  4},
    }, {
        {  -112,  5},  {   -80,  5},  {   -56,  4},  {   -40,  4},   {  -28,  3},   {  -20,  3},   {  -12,  3},   {   -4,  2},
        {     4,  2},  {    12,  3},  {    20,  3},  {    28,  3},   {   40,  4},   {   56,  4},   {   80,  5},   {  112,  5},
    }, {
        {  -224,  6},  {  -160,  6},  {  -112,  5},  {   -80,  5},   {  -56,  4},   {  -40,  4},   {  -24,  4},   {   -8,  3},
        {     8,  3},  {    24,  4},  {    40,  4},  {    56,  4},   {   80,  5},   {  112,  5},   {  160,  6},   {  224,  6},
    }, {
        {  -448,  7},  {  -320,  7},  {  -224,  6},  {  -160,  6},   { -112,  5},   {  -80,  5},   {  -48,  5},   {  -16,  4},
        {    16,  4},  {    48,  5},  {    80,  5},  {   112,  5},   {  160,  6},   {  224,  6},   {  320,  7},   {  448,  7},
    }, {
        {  -896,  8},  {  -640,  8},  {  -448,  7},  {  -320,  7},   { -224,  6},   { -160,  6},   {  -96,  6},   {  -32,  5},
        {    32,  5},  {    96,  6},  {   160,  6},  {   224,  6},   {  320,  7},   {  448,  7},   {  640,  8},   {  896,  8},
    }, {
        { -1792,  9},  { -1280,  9},  {  -896,  8},  {  -640,  8},   { -448,  7},   { -320,  7},   { -192,  7},   {  -64,  6},
        {    64,  6},  {   192,  7},  {   320,  7},  {   448,  7},   {  640,  8},   {  896,  8},   { 1280,  9},   { 1792,  9},
    }, {
        { -3584, 10},  { -2560, 10},  { -1792,  9},  { -1280,  9},   { -896,  8},   { -640,  8},   { -384,  8},   { -128,  7},
        {   128,  7},  {   384,  8},  {   640,  8},  {   896,  8},   { 1280,  9},   { 1792,  9},   { 2560, 10},   { 3584, 10},
    }, {
        { -7168, 11},  { -5120, 11},  { -3584, 10},  { -2560, 10},   {-1792,  9},   {-1280,  9},   { -768,  9},   { -256,  8},
        {   256,  8},  {   768,  9},  {  1280,  9},  {  1792,  9},   { 2560, 10},   { 3584, 10},   { 5120, 11},   { 7168, 11},
    }, {
        {-14336, 11},  {-10240, 11},  { -7168, 11},  { -5120, 11},   {-3584, 10},   {-2560, 10},   {-1536, 10},   { -512,  9},
        {   512,  9},  {  1536, 10},  {  2560, 10},  {  3584, 10},   { 5120, 11},   {  7168, 11},   {10240, 11},   {14336, 11},
    }, {
        {-28672, 11},  {-20480, 11},  {-14336, 11},  {-10240, 11},   {-7168, 11},   {-5120, 11},   {-3072, 11},   {-1024, 10},
        {  1024, 10},  {  3072, 11},  {  5120, 11},  {  7168, 11},   {10240, 11},   { 14336, 11},   {20480, 11},   {28672, 11},
    },
    {}, {}, {}, {},
};

inline int16_t clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

inline int16_t lire_s16le(const uint8_t* p) {
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

}  // namespace

size_t ptadpcm_decode(const uint8_t* data, size_t data_size, int channels, size_t frame_size,
                      size_t max_frames, std::vector<float>& out) {
    out.clear();
    if (!data || channels <= 0 || frame_size < 6) return 0;

    const size_t block_stride = frame_size * (size_t)channels;
    const size_t num_blocks = data_size / block_stride;
    if (num_blocks == 0) return 0;

    const size_t samples_per_frame = 2 + (frame_size - 5) * 2;
    const size_t total_frames = num_blocks * samples_per_frame;
    const size_t out_frames = (max_frames > 0 && max_frames < total_frames) ? max_frames : total_frames;

    out.resize(out_frames * (size_t)channels);
    constexpr float kScale = 1.0f / 32768.0f;

    for (size_t b = 0; b < num_blocks; ++b) {
        const size_t base_frame = b * samples_per_frame;
        if (base_frame >= out_frames) break;

        for (int c = 0; c < channels; ++c) {
            const uint8_t* f = data + b * block_stride + (size_t)c * frame_size;
            int16_t hist2 = lire_s16le(f + 0);
            int16_t hist1 = lire_s16le(f + 2);
            int index = f[4];
            if (index > 12) index = 12;

            // Les deux premiers échantillons du bloc sont stockés en clair dans l'en-tête.
            if (base_frame < out_frames) {
                out[base_frame * (size_t)channels + (size_t)c] = (float)hist2 * kScale;
            }
            if (base_frame + 1 < out_frames) {
                out[(base_frame + 1) * (size_t)channels + (size_t)c] = (float)hist1 * kScale;
            }

            // Décodage des quartets (poids faible en premier).
            for (size_t i = 0; i < samples_per_frame - 2; ++i) {
                const size_t frame_idx = base_frame + 2 + i;
                if (frame_idx >= out_frames) break;

                const uint8_t nibbles = f[5 + (i >> 1)];
                const int nibble = !(i & 1) ? (nibbles & 0x0F) : ((nibbles >> 4) & 0x0F);
                const int32_t step = kPtadpcmTable[index][nibble][0];
                index = kPtadpcmTable[index][nibble][1];

                const int16_t sample = clamp16(step + 2 * (int32_t)hist1 - (int32_t)hist2);
                out[frame_idx * (size_t)channels + (size_t)c] = (float)sample * kScale;
                hist2 = hist1;
                hist1 = sample;
            }
        }
    }

    return out_frames;
}

}  // namespace hos
