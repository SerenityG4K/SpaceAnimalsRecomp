#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>

namespace hos::vkr {

enum class SpirvContract { Compatible, Malformed, NeedsInt64Atomics, MissingBankGuard, StaleSamplerAbi, StaleDepthImageAbi };

// Cache artifacts use the host's little-endian SPIR-V word order. Check instruction framing
// and the capabilities we negotiate, not instruction legality (the driver validates that).
inline SpirvContract check_spirv_contract(const void* bytes, std::size_t size, bool int64_atomics_enabled) {
    constexpr uint32_t spirv_magic = 0x07230203;
    constexpr uint32_t op_capability = 17, int64_atomics = 12;
    constexpr std::size_t word_bytes = sizeof(uint32_t), header_words = 5;
    if (size <= header_words * word_bytes || size % word_bytes) return SpirvContract::Malformed;
    const auto* data = static_cast<const char*>(bytes);
    auto word = [&](std::size_t i) {
        uint32_t w;
        std::memcpy(&w, data + i * word_bytes, word_bytes);
        return w;
    };
    if (word(0) != spirv_magic) return SpirvContract::Malformed;
    bool requires_int64_atomics = false, has_uniform = false, has_push_constant = false;
    constexpr uint32_t op_variable = 59, storage_uniform = 2, storage_push_constant = 9;
    constexpr uint32_t op_decorate = 71, decoration_binding = 33, decoration_set = 34;
    constexpr uint32_t op_type_image = 25;
    const std::size_t words = size / word_bytes;
    // décorations ensemble/liaison par identifiant cible (les OpDecorate précèdent les variables)
    std::map<uint32_t, uint32_t> dec_set, dec_bind;
    bool has_depth_image = false;
    for (std::size_t i = header_words; i < words;) {
        const uint32_t first = word(i), wc = first >> 16;
        if (!wc || wc > words - i) return SpirvContract::Malformed;
        if ((first & 0xffff) == op_capability) {
            if (wc != 2) return SpirvContract::Malformed;
            requires_int64_atomics |= word(i + 1) == int64_atomics;
        }
        // Constant-bank reads are guarded in the shader against the bound sizes pushed by the
        // runtime (glsl.py cb()). A bank-reading shader without a push constant variable is a
        // pre-guard cache artifact: its out-of-range reads would not return zero.
        if ((first & 0xffff) == op_variable && wc >= 4) {
            has_uniform |= word(i + 3) == storage_uniform;
            has_push_constant |= word(i + 3) == storage_push_constant;
        }
        if ((first & 0xffff) == op_decorate && wc >= 4) {
            const uint32_t cible = word(i + 1), decoration = word(i + 2);
            if (decoration == decoration_set) dec_set[cible] = word(i + 3);
            else if (decoration == decoration_binding) dec_bind[cible] = word(i + 3);
        }
        // OpTypeImage : résultat, type échantillonné, dim, depth — depth est le 4e mot de l'instruction
        if ((first & 0xffff) == op_type_image && wc >= 5)
            has_depth_image |= word(i + 4) == 1;
        i += wc;
    }
    // jeu 2 : quelles liaisons sont déclarées — smt (7) traduit vers SMP (8), T2DSH (9) est le miroir depth
    bool has_smt = false, has_smp = false, has_t2dsh = false;
    for (auto& [id, b] : dec_bind) {
        auto it = dec_set.find(id);
        if (it == dec_set.end() || it->second != 2) continue;
        has_smt |= b == 7;
        has_smp |= b == 8;
        has_t2dsh |= b == 9;
    }
    if (requires_int64_atomics && !int64_atomics_enabled) return SpirvContract::NeedsInt64Atomics;
    if (has_uniform && !has_push_constant) return SpirvContract::MissingBankGuard;
    // ABI du cache, deux coupures postérieures à la garde des banques : un shader qui indexe SMP sans
    // la table de traduction smt lit hors du tableau compact (pré-47b1e8c) ; un type image depth=1
    // sans le miroir T2DSH est un artefact de l'harmonisation défaillante (pré-319a672) — son
    // échantillonnage s'effondrerait en niveaux de gris sans le moindre avertissement.
    if (has_smp && !has_smt) return SpirvContract::StaleSamplerAbi;
    if (has_depth_image && !has_t2dsh) return SpirvContract::StaleDepthImageAbi;
    return SpirvContract::Compatible;
}

}  // namespace hos::vkr
