#include "wal_scanner_v2.hpp"

#include "checked_arithmetic.hpp"
#include "endian.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace wal_kv::detail::v2 {
namespace {

constexpr char kFooterMagic[4] = {'W', 'K', 'F', '2'};
constexpr char kRecordTrailerMagic[4] = {'E', 'N', 'D', '2'};

[[noreturn]] void corruption(std::uint64_t segment_id, std::uint64_t offset,
                             std::string_view message,
                             std::optional<std::uint64_t> record_ordinal = std::nullopt,
                             std::string_view field = {}, std::string_view expected = {},
                             std::string_view actual = {}) {
    ErrorContext context;
    context.segment_id = segment_id;
    context.offset = offset;
    context.record_ordinal = record_ordinal;
    context.field = field;
    context.expected = expected;
    context.actual = actual;
    throw StorageError(ErrorKind::kCorruption, {},
                       "segment " + std::to_string(segment_id) + " at offset " +
                           std::to_string(offset) + ": " + std::string(message),
                       std::move(context));
}

[[noreturn]] void enrich_and_rethrow(const StorageError& error, std::uint64_t segment_id,
                                     std::uint64_t offset,
                                     std::optional<std::uint64_t> record_ordinal) {
    ErrorContext context = error.context();
    if (!context.segment_id) {
        context.segment_id = segment_id;
    }
    if (!context.offset) {
        context.offset = offset;
    }
    if (!context.record_ordinal) {
        context.record_ordinal = record_ordinal;
    }
    throw StorageError(error.kind(), error.code(), error.what(), std::move(context));
}

[[noreturn]] void resource_exhausted(std::string_view message) {
    throw StorageError(ErrorKind::kResourceExhausted, {}, std::string(message));
}

std::size_t validated_buffer_capacity(std::size_t capacity) {
    constexpr std::size_t kMinimum = 4096U;
    constexpr std::size_t kMaximum = 64U * 1024U * 1024U;
    if (capacity < kMinimum || capacity > kMaximum) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "scanner buffer must be between 4 KiB and 64 MiB");
    }
    return capacity;
}

bool magic_matches(const std::byte* bytes, const char (&magic)[4]) noexcept {
    for (std::size_t index = 0; index < 4U; ++index) {
        if (bytes[index] != static_cast<std::byte>(magic[index])) {
            return false;
        }
    }
    return true;
}

void check_interrupt(const ScannerLimits& limits) {
    if (limits.cancelled && limits.cancelled()) {
        throw StorageError(ErrorKind::kCancelled, {}, "WAL scan was cancelled");
    }
    if (std::chrono::steady_clock::now() > limits.deadline) {
        resource_exhausted("WAL scan exceeded its recovery time budget");
    }
}

class BufferedReader final {
public:
    BufferedReader(int fd, std::uint64_t segment_id, std::uint64_t start, std::uint64_t limit,
                   std::size_t capacity, const ScannerLimits& limits)
        : fd_(fd),
          segment_id_(segment_id),
          cursor_(start),
          limit_(limit),
          buffer_(validated_buffer_capacity(capacity)),
          limits_(limits) {
        if (start > limit) {
            throw StorageError(ErrorKind::kInvalidArgument, {},
                               "scanner start offset is beyond its data limit");
        }
        const std::uint64_t span = limit - start;
        const off_t advised_length =
            span <= static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())
                ? static_cast<off_t>(span)
                : 0;
        static_cast<void>(::posix_fadvise(fd_, checked_off_t(start, "WAL scan advice"),
                                          advised_length, POSIX_FADV_SEQUENTIAL));
    }

    [[nodiscard]] std::uint64_t cursor() const noexcept { return cursor_; }
    [[nodiscard]] std::uint64_t remaining() const noexcept { return limit_ - cursor_; }
    [[nodiscard]] std::uint64_t bytes_read() const noexcept { return bytes_read_; }
    [[nodiscard]] std::uint64_t refills() const noexcept { return refills_; }
    [[nodiscard]] bool unexpected_eof() const noexcept { return unexpected_eof_; }

    std::size_t read(void* destination, std::size_t size, Crc32c* first = nullptr,
                     Crc32c* second = nullptr) {
        auto* output = static_cast<std::byte*>(destination);
        std::size_t completed = 0;
        while (completed < size && cursor_ < limit_) {
            if (available() == 0U) {
                check_interrupt(limits_);
                refill();
                if (available() == 0U) {
                    break;
                }
            }
            const std::size_t take = std::min(size - completed, available());
            const std::byte* source = buffer_.data() + begin_;
            if (output != nullptr) {
                std::memcpy(output + completed, source, take);
            }
            if (first != nullptr) {
                first->update(source, take);
            }
            if (second != nullptr) {
                second->update(source, take);
            }
            begin_ += take;
            cursor_ += take;
            completed += take;
        }
        return completed;
    }

