#include "database_engine.hpp"

#include "checked_arithmetic.hpp"
#include "failpoint.hpp"
#include "file_io.hpp"
#include "generation_builder.hpp"
#include "record_io.hpp"
#include "recovery.hpp"
#include "storage.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wal_kv::detail {
namespace {

[[noreturn]] void invalid(std::string_view message) {
    throw StorageError(ErrorKind::kInvalidArgument, {}, std::string(message));
}

[[noreturn]] void unavailable() {
    throw StorageError(ErrorKind::kPoisoned, {},
                       "database requires close and reopen after an I/O or corruption failure");
}

void validate_key(std::string_view key) {
    if (key.empty()) {
        invalid("key must not be empty");
    }
    if (key.size() > kMaxKeyBytes) {
        invalid("key exceeds 64 KiB limit");
    }
}

// 记录一个键在批量操作中的完整生命周期，从旧值到新值再到最终状态
struct BatchTouch {
    std::string key;                        // 操作的键名
    RecordLocation committed;               // 已提交的旧记录位置（如果存在）
    bool existed = false;                   // 该键之前是否存在
    bool placeholder = false;               // 是否占位（文件I/O前的预留空间）
    bool final_put = false;                 // 最终操作是put还是delete
    RecordLocation final_location;          // 新数据最终存储位置
};

// Everything needed to atomically publish a batch after its single
// fdatasync: the final index writes, the placeholder rollback list, and the
// exact stats deltas. No allocation happens in the apply phase, so a crash or
// failure after sync always leaves the on-disk WAL as the source of truth.
// 包含一次fsync后需要原子应用的所有信息，确保崩溃后能完全恢复
struct BatchPublication {
    std::vector<BatchTouch> touches;        // 本次批次修改的所有键
    std::vector<std::string> placeholders;  // 需要回滚的占位符列表
    std::uint64_t data_end = 0;             // 数据文件新结尾位置
    std::uint64_t record_count = 0;         // 本次批次记录数
    
    // 统计信息（用于更新Stats）
    std::uint64_t wal_bytes = 0;            // WAL写入字节数
    std::uint64_t wal_records = 0;          // WAL记录条数
    std::uint64_t physical_records = 0;     // 物理记录数（含冗余）
    std::uint64_t tombstones = 0;           // 删除标记数
    std::uint64_t live_value_bytes = 0;     // 有效数据字节数
    std::uint64_t live_record_bytes = 0;    // 有效记录字节数
};

// 数据库启动时，从磁盘恢复状态
struct Bootstrap {
    OpenedStorage storage;
    RecoveryState recovery;
};

Bootstrap bootstrap_database(const std::filesystem::path& path, const OpenOptions& options) {
    Bootstrap bootstrap;
    OpenOptions effective = options;
    if (effective.read_only) {
        // A read-only handle must never create or repair files: it shares the
        // database with other readers and must leave the directory untouched.
        effective.create_if_missing = false;
        effective.truncate_incomplete_tail = false;
    }
    const auto deadline = make_recovery_deadline(effective.recovery_limits);
    enforce_recovery_budget(effective.recovery_limits, deadline, "database open");
    if (effective.read_only) {
        bootstrap.storage = open_storage_snapshot(path, effective, deadline);
    } else {
        bootstrap.storage = open_or_create_storage(path, effective, deadline);
    }
    bootstrap.recovery = recover_generation(bootstrap.storage.generation, effective, deadline);
    return bootstrap;
}

std::uint64_t add_counter(std::uint64_t value, std::uint64_t increment, std::string_view context) {
    return checked_add_u64(value, increment, context);
}

}  // namespace

class DatabaseEngine::Impl final {
public:
    Impl(const std::filesystem::path& path, OpenOptions options)
        : Impl(bootstrap_database(path, options), std::move(options)) {}

    std::optional<std::string> get(std::string_view key) const {
        validate_key(key);
        const std::string lookup_key(key);
        std::shared_ptr<SegmentFile> segment;
        RecordLocation location;
        std::uint64_t generation = 0;
        {
            std::shared_lock lock(state_mutex_);
            ensure_readable();
            const auto entry = index_.find(lookup_key);
            if (entry == index_.end() || entry->second.sequence == 0U) {
                return std::nullopt;
            }
            location = entry->second;
            segment = generation_->segment(location.segment_id);
            generation = generation_->generation;
            if (!segment) {
                mark_read_failure();
                throw StorageError(ErrorKind::kCorruption, {},
                                   "index references a segment outside its generation");
            }
            if (options_.strict_path_resolution) {
                try {
                    validate_file_identity(directory_fd_.get(), *segment, segment->name);
                } catch (...) {
                    mark_read_failure();
                    throw;
                }
            }
        }
        try {
            return read_put_value(*segment, generation, location, lookup_key);
        } catch (const StorageError& error) {
            if (error.kind() == ErrorKind::kIo || error.kind() == ErrorKind::kCorruption ||
                error.kind() == ErrorKind::kUnsupportedFormat) {
                mark_read_failure();
            }
            throw;
        }
    }

