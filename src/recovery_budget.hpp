#pragma once

#include "wal_kv/database.hpp"
#include "wal_kv/error.hpp"

#include <chrono>
#include <ratio>
#include <string>
#include <string_view>

namespace wal_kv::detail::v2 {

using RecoveryClock = std::chrono::steady_clock;

inline RecoveryClock::time_point make_recovery_deadline(const RecoveryLimits& limits) {
    if (limits.max_recovery_time.count() < 0) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "max_recovery_time must not be negative");
    }
    if (limits.max_recovery_time.count() == 0) {
        return RecoveryClock::time_point::max();
    }
    static_assert(std::ratio_less_equal_v<RecoveryClock::period, std::chrono::milliseconds::period>,
                  "wal-kv expects a steady clock at least as precise as milliseconds");
    const auto maximum_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(RecoveryClock::duration::max());
    if (limits.max_recovery_time >= maximum_milliseconds) {
        return RecoveryClock::time_point::max();
    }
    const RecoveryClock::duration budget =
        std::chrono::duration_cast<RecoveryClock::duration>(limits.max_recovery_time);
    const RecoveryClock::time_point now = RecoveryClock::now();
    if (budget >= RecoveryClock::time_point::max() - now) {
        return RecoveryClock::time_point::max();
    }
    return now + budget;
}

inline void enforce_recovery_budget(const RecoveryLimits& limits,
                                    RecoveryClock::time_point deadline,
                                    std::string_view operation) {
    if (limits.cancelled && limits.cancelled()) {
        throw StorageError(ErrorKind::kCancelled, {}, std::string(operation) + " was cancelled");
    }
    if (RecoveryClock::now() > deadline) {
        throw StorageError(ErrorKind::kResourceExhausted, {},
                           std::string(operation) + " exceeded its time budget");
    }
}

}  // namespace wal_kv::detail::v2
