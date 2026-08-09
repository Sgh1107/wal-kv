#include "inspection_v2.hpp"

#include "checked_arithmetic.hpp"
#include "file_io.hpp"
#include "recovery_budget.hpp"
#include "storage_v2.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <utility>

namespace wal_kv::detail::v2 {
namespace {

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

}  // namespace

InspectionReport inspect_database(const std::filesystem::path& path,
                                  const InspectionOptions& options,
                                  const InspectionVisitor& visitor) {
    const auto deadline = make_recovery_deadline(options.open.recovery_limits);
    enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
    OpenedStorage storage = open_storage_snapshot(path, options.open, deadline);
    InspectionReport report;
    report.identity = {storage.generation->database, storage.generation->generation};
    report.segments = storage.generation->segments.size();
    report.sealed_segments = static_cast<std::uint64_t>(
        std::count_if(storage.generation->segments.begin(), storage.generation->segments.end(),
                      [](const auto& segment) { return segment->metadata.sealed; }));
    enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
    std::uint64_t previous_sequence = 0;

    for (const auto& segment : storage.generation->segments) {
        enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
        const bool active = segment == storage.generation->active;
        const std::uint64_t file_size = regular_file_size(segment->fd.get(), segment->name);
        report.bytes = checked_add_u64(report.bytes, file_size, "inspection WAL bytes");
        if (report.bytes > options.open.recovery_limits.max_wal_bytes) {
            throw StorageError(ErrorKind::kResourceExhausted, {},
                               "WAL bytes exceed inspection limit");
        }
        std::uint64_t first_sequence = 0;
        ScanOptions scan_options;
        scan_options.buffer_bytes = options.open.scanner_buffer_bytes;
        scan_options.previous_sequence = previous_sequence;
        scan_options.sealed = !active;
        scan_options.allow_footer = active;
        scan_options.value_mode = options.value_mode;
        scan_options.value_preview_bytes = options.value_preview_bytes;
        scan_options.limits.max_records = options.open.recovery_limits.max_records - report.records;
        scan_options.limits.max_batch_operations =
            options.open.recovery_limits.max_batch_operations;
        scan_options.limits.max_batch_bytes = options.open.recovery_limits.max_batch_bytes;
        scan_options.limits.deadline = deadline;
        scan_options.limits.cancelled = options.open.recovery_limits.cancelled;
        const std::uint64_t limit = active ? file_size : segment->metadata.data_end;
        ScanResult scan;
        try {
            scan = scan_segment(
                segment->fd.get(), segment->metadata.segment_id, kSegmentHeaderSize, limit,
                scan_options,
                [&](ScannedRecord&& record) {
                    if (first_sequence == 0U) {
                        first_sequence = record.header.sequence;
                    }
                    if (record.header.operation == RecordOperation::kPut) {
                        report.puts = checked_add_u64(report.puts, 1, "inspection PUT count");
                    } else {
                        report.deletes =
                            checked_add_u64(report.deletes, 1, "inspection DELETE count");
                    }
                    report.max_key_bytes = std::max(report.max_key_bytes, record.header.key_size);
                    report.max_value_bytes =
                        std::max(report.max_value_bytes, record.header.value_size);
                },
                visitor);
        } catch (const StorageError& error) {
            rethrow_with_segment_context(error, *segment, storage.generation->generation);
        }
        if (scan.tail_bytes != 0U || scan.footer) {
            corruption(*segment, storage.generation->generation,
                       "active segment is not cleanly appendable");
        }
        if (!active &&
            (scan.data_end != segment->metadata.data_end ||
             scan.logical_records != segment->metadata.record_count ||
             scan.last_sequence != segment->metadata.last_sequence ||
             (scan.logical_records != 0U && first_sequence != segment->metadata.first_sequence))) {
            corruption(*segment, storage.generation->generation,
                       "sealed segment does not match manifest metadata");
        }
        report.records =
            checked_add_u64(report.records, scan.logical_records, "inspection logical records");
        report.physical_records = checked_add_u64(report.physical_records, scan.physical_records,
                                                  "inspection physical records");
        report.scanner_bytes =
            checked_add_u64(report.scanner_bytes, scan.bytes_read, "inspection scanned bytes");
        report.scanner_refills = checked_add_u64(report.scanner_refills, scan.buffer_refills,
                                                 "inspection scanner refills");
        previous_sequence = scan.last_sequence;
        enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
    }
    report.last_sequence = previous_sequence;
    return report;
}

}  // namespace wal_kv::detail::v2