    OperationId put(std::string_view key, std::string_view value) {
        validate_key(key);
        if (value.size() > kMaxValueBytes) {
            invalid("value exceeds 16 MiB limit");
        }
        return write_one(RecordOperation::kPut, key, value).operation;
    }

    // Public entry point for atomic batch commits; the implementation lives
    // with the other write-path helpers in the private section.
    OperationId write_batch(const wal_kv::WriteBatch& batch) {
        return write_batch_impl(batch);
    }

    EraseResult erase(std::string_view key) {
        validate_key(key);
        const WriteResult result = write_one(RecordOperation::kDelete, key, {});
        return {result.operation, result.existed};
    }

    // 压缩算法
    void compact() {
        // 获取互斥锁（阻止并发compaction和写入）
        std::unique_lock compaction_lock(compaction_mutex_);
        std::unique_lock writer_lock(writer_mutex_);
        ensure_readable();
        if (options_.read_only) {
            throw StorageError(ErrorKind::kInvalidArgument, {},
                               "database was opened read-only");
        }

        std::vector<const Index::value_type*> ordered;  // writer_mutex_ keeps nodes stable.
        std::shared_ptr<WalGeneration> source_generation;
        {
            std::shared_lock state_lock(state_mutex_);  // ① 获取共享读锁
            source_generation = generation_;
            for (const auto& entry : index_) {
                ordered.push_back(&entry);  // ② 收集所有有效键的指针
            }
        }  // ③ 离开作用域，自动释放读锁
        if (source_generation->generation == std::numeric_limits<std::uint64_t>::max() ||
            source_generation->manifest_revision == std::numeric_limits<std::uint64_t>::max()) {
            throw StorageError(ErrorKind::kSequenceExhausted, {},
                               "database generation or manifest revision is exhausted");
        }
        // 按sequence排序（保持写入顺序）
        std::sort(ordered.begin(), ordered.end(), [](const auto* left, const auto* right) {
            if (left->second.sequence != right->second.sequence) {
                return left->second.sequence < right->second.sequence;
            }
            return left->first < right->first;
        });

        const std::uint64_t new_generation = source_generation->generation + 1U;
        const std::uint64_t new_revision = source_generation->manifest_revision + 1U;
        remove_unpublished_revision_files(directory_fd_.get(), new_revision);
        std::shared_ptr<WalGeneration> compacted;
        bool current_published = false;
        try {
            GenerationBuilder builder(directory_fd_.get(), source_generation->database,
                                      new_generation, new_revision,
                                      source_generation->feature_flags);
            hit_failpoint(Failpoint::kCompactAfterTemporaryCreate);
            
            // 拷贝所有有效数据到新generation
            for (const auto* entry : ordered) {
                const auto segment = source_generation->segment(entry->second.segment_id);
                if (!segment) {
                    mark_read_failure();
                    throw StorageError(ErrorKind::kCorruption, {},
                                       "compaction index references a missing segment");
                }
                try {
                    if (options_.strict_path_resolution) {
                        validate_file_identity(directory_fd_.get(), *segment, segment->name);
                    }
                    // 写入新的generation
                    builder.put(entry->first,
                                read_put_value(*segment, source_generation->generation,
                                               entry->second, entry->first));
                } catch (const StorageError& error) {
                    if (error.kind() == ErrorKind::kIo || error.kind() == ErrorKind::kCorruption ||
                        error.kind() == ErrorKind::kUnsupportedFormat) {
                        mark_read_failure();
                    }
                    throw;
                }
                hit_failpoint(Failpoint::kCompactAfterRecordCopy);
            }

            BuiltGeneration built = builder.finish();
            compacted = built.generation;
            hit_failpoint(Failpoint::kCompactAfterTemporaryFdatasync);

            // 发布新manifest（原子操作）
            Manifest manifest = manifest_for_generation(*compacted);
            hit_failpoint(Failpoint::kCompactBeforeRename);
            publish_manifest(directory_fd_.get(), manifest, false);
            current_published = true;
            hit_failpoint(Failpoint::kCompactAfterRename);
            hit_failpoint(Failpoint::kCompactBeforeDirectoryFsync);
            sync_directory(directory_fd_.get(), "publish compacted generation");
            hit_failpoint(Failpoint::kCompactAfterDirectoryFsync);

            runtime_.generation = compacted;
            runtime_.wal_bytes = built.wal_bytes;
            runtime_.wal_records = built.wal_records;
            runtime_.physical_records = built.physical_records;
            runtime_.tombstones = 0;
            runtime_.live_value_bytes = built.live_value_bytes;
            runtime_.live_record_bytes = built.live_record_bytes;
            runtime_.last_sequence = built.last_sequence;
            runtime_.next_sequence = built.last_sequence == 0U ? 1U : built.last_sequence + 1U;
            runtime_.sequence_exhausted =
                runtime_.next_sequence == std::numeric_limits<std::uint64_t>::max();
            runtime_.fdatasync_count = add_counter(runtime_.fdatasync_count, built.wal_syncs,
                                                   "compaction fdatasync count");
            {
                std::unique_lock state_lock(state_mutex_);
                index_.swap(built.index);       // 替换索引
                generation_ = compacted;        // 切换到新generation
                refresh_stats_locked();
            }
            // 删除旧generation文件
            remove_obsolete_generation_files(directory_fd_.get(), *source_generation);
            try {
                sync_directory(directory_fd_.get(), "remove obsolete WAL generation");
            } catch (...) {
            }
        } catch (...) {
            if (current_published) {
                poisoned_.store(true, std::memory_order_release);
            } else if (compacted) {
                // 删除旧generation文件
                remove_obsolete_generation_files(directory_fd_.get(), *compacted);
            }
            throw;
        }
    }

