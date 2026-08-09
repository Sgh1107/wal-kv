#include "storage_format_v2.hpp"

#include "checked_arithmetic.hpp"
#include "endian.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <sys/random.h>

namespace wal_kv::detail::v2 {
namespace {

constexpr char kSegmentMagic[4] = {'W', 'K', 'S', '2'};
constexpr char kFooterMagic[4] = {'W', 'K', 'F', '2'};
constexpr char kRecordMagic[4] = {'W', 'K', 'R', '2'};
constexpr char kRecordTrailerMagic[4] = {'E', 'N', 'D', '2'};
constexpr char kManifestMagic[4] = {'W', 'K', 'M', '2'};
constexpr char kManifestTrailerMagic[4] = {'M', 'E', 'N', 'D'};
constexpr char kCurrentMagic[4] = {'W', 'K', 'C', '2'};

template <std::size_t Size>
void append_magic(std::vector<std::byte>& output, const char (&magic)[Size]) {
    for (const char byte : magic) {
        output.push_back(static_cast<std::byte>(byte));
    }
}

template <std::size_t Size>
void store_magic(std::array<std::byte, Size>& output, std::size_t offset, const char (&magic)[4]) {
    for (std::size_t index = 0; index < 4U; ++index) {
        output[offset + index] = static_cast<std::byte>(magic[index]);
    }
}

template <std::size_t Size>
bool matches_magic(const std::array<std::byte, Size>& bytes, std::size_t offset,
                   const char (&magic)[4]) noexcept {
    for (std::size_t index = 0; index < 4U; ++index) {
        if (bytes[offset + index] != static_cast<std::byte>(magic[index])) {
            return false;
        }
    }
    return true;
}

bool matches_magic(const std::byte* bytes, const char (&magic)[4]) noexcept {
    for (std::size_t index = 0; index < 4U; ++index) {
        if (bytes[index] != static_cast<std::byte>(magic[index])) {
            return false;
        }
    }
    return true;
}

template <std::size_t Size>
void store_u16(std::array<std::byte, Size>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xffU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 8U) & 0xffU);
}

template <std::size_t Size>
void store_u32(std::array<std::byte, Size>& bytes, std::size_t offset, std::uint32_t value) {
    for (unsigned index = 0; index < 4U; ++index) {
        bytes[offset + index] = static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
    }
}

template <std::size_t Size>
void store_u64(std::array<std::byte, Size>& bytes, std::size_t offset, std::uint64_t value) {
    for (unsigned index = 0; index < 8U; ++index) {
        bytes[offset + index] = static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
    }
}

template <std::size_t Size>
void store_uuid(std::array<std::byte, Size>& bytes, std::size_t offset, const DatabaseUuid& uuid) {
    for (std::size_t index = 0; index < uuid.bytes.size(); ++index) {
        bytes[offset + index] = static_cast<std::byte>(uuid.bytes[index]);
    }
}

DatabaseUuid load_uuid(const std::byte* bytes) {
    DatabaseUuid uuid;
    for (std::size_t index = 0; index < uuid.bytes.size(); ++index) {
        uuid.bytes[index] = std::to_integer<std::uint8_t>(bytes[index]);
    }
    return uuid;
}

[[noreturn]] void corruption(std::string_view context, const std::string& message) {
    throw StorageError(ErrorKind::kCorruption, {}, std::string(context) + ": " + message);
}

void require_crc(const std::byte* bytes, std::size_t protected_size, std::uint32_t stored,
                 std::string_view context) {
    if (crc32c(bytes, protected_size) != stored) {
        corruption(context, "CRC32C mismatch");
    }
}

void validate_uuid(const DatabaseUuid& uuid, std::string_view context) {
    const bool all_zero = std::all_of(uuid.bytes.begin(), uuid.bytes.end(),
                                      [](std::uint8_t byte) { return byte == 0U; });
    if (all_zero) {
        corruption(context, "database UUID is zero");
    }
}

