#pragma once

#include "wal_kv/database.hpp"
#include "wal_scanner_v2.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>

namespace wal_kv::detail::v2 {

struct InspectionReport {
    DatabaseIdentity identity;
    std::uint64_t segments = 0;
    std::uint64_t sealed_segments = 0;
    std::uint64_t physical_records = 0;
    std::uint64_t records = 0;
    std::uint64_t puts = 0;
    std::uint64_t deletes = 0;
    std::uint64_t bytes = 0;
    std::uint64_t last_sequence = 0;
    std::uint32_t max_key_bytes = 0;
    std::uint32_t max_value_bytes = 0;
    std::uint64_t scanner_bytes = 0;
    std::uint64_t scanner_refills = 0;
};

struct InspectionOptions {
    OpenOptions open;
    ScanValueMode value_mode = ScanValueMode::kSkipValues;
    std::size_t value_preview_bytes = 64;
};

using InspectionVisitor = std::function<void(const ScannedRecord&)>;

[[nodiscard]] InspectionReport inspect_database(const std::filesystem::path& path,
                                                const InspectionOptions& options,
                                                const InspectionVisitor& visitor = {});

}  // namespace wal_kv::detail::v2
