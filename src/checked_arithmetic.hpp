#pragma once

#include "wal_kv/error.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <type_traits>

namespace wal_kv::detail {

template <typename T>
[[nodiscard]] bool checked_add(T left, T right, T* out) noexcept {
    static_assert(std::is_unsigned<T>::value, "checked_add requires an unsigned type");
    if (right > std::numeric_limits<T>::max() - left) {
        return false;
    }
    *out = static_cast<T>(left + right);
    return true;
}

inline std::uint64_t checked_add_u64(std::uint64_t left, std::uint64_t right,
                                     std::string_view context) {
    std::uint64_t result = 0;
    if (!checked_add(left, right, &result)) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           std::string(context) + ": unsigned offset overflow");
    }
    return result;
}

inline std::size_t checked_add_size(std::size_t left, std::size_t right, std::string_view context) {
    std::size_t result = 0;
    if (!checked_add(left, right, &result)) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           std::string(context) + ": size overflow");
    }
    return result;
}

inline off_t checked_off_t(std::uint64_t value, std::string_view context) {
    static_assert(std::numeric_limits<off_t>::is_signed, "off_t must be signed");
    const auto maximum = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    if (value > maximum) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           std::string(context) + ": offset exceeds off_t");
    }
    return static_cast<off_t>(value);
}

}  // namespace wal_kv::detail