bool uuid_is_zero(const DatabaseUuid& uuid) noexcept {
    return std::all_of(uuid.bytes.begin(), uuid.bytes.end(),
                       [](std::uint8_t byte) { return byte == 0U; });
}

void validate_feature_flags_for_write(std::uint32_t flags, std::string_view context) {
    if ((flags & kRequiredFeatureFlags) != kRequiredFeatureFlags ||
        (flags & ~kSupportedFeatureFlags) != 0U) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           std::string(context) + ": unsupported feature flags");
    }
}

void validate_feature_flags_for_read(std::uint32_t flags, std::string_view context) {
    if ((flags & kRequiredFeatureFlags) != kRequiredFeatureFlags) {
        throw StorageError(
            ErrorKind::kUnsupportedFormat, {},
            std::string(context) + ": required atomic-batch feature flag is missing");
    }
    if ((flags & ~kSupportedFeatureFlags) != 0U) {
        throw StorageError(ErrorKind::kUnsupportedFormat, {},
                           std::string(context) + ": unknown required feature flags");
    }
}

std::uint32_t checked_record_size(std::size_t key_size, std::size_t value_size) {
    std::size_t size = checked_add_size(kRecordHeaderSize, key_size, "v2 record size");
    size = checked_add_size(size, value_size, "v2 record size");
    size = checked_add_size(size, kRecordTrailerSize, "v2 record size");
    if (size > kMaxRecordBytes || size > std::numeric_limits<std::uint32_t>::max()) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "v2 record exceeds format limit");
    }
    return static_cast<std::uint32_t>(size);
}

}  // namespace

std::array<IoSlice, 4> EncodedRecordParts::slices() const noexcept {
    return {{{header.data(), header.size()},
             {key.data(), key.size()},
             {value.data(), value.size()},
             {trailer.data(), trailer.size()}}};
}

void EncodedRecordParts::update_batch_checksum(Crc32c& checksum) const noexcept {
    checksum.update(header.data(), header.size());
    checksum.update(key.data(), key.size());
    checksum.update(value.data(), value.size());
    checksum.update(trailer.data(), trailer.size());
}

DatabaseUuid generate_database_uuid() {
    DatabaseUuid uuid;
    std::size_t completed = 0;
    while (completed < uuid.bytes.size()) {
        const ssize_t result =
            ::getrandom(uuid.bytes.data() + completed, uuid.bytes.size() - completed, 0);
        if (result > 0) {
            completed += static_cast<std::size_t>(result);
            continue;
        }
        if (result < 0 && errno == EINTR) {
            continue;
        }
        if (result == 0) {
            throw StorageError(ErrorKind::kRuntime, {},
                               "getrandom returned zero while generating database UUID");
        }
        throw_errno(ErrorKind::kRuntime, "getrandom database UUID");
    }
    uuid.bytes[6] = static_cast<std::uint8_t>((uuid.bytes[6] & 0x0fU) | 0x40U);
    uuid.bytes[8] = static_cast<std::uint8_t>((uuid.bytes[8] & 0x3fU) | 0x80U);
    return uuid;
}

std::string segment_file_name(std::uint64_t generation, std::uint64_t segment_id) {
    std::ostringstream output;
    output << 'g' << std::setw(20) << std::setfill('0') << generation << "-s" << std::setw(20)
           << segment_id << ".wal";
    return output.str();
}

std::string manifest_file_name(std::uint64_t revision) {
    std::ostringstream output;
    output << "MANIFEST-" << std::setw(20) << std::setfill('0') << revision;
    return output.str();
}

