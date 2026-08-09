#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace wal_kv {

enum class ErrorKind {
    kInvalidArgument,
    kLockBusy,
    kIo,
    kCorruption,
    kUnsupportedFormat,
    kMigrationRequired,
    kPoisoned,
    kSequenceExhausted,
    kResourceExhausted,
    kRuntime,
    kCancelled,
};

struct ErrorContext {
    std::string file;
    std::optional<std::uint64_t> generation;
    std::optional<std::uint64_t> segment_id;
    std::optional<std::uint64_t> offset;
    std::optional<std::uint64_t> record_ordinal;
    std::string field;
    std::string expected;
    std::string actual;

    [[nodiscard]] bool empty() const noexcept;
};

class StorageError final : public std::runtime_error {
public:
    StorageError(ErrorKind kind, std::error_code code, std::string message,
                 ErrorContext context = {});

    [[nodiscard]] ErrorKind kind() const noexcept;
    [[nodiscard]] const std::error_code& code() const noexcept;
    [[nodiscard]] const ErrorContext& context() const noexcept;

private:
    ErrorKind kind_;
    std::error_code code_;
    ErrorContext context_;
};

}  // namespace wal_kv
