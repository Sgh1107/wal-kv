#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace wal_kv {

struct DatabaseUuid {
    std::array<std::uint8_t, 16> bytes{};

    [[nodiscard]] std::string to_hex() const;

    friend bool operator==(const DatabaseUuid& left, const DatabaseUuid& right) noexcept {
        return left.bytes == right.bytes;
    }

    friend bool operator!=(const DatabaseUuid& left, const DatabaseUuid& right) noexcept {
        return !(left == right);
    }
};

struct OperationId {
    DatabaseUuid database;
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;

    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const OperationId& left, const OperationId& right) noexcept {
        return left.database == right.database && left.generation == right.generation &&
               left.sequence == right.sequence;
    }

    friend bool operator!=(const OperationId& left, const OperationId& right) noexcept {
        return !(left == right);
    }
};

struct DatabaseIdentity {
    DatabaseUuid database;
    std::uint64_t generation = 0;
};

struct EraseResult {
    OperationId operation;
    bool existed = false;
};

}  // namespace wal_kv
