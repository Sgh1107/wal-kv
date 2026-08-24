#include "inspection.hpp"

#include "checked_arithmetic.hpp"
#include "file_io.hpp"
#include "recovery_budget.hpp"
#include "storage.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <utility>

/*
┌───────────────────────────────────────┐
│     inspect_database()                │
│      数据库巡检主函数                  │
└───────────────────────────────────────┘
                    │
                    ▼
    ┌───────────────────────────┐
    │  1. 准备资源限制           │
    │  - deadline (超时时间)     │
    │  - 检查资源预算            │
    └───────────────────────────┘
                    │
                    ▼
    ┌───────────────────────────┐
    │  2. 打开数据库快照         │
    │  open_storage_snapshot()  │
    │  - 读取 manifest          │
    │  - 获取所有段文件列表      │
    │  - 以只读方式打开          │
    └───────────────────────────┘
                    │
                    ▼
    ┌───────────────────────────┐
    │  3. 初始化报告            │
    │  - identity               │
    │  - segments 总数          │
    │  - sealed_segments 数量   │
    └───────────────────────────┘
                    │
                    ▼
    ┌───────────────────────────┐
    │  4. 遍历每个段文件         │
    │  for segment in segments  │
    └───────────────────────────┘
                    │
                    ▼
    ┌─────────────────────────────────────────┐
    │  每个段文件的处理流程                    │
    ├─────────────────────────────────────────┤
    │  a. 获取文件大小，累加 bytes            │
    │  b. 配置扫描参数 ScanOptions            │
    │     - buffer_bytes / value_mode         │
    │     - previous_sequence                 │
    │     - 资源限制 (max_records等)          │
    │  c. 调用 scan_segment() 扫描记录        │
    │     ├── 扫描每条记录时:                 │
    │     │   - 统计 PUT/DELETE 数量          │
    │     │   - 更新 max_key/value_bytes      │
    │     └── 调用用户提供的 visitor 回调     │
    │  d. 验证段完整性                        │
    │     - 活跃段: 检查无尾部脏数据          │
    │     - 封存段: 对比 manifest 元数据      │
    │  e. 累加统计信息到 report               │
    └─────────────────────────────────────────┘
                    │
                    ▼
    ┌───────────────────────────┐
    │  5. 返回 InspectionReport │
    │  包含所有统计信息          │
    └───────────────────────────┘
*/


namespace wal_kv::detail {
namespace {

ErrorContext segment_context(const SegmentFile& segment, std::uint64_t generation) {
    ErrorContext context;
    context.file = segment.name;
    context.generation = generation;
    context.segment_id = segment.metadata.segment_id;
    return context;
}

/**
 * @brief 重新抛出异常，并附加段文件的上下文信息
 * 
 * 捕获 StorageError 后，补充当前正在处理的段文件信息，
 * 让错误信息更精确（哪个文件、哪个段出错了）
 * 
 * [[noreturn]] 表示此函数不会返回，总是抛出异常
 */
[[noreturn]] void 
rethrow_with_segment_context(const StorageError& error,
                            const SegmentFile& segment,
                            std::uint64_t generation) 
{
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

[[noreturn]] void 
corruption(const SegmentFile& segment, std::uint64_t generation, std::string_view message) {
    throw StorageError(ErrorKind::kCorruption, {}, segment.name + ": " + std::string(message),
                       segment_context(segment, generation));
}

}  // namespace

/**
 * @brief 巡检数据库主函数
 * 
 * 遍历所有 WAL 段文件，扫描每条记录，收集统计信息
 * 
 * 执行流程：
 * 1. 准备资源限制（deadline、内存限制等）
 * 2. 打开数据库快照（只读方式）
 * 3. 遍历每个段文件
 *    3.1 检查资源预算
 *    3.2 获取文件大小，累加总字节数
 *    3.3 配置扫描参数
 *    3.4 扫描段文件，收集记录
 *    3.5 验证段文件完整性（校验元数据）
 *    3.6 累加统计信息
 * 4. 返回巡检报告
 */
InspectionReport 
inspect_database(const std::filesystem::path& path,
                const InspectionOptions& options,
                const InspectionVisitor& visitor) 
{
    const auto deadline = make_recovery_deadline(options.open.recovery_limits);
    enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
    // 以只读快照方式打开数据库
    OpenedStorage storage = open_storage_snapshot(path, options.open, deadline);
    InspectionReport report;
    report.identity = {storage.generation->database, storage.generation->generation};
    report.segments = storage.generation->segments.size();
    report.sealed_segments = static_cast<std::uint64_t>(
        std::count_if(storage.generation->segments.begin(), storage.generation->segments.end(),
                      [](const auto& segment) { return segment->metadata.sealed; }));
    enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
    std::uint64_t previous_sequence = 0;

    // 遍历所有段文件
    for (const auto& segment : storage.generation->segments) {
        enforce_recovery_budget(options.open.recovery_limits, deadline, "WAL inspection");
        const bool active = segment == storage.generation->active;
        const std::uint64_t file_size = regular_file_size(segment->fd.get(), segment->name);
        report.bytes = checked_add_u64(report.bytes, file_size, "inspection WAL bytes");
        if (report.bytes > options.open.recovery_limits.max_wal_bytes) {
            throw StorageError(ErrorKind::kResourceExhausted, {}, "WAL bytes exceed inspection limit");
        }
        std::uint64_t first_sequence = 0;
        // 配置扫描参数
        ScanOptions scan_options;
        scan_options.buffer_bytes = options.open.scanner_buffer_bytes;
        scan_options.previous_sequence = previous_sequence;
        scan_options.sealed = !active;
        scan_options.allow_footer = active;
        scan_options.value_mode = options.value_mode;
        scan_options.value_preview_bytes = options.value_preview_bytes;
        scan_options.limits.max_records = options.open.recovery_limits.max_records - report.records;
        scan_options.limits.max_batch_operations = options.open.recovery_limits.max_batch_operations;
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
        // 累加统计结果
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

}  // namespace wal_kv::detail
