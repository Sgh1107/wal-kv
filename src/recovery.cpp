#include "recovery.hpp"

#include "checked_arithmetic.hpp"
#include "file_io.hpp"
#include "recovery_budget.hpp"
#include "wal_kv/error.hpp"
#include "wal_scanner.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace wal_kv::detail {
namespace {

/// @brief 计算在内存索引中存储一个键所需的字节数（含开销）
/// 
/// 用于精确控制内存使用，防止恢复时索引膨胀
/// 公式：键大小 + Index节点开销(包含指针、哈希等) + 64字节安全边界
std::uint64_t index_entry_bytes(std::string_view key) {
    return checked_add_u64(key.size(), sizeof(Index::value_type) + 64U, "recovery index bytes");
}

ErrorContext segment_context(const SegmentFile& segment, std::uint64_t generation) {
    ErrorContext context;
    context.file = segment.name;
    context.generation = generation;
    context.segment_id = segment.metadata.segment_id;
    return context;
}

/// @brief 重新抛出异常，并补充段相关的错误上下文
/// 
/// 设计目的：让日志/监控能精确定位到哪个段文件出了问题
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

void enforce_index_limits(const RecoveryState& state, const RecoveryLimits& limits) {
    if (state.index.size() > limits.max_live_keys || state.index_bytes > limits.max_index_bytes) {
        throw StorageError(ErrorKind::kResourceExhausted, {},
                           "recovered index exceeds configured resource limit");
    }
}

/// @brief 核心恢复逻辑：应用单条WAL记录到恢复状态
/// 
/// ⚠️ 这是整个恢复过程最重要的函数，维护了内存索引和所有统计数据的一致性
/// 
/// 处理流程：
/// 1. PUT操作：插入或更新索引，累加字节统计
/// 2. DELETE操作：标记删除，若键存在则从索引移除
/// 3. 每一步都检查资源限制，防止OOM
void apply_record(RecoveryState& state, ScannedRecord&& record, const RecoveryLimits& limits) {
    const auto existing = state.index.find(record.key);
    // ========== 处理已存在的键：先减去旧记录占用的空间 ==========
    // 这样做的目的是为了后续重新计算，防止统计值累积错误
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

    // ========== 处理PUT操作 ==========
    if (record.header.operation == RecordOperation::kPut) {
        // 构建记录位置信息（用于索引存储）
        RecordLocation location;
        location.segment_id = record.segment_id;
        location.record_offset = record.record_offset;
        location.record_size = record.header.record_size;
        location.value_offset = record.value_offset;
        location.value_size = record.header.value_size;
        location.sequence = record.header.sequence;
        
        if (existing == state.index.end()) {
            // 新键：检查是否超过最大键数限制
            if (state.index.size() >= limits.max_live_keys) {
                throw StorageError(ErrorKind::kResourceExhausted, {},
                                   "recovered live-key count exceeds configured limit");
            }
            // 检查索引内存是否超标（安全加法防止溢出）
            const std::uint64_t next_index_bytes = checked_add_u64(
                state.index_bytes, index_entry_bytes(record.key), "recovery index bytes");
            if (next_index_bytes > limits.max_index_bytes) {
                throw StorageError(ErrorKind::kResourceExhausted, {},
                                   "recovered index exceeds configured memory limit");
            }
            state.index_bytes = next_index_bytes;
            state.index.emplace(std::move(record.key), location);
        } else {
            // 已存在的键：更新位置信息（覆盖旧记录）
            existing->second = location;
        }
        // 累加存活数据的统计（再次使用安全加法）
        state.live_value_bytes = checked_add_u64(state.live_value_bytes, location.value_size,
                                                 "recovery live value bytes");
        state.live_record_bytes = checked_add_u64(state.live_record_bytes, location.record_size,
                                                  "recovery live record bytes");
    } 
    // ========== 处理DELETE操作 ==========
    else {
        // 记录墓碑（tombstone）数量，用于后续compaction决策
        state.tombstones = checked_add_u64(state.tombstones, 1, "recovery tombstones");
        
        // 如果键存在，从索引中移除
        if (existing != state.index.end()) {
            // 计算要释放的内存字节数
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
    
    // 每次应用记录后都检查资源限制
    enforce_index_limits(state, limits);
}

/// @brief 验证已封存段（Sealed Segment）的扫描结果与元数据一致
/// 
/// 已封存的段不应该再被修改，所以必须严格校验
void validate_scanned_sealed_segment(const SegmentFile& segment, std::uint64_t generation,
                                     const ScanResult& scan, std::uint64_t first_sequence) {
    if (scan.tail_bytes != 0U ||          // 不应该有未处理尾部
        scan.footer ||                     // 不应该有footer（已封存段footer已移除）
        scan.data_end != segment.metadata.data_end ||  // 数据结束位置必须一致
        scan.logical_records != segment.metadata.record_count ||  // 记录数必须一致
        scan.last_sequence != segment.metadata.last_sequence ||  // 序列号必须一致
        (scan.logical_records != 0U && first_sequence != segment.metadata.first_sequence)) {
        corruption(segment, generation, "scanner result does not match sealed manifest metadata");
    }
}

}  // namespace

/** @brief 遍历一个 WAL 代（Generation）的所有段文件，扫描并重放其中的操作，重建内存索引
 * 遍历每个 Segment
    │
    ├── 扫描段文件（scan_segment）
    │       │
    │       └── 对每条记录调用回调 → apply_record()
    │               │
    │               ├── PUT: 插入/更新 Index，累加统计
    │               └── DELETE: 插入 Tombstone，从 Index 移除
    │
    ├── 已封存段（Sealed）：验证扫描结果与元数据一致
    │
    └── 活动段（Active）：处理异常尾部/Footer
            │
            ├── 有未发布的 Footer → 截断（如果允许）
            └── 有不完整尾部 → 截断修复
 */
RecoveryState recover_generation(const std::shared_ptr<WalGeneration>& generation,
                                 const OpenOptions& options, RecoveryClock::time_point deadline) {
    const RecoveryClock::time_point recovery_start = RecoveryClock::now();
    if (!generation || !generation->active) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "cannot recover null WAL generation");
    }
    
