#include "wal_kv/operation_id.hpp"

#include <array>

namespace wal_kv {
namespace {

constexpr std::array<char, 16> kHex{'0', '1', '2', '3', '4', '5', '6', '7',
                                    '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};

}  // namespace

std::string DatabaseUuid::to_hex() const {
    std::string output;
    output.reserve(bytes.size() * 2U);
    for (const std::uint8_t byte : bytes) {
        output.push_back(kHex[byte >> 4U]);
        output.push_back(kHex[byte & 0x0fU]);
    }
    return output;
}

std::string OperationId::to_string() const {
    return database.to_hex() + ":" + std::to_string(generation) + ":" + std::to_string(sequence);
}

}  // namespace wal_kv