std::array<std::byte, kSegmentHeaderSize> encode_segment_header(const SegmentHeader& header) {
    if (uuid_is_zero(header.database) || header.generation == 0U || header.segment_id == 0U ||
        header.created_manifest_revision == 0U) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid v2 segment header identity");
    }
    validate_feature_flags_for_write(header.feature_flags, "v2 segment header");
    std::array<std::byte, kSegmentHeaderSize> bytes{};
    store_magic(bytes, 0, kSegmentMagic);
    store_u16(bytes, 4, kFormatVersion);
    store_u16(bytes, 6, static_cast<std::uint16_t>(kSegmentHeaderSize));
    store_uuid(bytes, 8, header.database);
    store_u64(bytes, 24, header.generation);
    store_u64(bytes, 32, header.segment_id);
    store_u64(bytes, 40, header.created_manifest_revision);
    store_u32(bytes, 48, header.feature_flags);
    store_u32(bytes, 60, crc32c(bytes.data(), 60));
    return bytes;
}

SegmentHeader decode_segment_header(const std::array<std::byte, kSegmentHeaderSize>& bytes,
                                    std::string_view context) {
    if (!matches_magic(bytes, 0, kSegmentMagic)) {
        corruption(context, "invalid segment magic");
    }
    if (load_u16_le(bytes.data() + 4) != kFormatVersion ||
        load_u16_le(bytes.data() + 6) != kSegmentHeaderSize) {
        throw StorageError(ErrorKind::kUnsupportedFormat, {},
                           std::string(context) + ": unsupported segment header");
    }
    require_crc(bytes.data(), 60, load_u32_le(bytes.data() + 60), context);
    SegmentHeader header;
    header.database = load_uuid(bytes.data() + 8);
    header.generation = load_u64_le(bytes.data() + 24);
    header.segment_id = load_u64_le(bytes.data() + 32);
    header.created_manifest_revision = load_u64_le(bytes.data() + 40);
    header.feature_flags = load_u32_le(bytes.data() + 48);
    validate_uuid(header.database, context);
    if (header.generation == 0U || header.segment_id == 0U ||
        header.created_manifest_revision == 0U) {
        corruption(context, "zero segment identity field");
    }
    validate_feature_flags_for_read(header.feature_flags, context);
    for (std::size_t index = 52; index < 60; ++index) {
        if (bytes[index] != std::byte{0}) {
            corruption(context, "non-zero segment reserved field");
        }
    }
    return header;
}

std::array<std::byte, kSegmentFooterSize> encode_segment_footer(const SegmentFooter& footer) {
    if (uuid_is_zero(footer.database) || footer.generation == 0U || footer.segment_id == 0U ||
        footer.data_end < kSegmentHeaderSize ||
        footer.last_sequence == std::numeric_limits<std::uint64_t>::max() ||
        ((footer.record_count == 0U) != (footer.last_sequence == 0U))) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid v2 segment footer");
    }
    std::array<std::byte, kSegmentFooterSize> bytes{};
    store_magic(bytes, 0, kFooterMagic);
    store_u16(bytes, 4, kFormatVersion);
    store_u16(bytes, 6, static_cast<std::uint16_t>(kSegmentFooterSize));
    store_uuid(bytes, 8, footer.database);
    store_u64(bytes, 24, footer.generation);
    store_u64(bytes, 32, footer.segment_id);
    store_u64(bytes, 40, footer.data_end);
    store_u64(bytes, 48, footer.record_count);
    store_u64(bytes, 56, footer.last_sequence);
    store_u32(bytes, 76, crc32c(bytes.data(), 76));
    return bytes;
}