    DatabaseIdentity identity() const {
        std::shared_lock lock(state_mutex_);
        ensure_readable();
        return {generation_->database, generation_->generation};
    }

    Stats stats() const {
        Stats result;
        {
            std::shared_lock lock(state_mutex_);
            result = stats_;
        }
        result.poisoned = poisoned_.load(std::memory_order_acquire);
        result.read_failure = read_failure_.load(std::memory_order_acquire);
        return result;
    }

private:
    struct Runtime {
        std::shared_ptr<WalGeneration> generation;
        std::uint64_t wal_bytes = 0;
        std::uint64_t wal_records = 0;
        std::uint64_t physical_records = 0;
        std::uint64_t tombstones = 0;
        std::uint64_t live_value_bytes = 0;
        std::uint64_t live_record_bytes = 0;
        std::uint64_t last_sequence = 0;
        std::uint64_t next_sequence = 1;
        std::uint64_t fdatasync_count = 0;
        bool sequence_exhausted = false;
    };

    struct WriteResult {
        OperationId operation;
        bool existed = false;
    };

    struct Publication {
        RecordLocation location;
        std::uint64_t live_value_bytes = 0;
        std::uint64_t live_record_bytes = 0;
        std::uint64_t wal_bytes = 0;
        std::uint64_t wal_records = 0;
        std::uint64_t physical_records = 0;
        std::uint64_t tombstones = 0;
        std::uint64_t data_end = 0;
        std::uint64_t record_count = 0;
        bool existed = false;
        bool placeholder = false;
    };

    Impl(Bootstrap bootstrap, OpenOptions options)
        : directory_fd_(std::move(bootstrap.storage.directory_fd)),
          lock_fd_(std::move(bootstrap.storage.lock_fd)),
          options_(std::move(options)),
          index_(std::move(bootstrap.recovery.index)),
          generation_(std::move(bootstrap.storage.generation)) {
        runtime_.generation = generation_;
        runtime_.wal_bytes = bootstrap.recovery.wal_bytes;
        runtime_.wal_records = bootstrap.recovery.wal_records;
        runtime_.physical_records = bootstrap.recovery.physical_records;
        runtime_.tombstones = bootstrap.recovery.tombstones;
        runtime_.live_value_bytes = bootstrap.recovery.live_value_bytes;
        runtime_.live_record_bytes = bootstrap.recovery.live_record_bytes;
        runtime_.last_sequence = bootstrap.recovery.last_sequence;
        runtime_.next_sequence = bootstrap.recovery.next_sequence;
        runtime_.sequence_exhausted = bootstrap.recovery.sequence_exhausted;
        refresh_stats_locked();
        stats_.recovered_tail_bytes = bootstrap.recovery.recovered_tail_bytes;
        stats_.recovery_scanned_bytes = bootstrap.recovery.scan_bytes;
        stats_.recovery_latency_ns = bootstrap.recovery.recovery_latency_ns;
    }

    void ensure_readable() const {
        if (poisoned_.load(std::memory_order_acquire) ||
            read_failure_.load(std::memory_order_acquire)) {
            unavailable();
        }
    }

    void ensure_writable() const {
        ensure_readable();
        if (options_.read_only) {
            throw StorageError(ErrorKind::kInvalidArgument, {},
                               "database was opened read-only");
        }
        if (runtime_.sequence_exhausted) {
            throw StorageError(ErrorKind::kSequenceExhausted, {},
                               "WAL sequence is exhausted; compact to start a new generation");
        }
    }

    void mark_read_failure() const noexcept {
        read_failure_.store(true, std::memory_order_release);
    }