private:
    [[nodiscard]] std::size_t available() const noexcept { return end_ - begin_; }

    void refill() {
        begin_ = 0;
        end_ = 0;
        const std::uint64_t remaining_bytes = limit_ - cursor_;
        if (remaining_bytes == 0U) {
            return;
        }
        const std::size_t request =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining_bytes, buffer_.size()));
        while (true) {
            const ssize_t result =
                ::pread(fd_, buffer_.data(), request, checked_off_t(cursor_, "WAL scan pread"));
            if (result > 0) {
                end_ = static_cast<std::size_t>(result);
                bytes_read_ = checked_add_u64(bytes_read_, end_, "scanner bytes read");
                refills_ = checked_add_u64(refills_, 1, "scanner buffer refills");
                return;
            }
            if (result == 0) {
                unexpected_eof_ = cursor_ < limit_;
                limit_ = cursor_;
                return;
            }
            if (errno == EINTR) {
                continue;
            }
            const int saved_errno = errno;
            ErrorContext context;
            context.segment_id = segment_id_;
            context.offset = cursor_;
            const std::error_code code(saved_errno, std::system_category());
            throw StorageError(ErrorKind::kIo, code, "scan WAL segment: " + code.message(),
                               std::move(context));
        }
    }

    int fd_;
    std::uint64_t segment_id_;
    std::uint64_t cursor_;
    std::uint64_t limit_;
    std::vector<std::byte> buffer_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    std::uint64_t bytes_read_ = 0;
    std::uint64_t refills_ = 0;
    bool unexpected_eof_ = false;
    const ScannerLimits& limits_;
};

struct PendingBatch {
    bool active = false;
    std::uint64_t id = 0;
    std::uint64_t begin_offset = 0;
    std::uint64_t previous_sequence = 0;
    std::uint32_t expected_operations = 0;
    std::uint64_t expected_bytes = 0;
    std::uint64_t observed_bytes = 0;
    Crc32c checksum;
    std::vector<ScannedRecord> records;
};

void require_sequence(std::uint64_t segment_id, std::uint64_t offset,
                      std::uint64_t previous_sequence, std::uint64_t sequence,
                      std::uint64_t physical_ordinal) {
    if (sequence <= previous_sequence) {
        corruption(segment_id, offset, "record sequence is not strictly increasing",
                   physical_ordinal, "sequence", "> " + std::to_string(previous_sequence),
                   std::to_string(sequence));
    }
}

void validate_batch_operation(const PendingBatch& batch, const ScannedRecord& record) {
    const RecordHeader& header = record.header;
    if (header.batch_id != batch.id || header.batch_operation_count != batch.expected_operations ||
        header.batch_payload_bytes != batch.expected_bytes ||
        header.batch_ordinal != batch.records.size()) {
        corruption(record.segment_id, record.record_offset,
                   "batch operation metadata does not match begin marker");
    }
}

void emit_committed_batch(PendingBatch& batch, const RecordVisitor& visitor, ScanResult& result) {
    for (ScannedRecord& record : batch.records) {
        if (record.header.operation == RecordOperation::kDelete) {
            result.tombstones = checked_add_u64(result.tombstones, 1, "scan tombstones");
        }
        visitor(std::move(record));
    }
    result.logical_records =
        checked_add_u64(result.logical_records, batch.records.size(), "scan logical records");
    result.physical_records = checked_add_u64(result.physical_records, batch.records.size() + 2U,
                                              "scan physical records");
    batch = PendingBatch{};
}

