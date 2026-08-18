#pragma once

#include "wal_generation.hpp"

#include <cstdint>
#include <memory>
#include <string_view>

/**
 * GenerationBuilder 是数据库 Compaction（压缩/整理）功能的核心引擎
 * 专门用于构建一个全新的、只包含有效数据的 Generation 
 * 将现有的有效键值对，重新写入到一个全新的Generation中，实现数据整理和空间回收 
*/

namespace wal_kv::detail {

struct BuiltGeneration {
    std::shared_ptr<WalGeneration> generation;  // 新构建的Generation对象
    Index index;                    // 新的索引（只包含有效键）
    std::uint64_t wal_bytes = 0;    // WAL总字节数
    std::uint64_t wal_records = 0;  // WAL记录数
    std::uint64_t physical_records = 0;     // 物理记录数（含元数据）
    std::uint64_t live_value_bytes = 0;     // 有效数据字节数
    std::uint64_t live_record_bytes = 0;    // 有效记录字节数
    std::uint64_t last_sequence = 0;        // 最后使用的Sequence号
    std::uint64_t wal_syncs = 0;            // fsync调用次数
};

class GenerationBuilder final {
public:
    GenerationBuilder(int directory_fd, DatabaseUuid database, std::uint64_t generation,
                      std::uint64_t manifest_revision,
                      std::uint32_t feature_flags = kDefaultFeatureFlags);
    ~GenerationBuilder() noexcept;

    GenerationBuilder(const GenerationBuilder&) = delete;
    GenerationBuilder& operator=(const GenerationBuilder&) = delete;

    // 添加一个键值对到新Generation（压缩时的put）
    void put(std::string_view key, std::string_view value);

    // 完成构建，返回BuiltGeneration
    [[nodiscard]] BuiltGeneration finish();

private:
    [[nodiscard]] std::uint64_t append_record_parts(EncodedRecordParts& encoded);

    int directory_fd_;
    std::uint64_t next_sequence_ = 1;
    BuiltGeneration built_;
    std::shared_ptr<SegmentFile> active_;
    bool released_ = false;
};

}  // namespace wal_kv::detail

/** @brief 正常写入与GenerationBuilder写入的对比
 *  特性	    正常写入 (put)	        压缩写入 (GenerationBuilder::put)
 *  数据来源	用户提供的新数据	    从旧Generation读取的有效数据
 *  WAL同步	    每次写入都fdatasync	    批量写入，最后一次性刷盘
 *  Sequence号	使用当前next_sequence   从1开始重新编号
 *  目的	    写入新数据	            整理旧数据，回收空间
 *  性能	    每条记录都刷盘	        批量刷盘，更高效
 */