SegmentFooter decode_segment_footer(const std::array<std::byte, kSegmentFooterSize>& bytes,
                                    std::string_view context) {
    if (!matches_magic(bytes, 0, kFooterMagic)) {
        corruption(context, "invalid segment footer magic");
    }
    if (load_u16_le(bytes.data() + 4) != kFormatVersion ||
        load_u16_le(bytes.data() + 6) != kSegmentFooterSize) {
        throw StorageError(ErrorKind::kUnsupportedFormat, {},
                           std::string(context) + ": unsupported segment footer");
    }
    require_crc(bytes.data(), 76, load_u32_le(bytes.data() + 76), context);
    SegmentFooter footer;
    footer.database = load_uuid(bytes.data() + 8);
    footer.generation = load_u64_le(bytes.data() + 24);
    footer.segment_id = load_u64_le(bytes.data() + 32);
    footer.data_end = load_u64_le(bytes.data() + 40);
    footer.record_count = load_u64_le(bytes.data() + 48);
    footer.last_sequence = load_u64_le(bytes.data() + 56);
    validate_uuid(footer.database, context);
    if (footer.generation == 0U || footer.segment_id == 0U ||
        footer.data_end < kSegmentHeaderSize ||
        footer.last_sequence == std::numeric_limits<std::uint64_t>::max() ||
        ((footer.record_count == 0U) != (footer.last_sequence == 0U))) {
        corruption(context, "invalid segment footer identity");
    }
    for (std::size_t index = 64; index < 76; ++index) {
        if (bytes[index] != std::byte{0}) {
            corruption(context, "non-zero footer reserved field");
        }
    }
    return footer;
}

std::vector<std::byte> encode_manifest(const Manifest& manifest) {
    if (uuid_is_zero(manifest.database) || manifest.generation == 0U || manifest.revision == 0U ||
        manifest.active_segment_id == 0U || manifest.next_segment_id == 0U ||
        manifest.segments.empty() ||
        manifest.segments.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid v2 manifest identity");
    }
    validate_feature_flags_for_write(manifest.feature_flags, "v2 manifest");
    std::uint64_t previous_id = 0;
    std::uint64_t previous_sequence = 0;
    bool active_found = false;
    for (std::size_t index = 0; index < manifest.segments.size(); ++index) {
        const ManifestSegment& segment = manifest.segments[index];
        if (segment.segment_id == 0U || segment.segment_id <= previous_id ||
            segment.data_end < kSegmentHeaderSize ||
            ((segment.record_count == 0U) !=
             (segment.first_sequence == 0U && segment.last_sequence == 0U)) ||
            (segment.record_count != 0U &&
             (segment.first_sequence == std::numeric_limits<std::uint64_t>::max() ||
              segment.last_sequence == std::numeric_limits<std::uint64_t>::max() ||
              segment.first_sequence <= previous_sequence ||
              segment.last_sequence < segment.first_sequence))) {
            throw StorageError(ErrorKind::kInvalidArgument, {},
                               "invalid v2 manifest segment metadata");
        }
        if (segment.segment_id == manifest.active_segment_id) {
            if (segment.sealed || index + 1U != manifest.segments.size()) {
                throw StorageError(ErrorKind::kInvalidArgument, {},
                                   "active v2 manifest segment must be the final unsealed entry");
            }
            active_found = true;
        } else if (!segment.sealed) {
            throw StorageError(ErrorKind::kInvalidArgument, {},
                               "non-active v2 manifest segment must be sealed");
        }
        previous_id = segment.segment_id;
        previous_sequence = std::max(previous_sequence, segment.last_sequence);
    }
    if (!active_found || manifest.next_segment_id <= previous_id) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "invalid v2 manifest active or next segment id");
    }

    if (manifest.segments.size() > std::numeric_limits<std::size_t>::max() / kManifestEntrySize) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "v2 manifest entries size overflows");
    }
    std::vector<std::byte> bytes;
    const std::size_t entries_size = manifest.segments.size() * kManifestEntrySize;
    std::size_t encoded_size =
        checked_add_size(kManifestHeaderSize, entries_size, "v2 manifest encoded size");
    encoded_size = checked_add_size(encoded_size, kManifestTrailerSize, "v2 manifest encoded size");
    if (encoded_size > kMaximumManifestBytes) {
        throw StorageError(ErrorKind::kResourceExhausted, {},
                           "v2 manifest exceeds the supported size limit");
    }
    bytes.reserve(encoded_size);
    append_magic(bytes, kManifestMagic);
    append_u16_le(bytes, kFormatVersion);
    append_u16_le(bytes, static_cast<std::uint16_t>(kManifestHeaderSize));
    for (const std::uint8_t byte : manifest.database.bytes) {
        bytes.push_back(static_cast<std::byte>(byte));
    }
    append_u64_le(bytes, manifest.generation);
    append_u64_le(bytes, manifest.revision);
    append_u64_le(bytes, manifest.active_segment_id);
    append_u64_le(bytes, manifest.next_segment_id);
    append_u32_le(bytes, static_cast<std::uint32_t>(manifest.segments.size()));
    append_u32_le(bytes, manifest.feature_flags);
    for (const ManifestSegment& segment : manifest.segments) {
        append_u64_le(bytes, segment.segment_id);
        append_u64_le(bytes, segment.data_end);
        append_u64_le(bytes, segment.first_sequence);
        append_u64_le(bytes, segment.last_sequence);
        append_u64_le(bytes, segment.record_count);
        append_u32_le(bytes, segment.sealed ? 1U : 0U);
        append_u32_le(bytes, 0);
    }
    append_u32_le(bytes, crc32c(bytes.data(), bytes.size()));
    append_magic(bytes, kManifestTrailerMagic);
    return bytes;
}