std::size_t read_payload(BufferedReader& reader, std::size_t size, std::string* output,
                         Crc32c& record_checksum, Crc32c* batch_checksum) {
    if (output != nullptr) {
        output->resize(size);
        return reader.read(output->data(), size, &record_checksum, batch_checksum);
    }
    return reader.read(nullptr, size, &record_checksum, batch_checksum);
}

std::size_t read_value(BufferedReader& reader, std::size_t size, const ScanOptions& options,
                       std::optional<std::string>* output, Crc32c& record_checksum,
                       Crc32c* batch_checksum) {
    std::size_t materialized = 0;
    if (options.value_mode == ScanValueMode::kMaterializeValues) {
        materialized = size;
    } else if (options.value_mode == ScanValueMode::kPreviewValues) {
        materialized = std::min(size, options.value_preview_bytes);
    }
    if (materialized != 0U || options.value_mode != ScanValueMode::kSkipValues) {
        output->emplace(materialized, '\0');
    }
    std::size_t completed = 0;
    if (materialized != 0U) {
        completed =
            reader.read(output->value().data(), materialized, &record_checksum, batch_checksum);
        if (completed != materialized) {
            return completed;
        }
    }
    const std::size_t remainder = size - materialized;
    return completed + reader.read(nullptr, remainder, &record_checksum, batch_checksum);
}

}  // namespace

