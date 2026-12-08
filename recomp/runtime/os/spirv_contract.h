#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hos::vkr {

enum class SpirvContract { Compatible, Malformed, NeedsInt64Atomics };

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
    bool requires_int64_atomics = false;
    const std::size_t words = size / word_bytes;
    for (std::size_t i = header_words; i < words;) {
        const uint32_t first = word(i), wc = first >> 16;
        if (!wc || wc > words - i) return SpirvContract::Malformed;
        if ((first & 0xffff) == op_capability) {
            if (wc != 2) return SpirvContract::Malformed;
            requires_int64_atomics |= word(i + 1) == int64_atomics;
        }
        i += wc;
    }
    return requires_int64_atomics && !int64_atomics_enabled ? SpirvContract::NeedsInt64Atomics : SpirvContract::Compatible;
}

}  // namespace hos::vkr
