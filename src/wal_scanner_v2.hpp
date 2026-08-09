#pragma once

#include "storage_format_v2.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace wal_kv::detail::v2 {

enum class ScanValueMode {
    kSkipValues,
    kPreviewValues,
    kMaterializeValues,
};

struct ScannedRecord {
    RecordHeader header;
    std::uint64_t segment_id = 0;
    std::uint64_t record_offset = 0;
    std::uint64_t physical_ordinal = 0;
    std::uint64_t value_offset = 0;
    std::string key;
    std::optional<std::string> value;
};

struct ScannerLimits {
    std::uint64_t max_records = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_batch_operations = 65536;
    std::uint64_t max_batch_bytes = 256U * 1024U * 1024U;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    std::function<bool()> cancelled;
};

struct ScanOptions {
    std::size_t buffer_bytes = 2U * 1024U * 1024U;
    std::uint64_t previous_sequence = 0;
    bool sealed = false;
    bool allow_footer = false;
    ScanValueMode value_mode = ScanValueMode::kSkipValues;
    std::size_t value_preview_bytes = 64;
    ScannerLimits limits;
};

struct ScanResult {
    std::uint64_t data_end = kSegmentHeaderSize;
    std::uint64_t tail_start = kSegmentHeaderSize;
    std::uint64_t tail_bytes = 0;
    std::uint64_t physical_records = 0;
    std::uint64_t examined_records = 0;
    std::uint64_t logical_records = 0;
    std::uint64_t tombstones = 0;
    std::uint64_t last_sequence = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t buffer_refills = 0;
    std::optional<SegmentFooter> footer;
};

using RecordVisitor = std::function<void(ScannedRecord&&)>;
using PhysicalRecordVisitor = std::function<void(const ScannedRecord&)>;

[[nodiscard]] ScanResult scan_segment(int fd, std::uint64_t segment_id, std::uint64_t start_offset,
                                      std::uint64_t data_limit, const ScanOptions& options,
                                      const RecordVisitor& visitor,
                                      const PhysicalRecordVisitor& physical_visitor = {});

}  // namespace wal_kv::detail::v2