ScanResult scan_segment(int fd, std::uint64_t segment_id, std::uint64_t start_offset,
                        std::uint64_t data_limit, const ScanOptions& options,
                        const RecordVisitor& visitor,
                        const PhysicalRecordVisitor& physical_visitor) {
    if (segment_id == 0U || start_offset < kSegmentHeaderSize || !visitor) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid v2 scanner arguments");
    }
    BufferedReader reader(fd, segment_id, start_offset, data_limit, options.buffer_bytes,
                          options.limits);
    ScanResult result;
    result.data_end = start_offset;
    result.tail_start = start_offset;
    result.last_sequence = options.previous_sequence;
    PendingBatch batch;

    while (reader.remaining() != 0U) {
        check_interrupt(options.limits);
        const std::uint64_t record_offset = reader.cursor();
        const std::uint64_t physical_ordinal = result.examined_records;
        std::array<std::byte, kRecordHeaderSize> header_bytes{};
        const std::size_t header_read = reader.read(header_bytes.data(), header_bytes.size());
        if (header_read != header_bytes.size()) {
            if (options.sealed) {
                corruption(segment_id, record_offset, "sealed segment has a partial record header",
                           physical_ordinal, "record_header_bytes",
                           std::to_string(kRecordHeaderSize), std::to_string(header_read));
            }
            result.tail_start = batch.active ? batch.begin_offset : record_offset;
            result.tail_bytes = data_limit - result.tail_start;
            break;
        }

        if (magic_matches(header_bytes.data(), kFooterMagic)) {
            if (!options.allow_footer || batch.active) {
                corruption(segment_id, record_offset, "unexpected segment footer");
            }
            std::array<std::byte, kSegmentFooterSize> footer_bytes{};
            std::memcpy(footer_bytes.data(), header_bytes.data(), header_bytes.size());
            const std::size_t suffix_size = kSegmentFooterSize - kRecordHeaderSize;
            if (reader.read(footer_bytes.data() + kRecordHeaderSize, suffix_size) != suffix_size) {
                if (options.sealed) {
                    corruption(segment_id, record_offset, "sealed segment has a partial footer");
                }
                result.tail_start = record_offset;
                result.tail_bytes = data_limit - record_offset;
                break;
            }
            try {
                result.footer = decode_segment_footer(
                    footer_bytes, "segment " + std::to_string(segment_id) + " footer");
            } catch (const StorageError& error) {
                enrich_and_rethrow(error, segment_id, record_offset, std::nullopt);
            }
            if (reader.remaining() != 0U) {
                corruption(segment_id, reader.cursor(), "bytes follow the segment footer");
            }
            break;
        }

        RecordHeader header;
        try {
            header = decode_record_header(header_bytes, record_offset);
        } catch (const StorageError& error) {
            enrich_and_rethrow(error, segment_id, record_offset, physical_ordinal);
        }
        const std::uint64_t previous_sequence = result.last_sequence;
        require_sequence(segment_id, record_offset, previous_sequence, header.sequence,
                         physical_ordinal);
        if (result.logical_records >= options.limits.max_records &&
            header.operation != RecordOperation::kBatchBegin &&
            header.operation != RecordOperation::kBatchCommit) {
            resource_exhausted("WAL record count exceeds recovery limit");
        }

        Crc32c record_checksum;
        record_checksum.update(header_bytes.data(), header_bytes.size());
        Crc32c* batch_checksum = nullptr;
        if (batch.active && (header.operation == RecordOperation::kPut ||
                             header.operation == RecordOperation::kDelete)) {
            batch_checksum = &batch.checksum;
            batch.checksum.update(header_bytes.data(), header_bytes.size());
        }

        ScannedRecord record;
        record.header = header;
        record.segment_id = segment_id;
        record.record_offset = record_offset;
        record.physical_ordinal = physical_ordinal;
        record.value_offset =
            checked_add_u64(record_offset, kRecordHeaderSize + header.key_size, "v2 value offset");
        if (read_payload(reader, header.key_size, &record.key, record_checksum, batch_checksum) !=
            header.key_size) {
            if (options.sealed) {
                corruption(segment_id, record_offset, "sealed segment has a partial key",
                           physical_ordinal, "key_bytes", std::to_string(header.key_size),
                           "partial");
            }
            result.tail_start = batch.active ? batch.begin_offset : record_offset;
            result.tail_bytes = data_limit - result.tail_start;
            break;
        }
        if (read_value(reader, header.value_size, options, &record.value, record_checksum,
                       batch_checksum) != header.value_size) {
            if (options.sealed) {
                corruption(segment_id, record_offset, "sealed segment has a partial value",
                           physical_ordinal, "value_bytes", std::to_string(header.value_size),
                           "partial");
            }
            result.tail_start = batch.active ? batch.begin_offset : record_offset;
            result.tail_bytes = data_limit - result.tail_start;
            break;
        }
        std::array<std::byte, kRecordTrailerSize> trailer{};
        if (reader.read(trailer.data(), trailer.size()) != trailer.size()) {
            if (options.sealed) {
                corruption(segment_id, record_offset, "sealed segment has a partial trailer",
                           physical_ordinal, "record_trailer_bytes",
                           std::to_string(kRecordTrailerSize), "partial");
            }
            result.tail_start = batch.active ? batch.begin_offset : record_offset;
            result.tail_bytes = data_limit - result.tail_start;
            break;
        }
        if (!magic_matches(trailer.data() + 4U, kRecordTrailerMagic)) {
            corruption(segment_id, record_offset, "record trailer magic is invalid",
                       physical_ordinal, "trailer_magic", "END2", "mismatch");
        }
        const std::uint32_t stored_checksum = load_u32_le(trailer.data());
        const std::uint32_t computed_checksum = record_checksum.finish();
        if (stored_checksum != computed_checksum) {
            corruption(segment_id, record_offset, "record CRC32C is invalid", physical_ordinal,
                       "crc32c", std::to_string(computed_checksum),
                       std::to_string(stored_checksum));
        }
        if (batch_checksum != nullptr) {
            batch.checksum.update(trailer.data(), trailer.size());
        }
        result.examined_records =
            checked_add_u64(result.examined_records, 1, "scan examined physical records");

        result.last_sequence = header.sequence;
        const std::uint64_t next_offset = reader.cursor();
        switch (header.operation) {
            case RecordOperation::kBatchBegin:
                if (batch.active || header.batch_ordinal != 0U || header.batch_crc32c != 0U ||
                    header.batch_operation_count >
                        header.batch_payload_bytes /
                            (kRecordHeaderSize + 1U + kRecordTrailerSize)) {
                    corruption(segment_id, record_offset, "invalid or nested batch begin marker");
                }
                if (header.batch_operation_count > options.limits.max_batch_operations ||
                    header.batch_payload_bytes > options.limits.max_batch_bytes) {
                    resource_exhausted("WAL batch exceeds configured recovery limit");
                }
                if (header.batch_operation_count >
                    options.limits.max_records -
                        std::min(options.limits.max_records, result.logical_records)) {
                    resource_exhausted("WAL batch exceeds remaining record recovery limit");
                }
                if (physical_visitor) {
                    physical_visitor(record);
                }
                batch.active = true;
                batch.id = header.batch_id;
                batch.begin_offset = record_offset;
                batch.previous_sequence = previous_sequence;
                batch.expected_operations = header.batch_operation_count;
                batch.expected_bytes = header.batch_payload_bytes;
                batch.records.reserve(std::min<std::uint32_t>(header.batch_operation_count, 4096U));
                break;
            case RecordOperation::kPut:
            case RecordOperation::kDelete:
                if (header.batch_id == 0U) {
                    if (batch.active) {
                        corruption(segment_id, record_offset,
                                   "standalone record interrupts an active batch");
                    }
                    if (header.operation == RecordOperation::kDelete) {
                        result.tombstones =
                            checked_add_u64(result.tombstones, 1, "scan tombstones");
                    }
                    if (physical_visitor) {
                        physical_visitor(record);
                    }
                    visitor(std::move(record));
                    result.logical_records =
                        checked_add_u64(result.logical_records, 1, "scan logical records");
                    result.physical_records =
                        checked_add_u64(result.physical_records, 1, "scan physical records");
                    result.data_end = next_offset;
                    result.tail_start = next_offset;
                } else {
                    if (!batch.active) {
                        corruption(segment_id, record_offset,
                                   "batch operation has no begin marker");
                    }
                    validate_batch_operation(batch, record);
                    batch.observed_bytes = checked_add_u64(batch.observed_bytes, header.record_size,
                                                           "batch payload bytes");
                    if (batch.observed_bytes > batch.expected_bytes ||
                        batch.records.size() >= batch.expected_operations) {
                        corruption(segment_id, record_offset, "batch exceeds declared size");
                    }
                    if (physical_visitor) {
                        physical_visitor(record);
                    }
                    batch.records.push_back(std::move(record));
                }
                break;
            case RecordOperation::kBatchCommit:
                if (!batch.active || header.batch_id != batch.id ||
                    header.batch_ordinal != batch.expected_operations ||
                    header.batch_operation_count != batch.expected_operations ||
                    header.batch_payload_bytes != batch.expected_bytes ||
                    batch.records.size() != batch.expected_operations ||
                    batch.observed_bytes != batch.expected_bytes ||
                    header.batch_crc32c != batch.checksum.finish()) {
                    corruption(segment_id, record_offset,
                               "batch commit marker does not match batch");
                }
                if (physical_visitor) {
                    physical_visitor(record);
                }
                if (batch.records.size() > options.limits.max_records ||
                    result.logical_records > options.limits.max_records - batch.records.size()) {
                    resource_exhausted("WAL record count exceeds recovery limit");
                }
                emit_committed_batch(batch, visitor, result);
                result.data_end = next_offset;
                result.tail_start = next_offset;
                break;
        }
    }

    if (batch.active) {
        if (result.tail_bytes == 0U) {
            if (options.sealed) {
                corruption(segment_id, batch.begin_offset,
                           "sealed segment ends with an uncommitted batch");
            }
            result.tail_start = batch.begin_offset;
            result.tail_bytes = data_limit - batch.begin_offset;
        }
        result.last_sequence = batch.previous_sequence;
    }
    if (reader.unexpected_eof()) {
        corruption(segment_id, reader.cursor(),
                   "file became shorter than the size observed at scan start");
    }
    result.bytes_read = reader.bytes_read();
    result.buffer_refills = reader.refills();
    return result;
}

}  // namespace wal_kv::detail::v2
