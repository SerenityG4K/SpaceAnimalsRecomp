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
    constexpr uint32_t op_type_image = 25, op_type_array = 28, op_type_runtime_array = 29, op_type_pointer = 32;
    const std::size_t words = size / word_bytes;
    // décorations ensemble/liaison par identifiant cible (les OpDecorate précèdent les variables)
    std::map<uint32_t, uint32_t> dec_set, dec_bind;
    // structure des types : le drapeau depth d'une liaison se lit en descendant de la variable
    // à l'OpTypeImage — la seule preuve qu'un miroir T2DSH a bien été reciblé en depth (319a672)
    std::map<uint32_t, uint32_t> img_depth, img_dim, img_arrayed, type_ptr, type_arr, var_type;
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
        // OpTypeImage : résultat, type échantillonné, dim, depth, arrayed — profondeur et forme par identifiant
        if ((first & 0xffff) == op_type_image && wc >= 6) {
            const uint32_t id = word(i + 1);
            img_depth[id] = word(i + 4);
            img_dim[id] = word(i + 3);
            img_arrayed[id] = word(i + 5);
        }
        if ((first & 0xffff) == op_type_pointer && wc >= 4) type_ptr[word(i + 1)] = word(i + 3);
        if (((first & 0xffff) == op_type_array || (first & 0xffff) == op_type_runtime_array) && wc >= 3)
            type_arr[word(i + 1)] = word(i + 2);
        if ((first & 0xffff) == op_variable && wc >= 4) var_type[word(i + 2)] = word(i + 1);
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
    // Profondeur déclarée des liaisons 1 (T2D couleur) et 9 (T2DSH miroir) du jeu 2, lue sur la
    // structure des types — pas sur la présence d'un depth=1 quelconque : glslang émet toujours un
    // OpTypeImage depth=1 pour l'OpTypeSampledImage de la lecture shadow, même quand la liaison 9
    // n'a jamais été recibée (depth=0) — artefact admis par l'ancien test booléen.
    auto depth_of = [&](uint32_t varid) -> int {
        uint32_t t = var_type.count(varid) ? var_type[varid] : 0;
        for (int garde = 0; t && garde < 8; garde++) {
            if (img_depth.count(t)) return (int)img_depth[t];
            if (type_ptr.count(t)) { t = type_ptr[t]; continue; }
            if (type_arr.count(t)) { t = type_arr[t]; continue; }
            break;
        }
        return -1;
    };
    for (auto& [id, b] : dec_bind) {
        auto it = dec_set.find(id);
        if (it == dec_set.end() || it->second != 2) continue;
        if (b == 1 && depth_of(id) == 1) return SpirvContract::StaleDepthImageAbi;   // couleur recibée en depth : corruption
        // Depth == 2 (« aucune indication ») n'est pas une preuve de profondeur : seul depth == 1
        // garantit le miroir. -1 (chaîne de types inconnue) reste admis — hors de ce contrat.
        if (b == 9) {
            const int d = depth_of(id);
            if (d >= 0 && d != 1) return SpirvContract::StaleDepthImageAbi;   // miroir non recibé : shadow lu en couleur
        }
    }
    // texture depth 2D non tableaux présente sans le miroir liaisons 9 : artefact d'avant la séparation
    // (la lecture shadow s'effondrerait en niveaux de gris). Restreint au 2D simple : les formes futures
    // (shadow en tableau, en cube) ne doivent pas être rejetées par ce contrat.
    if (!has_t2dsh) {
        bool depth2d_simple = false;
        for (auto& [id, d] : img_depth)
            if (d == 1 && img_dim.count(id) && img_dim[id] == 1 && img_arrayed.count(id) && !img_arrayed[id]) depth2d_simple = true;
        if (depth2d_simple) return SpirvContract::StaleDepthImageAbi;
    }
    return SpirvContract::Compatible;
}

}  // namespace hos::vkr
