#pragma once

#include "file_io.hpp"
#include "storage_format_v2.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace wal_kv::detail::v2 {

struct FileIdentity {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
};

struct SegmentFile {
    UniqueFd fd;
    std::string name;
    FileIdentity identity;
    ManifestSegment metadata;
};

struct WalGeneration {
    DatabaseUuid database;
    std::uint64_t generation = 0;
    std::uint64_t manifest_revision = 0;
    std::uint32_t feature_flags = kDefaultFeatureFlags;
    std::vector<std::shared_ptr<SegmentFile>> segments;
    std::unordered_map<std::uint64_t, std::shared_ptr<SegmentFile>> by_id;
    std::shared_ptr<SegmentFile> active;

    [[nodiscard]] std::shared_ptr<SegmentFile> segment(std::uint64_t segment_id) const {
        const auto entry = by_id.find(segment_id);
        return entry == by_id.end() ? nullptr : entry->second;
    }
};

struct RecordLocationV2 {
    std::uint64_t segment_id = 0;
    std::uint64_t record_offset = 0;
    std::uint32_t record_size = 0;
    std::uint64_t value_offset = 0;
    std::uint32_t value_size = 0;
    std::uint64_t sequence = 0;
};

using IndexV2 = std::unordered_map<std::string, RecordLocationV2>;

}  // namespace wal_kv::detail::v2