    Publication prepare_publication(RecordOperation operation, const std::string& key,
                                    const EncodedRecordParts& encoded) {
        Publication plan;
        SegmentFile& active = *runtime_.generation->active;
        plan.location.segment_id = active.metadata.segment_id;
        plan.location.record_offset = active.metadata.data_end;
        plan.location.record_size = encoded.size();
        plan.location.value_offset =
            checked_add_u64(active.metadata.data_end, kRecordHeaderSize + encoded.key.size(),
                            "record value offset");
        plan.location.value_size = encoded.decoded.value_size;
        plan.location.sequence = encoded.decoded.sequence;
        plan.data_end =
            checked_add_u64(active.metadata.data_end, encoded.size(), "active segment data end");
        static_cast<void>(checked_off_t(plan.data_end, "active segment append"));
        plan.record_count = add_counter(active.metadata.record_count, 1, "active segment records");
        plan.wal_bytes = add_counter(runtime_.wal_bytes, encoded.size(), "WAL bytes");
        plan.wal_records = add_counter(runtime_.wal_records, 1, "WAL logical records");
        plan.physical_records = add_counter(runtime_.physical_records, 1, "WAL physical records");
        plan.tombstones = operation == RecordOperation::kDelete
                              ? add_counter(runtime_.tombstones, 1, "WAL tombstones")
                              : runtime_.tombstones;
        plan.live_value_bytes = runtime_.live_value_bytes;
        plan.live_record_bytes = runtime_.live_record_bytes;

        std::unique_lock lock(state_mutex_);
        const auto existing = index_.find(key);
        if (existing != index_.end()) {
            if (existing->second.sequence == 0U) {
                poisoned_.store(true, std::memory_order_release);
                throw StorageError(ErrorKind::kCorruption, {},
                                   "index contains an uncommitted placeholder");
            }
            plan.existed = true;
            if (plan.live_value_bytes < existing->second.value_size ||
                plan.live_record_bytes < existing->second.record_size) {
                poisoned_.store(true, std::memory_order_release);
                throw StorageError(ErrorKind::kCorruption, {},
                                   "live-byte accounting is inconsistent with the index");
            }
            plan.live_value_bytes -= existing->second.value_size;
            plan.live_record_bytes -= existing->second.record_size;
        }
        if (operation == RecordOperation::kPut) {
            plan.live_value_bytes =
                add_counter(plan.live_value_bytes, encoded.decoded.value_size, "live value bytes");
            plan.live_record_bytes =
                add_counter(plan.live_record_bytes, encoded.size(), "live record bytes");
            if (existing == index_.end()) {
                index_.reserve(checked_add_size(index_.size(), 1, "index publication reserve"));
                plan.placeholder = index_.try_emplace(key, RecordLocation{}).second;
                if (!plan.placeholder) {
                    poisoned_.store(true, std::memory_order_release);
                    throw StorageError(ErrorKind::kCorruption, {},
                                       "failed to reserve index publication slot");
                }
            }
        }
        return plan;
    }

    void rollback_placeholder(const std::string& key, const Publication& plan) noexcept {
        if (!plan.placeholder) {
            return;
        }
        try {
            std::unique_lock lock(state_mutex_);
            index_.erase(key);
        } catch (...) {
            poisoned_.store(true, std::memory_order_release);
        }
    }

    WriteResult write_one(RecordOperation operation, std::string_view key, std::string_view value) {
        std::unique_lock writer_lock(writer_mutex_);
        ensure_writable();
        const std::uint64_t sequence = runtime_.next_sequence;
        EncodedRecordParts encoded = encode_record(operation, key, value, sequence);
        const std::string owned_key(key);
        Publication plan = prepare_publication(operation, owned_key, encoded);

        bool append_attempted = false;
        bool committed = false;
        try {
            if (options_.strict_path_resolution) {
                try {
                    validate_append_target(directory_fd_.get(), *runtime_.generation->active,
                                           runtime_.generation->active->metadata.data_end,
                                           "active WAL segment");
                } catch (...) {
                    mark_read_failure();
                    throw;
                }
            }
            // 写入WAL + fsync（持久化）
            append_attempted = true;
            append_record(runtime_.generation->active->fd.get(), encoded,
                          plan.location.record_offset);
            hit_failpoint(Failpoint::kWriteBeforeFdatasync);
            sync_data(runtime_.generation->active->fd.get(), "commit WAL record");
            hit_failpoint(Failpoint::kWriteAfterFdatasync);

            hit_failpoint(Failpoint::kWriteBeforeIndexApply);
            // 应用索引（原子操作）
            {
                std::unique_lock state_lock(state_mutex_);
                if (operation == RecordOperation::kPut) {
                    const auto entry = index_.find(owned_key);
                    if (entry == index_.end()) {
                        poisoned_.store(true, std::memory_order_release);
                        unavailable();
                    }
                    entry->second = plan.location;
                } else {
                    index_.erase(owned_key);
                }
                SegmentFile& active = *runtime_.generation->active;
                if (active.metadata.record_count == 0U) {
                    active.metadata.first_sequence = sequence;
                }
                active.metadata.data_end = plan.data_end;
                active.metadata.record_count = plan.record_count;
                active.metadata.last_sequence = sequence;
                runtime_.wal_bytes = plan.wal_bytes;
                runtime_.wal_records = plan.wal_records;
                runtime_.physical_records = plan.physical_records;
                runtime_.tombstones = plan.tombstones;
                runtime_.live_value_bytes = plan.live_value_bytes;
                runtime_.live_record_bytes = plan.live_record_bytes;
                runtime_.last_sequence = sequence;
                runtime_.next_sequence = sequence + 1U;
                runtime_.sequence_exhausted =
                    runtime_.next_sequence == std::numeric_limits<std::uint64_t>::max();
                runtime_.fdatasync_count =
                    add_counter(runtime_.fdatasync_count, 1, "fdatasync count");
                refresh_stats_locked();
            }
            committed = true;
            hit_failpoint(Failpoint::kWriteAfterIndexApply);
        } catch (...) {
            if (!committed) {
                rollback_placeholder(owned_key, plan);
            }
            if (append_attempted) {
                poisoned_.store(true, std::memory_order_release);
            }
            throw;
        }
        // 如果segment满了，轮转
        maybe_rotate_active_segment();
        return {{runtime_.generation->database, runtime_.generation->generation, sequence},
                plan.existed};
    }

