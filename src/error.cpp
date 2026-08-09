#include "wal_kv/error.hpp"

#include <utility>

namespace wal_kv {

bool ErrorContext::empty() const noexcept {
    return file.empty() && !generation && !segment_id && !offset && !record_ordinal &&
           field.empty() && expected.empty() && actual.empty();
}

StorageError::StorageError(ErrorKind kind, std::error_code code, std::string message,
                           ErrorContext context)
    : std::runtime_error(std::move(message)),
      kind_(kind),
      code_(code),
      context_(std::move(context)) {}

ErrorKind StorageError::kind() const noexcept {
    return kind_;
}

const std::error_code& StorageError::code() const noexcept {
    return code_;
}

const ErrorContext& StorageError::context() const noexcept {
    return context_;
}

}  // namespace wal_kv
