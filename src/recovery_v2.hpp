#pragma once

#include "recovery_budget.hpp"
#include "wal_generation_v2.hpp"
#include "wal_kv/database.hpp"

#include <cstdint>
#include <memory>

namespace wal_kv::detail::v2 {

struct RecoveryStateV2 {
    IndexV2 index;
    std::uint64_t wal_bytes = 0;
    std::uint64_t wal_records = 0;
    std::uint64_t physical_records = 0;
    std::uint64_t tombstones = 0;
    std::uint64_t live_value_bytes = 0;
    std::uint64_t live_record_bytes = 0;
    std::uint64_t index_bytes = 0;
    std::uint64_t last_sequence = 0;
    std::uint64_t next_sequence = 1;
    std::uint64_t recovered_tail_bytes = 0;
    std::uint64_t scan_bytes = 0;
    std::uint64_t recovery_latency_ns = 0;
    bool sequence_exhausted = false;
};

[[nodiscard]] RecoveryStateV2 recover_generation(const std::shared_ptr<WalGeneration>& generation,
                                                 const OpenOptions& options,
                                                 RecoveryClock::time_point deadline);

}  // namespace wal_kv::detail::v2