    // 多条写入 BEGIN + Ops + COMMIT
    OperationId write_batch_impl(const wal_kv::WriteBatch& batch) {
        std::unique_lock writer_lock(writer_mutex_);
        ensure_writable();
        const std::vector<wal_kv::WriteBatch::Entry>& entries = batch.entries();
        if (entries.empty()) {
            invalid("write batch must not be empty");
        }
        if (entries.size() > options_.recovery_limits.max_batch_operations) {
            invalid("write batch exceeds the configured operation limit");
        }

        // Validate every entry before touching the WAL so a bad batch never
        // partially encodes or reserves index state.
        std::uint64_t payload_bytes = 0;
        for (const auto& entry : entries) {
            validate_key(entry.key);
            if (entry.is_delete) {
                if (!entry.value.empty()) {
                    invalid("batch delete must not carry a value");
                }
            } else if (entry.value.size() > kMaxValueBytes) {
                invalid("value exceeds 16 MiB limit");
            }
            std::uint64_t record_size = kRecordHeaderSize + entry.key.size();
            record_size =
                checked_add_u64(record_size, entry.value.size(), "batch record size");
            record_size = checked_add_u64(record_size, kRecordTrailerSize, "batch record size");
            payload_bytes = checked_add_u64(payload_bytes, record_size, "batch payload bytes");
        }
        if (payload_bytes > options_.recovery_limits.max_batch_bytes) {
            invalid("write batch exceeds the configured byte limit");
        }

        // Sequence plan: BEGIN takes the next sequence, operations take the
        // following n sequences and COMMIT takes the final one. The commit
        // sequence is returned as the batch's durable OperationId.
        const std::uint64_t begin_sequence = runtime_.next_sequence;
        const std::uint64_t operation_count = static_cast<std::uint64_t>(entries.size());
        if (begin_sequence >
            std::numeric_limits<std::uint64_t>::max() - (operation_count + 1U)) {
            throw StorageError(ErrorKind::kSequenceExhausted, {},
                               "WAL sequence is exhausted; compact to start a new generation");
        }
        const std::uint64_t commit_sequence = begin_sequence + operation_count + 1U;
        if (commit_sequence == std::numeric_limits<std::uint64_t>::max()) {
            throw StorageError(ErrorKind::kSequenceExhausted, {},
                               "WAL sequence is exhausted; compact to start a new generation");
        }

        // Encode BEGIN, every operation and COMMIT up front. Per-record
        // checksums are accumulated into one batch checksum stored on COMMIT.
        std::vector<EncodedRecordParts> records;
        records.reserve(entries.size() + 2U);
        records.push_back(encode_record(RecordOperation::kBatchBegin, {}, {}, begin_sequence,
                                        begin_sequence, 0U,
                                        static_cast<std::uint32_t>(entries.size()),
                                        payload_bytes));
        Crc32c batch_checksum;
        std::vector<std::uint64_t> op_offsets;
        op_offsets.reserve(entries.size());
        std::uint64_t next_offset =
            checked_add_u64(runtime_.generation->active->metadata.data_end,
                            records.back().size(), "batch begin offset");
        for (std::size_t index = 0; index < entries.size(); ++index) {
            const auto& entry = entries[index];
            const RecordOperation operation =
                entry.is_delete ? RecordOperation::kDelete : RecordOperation::kPut;
            EncodedRecordParts encoded = encode_record(
                operation, entry.key, entry.value,
                checked_add_u64(begin_sequence, index + 1U, "batch operation sequence"),
                begin_sequence, static_cast<std::uint32_t>(index),
                static_cast<std::uint32_t>(entries.size()), payload_bytes);
            encoded.update_batch_checksum(batch_checksum);
            op_offsets.push_back(next_offset);
            next_offset = checked_add_u64(next_offset, encoded.size(), "batch operation offset");
            records.push_back(std::move(encoded));
        }
        records.push_back(encode_record(RecordOperation::kBatchCommit, {}, {}, commit_sequence,
                                        begin_sequence,
                                        static_cast<std::uint32_t>(entries.size()),
                                        static_cast<std::uint32_t>(entries.size()),
                                        payload_bytes, batch_checksum.finish()));

        BatchPublication plan;
        plan_batch_publication(plan, entries, records, op_offsets, begin_sequence);

        bool append_attempted = false;
        bool committed = false;
        try {
            if (options_.strict_path_resolution) {
                try {
                    validate_append_target(directory_fd_.get(), *runtime_.generation->active,
                                           runtime_.generation->active->metadata.data_end,
                                           "active WAL segment");
                } catch (...) {
                    mark_read_failure();
                    throw;
                }
            }
            SegmentFile& active = *runtime_.generation->active;
            std::uint64_t append_offset = active.metadata.data_end;
            append_attempted = true;
            for (std::size_t index = 0; index < records.size(); ++index) {
                append_record(active.fd.get(), records[index], append_offset);
                append_offset =
                    checked_add_u64(append_offset, records[index].size(), "batch append");
                if (index == 0U) {
                    hit_failpoint(Failpoint::kBatchAfterBegin);
                } else if (index + 1U < records.size()) {
                    hit_failpoint(Failpoint::kBatchAfterOpRecord);
                }
            }
            hit_failpoint(Failpoint::kBatchBeforeFdatasync);
            sync_data(active.fd.get(), "commit WAL batch");
            hit_failpoint(Failpoint::kBatchAfterFdatasync);

            hit_failpoint(Failpoint::kBatchBeforeIndexApply);
            {
                std::unique_lock state_lock(state_mutex_);
                for (const auto& touch : plan.touches) {
                    if (touch.final_put) {
                        index_[touch.key] = touch.final_location;
                    } else {
                        index_.erase(touch.key);
                    }
                }
                SegmentFile& active_segment = *runtime_.generation->active;
                if (active_segment.metadata.record_count == 0U) {
                    // The manifest/footer first_sequence is the first applied
                    // operation, not the BEGIN marker, matching what recovery
                    // derives from the scanned logical records.
                    active_segment.metadata.first_sequence = begin_sequence + 1U;
                }
                active_segment.metadata.data_end = plan.data_end;
                active_segment.metadata.record_count = plan.record_count;
                active_segment.metadata.last_sequence = commit_sequence;
                runtime_.wal_bytes = plan.wal_bytes;
                runtime_.wal_records = plan.wal_records;
                runtime_.physical_records = plan.physical_records;
                runtime_.tombstones = plan.tombstones;
                runtime_.live_value_bytes = plan.live_value_bytes;
                runtime_.live_record_bytes = plan.live_record_bytes;
                runtime_.last_sequence = commit_sequence;
                runtime_.next_sequence = commit_sequence + 1U;
                runtime_.sequence_exhausted =
                    runtime_.next_sequence == std::numeric_limits<std::uint64_t>::max();
                runtime_.fdatasync_count =
                    add_counter(runtime_.fdatasync_count, 1, "batch fdatasync count");
                refresh_stats_locked();
            }
            committed = true;
            hit_failpoint(Failpoint::kBatchAfterIndexApply);
        } catch (...) {
            if (!committed) {
                rollback_batch_placeholders(plan);
            }
            if (append_attempted) {
                poisoned_.store(true, std::memory_order_release);
            }
            throw;
        }
        maybe_rotate_active_segment();
        return {runtime_.generation->database, runtime_.generation->generation,
                commit_sequence};
    }

