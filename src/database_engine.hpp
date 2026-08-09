#pragma once

#include "wal_kv/database.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace wal_kv::detail::v2 {

class DatabaseEngine final {
public:
    DatabaseEngine(const std::filesystem::path& path, OpenOptions options);
    ~DatabaseEngine() noexcept;

    DatabaseEngine(const DatabaseEngine&) = delete;
    DatabaseEngine& operator=(const DatabaseEngine&) = delete;

    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;
    [[nodiscard]] OperationId put(std::string_view key, std::string_view value);
    [[nodiscard]] OperationId write_batch(const wal_kv::WriteBatch& batch);
    [[nodiscard]] EraseResult erase(std::string_view key);
    void compact();
    [[nodiscard]] DatabaseIdentity identity() const;
    [[nodiscard]] Stats stats() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wal_kv::detail::v2
