#include "record_io.hpp"

#include "checked_arithmetic.hpp"
#include "endian.hpp"
#include "failpoint.hpp"
#include "file_io.hpp"
#include "storage.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <utility>

namespace wal_kv::detail {
namespace {

constexpr char kRecordTrailerMagic[4] = {'E', 'N', 'D', '2'};

// 检查字节数组是否匹配 END2 这个魔数，用于验证记录尾部的完整性
bool magic_matches(const std::byte* bytes, const char (&magic)[4]) noexcept {
    for (std::size_t index = 0; index < 4U; ++index) {
        if (bytes[index] != static_cast<std::byte>(magic[index])) {
            return false;
        }
    }
    return true;
}

// 写入记录的前 prefix 字节
void 
write_prefix(int fd, const EncodedRecordParts& record, std::uint64_t offset, std::size_t prefix) 
{
    const auto slices = record.slices();
    std::size_t remaining = prefix;
    for (const IoSlice& slice : slices) {
        const std::size_t take = std::min(remaining, slice.size);
        if (take != 0U) {
            pwrite_all(fd, slice.data, take, offset);
            offset = checked_add_u64(offset, take, "failpoint record prefix");
            remaining -= take;
        }
        if (remaining == 0U) {
            return;
        }
    }
}

// 写入剩余的部分
void 
write_suffix(int fd, const EncodedRecordParts& record, std::uint64_t offset, std::size_t skipped)
{
    const auto slices = record.slices();
    std::array<IoSlice, 4> remaining{};
    std::size_t count = 0;
    for (const IoSlice& slice : slices) {
        if (skipped >= slice.size) {
            skipped -= slice.size;
            continue;
        }
        const auto* bytes = static_cast<const std::byte*>(slice.data);
        remaining[count++] = {bytes + skipped, slice.size - skipped};
        skipped = 0;
    }
    pwritev_all(fd, remaining.data(), count, offset);
}

std::size_t 
failpoint_prefix(const EncodedRecordParts& record, std::optional<Failpoint>* selected) {
    // The partial-record prefix failpoints describe a single standalone write.
    // Batch operations are exercised through their own failpoints so a batch
    // crash always stops at a batch boundary the recovery logic understands.
    if (record.decoded.batch_id != 0U) {
        return 0;
    }
    if (failpoint_is_active(Failpoint::kWriteAfterHeaderPrefix)) {
        *selected = Failpoint::kWriteAfterHeaderPrefix;
        return kRecordHeaderSize / 2U;
    }
    if (!record.key.empty() && failpoint_is_active(Failpoint::kWriteAfterKeyPrefix)) {
        *selected = Failpoint::kWriteAfterKeyPrefix;
        return kRecordHeaderSize + std::max<std::size_t>(1, record.key.size() / 2U);
    }
    if (!record.value.empty() && failpoint_is_active(Failpoint::kWriteAfterValuePrefix)) {
        *selected = Failpoint::kWriteAfterValuePrefix;
        return kRecordHeaderSize + record.key.size() +
               std::max<std::size_t>(1, record.value.size() / 2U);
    }
    return 0;
}

ErrorContext record_context(const SegmentFile& segment, std::uint64_t generation,
                            const RecordLocation& location) {
    ErrorContext context;
    context.file = segment.name;
    context.generation = generation;
    context.segment_id = segment.metadata.segment_id;
    context.offset = location.record_offset;
    return context;
}

[[noreturn]] void 
mismatch(const SegmentFile& segment, std::uint64_t generation,
        const RecordLocation& location, std::string_view field,
        std::string_view message, std::string expected = {},
        std::string actual = {}) 
{
    ErrorContext context = record_context(segment, generation, location);
    context.field = field;
    context.expected = std::move(expected);
    context.actual = std::move(actual);
    throw StorageError(ErrorKind::kCorruption, {},
                       segment.name + " at offset " + std::to_string(location.record_offset) +
                           ": " + std::string(message),
                       std::move(context));
}

[[noreturn]] void 
rethrow_with_record_context(const StorageError& error, 
                            const SegmentFile& segment,
                            std::uint64_t generation,
                            const RecordLocation& location) 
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
    if (!context.offset) {
        context.offset = location.record_offset;
    }
    throw StorageError(error.kind(), error.code(), error.what(), std::move(context));
}

}  // namespace


/**
 * @brief 将编码后的 WAL 记录原子性地追加到日志文件中
 * 
 * 该函数支持两种写入模式：
 * 1. 正常模式：使用 pwritev_all 一次性写入所有分片数据
 * 2. 故障注入模式：在指定位置截断写入，模拟进程崩溃场景
 * 
 * 故障注入点（仅对非 batch 操作生效）：
 *   - kWriteAfterHeaderPrefix: 写入半个头部后触发故障
 *   - kWriteAfterKeyPrefix: 写入头部 + 半个 key 后触发故障
 *   - kWriteAfterValuePrefix: 写入头部 + key + 半个 value 后触发故障
 * 
 * @param fd     已打开的文件描述符（必须是可写的）
 * @param record 已序列化的记录数据，包含多个 I/O 分片（IoSlice）
 * @param offset 写入的起始偏移量（通常为当前文件末尾）
 * 
 * @note 函数执行完毕后会触发 kWriteAfterFullRecord 故障点
 * @note batch 操作（batch_id != 0）不会触发部分写入故障注入
 * 
 * @warning 如果故障注入激活，实际写入的数据可能是不完整的，
 *          这用于测试恢复逻辑是否正确处理部分写入的记录
 */
