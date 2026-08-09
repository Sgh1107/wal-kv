#pragma once

#include <cstdint>

namespace wal_kv {

struct Stats {
    std::uint64_t live_keys = 0;
    std::uint64_t wal_records = 0;
    std::uint64_t physical_records = 0;
    std::uint64_t tombstones = 0;
    std::uint64_t wal_bytes = 0;
    std::uint64_t live_value_bytes = 0;
    std::uint64_t reclaimable_bytes = 0;
    std::uint64_t last_sequence = 0;
    std::uint64_t recovered_tail_bytes = 0;
    std::uint64_t fdatasync_count = 0;
    std::uint64_t generation = 0;
    std::uint64_t segment_count = 0;
    std::uint64_t sealed_segment_count = 0;
    std::uint64_t recovery_scanned_bytes = 0;
    std::uint64_t recovery_latency_ns = 0;
    bool poisoned = false;
    bool read_failure = false;
};

}  // namespace wal_kv