Manifest decode_manifest(const std::vector<std::byte>& bytes, std::string_view context) {
    if (bytes.size() < kManifestHeaderSize + kManifestTrailerSize ||
        bytes.size() > kMaximumManifestBytes) {
        corruption(context, "manifest size is outside the supported range");
    }
    if (!matches_magic(bytes.data(), kManifestMagic)) {
        corruption(context, "invalid manifest magic");
    }
    if (load_u16_le(bytes.data() + 4) != kFormatVersion ||
        load_u16_le(bytes.data() + 6) != kManifestHeaderSize) {
        throw StorageError(ErrorKind::kUnsupportedFormat, {},
                           std::string(context) + ": unsupported manifest");
    }
    const std::uint32_t segment_count = load_u32_le(bytes.data() + 56);
    std::size_t expected = kManifestHeaderSize;
    if (segment_count >
        (std::numeric_limits<std::size_t>::max() - expected - kManifestTrailerSize) /
            kManifestEntrySize) {
        corruption(context, "manifest segment count overflows size");
    }
    expected += static_cast<std::size_t>(segment_count) * kManifestEntrySize;
    expected += kManifestTrailerSize;
    if (expected != bytes.size()) {
        corruption(context, "manifest size does not match segment count");
    }
    const std::size_t trailer_offset = bytes.size() - kManifestTrailerSize;
    if (!matches_magic(bytes.data() + trailer_offset + 4U, kManifestTrailerMagic)) {
        corruption(context, "invalid manifest trailer magic");
    }
    require_crc(bytes.data(), trailer_offset, load_u32_le(bytes.data() + trailer_offset), context);
    const std::uint32_t feature_flags = load_u32_le(bytes.data() + 60);
    validate_feature_flags_for_read(feature_flags, context);

    Manifest manifest;
    manifest.database = load_uuid(bytes.data() + 8);
    manifest.generation = load_u64_le(bytes.data() + 24);
    manifest.revision = load_u64_le(bytes.data() + 32);
    manifest.active_segment_id = load_u64_le(bytes.data() + 40);
    manifest.next_segment_id = load_u64_le(bytes.data() + 48);
    manifest.feature_flags = feature_flags;
    validate_uuid(manifest.database, context);
    if (manifest.generation == 0U || manifest.revision == 0U || manifest.active_segment_id == 0U ||
        manifest.next_segment_id == 0U || segment_count == 0U) {
        corruption(context, "zero manifest identity field");
    }
    manifest.segments.reserve(segment_count);
    std::uint64_t previous_id = 0;
    std::uint64_t previous_sequence = 0;
    std::size_t offset = kManifestHeaderSize;
    bool active_found = false;
    for (std::uint32_t index = 0; index < segment_count; ++index) {
        ManifestSegment segment;
        segment.segment_id = load_u64_le(bytes.data() + offset);
        segment.data_end = load_u64_le(bytes.data() + offset + 8U);
        segment.first_sequence = load_u64_le(bytes.data() + offset + 16U);
        segment.last_sequence = load_u64_le(bytes.data() + offset + 24U);
        segment.record_count = load_u64_le(bytes.data() + offset + 32U);
        const std::uint32_t flags = load_u32_le(bytes.data() + offset + 40U);
        const std::uint32_t reserved = load_u32_le(bytes.data() + offset + 44U);
        if (segment.segment_id == 0U || segment.segment_id <= previous_id ||
            segment.data_end < kSegmentHeaderSize || flags > 1U || reserved != 0U) {
            corruption(context, "invalid manifest segment entry");
        }
        segment.sealed = flags == 1U;
        if (segment.record_count == 0U) {
            if (segment.first_sequence != 0U || segment.last_sequence != 0U) {
                corruption(context, "empty segment has sequence range");
            }
        } else if (segment.first_sequence == 0U ||
                   segment.first_sequence == std::numeric_limits<std::uint64_t>::max() ||
                   segment.last_sequence == std::numeric_limits<std::uint64_t>::max() ||
                   segment.first_sequence <= previous_sequence ||
                   segment.last_sequence < segment.first_sequence) {
            corruption(context, "invalid segment sequence range");
        }
        if (segment.segment_id == manifest.active_segment_id) {
            if (segment.sealed || index + 1U != segment_count) {
                corruption(context, "active segment is sealed or not last");
            }
            active_found = true;
        } else if (!segment.sealed) {
            corruption(context, "non-active segment is not sealed");
        }
        previous_id = segment.segment_id;
        previous_sequence = std::max(previous_sequence, segment.last_sequence);
        manifest.segments.push_back(segment);
        offset += kManifestEntrySize;
    }
    if (!active_found || manifest.next_segment_id <= previous_id) {
        corruption(context, "manifest active/next segment identity is invalid");
    }
    return manifest;
}