    void plan_batch_publication(
        BatchPublication& plan,
        const std::vector<wal_kv::WriteBatch::Entry>& entries,
        const std::vector<EncodedRecordParts>& records,
        const std::vector<std::uint64_t>& op_offsets, std::uint64_t begin_sequence) {
        std::unordered_map<std::string, std::size_t> touch_index;
        std::uint64_t old_value_bytes = 0;
        std::uint64_t old_record_bytes = 0;
        std::uint64_t new_value_bytes = 0;
        std::uint64_t new_record_bytes = 0;
        std::uint64_t delete_count = 0;
        std::uint64_t total_bytes = 0;
        for (const auto& record : records) {
            total_bytes = checked_add_u64(total_bytes, record.size(), "batch total bytes");
        }
        const SegmentFile& active = *runtime_.generation->active;
        plan.data_end = checked_add_u64(active.metadata.data_end, total_bytes, "batch data end");
        static_cast<void>(checked_off_t(plan.data_end, "batch append"));
        // Segment metadata counts logical records (the applied operations);
        // BEGIN/COMMIT markers are physical framing and never appear in the
        // manifest/footer record_count that sealed-segment recovery verifies.
        plan.record_count =
            add_counter(active.metadata.record_count, entries.size(), "batch segment records");
        plan.wal_bytes = add_counter(runtime_.wal_bytes, total_bytes, "batch WAL bytes");
        plan.wal_records =
            add_counter(runtime_.wal_records, entries.size(), "batch logical records");
        plan.physical_records =
            add_counter(runtime_.physical_records, records.size(), "batch physical records");

        try {
            {
                std::unique_lock state_lock(state_mutex_);
                for (std::size_t index = 0; index < entries.size(); ++index) {
                    const auto& entry = entries[index];
                    const auto found = touch_index.find(entry.key);
                    std::size_t touch_index_value = 0;
                    if (found == touch_index.end()) {
                        touch_index_value = plan.touches.size();
                        BatchTouch item;
                        item.key = entry.key;
                        const auto existing = index_.find(entry.key);
                        if (existing != index_.end()) {
                            if (existing->second.sequence == 0U) {
                                poisoned_.store(true, std::memory_order_release);
                                throw StorageError(ErrorKind::kCorruption, {},
                                                   "index contains an uncommitted placeholder");
                            }
                            item.existed = true;
                            item.committed = existing->second;
                            old_value_bytes = checked_add_u64(old_value_bytes,
                                                              existing->second.value_size,
                                                              "batch old value bytes");
                            old_record_bytes = checked_add_u64(old_record_bytes,
                                                               existing->second.record_size,
                                                               "batch old record bytes");
                        }
                        touch_index.emplace(entry.key, touch_index_value);
                        plan.touches.push_back(std::move(item));
                    } else {
                        touch_index_value = found->second;
                    }

                    // Reserve a placeholder before any file I/O so the apply
                    // phase after fdatasync cannot allocate and therefore
                    // cannot fail.
                    BatchTouch& item = plan.touches[touch_index_value];
                    if (!entry.is_delete) {
                        if (!item.placeholder && !item.existed) {
                            const bool inserted =
                                index_.try_emplace(entry.key, RecordLocation{}).second;
                            if (!inserted) {
                                poisoned_.store(true, std::memory_order_release);
                                throw StorageError(ErrorKind::kCorruption, {},
                                                   "failed to reserve batch index slot");
                            }
                            item.placeholder = true;
                            plan.placeholders.push_back(entry.key);
                        }
                        RecordLocation location;
                        location.segment_id = active.metadata.segment_id;
                        location.record_offset = op_offsets[index];
                        location.record_size = records[index + 1U].size();
                        location.value_offset = checked_add_u64(
                            op_offsets[index], kRecordHeaderSize + entry.key.size(),
                            "batch value offset");
                        location.value_size = records[index + 1U].decoded.value_size;
                        location.sequence =
                            checked_add_u64(begin_sequence, index + 1U, "batch op sequence");
                        item.final_put = true;
                        item.final_location = location;
                    } else {
                        item.final_put = false;
                        delete_count = add_counter(delete_count, 1, "batch tombstones");
                    }
                }

                index_.reserve(checked_add_size(index_.size(), plan.touches.size(),
                                                "batch index reserve"));
                for (const auto& touch : plan.touches) {
                    if (!touch.final_put) {
                        continue;
                    }
                    new_value_bytes = checked_add_u64(new_value_bytes,
                                                      touch.final_location.value_size,
                                                      "batch new value bytes");
                    new_record_bytes = checked_add_u64(new_record_bytes,
                                                       touch.final_location.record_size,
                                                       "batch new record bytes");
                }
                if (runtime_.live_value_bytes < old_value_bytes ||
                    runtime_.live_record_bytes < old_record_bytes) {
                    poisoned_.store(true, std::memory_order_release);
                    throw StorageError(ErrorKind::kCorruption, {},
                                       "live-byte accounting is inconsistent with the index");
                }
                plan.live_value_bytes =
                    checked_add_u64(runtime_.live_value_bytes - old_value_bytes,
                                    new_value_bytes, "batch live value bytes");
                plan.live_record_bytes =
                    checked_add_u64(runtime_.live_record_bytes - old_record_bytes,
                                    new_record_bytes, "batch live record bytes");
                plan.tombstones =
                    add_counter(runtime_.tombstones, delete_count, "batch tombstones");
            }
        } catch (...) {
            // Planning may have reserved placeholders before failing (for
            // example on allocation failure); remove them so the index never
            // keeps uncommitted slots the writer would later poison on.
            rollback_batch_placeholders(plan);
            throw;
        }
    }

