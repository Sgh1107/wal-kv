#include "recovery_v2.hpp"

#include "checked_arithmetic.hpp"
#include "file_io.hpp"
#include "recovery_budget.hpp"
#include "wal_kv/error.hpp"
#include "wal_scanner_v2.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace wal_kv::detail::v2 {
namespace {

std::uint64_t index_entry_bytes(std::string_view key) {
    return checked_add_u64(key.size(), sizeof(IndexV2::value_type) + 64U, "recovery index bytes");
}

ErrorContext segment_context(const SegmentFile& segment, std::uint64_t generation) {
    ErrorContext context;
    context.file = segment.name;
    context.generation = generation;
    context.segment_id = segment.metadata.segment_id;
    return context;
}

[[noreturn]] void rethrow_with_segment_context(const StorageError& error,
                                               const SegmentFile& segment,
                                               std::uint64_t generation) {
    ErrorContext context = error.context();
    if (context.file.empty()) {
        context.file = segment.name;
    }
    if (!context.generation) {
        context.generation = generation;
    }
    if (!context.segment_id) {
        context.segment_id = segment.metadata.segment_id;
    }
    throw StorageError(error.kind(), error.code(), error.what(), std::move(context));
}

[[noreturn]] void corruption(const SegmentFile& segment, std::uint64_t generation,
                             std::string_view message) {
    throw StorageError(ErrorKind::kCorruption, {}, segment.name + ": " + std::string(message),
                       segment_context(segment, generation));
}

void enforce_index_limits(const RecoveryStateV2& state, const RecoveryLimits& limits) {
    if (state.index.size() > limits.max_live_keys || state.index_bytes > limits.max_index_bytes) {
        throw StorageError(ErrorKind::kResourceExhausted, {},
                           "recovered index exceeds configured resource limit");
    }
}

void apply_record(RecoveryStateV2& state, ScannedRecord&& record, const RecoveryLimits& limits) {
    const auto existing = state.index.find(record.key);
    if (existing != state.index.end()) {
        if (state.live_value_bytes < existing->second.value_size ||
            state.live_record_bytes < existing->second.record_size) {
            throw StorageError(ErrorKind::kCorruption, {},
                               "recovery counters underflow at segment " +
                                   std::to_string(record.segment_id) + " offset " +
                                   std::to_string(record.record_offset));
        }
        state.live_value_bytes -= existing->second.value_size;
        state.live_record_bytes -= existing->second.record_size;
    }

    if (record.header.operation == RecordOperation::kPut) {
        RecordLocationV2 location;
        location.segment_id = record.segment_id;
        location.record_offset = record.record_offset;
        location.record_size = record.header.record_size;
        location.value_offset = record.value_offset;
        location.value_size = record.header.value_size;
        location.sequence = record.header.sequence;
        if (existing == state.index.end()) {
            if (state.index.size() >= limits.max_live_keys) {
                throw StorageError(ErrorKind::kResourceExhausted, {},
                                   "recovered live-key count exceeds configured limit");
            }
            const std::uint64_t next_index_bytes = checked_add_u64(
                state.index_bytes, index_entry_bytes(record.key), "recovery index bytes");
            if (next_index_bytes > limits.max_index_bytes) {
                throw StorageError(ErrorKind::kResourceExhausted, {},
                                   "recovered index exceeds configured memory limit");
            }
            state.index_bytes = next_index_bytes;
            state.index.emplace(std::move(record.key), location);
        } else {
            existing->second = location;
        }
        state.live_value_bytes = checked_add_u64(state.live_value_bytes, location.value_size,
                                                 "recovery live value bytes");
        state.live_record_bytes = checked_add_u64(state.live_record_bytes, location.record_size,
                                                  "recovery live record bytes");
    } else {
        state.tombstones = checked_add_u64(state.tombstones, 1, "recovery tombstones");
        if (existing != state.index.end()) {
            const std::uint64_t removed_bytes = index_entry_bytes(existing->first);
            if (state.index_bytes < removed_bytes) {
                throw StorageError(ErrorKind::kCorruption, {},
                                   "recovery index accounting underflow at segment " +
                                       std::to_string(record.segment_id) + " offset " +
                                       std::to_string(record.record_offset));
            }
            state.index_bytes -= removed_bytes;
            state.index.erase(existing);
        }
    }
    enforce_index_limits(state, limits);
}

void validate_scanned_sealed_segment(const SegmentFile& segment, std::uint64_t generation,
                                     const ScanResult& scan, std::uint64_t first_sequence) {
    if (scan.tail_bytes != 0U || scan.footer || scan.data_end != segment.metadata.data_end ||
        scan.logical_records != segment.metadata.record_count ||
        scan.last_sequence != segment.metadata.last_sequence ||
        (scan.logical_records != 0U && first_sequence != segment.metadata.first_sequence)) {
        corruption(segment, generation, "scanner result does not match sealed manifest metadata");
    }
}

}  // namespace

