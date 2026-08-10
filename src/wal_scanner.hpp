#pragma once

#include "storage_format.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>       // std::function（用于回调函数）
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace wal_kv::detail {

// =========================================================================
// 值读取模式枚举
// =========================================================================
// 控制扫描记录时如何处理值（value）部分，本质是**性能优化**的手段
enum class ScanValueMode {
    kSkipValues,        // 完全跳过值，连磁盘读都不读（最快，用于仅需要键/序列号的场景）
    kPreviewValues,     // 只读取值的前 N 个字节做"预览"（用于调试或日志展示）
    kMaterializeValues, // 完整读取整个值到内存（最慢但最完整，用于真正的数据恢复）
};

// =========================================================================
// 扫描到的记录结构
// =========================================================================
// 这是扫描器解析出的**逻辑记录**，包含了恢复和重放所需的全部上下文
struct ScannedRecord {
    RecordHeader header;               // 解码后的记录头（操作类型、序列号、批处理信息等）
    std::uint64_t segment_id = 0;      // 记录所在的段文件 ID
    std::uint64_t record_offset = 0;   // 记录在段文件中的起始字节偏移量
    std::uint64_t physical_ordinal = 0;// 物理序号（段内第几条记录，用于调试和校验）
    std::uint64_t value_offset = 0;    // 值在记录中的偏移（方便直接定位读取）
    std::string key;                   // 记录的键（总是完整读取到内存）
    std::optional<std::string> value;  // 记录的值（可能为空，取决于 ScanValueMode）
};

// =========================================================================
// 扫描器资源限制
// =========================================================================
// 类似于之前学过的 RecoveryLimits，防止损坏文件或恶意数据导致扫描过程耗尽资源
struct ScannerLimits {
    std::uint64_t max_records = std::numeric_limits<std::uint64_t>::max(); // 最多扫描的记录数
    std::uint64_t max_batch_operations = 65536;   // 单个批处理允许的最大操作数
    std::uint64_t max_batch_bytes = 256U * 1024U * 1024U; // 单个批处理最大字节数 (256MB)
    
    // 扫描截止时间点（超过此时间会中止扫描，防止恢复过程阻塞过久）
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
    
    // 外部取消回调函数（返回 true 时扫描会优雅中止）
    std::function<bool()> cancelled;
};

// =========================================================================
// 扫描选项配置
// =========================================================================
struct ScanOptions {
    // 内部 I/O 缓冲区大小（默认 2MB，减少磁盘随机读取次数）
    std::size_t buffer_bytes = 2U * 1024U * 1024U;
    
    // 前一个段的最大序列号（用于新段的序列号单调递增校验）
    std::uint64_t previous_sequence = 0;
    
    // 当前段是否已封存（影响扫描行为：未封存段可能尾部有半写的不完整记录）
    bool sealed = false;
    
    // 是否允许段末尾存在有效的 Footer 记录
    bool allow_footer = false;
    
    // 值读取策略
    ScanValueMode value_mode = ScanValueMode::kSkipValues;
    
    // 预览模式下保留的值字节数（仅当 value_mode 为 kPreviewValues 时有效）
    std::size_t value_preview_bytes = 64;
    
    // 资源使用限制
    ScannerLimits limits;
};

// =========================================================================
// 5. 扫描结果统计
// =========================================================================
// 扫描结束后返回的**完整元数据汇总**，用于恢复过程判断数据完整性
struct ScanResult {
    // 实际有效数据的结束偏移量（不包含尾部半写数据）
    std::uint64_t data_end = kSegmentHeaderSize;
    
    // 不完整尾部数据的起始偏移量
    std::uint64_t tail_start = kSegmentHeaderSize;
    
    // 尾部数据的字节数（恢复时会被截断丢弃）
    std::uint64_t tail_bytes = 0;
    
    // 物理记录总数（包括所有读取到的物理字节块）
    std::uint64_t physical_records = 0;
    
    // 已检查的物理记录数（通过完整性校验的记录）
    std::uint64_t examined_records = 0;
    
    // 逻辑记录总数（实际有效的业务操作记录数）
    std::uint64_t logical_records = 0;
    
    // 删除操作记录数（墓碑记录）
    std::uint64_t tombstones = 0;
    
    // 段内最后一条有效记录的序列号
    std::uint64_t last_sequence = 0;
    
    // 扫描过程中总共读取的字节数（性能指标）
    std::uint64_t bytes_read = 0;
    
    // 缓冲区重新填充次数（性能指标，越少说明 I/O 效率越高）
    std::uint64_t buffer_refills = 0;
    
    // 如果 allow_footer=true 且段末尾有合法 Footer，则解码后存储在此
    std::optional<SegmentFooter> footer;
};

// =========================================================================
// 回调函数类型定义
// =========================================================================
// 逻辑记录访问器：接收可以被移动的临时记录（用于高效处理，避免拷贝）
using RecordVisitor = std::function<void(ScannedRecord&&)>;

// 物理记录访问器：接收不可修改的记录引用（用于观察和统计）
using PhysicalRecordVisitor = std::function<void(const ScannedRecord&)>;

// =========================================================================
// 核心扫描函数
// =========================================================================
/**
 * 扫描一个 WAL 段文件，逐条解析记录并触发回调
 * 
 * 这是崩溃恢复的核心引擎，负责：
 * 1. 从磁盘读取原始字节
 * 2. 识别并解码每条记录（包括完整的批处理逻辑）
 * 3. 处理未封存段尾部的半写数据（截断不完整记录）
 * 4. 通过回调函数将有效记录传递给上层恢复逻辑
 * 
 * @param fd               已打开的文件描述符
 * @param segment_id       段文件 ID（用于记录溯源和调试）
 * @param start_offset     扫描起始偏移量（通常从 Header 之后开始）
 * @param data_limit       扫描数据的上限偏移（用于处理崩溃恢复场景）
 * @param options          扫描配置选项
 * @param visitor          每条逻辑记录的回调（例如用于重建内存索引）
 * @param physical_visitor 每条物理记录的回调（可选，例如用于统计和校验）
 * @return ScanResult      包含数据一致性判断依据的扫描结果
 */
[[nodiscard]] ScanResult scan_segment(int fd, std::uint64_t segment_id, std::uint64_t start_offset,
                                      std::uint64_t data_limit, const ScanOptions& options,
                                      const RecordVisitor& visitor,
                                      const PhysicalRecordVisitor& physical_visitor = {});

}  // namespace wal_kv::detail