    void rollback_batch_placeholders(const BatchPublication& plan) noexcept {
        if (plan.placeholders.empty()) {
            return;
        }
        try {
            std::unique_lock state_lock(state_mutex_);
            for (const std::string& key : plan.placeholders) {
                index_.erase(key);
            }
        } catch (...) {
            poisoned_.store(true, std::memory_order_release);
        }
    }

    // 当当前WAL段写满时，自动切换到新段，类似于日志文件的"滚动"机制
    /**
    @brief 为什么要轮转？
    目的	说明
    控制文件大小	防止单个WAL文件无限增长
    加速恢复	崩溃恢复时只需扫描最新段，而不是整个数据库
    支持并发	封存段可被读取，同时新段继续写入
    便于归档	封存段可独立备份或删除
    空间回收	配合compaction删除过期段
    */
    void maybe_rotate_active_segment() {
        if (options_.max_segment_bytes == 0U) {
            return;
        }
        SegmentFile& active = *runtime_.generation->active;
        if (active.metadata.data_end < options_.max_segment_bytes) {
            return;
        }

        std::uint64_t maximum_id = 0;
        for (const auto& segment : runtime_.generation->segments) {
            maximum_id = std::max(maximum_id, segment->metadata.segment_id);
        }
        const std::uint64_t new_segment_id =
            checked_add_u64(maximum_id, 1, "rotation segment id");
        const std::uint64_t new_revision = checked_add_u64(
            runtime_.generation->manifest_revision, 1, "rotation manifest revision");
        const std::string new_segment_name =
            segment_file_name(runtime_.generation->generation, new_segment_id);

        // 之前崩溃可能遗留下未发布的segment/manifest
        remove_unpublished_revision_files(directory_fd_.get(), new_revision);
        remove_unpublished_storage_file(directory_fd_.get(), new_segment_name);

        std::shared_ptr<SegmentFile> next;
        bool manifest_published = false;
        try {
            // 1) Seal the full active segment with its footer. A crash before
            // the manifest publish is repaired by recovery, which truncates
            // the unpublished footer and removes the orphaned segment file.
            // 1. 封存旧段
            seal_segment(runtime_.generation->database, runtime_.generation->generation, active);
            hit_failpoint(Failpoint::kRotateAfterFooterSync);

            // 2. 创建新段
            next = create_segment(
                directory_fd_.get(),
                {runtime_.generation->database, runtime_.generation->generation,
                 new_segment_id, new_revision, runtime_.generation->feature_flags});
            sync_data(next->fd.get(), "stabilize rotated active segment");
            {
                std::unique_lock state_lock(state_mutex_);
                runtime_.generation->segments.push_back(next);
                runtime_.generation->by_id.emplace(new_segment_id, next);
                runtime_.generation->active = next;
                runtime_.generation->manifest_revision = new_revision;
            }

            // 3. 发布新清单
            const Manifest manifest = manifest_for_generation(*runtime_.generation);
            publish_manifest(directory_fd_.get(), manifest);
            manifest_published = true;
            hit_failpoint(Failpoint::kRotateAfterManifestPublish);

            runtime_.wal_bytes =
                checked_add_u64(runtime_.wal_bytes, kSegmentHeaderSize, "rotation WAL bytes");
            runtime_.fdatasync_count =
                add_counter(runtime_.fdatasync_count, 1, "rotation fdatasync count");
            {
                std::unique_lock state_lock(state_mutex_);
                refresh_stats_locked();
            }
        } catch (...) {
            if (!manifest_published && next) {
                remove_storage_file_noexcept(directory_fd_.get(), next->name);
            }
            poisoned_.store(true, std::memory_order_release);
            throw;
        }
    }

