#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace wal_kv::detail {

inline void append_u16_le(std::vector<std::byte>& output, std::uint16_t value) {
    output.push_back(static_cast<std::byte>(value & 0xffU));
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xffU));
}

inline void append_u32_le(std::vector<std::byte>& output, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

inline void append_u64_le(std::vector<std::byte>& output, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

inline std::uint16_t load_u16_le(const std::byte* bytes) noexcept {
    return static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(bytes[0]) |
                                      (std::to_integer<std::uint16_t>(bytes[1]) << 8U));
}

inline std::uint32_t load_u32_le(const std::byte* bytes) noexcept {
    std::uint32_t value = 0;
    for (unsigned index = 0; index < 4; ++index) {
        value |= std::to_integer<std::uint32_t>(bytes[index]) << (index * 8U);
    }
    return value;
}

inline std::uint64_t load_u64_le(const std::byte* bytes) noexcept {
    std::uint64_t value = 0;
    for (unsigned index = 0; index < 8; ++index) {
        value |= std::to_integer<std::uint64_t>(bytes[index]) << (index * 8U);
    }
    return value;
}

}  // namespace wal_kv::detail
