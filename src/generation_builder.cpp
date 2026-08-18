#include "generation_builder.hpp"

#include "checked_arithmetic.hpp"
#include "file_io.hpp"
#include "record_io.hpp"
#include "storage.hpp"
#include "wal_kv/error.hpp"

#include <limits>
#include <string>
#include <utility>

/**
// 压缩时使用
GenerationBuilder builder(fd, db_uuid, 2, 1);

// 添加3个有效键值对
builder.put("alpha", "one");   // sequence=1
builder.put("beta", "two");    // sequence=2
builder.put("gamma", "three"); // sequence=3

BuiltGeneration result = builder.finish();

// result 包含：
// - generation: Generation 2
// - index: {alpha→位置, beta→位置, gamma→位置}
// - wal_bytes: 总字节数
// - live_value_bytes: "one"+"two"+"three" 的大小
// - last_sequence: 3
 */

namespace wal_kv::detail {

GenerationBuilder::GenerationBuilder(int directory_fd, DatabaseUuid database,
                                     std::uint64_t generation, std::uint64_t manifest_revision,
                                     std::uint32_t feature_flags) : directory_fd_(directory_fd) 
{
    if (generation == 0U || manifest_revision == 0U) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "invalid generation builder configuration");
    }
    // 创建 WalGeneration 对象
    built_.generation = std::make_shared<WalGeneration>();
    built_.generation->database = database;
    built_.generation->generation = generation;
    built_.generation->manifest_revision = manifest_revision;
    built_.generation->feature_flags = feature_flags;
    constexpr std::uint64_t kSegmentId = 1;
    remove_unpublished_storage_file(directory_fd_,
                                    segment_file_name(built_.generation->generation, kSegmentId));
    try {
        active_ = create_segment(
            directory_fd_, {database, generation, kSegmentId, manifest_revision, feature_flags});
        built_.generation->segments.push_back(active_);
        built_.generation->by_id.emplace(kSegmentId, active_);
        built_.generation->active = active_;
    } catch (...) {
        if (active_) {
            remove_storage_file_noexcept(directory_fd_, active_->name);
        }
        throw;
    }
    built_.wal_bytes =
        checked_add_u64(built_.wal_bytes, kSegmentHeaderSize, "generation builder WAL bytes");
}

GenerationBuilder::~GenerationBuilder() noexcept {
    if (!released_ && active_) {
        remove_storage_file_noexcept(directory_fd_, active_->name);
    }
}

std::uint64_t GenerationBuilder::append_record_parts(EncodedRecordParts& encoded) 
{
    const std::uint64_t offset = active_->metadata.data_end;
    append_record(active_->fd.get(), encoded, offset);
    if (active_->metadata.record_count == 0U) {
        active_->metadata.first_sequence = encoded.decoded.sequence;
    }
    active_->metadata.data_end =
        checked_add_u64(active_->metadata.data_end, encoded.size(), "generation builder data end");
    active_->metadata.record_count =
        checked_add_u64(active_->metadata.record_count, 1, "generation builder records");
    active_->metadata.last_sequence = encoded.decoded.sequence;
    built_.wal_bytes =
        checked_add_u64(built_.wal_bytes, encoded.size(), "generation builder WAL bytes");
    built_.wal_records =
        checked_add_u64(built_.wal_records, 1, "generation builder logical records");
    built_.physical_records =
        checked_add_u64(built_.physical_records, 1, "generation builder physical records");
    built_.last_sequence = encoded.decoded.sequence;
    return offset;  // 返回记录在段中的偏移量
}

void GenerationBuilder::put(std::string_view key, std::string_view value) {
    // Sequence号耗尽检查
    if (next_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
        throw StorageError(ErrorKind::kSequenceExhausted, {},
                           "generation builder sequence is exhausted");
    }
    // 编码记录（使用当前 sequence）
    EncodedRecordParts encoded = encode_record(RecordOperation::kPut, key, value, next_sequence_);
    // 追加到文件
    const std::uint64_t offset = append_record_parts(encoded);
    // 处理索引：如果key已存在，减去旧值的大小
    std::string owned_key(key);
    const auto existing = built_.index.find(owned_key);
    if (existing != built_.index.end()) {
        built_.live_value_bytes -= existing->second.value_size;
        built_.live_record_bytes -= existing->second.record_size;
    }
    // 创建 RecordLocation（记录在段中的位置）
    RecordLocation location;
    location.segment_id = active_->metadata.segment_id;
    location.record_offset = offset;
    location.record_size = encoded.size();
    location.value_offset = checked_add_u64(offset, kRecordHeaderSize + encoded.key.size(),
                                            "generation builder value offset");
    location.value_size = encoded.decoded.value_size;
    location.sequence = next_sequence_;
    built_.index.insert_or_assign(std::move(owned_key), location);
    built_.live_value_bytes = checked_add_u64(built_.live_value_bytes, value.size(),
                                              "generation builder live value bytes");
    built_.live_record_bytes = checked_add_u64(built_.live_record_bytes, encoded.size(),
                                               "generation builder live record bytes");
    ++next_sequence_;   // 下一个 sequence
}

BuiltGeneration GenerationBuilder::finish() {
    if (released_) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "generation builder was already finished");
    }
    sync_data(active_->fd.get(), "stabilize generation active segment");
    built_.wal_syncs = checked_add_u64(built_.wal_syncs, 1, "generation builder WAL syncs");
    released_ = true;
    return std::move(built_);
}

}  // namespace wal_kv::detail