    void refresh_stats_locked() {
        stats_.live_keys = index_.size();
        stats_.wal_records = runtime_.wal_records;
        stats_.physical_records = runtime_.physical_records;
        stats_.tombstones = runtime_.tombstones;
        stats_.wal_bytes = runtime_.wal_bytes;
        stats_.live_value_bytes = runtime_.live_value_bytes;
        stats_.reclaimable_bytes = runtime_.wal_bytes >= runtime_.live_record_bytes
                                       ? runtime_.wal_bytes - runtime_.live_record_bytes
                                       : 0U;
        stats_.last_sequence = runtime_.last_sequence;
        stats_.fdatasync_count = runtime_.fdatasync_count;
        stats_.generation = runtime_.generation->generation;
        stats_.segment_count = runtime_.generation->segments.size();
        stats_.sealed_segment_count = static_cast<std::uint64_t>(std::count_if(
            runtime_.generation->segments.begin(), runtime_.generation->segments.end(),
            [](const auto& segment) { return segment->metadata.sealed; }));
    }

    UniqueFd directory_fd_;
    UniqueFd lock_fd_;
    OpenOptions options_;

    mutable std::shared_mutex state_mutex_;
    Index index_;
    std::shared_ptr<WalGeneration> generation_;
    Stats stats_;
    mutable std::atomic<bool> read_failure_{false};
    std::atomic<bool> poisoned_{false};

    std::mutex writer_mutex_;
    std::mutex compaction_mutex_;
    Runtime runtime_;
};

DatabaseEngine::DatabaseEngine(const std::filesystem::path& path, OpenOptions options)
    : impl_(std::make_unique<Impl>(path, std::move(options))) {}

DatabaseEngine::~DatabaseEngine() noexcept = default;

std::optional<std::string> DatabaseEngine::get(std::string_view key) const {
    return impl_->get(key);
}

OperationId DatabaseEngine::put(std::string_view key, std::string_view value) {
    return impl_->put(key, value);
}

OperationId DatabaseEngine::write_batch(const wal_kv::WriteBatch& batch) {
    return impl_->write_batch(batch);
}

EraseResult DatabaseEngine::erase(std::string_view key) {
    return impl_->erase(key);
}

void DatabaseEngine::compact() {
    impl_->compact();
}

DatabaseIdentity DatabaseEngine::identity() const {
    return impl_->identity();
}

Stats DatabaseEngine::stats() const {
    return impl_->stats();
}

}  // namespace wal_kv::detail