std::array<std::byte, kCurrentSize> encode_current(const CurrentPointer& current) {
    if (uuid_is_zero(current.database) || current.manifest_revision == 0U) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "CURRENT revision must not be zero");
    }
    validate_feature_flags_for_write(current.feature_flags, "CURRENT");
    std::array<std::byte, kCurrentSize> bytes{};
    store_magic(bytes, 0, kCurrentMagic);
    store_u16(bytes, 4, kFormatVersion);
    store_u16(bytes, 6, static_cast<std::uint16_t>(kCurrentSize));
    store_uuid(bytes, 8, current.database);
    store_u64(bytes, 24, current.manifest_revision);
    store_u32(bytes, 32, current.feature_flags);
    store_u32(bytes, 36, crc32c(bytes.data(), 36));
    return bytes;
}

CurrentPointer decode_current(const std::array<std::byte, kCurrentSize>& bytes,
                              std::string_view context) {
    if (!matches_magic(bytes, 0, kCurrentMagic)) {
        corruption(context, "invalid CURRENT magic");
    }
    if (load_u16_le(bytes.data() + 4) != kFormatVersion ||
        load_u16_le(bytes.data() + 6) != kCurrentSize) {
        throw StorageError(ErrorKind::kUnsupportedFormat, {},
                           std::string(context) + ": unsupported CURRENT format");
    }
    require_crc(bytes.data(), 36, load_u32_le(bytes.data() + 36), context);
    CurrentPointer current;
    current.database = load_uuid(bytes.data() + 8);
    current.manifest_revision = load_u64_le(bytes.data() + 24);
    current.feature_flags = load_u32_le(bytes.data() + 32);
    validate_uuid(current.database, context);
    if (current.manifest_revision == 0U) {
        corruption(context, "zero CURRENT manifest revision");
    }
    validate_feature_flags_for_read(current.feature_flags, context);
    return current;
}

