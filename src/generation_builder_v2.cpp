#include "generation_builder_v2.hpp"

#include "checked_arithmetic.hpp"
#include "file_io.hpp"
#include "record_io_v2.hpp"
#include "storage_v2.hpp"
#include "wal_kv/error.hpp"

#include <limits>
#include <string>
#include <utility>

namespace wal_kv::detail::v2 {

GenerationBuilder::GenerationBuilder(int directory_fd, DatabaseUuid database,
                                     std::uint64_t generation, std::uint64_t manifest_revision,
                                     std::uint32_t feature_flags)
    : directory_fd_(directory_fd) {
    if (generation == 0U || manifest_revision == 0U) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "invalid generation builder configuration");
    }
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

std::uint64_t GenerationBuilder::append_record_parts(EncodedRecordParts& encoded) {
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
    return offset;
}

void GenerationBuilder::put(std::string_view key, std::string_view value) {
    if (next_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
        throw StorageError(ErrorKind::kSequenceExhausted, {},
                           "generation builder sequence is exhausted");
    }
    EncodedRecordParts encoded = encode_record(RecordOperation::kPut, key, value, next_sequence_);
    const std::uint64_t offset = append_record_parts(encoded);
    std::string owned_key(key);
    const auto existing = built_.index.find(owned_key);
    if (existing != built_.index.end()) {
        built_.live_value_bytes -= existing->second.value_size;
        built_.live_record_bytes -= existing->second.record_size;
    }
    RecordLocationV2 location;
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
    ++next_sequence_;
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

}  // namespace wal_kv::detail::v2