    RecoveryState state;
    enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");  // 执行首次预算检查（后续循环中会反复检查）
    enforce_index_limits(state, options.recovery_limits);
    enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");

    // ========== 遍历所有段文件 ==========
    for (std::size_t index = 0; index < generation->segments.size(); ++index) {
        enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");
        const auto& segment = generation->segments[index];
        const bool active = (segment == generation->active);
        
        // 获取文件大小并累加到总WAL字节数
        const std::uint64_t file_size = regular_file_size(segment->fd.get(), segment->name);
        state.wal_bytes = checked_add_u64(state.wal_bytes, file_size, "recovery WAL bytes");
        if (state.wal_bytes > options.recovery_limits.max_wal_bytes) {
            throw StorageError(ErrorKind::kResourceExhausted, {},
                               "WAL bytes exceed configured recovery limit");
        }

        // ========== 配置扫描参数 ==========
        const std::uint64_t start = kSegmentHeaderSize;  // 从段头之后开始
        // 活动段读取到文件末尾，已封存段只读到已记录的数据结束位置
        const std::uint64_t limit = active ? file_size : segment->metadata.data_end;
        std::uint64_t first_sequence = 0;
        ScanOptions scan_options;
        scan_options.buffer_bytes = options.scanner_buffer_bytes;
        scan_options.previous_sequence = state.last_sequence;  // 用于序列号连续性检查
        scan_options.sealed = !active;      // 已封存段不允许有尾部数据
        scan_options.allow_footer = active;  // 只有活动段才可能有未发布的footer
        scan_options.value_mode = ScanValueMode::kSkipValues;  // 恢复时跳过value内容（只读元数据）

        // 设置扫描限制（防止单次扫描过多数据）
        scan_options.limits.max_records = options.recovery_limits.max_records - state.wal_records;
        scan_options.limits.max_batch_operations = options.recovery_limits.max_batch_operations;
        scan_options.limits.max_batch_bytes = options.recovery_limits.max_batch_bytes;
        scan_options.limits.deadline = deadline;
        scan_options.limits.cancelled = options.recovery_limits.cancelled;
        
        // ========== 执行扫描 ==========
        ScanResult scan;
        try {
            // TODO 考虑到性能这里用右值避免值拷贝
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

        // ========== 累加扫描统计 ==========
        state.scan_bytes =
            checked_add_u64(state.scan_bytes, scan.bytes_read, "recovery scanned bytes");
        state.wal_records =
            checked_add_u64(state.wal_records, scan.logical_records, "recovery WAL records");
        state.physical_records = checked_add_u64(state.physical_records, scan.physical_records,
                                                 "recovery physical records");
        state.last_sequence = scan.last_sequence;   // 更新到当前段的最大序列号
        enforce_recovery_budget(options.recovery_limits, deadline, "WAL recovery");

        // ========== 已封存段：严格验证 ==========
        if (!active) {
            validate_scanned_sealed_segment(*segment, generation->generation, scan, first_sequence);
            continue;
        }

        // ========== 活动段：处理异常情况（崩溃恢复关键部分） ==========
        // 活动段可能因崩溃而处于不一致状态，需要修复：
        // 1. Footer已写入但未发布（轮转中断）
        // 2. 尾部数据不完整（最后一条记录写了一半）

        // 情况1：存在未发布的footer（表明轮转过程被中断）
        if (scan.footer) {
            const SegmentFooter& footer = *scan.footer;
            // 验证footer内容与扫描结果一致
            if (footer.database != generation->database ||
                footer.generation != generation->generation ||
                footer.segment_id != segment->metadata.segment_id ||
                footer.data_end != scan.data_end || footer.last_sequence != scan.last_sequence ||
                footer.record_count != scan.logical_records) {
                corruption(*segment, generation->generation,
                           "interrupted rotation footer is inconsistent");
            }
            if (options.truncate_incomplete_tail) {
                // 安全修复：截断到有效数据结束位置
                // Footer从未被发布，删除它是安全的
                truncate_file(segment->fd.get(), scan.data_end,
                              "remove unpublished active segment footer");
                sync_data(segment->fd.get(), "remove unpublished active segment footer");
                state.recovered_tail_bytes = checked_add_u64(
                    state.recovered_tail_bytes, kSegmentFooterSize, "recovered footer bytes");
            } else {
                // 只读或严格模式下，不允许修复，直接报错
                corruption(*segment, generation->generation,
                           "active segment has an unpublished rotation footer");
            }
        }
        // 情况2：尾部有不完整数据（最后一条记录未完整写入）
        if (scan.tail_bytes != 0U) {
            if (!options.truncate_incomplete_tail) {
                corruption(*segment, generation->generation,
                           "active segment has an incomplete tail");
            }
            // 截断到有效数据开始位置（移除不完整部分）
            truncate_file(segment->fd.get(), scan.tail_start, "repair WAL tail");
            sync_data(segment->fd.get(), "repair WAL tail");
            state.recovered_tail_bytes = checked_add_u64(state.recovered_tail_bytes,
                                                         scan.tail_bytes, "recovered tail bytes");
        }
        // ========== 更新段元数据 ==========
        // 注意：已封存段的元数据是只读的，只有活动段的元数据会被更新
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
    // ========== 处理序列号耗尽（极端情况） ==========
    if (state.last_sequence >= std::numeric_limits<std::uint64_t>::max() - 1U) {
        state.next_sequence = std::numeric_limits<std::uint64_t>::max();
        state.sequence_exhausted = true;
    } else {
        state.next_sequence = state.last_sequence + 1U;
    }
    // ========== 记录恢复耗时 ==========
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(RecoveryClock::now() - recovery_start)
            .count();
    state.recovery_latency_ns = elapsed <= 0 ? 0U : static_cast<std::uint64_t>(elapsed);
    return state;
}

}  // namespace wal_kv::detail