EncodedRecordParts encode_record(RecordOperation operation, std::string_view key,
                                 std::string_view value, std::uint64_t sequence,
                                 std::uint64_t batch_id, std::uint32_t batch_ordinal,
                                 std::uint32_t batch_operation_count,
                                 std::uint64_t batch_payload_bytes, std::uint32_t batch_crc32c) {
    const bool control =
        operation == RecordOperation::kBatchBegin || operation == RecordOperation::kBatchCommit;
    if (sequence == 0U || sequence == std::numeric_limits<std::uint64_t>::max() ||
        (control && batch_id == 0U) || (!control && (key.empty() || key.size() > kMaxKeyBytes)) ||
        value.size() > kMaxValueBytes ||
        (operation == RecordOperation::kDelete && !value.empty()) ||
        (control && (!key.empty() || !value.empty() || batch_operation_count == 0U ||
                     batch_payload_bytes == 0U)) ||
        (batch_id == 0U && (batch_ordinal != 0U || batch_operation_count != 0U ||
                            batch_payload_bytes != 0U || batch_crc32c != 0U)) ||
        (operation != RecordOperation::kPut && operation != RecordOperation::kDelete &&
         operation != RecordOperation::kBatchBegin && operation != RecordOperation::kBatchCommit)) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid v2 record fields");
    }
    if (!control && batch_id != 0U && batch_ordinal >= batch_operation_count) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid batch operation ordinal");
    }
    if ((operation == RecordOperation::kBatchBegin &&
         (batch_ordinal != 0U || batch_id != sequence)) ||
        (operation == RecordOperation::kBatchCommit && batch_ordinal != batch_operation_count)) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid batch marker ordinal");
    }
    if (operation != RecordOperation::kBatchCommit && batch_crc32c != 0U) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "batch checksum is only valid on commit records");
    }

    EncodedRecordParts encoded;
    encoded.key = key;
    encoded.value = value;
    encoded.decoded.record_size = checked_record_size(key.size(), value.size());
    encoded.decoded.key_size = static_cast<std::uint32_t>(key.size());
    encoded.decoded.value_size = static_cast<std::uint32_t>(value.size());
    encoded.decoded.operation = operation;
    encoded.decoded.sequence = sequence;
    encoded.decoded.batch_id = batch_id;
    encoded.decoded.batch_ordinal = batch_ordinal;
    encoded.decoded.batch_operation_count = batch_operation_count;
    encoded.decoded.batch_payload_bytes = batch_payload_bytes;
    encoded.decoded.batch_crc32c = batch_crc32c;

    store_magic(encoded.header, 0, kRecordMagic);
    store_u16(encoded.header, 4, kFormatVersion);
    store_u16(encoded.header, 6, static_cast<std::uint16_t>(kRecordHeaderSize));
    store_u32(encoded.header, 8, encoded.decoded.record_size);
    store_u32(encoded.header, 12, encoded.decoded.key_size);
    store_u32(encoded.header, 16, encoded.decoded.value_size);
    encoded.header[20] = static_cast<std::byte>(operation);
    store_u64(encoded.header, 24, sequence);
    store_u64(encoded.header, 32, batch_id);
    store_u32(encoded.header, 40, batch_ordinal);
    store_u32(encoded.header, 44, batch_operation_count);
    store_u64(encoded.header, 48, batch_payload_bytes);
    store_u32(encoded.header, 56, batch_crc32c);

    Crc32c checksum;
    checksum.update(encoded.header.data(), encoded.header.size());
    checksum.update(key.data(), key.size());
    checksum.update(value.data(), value.size());
    store_u32(encoded.trailer, 0, checksum.finish());
    store_magic(encoded.trailer, 4, kRecordTrailerMagic);
    return encoded;
}

