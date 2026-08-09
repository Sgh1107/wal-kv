#pragma once

#include "wal_kv/error.hpp"
#include "wal_kv/operation_id.hpp"
#include "wal_kv/stats.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wal_kv {

// A set of mutations applied atomically as one durable unit. Every operation
// in the batch becomes visible (or none of them do) after a single
// fdatasync; an uncommitted batch is truncated from its BEGIN marker during
// recovery, exactly like the legacy v2 batch records the engine can replay.
class WriteBatch final {
public:
    struct Entry {
        std::string key;
        std::string value;
        bool is_delete = false;
    };

    WriteBatch() = default;

    void put(std::string_view key, std::string_view value) {
        entries_.push_back(Entry{std::string(key), std::string(value), false});
    }

    void erase(std::string_view key) {
        entries_.push_back(Entry{std::string(key), {}, true});
    }

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    void clear() noexcept { entries_.clear(); }

    [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

private:
    std::vector<Entry> entries_;
};

struct RecoveryLimits {
    std::uint64_t max_wal_bytes = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_records = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_live_keys = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_index_bytes = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_batch_operations = 65536;
    std::uint64_t max_batch_bytes = 256U * 1024U * 1024U;
    std::chrono::milliseconds max_recovery_time{0};
    std::function<bool()> cancelled;
};

struct OpenOptions {
    bool create_if_missing = true;
    bool truncate_incomplete_tail = true;
    RecoveryLimits recovery_limits;
    std::size_t scanner_buffer_bytes = 2U * 1024U * 1024U;
    bool strict_path_resolution = false;
    // Open a shared-lock read-only handle. No file is created or repaired and
    // all mutating operations fail with kInvalidArgument.
    bool read_only = false;
    // Optional active-segment rotation threshold in bytes. 0 disables rotation
    // (a single active segment, the historical behavior). When nonzero, the
    // write path seals the full segment and atomically switches to a new one
    // once data_end reaches this size.
    std::uint64_t max_segment_bytes = 0;
};

class Database final {
public:
    static std::unique_ptr<Database> open(const std::filesystem::path& path,
                                          const OpenOptions& options = {});

    ~Database() noexcept;

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) = delete;
    Database& operator=(Database&&) = delete;

    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;
    void put(std::string_view key, std::string_view value);
    [[nodiscard]] OperationId put_with_id(std::string_view key, std::string_view value);
    // Atomically commit every mutation in the batch with one fdatasync and
    // return the COMMIT record's OperationId (the batch's final sequence).
    [[nodiscard]] OperationId write_batch(WriteBatch batch);
    [[nodiscard]] bool erase(std::string_view key);
    [[nodiscard]] EraseResult erase_with_id(std::string_view key);
    void compact();
    [[nodiscard]] DatabaseIdentity identity() const;
    [[nodiscard]] Stats stats() const;

private:
    class Impl;

    explicit Database(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
};

}  // namespace wal_kv
