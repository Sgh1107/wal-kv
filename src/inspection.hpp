#pragma once

#include "wal_kv/database.hpp"
#include "wal_scanner.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>

namespace wal_kv::detail {

/**
 * @brief 数据库巡检报告结构体
 * 存储扫描 WAL 数据库后收集的所有统计信息，
 * 用于了解数据库的健康状况、数据量、操作分布等
 */
struct InspectionReport {
    DatabaseIdentity identity;
    std::uint64_t segments = 0;
    // 已封存（不再写入）的分段数量
    std::uint64_t sealed_segments = 0;
    
    // 物理记录总数（包括被删除的记录，即磁盘上实际存储的条目数）
    std::uint64_t physical_records = 0;
    // 逻辑有效记录数（过滤掉已删除标记后的实际存活记录）
    std::uint64_t records = 0;
    
    // PUT 操作（写入/更新）的次数
    std::uint64_t puts = 0;
    // DELETE 操作（删除）的次数
    std::uint64_t deletes = 0;
    
    // 所有记录占用的总字节数（用于评估存储空间占用）
    std::uint64_t bytes = 0;
    // 最后一条操作的序列号（可用于判断数据的新旧程度）
    std::uint64_t last_sequence = 0;
    
    std::uint32_t max_key_bytes = 0;
    std::uint32_t max_value_bytes = 0;
    
    // 扫描器累计读取的字节数（用于性能监控）
    std::uint64_t scanner_bytes = 0;
    // 扫描器缓冲区重填次数（频繁重填可能意味着读取效率低）
    std::uint64_t scanner_refills = 0;
};


/**
 * @brief 数据库巡检配置选项
 * 控制巡检时的行为，如是否读取 Value 内容、预览长度等
 */
struct InspectionOptions {
    // 打开数据库时的配置选项（如只读模式、校验和验证等）
    OpenOptions open;
    
    // 扫描时如何处理 Value 值：
    // - kSkipValues: 跳过值内容，只读 Key（最快）
    // - kReadValues: 读取完整值（最慢但信息最全）
    // - kPreviewValues: 只预览前 N 字节（折中方案）
    ScanValueMode value_mode = ScanValueMode::kSkipValues;
    
    // 当 value_mode 为 kPreviewValues 时，预览的字节数
    // 默认 64 字节，足以判断数据格式但不会占用太多内存
    std::size_t value_preview_bytes = 64;
};

/**
 * @brief 巡检访问者回调函数类型
 * 每扫描到一条 WAL 记录，就会调用此回调函数，
 * 用户可以在这里自定义处理逻辑，如打印、过滤、统计分析等
 * @param ScannedRecord 扫描到的单条记录（包含 Key、Value、序列号等）
 */
using InspectionVisitor = std::function<void(const ScannedRecord&)>;


/**
 * @brief 执行数据库巡检的核心函数
 * 扫描指定路径下的 WAL 数据库，收集统计信息并通过回调处理每条记录
 * 
 * @param path       数据库文件所在的目录路径
 * @param options    巡检配置选项（控制扫描行为）
 * @param visitor    可选的回调函数，用于逐条处理记录（默认为空，不处理）
 * @return InspectionReport 包含完整统计信息的报告
 * 
 * @note 此函数是只读操作，不会修改数据库内容
 * @note 如果路径不存在或数据库损坏，会抛出异常
 */
[[nodiscard]] InspectionReport 
inspect_database(const std::filesystem::path& path,
                const InspectionOptions& options,
                const InspectionVisitor& visitor = {});

}  // namespace wal_kv::detail