RecordHeader decode_record_header(const std::array<std::byte, kRecordHeaderSize>& bytes,
                                  std::uint64_t offset) {
    const std::string context = "v2 WAL record at offset " + std::to_string(offset);
    if (!matches_magic(bytes, 0, kRecordMagic)) {
        corruption(context, "invalid record magic");
    }
    if (load_u16_le(bytes.data() + 4) != kFormatVersion ||
        load_u16_le(bytes.data() + 6) != kRecordHeaderSize) {
        throw StorageError(ErrorKind::kUnsupportedFormat, {},
                           context + ": unsupported record header");
    }
    RecordHeader header;
    header.record_size = load_u32_le(bytes.data() + 8);
    header.key_size = load_u32_le(bytes.data() + 12);
    header.value_size = load_u32_le(bytes.data() + 16);
    header.operation = static_cast<RecordOperation>(std::to_integer<std::uint8_t>(bytes[20]));
    header.sequence = load_u64_le(bytes.data() + 24);
    header.batch_id = load_u64_le(bytes.data() + 32);
    header.batch_ordinal = load_u32_le(bytes.data() + 40);
    header.batch_operation_count = load_u32_le(bytes.data() + 44);
    header.batch_payload_bytes = load_u64_le(bytes.data() + 48);
    header.batch_crc32c = load_u32_le(bytes.data() + 56);
    if (bytes[21] != std::byte{0} || load_u16_le(bytes.data() + 22) != 0U ||
        load_u32_le(bytes.data() + 60) != 0U || header.sequence == 0U ||
        header.sequence == std::numeric_limits<std::uint64_t>::max()) {
        corruption(context, "invalid reserved field or sequence");
    }
    const bool control = header.operation == RecordOperation::kBatchBegin ||
                         header.operation == RecordOperation::kBatchCommit;
    if (header.operation != RecordOperation::kPut && header.operation != RecordOperation::kDelete &&
        header.operation != RecordOperation::kBatchBegin &&
        header.operation != RecordOperation::kBatchCommit) {
        corruption(context, "invalid operation");
    }
    if ((!control && (header.key_size == 0U || header.key_size > kMaxKeyBytes)) ||
        header.value_size > kMaxValueBytes ||
        (header.operation == RecordOperation::kDelete && header.value_size != 0U) ||
        (control && (header.key_size != 0U || header.value_size != 0U || header.batch_id == 0U ||
                     header.batch_operation_count == 0U || header.batch_payload_bytes == 0U)) ||
        (header.batch_id == 0U &&
         (header.batch_ordinal != 0U || header.batch_operation_count != 0U ||
          header.batch_payload_bytes != 0U || header.batch_crc32c != 0U)) ||
        (!control && header.batch_id != 0U &&
         header.batch_ordinal >= header.batch_operation_count) ||
        (header.operation == RecordOperation::kBatchBegin &&
         (header.batch_ordinal != 0U || header.batch_id != header.sequence)) ||
        (header.operation == RecordOperation::kBatchCommit &&
         header.batch_ordinal != header.batch_operation_count) ||
        (header.operation != RecordOperation::kBatchCommit && header.batch_crc32c != 0U)) {
        corruption(context, "inconsistent operation or batch fields");
    }
    std::size_t expected = kRecordHeaderSize;
    if (!checked_add(expected, static_cast<std::size_t>(header.key_size), &expected) ||
        !checked_add(expected, static_cast<std::size_t>(header.value_size), &expected) ||
        !checked_add(expected, kRecordTrailerSize, &expected) || expected > kMaxRecordBytes ||
        expected != header.record_size) {
        corruption(context, "inconsistent record size");
    }
    return header;
}

}  // namespace wal_kv::detail::v2
