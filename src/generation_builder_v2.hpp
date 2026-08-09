#pragma once

#include "wal_generation_v2.hpp"

#include <cstdint>
#include <memory>
#include <string_view>

namespace wal_kv::detail::v2 {

struct BuiltGeneration {
    std::shared_ptr<WalGeneration> generation;
    IndexV2 index;
    std::uint64_t wal_bytes = 0;
    std::uint64_t wal_records = 0;
    std::uint64_t physical_records = 0;
    std::uint64_t live_value_bytes = 0;
    std::uint64_t live_record_bytes = 0;
    std::uint64_t last_sequence = 0;
    std::uint64_t wal_syncs = 0;
};

class GenerationBuilder final {
public:
    GenerationBuilder(int directory_fd, DatabaseUuid database, std::uint64_t generation,
                      std::uint64_t manifest_revision,
                      std::uint32_t feature_flags = kDefaultFeatureFlags);
    ~GenerationBuilder() noexcept;

    GenerationBuilder(const GenerationBuilder&) = delete;
    GenerationBuilder& operator=(const GenerationBuilder&) = delete;

    void put(std::string_view key, std::string_view value);
    [[nodiscard]] BuiltGeneration finish();

private:
    [[nodiscard]] std::uint64_t append_record_parts(EncodedRecordParts& encoded);

    int directory_fd_;
    std::uint64_t next_sequence_ = 1;
    BuiltGeneration built_;
    std::shared_ptr<SegmentFile> active_;
    bool released_ = false;
};

}  // namespace wal_kv::detail::v2
