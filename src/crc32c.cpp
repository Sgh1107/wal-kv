#include "crc32c.hpp"

#include <array>
#include <cstdint>

namespace wal_kv::detail {
namespace {

constexpr std::uint32_t kPolynomial = 0x82f63b78U;

constexpr std::array<std::uint32_t, 256> make_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::size_t index = 0; index < table.size(); ++index) {
        std::uint32_t value = static_cast<std::uint32_t>(index);
        for (unsigned bit = 0; bit < 8; ++bit) {
            value = (value >> 1U) ^ ((value & 1U) != 0U ? kPolynomial : 0U);
        }
        table[index] = value;
    }
    return table;
}

constexpr auto kTable = make_table();

std::uint32_t update_table(std::uint32_t state, const std::uint8_t* bytes,
                           std::size_t size) noexcept {
    for (std::size_t index = 0; index < size; ++index) {
        const auto slot = static_cast<std::uint8_t>(state ^ bytes[index]);
        state = kTable[slot] ^ (state >> 8U);
    }
    return state;
}

}  // namespace

void Crc32c::update(const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    state_ = update_table(state_, bytes, size);
}

std::uint32_t Crc32c::finish() const noexcept {
    return state_ ^ 0xffffffffU;
}

std::uint32_t crc32c(const void* data, std::size_t size) noexcept {
    Crc32c checksum;
    checksum.update(data, size);
    return checksum.finish();
}

}  // namespace wal_kv::detail
