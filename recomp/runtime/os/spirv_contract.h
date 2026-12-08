#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hos::vkr {

enum class SpirvContract { Compatible, Malformed, NeedsInt64Atomics, MissingBankGuard };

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
    const std::size_t words = size / word_bytes;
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
        i += wc;
    }
    if (requires_int64_atomics && !int64_atomics_enabled) return SpirvContract::NeedsInt64Atomics;
    if (has_uniform && !has_push_constant) return SpirvContract::MissingBankGuard;
    return SpirvContract::Compatible;
}

}  // namespace hos::vkr
