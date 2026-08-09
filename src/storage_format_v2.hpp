#pragma once

#include "crc32c.hpp"
#include "file_io.hpp"
#include "wal_kv/operation_id.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wal_kv::detail::v2 {

inline constexpr std::uint16_t kFormatVersion = 2;
inline constexpr std::size_t kSegmentHeaderSize = 64;
inline constexpr std::size_t kSegmentFooterSize = 80;
inline constexpr std::size_t kRecordHeaderSize = 64;
inline constexpr std::size_t kRecordTrailerSize = 8;
inline constexpr std::size_t kCurrentSize = 40;
inline constexpr std::size_t kManifestHeaderSize = 64;
inline constexpr std::size_t kManifestEntrySize = 48;
inline constexpr std::size_t kManifestTrailerSize = 8;
inline constexpr std::size_t kMaximumManifestBytes = 64U * 1024U * 1024U;
inline constexpr std::size_t kMaxKeyBytes = 64U * 1024U;
inline constexpr std::size_t kMaxValueBytes = 16U * 1024U * 1024U;
inline constexpr std::size_t kMaxRecordBytes =
    kRecordHeaderSize + kMaxKeyBytes + kMaxValueBytes + kRecordTrailerSize;
inline constexpr std::uint32_t kFeatureAtomicBatchRecords = 1U << 0U;
inline constexpr std::uint32_t kSupportedFeatureFlags = kFeatureAtomicBatchRecords;
inline constexpr std::uint32_t kRequiredFeatureFlags = kFeatureAtomicBatchRecords;
inline constexpr std::uint32_t kDefaultFeatureFlags = kRequiredFeatureFlags;
inline constexpr char kCurrentFileName[] = "CURRENT";
inline constexpr char kCurrentTemporaryFileName[] = "CURRENT.tmp";
inline constexpr char kLockFileName[] = "LOCK";

enum class RecordOperation : std::uint8_t {
    kPut = 1,
    kDelete = 2,
    kBatchBegin = 3,
    kBatchCommit = 4,
};

struct SegmentHeader {
    DatabaseUuid database;
    std::uint64_t generation = 0;
    std::uint64_t segment_id = 0;
    std::uint64_t created_manifest_revision = 0;
    std::uint32_t feature_flags = kDefaultFeatureFlags;
};

struct SegmentFooter {
    DatabaseUuid database;
    std::uint64_t generation = 0;
    std::uint64_t segment_id = 0;
    std::uint64_t data_end = 0;
    std::uint64_t record_count = 0;
    std::uint64_t last_sequence = 0;
};

struct ManifestSegment {
    std::uint64_t segment_id = 0;
    std::uint64_t data_end = kSegmentHeaderSize;
    std::uint64_t first_sequence = 0;
    std::uint64_t last_sequence = 0;
    std::uint64_t record_count = 0;
    bool sealed = false;
};

struct Manifest {
    DatabaseUuid database;
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;
    std::uint64_t active_segment_id = 0;
    std::uint64_t next_segment_id = 1;
    std::uint32_t feature_flags = kDefaultFeatureFlags;
    std::vector<ManifestSegment> segments;
};

struct CurrentPointer {
    DatabaseUuid database;
    std::uint64_t manifest_revision = 0;
    std::uint32_t feature_flags = kDefaultFeatureFlags;
};

struct RecordHeader {
    std::uint32_t record_size = 0;
    std::uint32_t key_size = 0;
    std::uint32_t value_size = 0;
    RecordOperation operation = RecordOperation::kPut;
    std::uint64_t sequence = 0;
    std::uint64_t batch_id = 0;
    std::uint32_t batch_ordinal = 0;
    std::uint32_t batch_operation_count = 0;
    std::uint64_t batch_payload_bytes = 0;
    std::uint32_t batch_crc32c = 0;
};

struct EncodedRecordParts {
    std::array<std::byte, kRecordHeaderSize> header{};
    std::string_view key;
    std::string_view value;
    std::array<std::byte, kRecordTrailerSize> trailer{};
    RecordHeader decoded;

    [[nodiscard]] std::uint32_t size() const noexcept { return decoded.record_size; }
    [[nodiscard]] std::array<IoSlice, 4> slices() const noexcept;
    void update_batch_checksum(Crc32c& checksum) const noexcept;
};

[[nodiscard]] DatabaseUuid generate_database_uuid();
[[nodiscard]] std::string segment_file_name(std::uint64_t generation, std::uint64_t segment_id);
[[nodiscard]] std::string manifest_file_name(std::uint64_t revision);

[[nodiscard]] std::array<std::byte, kSegmentHeaderSize> encode_segment_header(
    const SegmentHeader& header);
[[nodiscard]] SegmentHeader decode_segment_header(
    const std::array<std::byte, kSegmentHeaderSize>& bytes, std::string_view context);

[[nodiscard]] std::array<std::byte, kSegmentFooterSize> encode_segment_footer(
    const SegmentFooter& footer);
[[nodiscard]] SegmentFooter decode_segment_footer(
    const std::array<std::byte, kSegmentFooterSize>& bytes, std::string_view context);

[[nodiscard]] std::vector<std::byte> encode_manifest(const Manifest& manifest);
[[nodiscard]] Manifest decode_manifest(const std::vector<std::byte>& bytes,
                                       std::string_view context);

[[nodiscard]] std::array<std::byte, kCurrentSize> encode_current(const CurrentPointer& current);
[[nodiscard]] CurrentPointer decode_current(const std::array<std::byte, kCurrentSize>& bytes,
                                            std::string_view context);

[[nodiscard]] EncodedRecordParts encode_record(RecordOperation operation, std::string_view key,
                                               std::string_view value, std::uint64_t sequence,
                                               std::uint64_t batch_id = 0,
                                               std::uint32_t batch_ordinal = 0,
                                               std::uint32_t batch_operation_count = 0,
                                               std::uint64_t batch_payload_bytes = 0,
                                               std::uint32_t batch_crc32c = 0);
[[nodiscard]] RecordHeader decode_record_header(
    const std::array<std::byte, kRecordHeaderSize>& bytes, std::uint64_t offset);

}  // namespace wal_kv::detail::v2
