#pragma once

#include "crc32c.hpp"               // 用于数据完整性校验的 CRC32C 算法
#include "file_io.hpp"              // 文件 I/O 相关定义 (比如 IoSlice)
#include "wal_kv/operation_id.hpp"  // 操作ID、数据库UUID等通用定义

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wal_kv::detail::v2 {

// =========================================================================
// 1. 格式常量 - 定义了V2版本磁盘格式的所有“硬编码”规则
// =========================================================================

// 当前磁盘格式版本号
inline constexpr std::uint16_t kFormatVersion = 2;

// 各数据块的固定大小（字节）
inline constexpr std::size_t kSegmentHeaderSize = 64;   // 段文件头
inline constexpr std::size_t kSegmentFooterSize = 80;   // 段文件尾
inline constexpr std::size_t kRecordHeaderSize = 64;    // 每条数据记录头
inline constexpr std::size_t kRecordTrailerSize = 8;    // 每条数据记录尾（通常存校验和）
inline constexpr std::size_t kCurrentSize = 40;         // CURRENT 指针文件大小
inline constexpr std::size_t kManifestHeaderSize = 64;  // 清单文件头
inline constexpr std::size_t kManifestEntrySize = 48;   // 清单中每条段信息的条目大小
inline constexpr std::size_t kManifestTrailerSize = 8;  // 清单文件尾

// 清单文件的最大尺寸限制 (64 MB)，防止损坏时无限读取
inline constexpr std::size_t kMaximumManifestBytes = 64U * 1024U * 1024U;

// 键和值的最大尺寸限制
inline constexpr std::size_t kMaxKeyBytes = 64U * 1024U;            // 64 KB
inline constexpr std::size_t kMaxValueBytes = 16U * 1024U * 1024U;  // 16 MB

// 一条记录的理论最大总大小
inline constexpr std::size_t kMaxRecordBytes = kRecordHeaderSize + kMaxKeyBytes + kMaxValueBytes + kRecordTrailerSize;

// =========================================================================
// 2. 特性标志位 - 用于版本兼容和功能协商
// =========================================================================
// 原子批处理记录：支持 WriteBatch 的原子提交特性
inline constexpr std::uint32_t kFeatureAtomicBatchRecords = 1U << 0U;

// 当前版本支持的特性集合
inline constexpr std::uint32_t kSupportedFeatureFlags = kFeatureAtomicBatchRecords;

// 打开此文件必须要支持的特性（硬性要求）
inline constexpr std::uint32_t kRequiredFeatureFlags = kFeatureAtomicBatchRecords;

// 新建文件时的默认特性集合
inline constexpr std::uint32_t kDefaultFeatureFlags = kRequiredFeatureFlags;

// =========================================================================
// 3. 特殊文件名常量 - 数据库目录下的元数据文件
// =========================================================================
inline constexpr char kCurrentFileName[] = "CURRENT";               // 当前有效的清单版本指针
inline constexpr char kCurrentTemporaryFileName[] = "CURRENT.tmp";  // 原子更新 CURRENT 时使用的临时文件
inline constexpr char kLockFileName[] = "LOCK";                     // 文件锁，防止多进程同时打开

// =========================================================================
// 4. 数据结构定义 - 磁盘上的实际数据布局
// =========================================================================

// --- 记录操作类型 ---
// 每条数据记录可以是这几种类型之一
enum class RecordOperation : std::uint8_t {
    kPut = 1,         // 普通写入操作
    kDelete = 2,      // 删除操作
    kBatchBegin = 3,  // 一个原子批处理的开始标记
    kBatchCommit = 4, // 一个原子批处理的提交标记
};

// --- 段文件头 ---
// 每个 WAL 段文件的头部信息
struct SegmentHeader {
    DatabaseUuid database;                              // 所属数据库的唯一ID
    std::uint64_t generation = 0;                       // 数据库的代际（每次重新生成+1）
    std::uint64_t segment_id = 0;                       // 本段的唯一编号
    std::uint64_t created_manifest_revision = 0;        // 创建本段时的清单版本号
    std::uint32_t feature_flags = kDefaultFeatureFlags; // 特性标志位
};

// --- 段文件尾 ---
// 段被封闭（Seal）时写入，记录本段最终的统计信息
struct SegmentFooter {
    DatabaseUuid database;              // 数据库UUID，用于一致性校验
    std::uint64_t generation = 0;       // 代际
    std::uint64_t segment_id = 0;       // 段ID
    std::uint64_t data_end = 0;         // 段内有效数据的结束偏移量
    std::uint64_t record_count = 0;     // 段内的记录总数
    std::uint64_t last_sequence = 0;    // 段内最后一条记录的序列号
};

// --- 清单文件中的单个段条目 ---
// Manifest 文件是一个列表，每条记录描述一个段文件的信息
struct ManifestSegment {
    std::uint64_t segment_id = 0;       // 段ID
    std::uint64_t data_end = kSegmentHeaderSize; // 有效数据结束偏移量
    std::uint64_t first_sequence = 0;   // 段内起始序列号
    std::uint64_t last_sequence = 0;    // 段内结束序列号
    std::uint64_t record_count = 0;     // 记录总数
    bool sealed = false;                // 是否已封闭（封闭后不再写入）
};

// --- 清单文件 ---
// 相当于数据库的“目录”，记录所有WAL段文件的元信息
struct Manifest {
    DatabaseUuid database;                      // 数据库UUID
    std::uint64_t generation = 0;               // 代际
    std::uint64_t revision = 0;                 // 清单自身的版本号（每次更新递增）
    std::uint64_t active_segment_id = 0;        // 当前正在写入的活动段ID
    std::uint64_t next_segment_id = 1;          // 下一个新段的ID分配器
    std::uint32_t feature_flags = kDefaultFeatureFlags; // 特性标志
    std::vector<ManifestSegment> segments;      // 所有段的列表
};

// --- CURRENT 指针 ---
// CURRENT 文件非常小，只指向最新的一个 Manifest 版本
struct CurrentPointer {
    DatabaseUuid database;                  // 数据库UUID
    std::uint64_t manifest_revision = 0;    // 当前生效的 Manifest 版本号
    std::uint32_t feature_flags = kDefaultFeatureFlags; // 特性标志
};

// --- 记录头 ---
// 每条数据记录（PUT/DELETE）的前缀元数据
struct RecordHeader {
    std::uint32_t record_size = 0;       // 整个记录的物理大小
    std::uint32_t key_size = 0;          // 键的长度
    std::uint32_t value_size = 0;        // 值的长度
    RecordOperation operation = RecordOperation::kPut; // 操作类型
    std::uint64_t sequence = 0;          // 全局唯一的序列号
    std::uint64_t batch_id = 0;          // 所属批处理的ID（0表示非批处理）
    std::uint32_t batch_ordinal = 0;     // 在批处理中的序号
    std::uint32_t batch_operation_count = 0; // 批处理包含的操作总数
    std::uint64_t batch_payload_bytes = 0;   // 批处理总字节数
    std::uint32_t batch_crc32c = 0;      // 批处理的CRC32C校验和
};

// --- 编码后的记录部件 ---
// 一个完整记录在内存中的表示，包含原始二进制块和解析后的视图
struct EncodedRecordParts {
    std::array<std::byte, kRecordHeaderSize> header{};      // 64字节的记录头
    std::string_view key;                                   // 键数据视图
    std::string_view value;                                 // 值数据视图
    std::array<std::byte, kRecordTrailerSize> trailer{};    // 8字节的记录尾（CRC校验和）
    RecordHeader decoded; // 解码后的记录头信息（直接从header解析而来）

    // 返回记录的总大小
    [[nodiscard]] std::uint32_t size() const noexcept { return decoded.record_size; }
    
    // 将记录拆分为4个IoSlice（用于向量化I/O，一次writev系统调用完成）
    [[nodiscard]] std::array<IoSlice, 4> slices() const noexcept;
    
    // 更新批处理的CRC32C校验和
    void update_batch_checksum(Crc32c& checksum) const noexcept;
};

// =========================================================================
// 5. 工具函数声明 - 编码/解码操作
// =========================================================================

// 生成一个新的数据库UUID
[[nodiscard]] DatabaseUuid generate_database_uuid();

// 生成标准化的文件名
[[nodiscard]] std::string segment_file_name(std::uint64_t generation, std::uint64_t segment_id);
[[nodiscard]] std::string manifest_file_name(std::uint64_t revision);

// 将结构体编码为字节数组（准备写入磁盘）
[[nodiscard]] std::array<std::byte, kSegmentHeaderSize> encode_segment_header(const SegmentHeader& header);
[[nodiscard]] std::array<std::byte, kSegmentFooterSize> encode_segment_footer(const SegmentFooter& footer);
[[nodiscard]] std::vector<std::byte> encode_manifest(const Manifest& manifest);
[[nodiscard]] std::array<std::byte, kCurrentSize> encode_current(const CurrentPointer& current);

// 从字节数组解码为结构体（从磁盘读取后解析）
// context参数用于错误信息，指出解析失败的具体上下文
[[nodiscard]] SegmentHeader decode_segment_header(
    const std::array<std::byte, kSegmentHeaderSize>& bytes, std::string_view context);
[[nodiscard]] SegmentFooter decode_segment_footer(
    const std::array<std::byte, kSegmentFooterSize>& bytes, std::string_view context);
[[nodiscard]] Manifest decode_manifest(const std::vector<std::byte>& bytes,
                                       std::string_view context);
[[nodiscard]] CurrentPointer decode_current(const std::array<std::byte, kCurrentSize>& bytes,
                                            std::string_view context);

// 将一条操作（PUT/DELETE）编码为磁盘上的记录格式
// 批处理相关参数在单独操作时使用默认值0
[[nodiscard]] EncodedRecordParts encode_record(RecordOperation operation, std::string_view key,
                                               std::string_view value, std::uint64_t sequence,
                                               std::uint64_t batch_id = 0,
                                               std::uint32_t batch_ordinal = 0,
                                               std::uint32_t batch_operation_count = 0,
                                               std::uint64_t batch_payload_bytes = 0,
                                               std::uint32_t batch_crc32c = 0);

// 仅解码记录头（用于快速扫描，不需要解析完整的键值内容）
[[nodiscard]] RecordHeader decode_record_header(
    const std::array<std::byte, kRecordHeaderSize>& bytes, std::uint64_t offset);

}  // namespace wal_kv::detail::v2