void append_record(int fd, const EncodedRecordParts& record, std::uint64_t offset) {
    std::optional<Failpoint> failpoint;     // 可能没有故障点因此使用optional
    const std::size_t prefix = failpoint_prefix(record, &failpoint);
    if (failpoint) {
        const std::size_t bounded_prefix =
            std::min(prefix, static_cast<std::size_t>(record.size() - 1U));
        write_prefix(fd, record, offset, bounded_prefix);
        hit_failpoint(*failpoint);
        write_suffix(fd, record, checked_add_u64(offset, bounded_prefix, "failpoint record suffix"),
                     bounded_prefix);
    } else {
        const auto slices = record.slices();
        pwritev_all(fd, slices.data(), slices.size(), offset);
    }
    hit_failpoint(Failpoint::kWriteAfterFullRecord);
}


/**
 * @brief 从 WAL 日志段中读取指定 PUT 记录的值，并执行 6 层完整性校验
 * 
 * 该函数根据索引中的 RecordLocation 定位并读取完整的记录数据，验证数据一致性后返回值。
 * 
 * 校验流程：
 *   1. 读取并解码记录头，验证完整性
 *   2. 验证索引元数据与记录头是否一致
 *   3. 验证索引记录的值偏移量与头部计算是否匹配
 *   4. 读取完整负载（key + value + trailer），验证完整性
 *   5. 验证 key 与 expected_key 匹配，trailer 魔数为 "END2"
 *   6. 验证 CRC32 校验和
 * 
 * @param segment      日志段文件信息（包含 fd、段 ID、文件名等）
 * @param generation   日志世代编号，用于错误上下文定位
 * @param location     索引中存储的记录位置信息（偏移量、大小、序列号等）
 * @param expected_key 期望的键，用于校验读取的 key 是否匹配
 * @return std::string 该 PUT 记录对应的值
 * @throws StorageError 任何校验失败或 I/O 错误时抛出，携带精确定位信息
 */
std::string 
read_put_value(const SegmentFile& segment, std::uint64_t generation,
               const RecordLocation& location, std::string_view expected_key) {
    try {
        std::array<std::byte, kRecordHeaderSize> header_bytes{};
        std::size_t completed = 0;
        if (pread_exact(segment.fd.get(), header_bytes.data(), header_bytes.size(),
                        location.record_offset, &completed) != ExactReadResult::kComplete)  {
            mismatch(segment, generation, location, "record_header",
                     "index points to a partial record header", std::to_string(header_bytes.size()),
                     std::to_string(completed));
        }
        // 验证操作类型、key/value 大小、记录大小、序列号等是否一致
        const RecordHeader header = decode_record_header(header_bytes, location.record_offset);
        if (header.operation != RecordOperation::kPut || header.key_size != expected_key.size() ||
            header.value_size != location.value_size ||
            header.record_size != location.record_size || header.sequence != location.sequence ||
            (header.batch_id != 0U && header.batch_operation_count == 0U)) {
            mismatch(segment, generation, location, "index_metadata",
                     "index metadata does not match record header");
        }
        // 根据头部计算的 value 偏移量必须与索引中记录的一致
        const std::uint64_t expected_value_offset = checked_add_u64(
            location.record_offset, kRecordHeaderSize + header.key_size, "indexed value offset");
        if (expected_value_offset != location.value_offset) {
            mismatch(segment, generation, location, "value_offset",
                     "index value offset does not match record header",
                     std::to_string(expected_value_offset), std::to_string(location.value_offset));
        }
        // 一次性读取 key、value、trailer，减少系统调用
        std::string key(header.key_size, '\0');
        std::string value(header.value_size, '\0');
        std::array<std::byte, kRecordTrailerSize> trailer{};
        std::array<MutableIoSlice, 3> slices{{{key.data(), key.size()},
                                              {value.data(), value.size()},
                                              {trailer.data(), trailer.size()}}};
        if (preadv_exact(
                segment.fd.get(), slices.data(), slices.size(),
                checked_add_u64(location.record_offset, kRecordHeaderSize, "record payload offset"),
                &completed) != ExactReadResult::kComplete) {
            mismatch(segment, generation, location, "record_payload",
                     "index points to a partial record payload",
                     std::to_string(key.size() + value.size() + trailer.size()),
                     std::to_string(completed));
        }
        if (std::string_view(key) != expected_key ||
            !magic_matches(trailer.data() + 4U, kRecordTrailerMagic)) {
            mismatch(segment, generation, location, "record_identity",
                     "record key or trailer does not match index", "indexed key and END2 trailer",
                     "mismatch");
        }
        // CRC32 校验和
        Crc32c checksum;
        checksum.update(header_bytes.data(), header_bytes.size());
        checksum.update(key.data(), key.size());
        checksum.update(value.data(), value.size());
        const std::uint32_t computed_checksum = checksum.finish();
        const std::uint32_t stored_checksum = load_u32_le(trailer.data());
        if (computed_checksum != stored_checksum) {
            mismatch(segment, generation, location, "crc32c", "record CRC32C does not match",
                     std::to_string(computed_checksum), std::to_string(stored_checksum));
        }
        return value;
    } catch (const StorageError& error) {
        rethrow_with_record_context(error, segment, generation, location);
    }
}

}  // namespace wal_kv::detail
