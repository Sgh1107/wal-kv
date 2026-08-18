#pragma once

#include "recovery_budget.hpp"
#include "wal_generation.hpp"
#include "wal_kv/database.hpp"

#include <cstdint>
#include <memory>

namespace wal_kv::detail {

/// @brief WAL恢复过程的统计信息
/// 
/// 当数据库从WAL日志恢复时，记录所有关键指标，用于性能分析、监控告警和问题排查
struct RecoveryState {
    // ========== WAL日志处理统计 ==========
    /// WAL日志总字节数（反映恢复需要读取的数据量）
    std::uint64_t wal_bytes = 0;
    /// WAL日志中的记录条数
    std::uint64_t wal_records = 0;
    /// 物理存储层记录数（可能与WAL记录数不同，因为存在合并）
    std::uint64_t physical_records = 0;
    
    // ========== 数据清理统计 ==========
    /// 墓碑（tombstone）记录数，用于标记已删除的键
    /// 大量墓碑会影响查询性能，需要定期compaction清理
    std::uint64_t tombstones = 0;
    
    // ========== 有效数据统计 ==========
    /// 所有存活键值对的值部分占用的字节数（用户数据）
    std::uint64_t live_value_bytes = 0;
    /// 所有存活记录（键+值+元数据）占用的总字节数
    std::uint64_t live_record_bytes = 0;
    /// 重建的内存索引（key -> 记录位置）
    Index index;
    /// 重建的内存索引占用的字节数
    std::uint64_t index_bytes = 0;
    
    // ========== 序列号管理 ==========
    /// 恢复过程中遇到的最大序列号（用于MVCC版本控制）
    std::uint64_t last_sequence = 0;
    /// 下一个可分配的序列号（last_sequence + 1）
    std::uint64_t next_sequence = 1;
    
    // ========== 恢复性能指标 ==========
    /// 恢复过程中扫描的尾部日志字节数（增量恢复时有效）
    std::uint64_t recovered_tail_bytes = 0;
    /// 恢复过程中总扫描字节数（用于评估IO压力）
    std::uint64_t scan_bytes = 0;
    /// 恢复耗时（纳秒），用于性能监控和SLI/SLO评估
    std::uint64_t recovery_latency_ns = 0;
    
    // ========== 异常状态标志 ==========
    /// 序列号是否耗尽（超过最大值），此时需要特殊处理
    /// 例如重置序列号或触发告警
    bool sequence_exhausted = false;
};

/// @brief 从指定的WAL代（generation）中恢复数据
/// 
/// 这是数据库启动时"崩溃恢复"的核心入口。它会读取WAL日志文件，
/// 重放所有已提交但尚未持久化到数据文件的变更操作，保证数据完整性。
/// 
/// @param generation WAL代对象，包含待恢复的日志文件列表
/// @param options 恢复选项（如：超时时间、校验开关、损坏处理策略等）
/// @param deadline 恢复的截止时间点，超时则放弃恢复，防止启动卡死
/// 
/// @return RecoveryState 包含恢复过程的详细统计信息
/// 
/// @note 此函数是阻塞的，恢复完成或超时才会返回
/// @warning 如果generation包含损坏的WAL记录，具体行为取决于options配置
///          可能会跳过损坏记录（尽量恢复）或直接失败（保证一致性）
[[nodiscard]] RecoveryState recover_generation(
        const std::shared_ptr<WalGeneration>& generation,
        const OpenOptions& options,
        RecoveryClock::time_point deadline
);

}  // namespace wal_kv::detail