RecoveryStateV2 recover_generation(const std::shared_ptr<WalGeneration>& generation,
                                   const OpenOptions& options, RecoveryClock::time_point deadline) {
    const RecoveryClock::time_point recovery_start = RecoveryClock::now();
    if (!generation || !generation->active) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "cannot recover null WAL generation");
    }
    RecoveryStateV2 state;
    enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");
    enforce_index_limits(state, options.recovery_limits);
    enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");

    for (std::size_t index = 0; index < generation->segments.size(); ++index) {
        enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");
        const auto& segment = generation->segments[index];
        const bool active = segment == generation->active;
        const std::uint64_t file_size = regular_file_size(segment->fd.get(), segment->name);
        state.wal_bytes = checked_add_u64(state.wal_bytes, file_size, "recovery WAL bytes");
        if (state.wal_bytes > options.recovery_limits.max_wal_bytes) {
            throw StorageError(ErrorKind::kResourceExhausted, {},
                               "WAL bytes exceed configured recovery limit");
        }
        const std::uint64_t start = kSegmentHeaderSize;
        const std::uint64_t limit = active ? file_size : segment->metadata.data_end;
        std::uint64_t first_sequence = 0;
        ScanOptions scan_options;
        scan_options.buffer_bytes = options.scanner_buffer_bytes;
        scan_options.previous_sequence = state.last_sequence;
        scan_options.sealed = !active;
        scan_options.allow_footer = active;
        scan_options.value_mode = ScanValueMode::kSkipValues;
        scan_options.limits.max_records = options.recovery_limits.max_records - state.wal_records;
        scan_options.limits.max_batch_operations = options.recovery_limits.max_batch_operations;
        scan_options.limits.max_batch_bytes = options.recovery_limits.max_batch_bytes;
        scan_options.limits.deadline = deadline;
        scan_options.limits.cancelled = options.recovery_limits.cancelled;
        ScanResult scan;
        try {
            scan = scan_segment(segment->fd.get(), segment->metadata.segment_id, start, limit,
                                scan_options, [&](ScannedRecord&& record) {
                                    if (first_sequence == 0U) {
                                        first_sequence = record.header.sequence;
                                    }
                                    try {
                                        apply_record(state, std::move(record),
                                                     options.recovery_limits);
                                    } catch (const StorageError& error) {
                                        ErrorContext context = error.context();
                                        if (!context.offset) {
                                            context.offset = record.record_offset;
                                        }
                                        if (!context.record_ordinal) {
                                            context.record_ordinal = record.physical_ordinal;
                                        }
                                        throw StorageError(error.kind(), error.code(), error.what(),
                                                           std::move(context));
                                    }
                                });
        } catch (const StorageError& error) {
            rethrow_with_segment_context(error, *segment, generation->generation);
        }
        state.scan_bytes =
            checked_add_u64(state.scan_bytes, scan.bytes_read, "recovery scanned bytes");
        state.wal_records =
            checked_add_u64(state.wal_records, scan.logical_records, "recovery WAL records");
        state.physical_records = checked_add_u64(state.physical_records, scan.physical_records,
                                                 "recovery physical records");
        state.last_sequence = scan.last_sequence;
        enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");
        if (!active) {
            validate_scanned_sealed_segment(*segment, generation->generation, scan, first_sequence);
            continue;
        }

        if (scan.footer) {
            const SegmentFooter& footer = *scan.footer;
            if (footer.database != generation->database ||
                footer.generation != generation->generation ||
                footer.segment_id != segment->metadata.segment_id ||
                footer.data_end != scan.data_end || footer.last_sequence != scan.last_sequence ||
                footer.record_count != scan.logical_records) {
                corruption(*segment, generation->generation,
                           "interrupted rotation footer is inconsistent");
            }
            if (options.truncate_incomplete_tail) {
                // The footer was written but never published by rotation; it
                // is safe to remove once the file can be modified. Read-only
                // and strict (`--no-tail-repair`) opens must leave the file
                // untouched and report the anomaly instead.
                truncate_file(segment->fd.get(), scan.data_end,
                              "remove unpublished active segment footer");
                sync_data(segment->fd.get(), "remove unpublished active segment footer");
                state.recovered_tail_bytes = checked_add_u64(
                    state.recovered_tail_bytes, kSegmentFooterSize, "recovered footer bytes");
            } else {
                corruption(*segment, generation->generation,
                           "active segment has an unpublished rotation footer");
            }
        }
        if (scan.tail_bytes != 0U) {
            if (!options.truncate_incomplete_tail) {
                corruption(*segment, generation->generation,
                           "active segment has an incomplete tail");
            }
            truncate_file(segment->fd.get(), scan.tail_start, "repair v2 WAL tail");
            sync_data(segment->fd.get(), "repair v2 WAL tail");
            state.recovered_tail_bytes = checked_add_u64(state.recovered_tail_bytes,
                                                         scan.tail_bytes, "recovered tail bytes");
        }
        segment->metadata.data_end = scan.data_end;
        segment->metadata.record_count = scan.logical_records;
        segment->metadata.first_sequence = first_sequence;
        segment->metadata.last_sequence = scan.last_sequence;
    }

    state.wal_bytes = 0;
    for (const auto& segment : generation->segments) {
        state.wal_bytes =
            checked_add_u64(state.wal_bytes, regular_file_size(segment->fd.get(), segment->name),
                            "recovered WAL bytes");
    }
    if (state.wal_bytes > options.recovery_limits.max_wal_bytes) {
        throw StorageError(ErrorKind::kResourceExhausted, {},
                           "WAL bytes exceed configured recovery limit");
    }
    enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");
    if (state.last_sequence >= std::numeric_limits<std::uint64_t>::max() - 1U) {
        state.next_sequence = std::numeric_limits<std::uint64_t>::max();
        state.sequence_exhausted = true;
    } else {
        state.next_sequence = state.last_sequence + 1U;
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(RecoveryClock::now() - recovery_start)
            .count();
    state.recovery_latency_ns = elapsed <= 0 ? 0U : static_cast<std::uint64_t>(elapsed);
    return state;
}

}  // namespace wal_kv::detail::v2
