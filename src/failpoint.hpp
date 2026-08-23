#pragma once

#include <string_view>

namespace wal_kv::detail {

/*
写入流程的故障点分布：
    [开始写入]
        ↓
    kWriteAfterHeaderPrefix  ← 半个头部
        ↓
    kWriteAfterKeyPrefix     ← 头部 + 半个Key
        ↓
    kWriteAfterValuePrefix   ← 头部 + Key + 半个Value
        ↓
    kWriteAfterFullRecord    ← 完整记录已写入
        ↓
    kWriteBeforeFdatasync    ← fdatasync 调用前
        ↓
    kWriteAfterFdatasync     ← fdatasync 调用后
        ↓
    kWriteBeforeIndexApply   ← 更新索引前
        ↓
    kWriteAfterIndexApply    ← 更新索引后
        ↓
    [写入完成]
*/

enum class Failpoint {
    // ========== 单条记录写入 ==========
    kWriteAfterHeaderPrefix,    // 写入半个记录头后
    kWriteAfterKeyPrefix,       // 写入头部+半个Key后
    kWriteAfterValuePrefix,     // 写入头部+Key+半个Value后
    kWriteAfterFullRecord,      // 完整记录写入页面缓存后

    // ========== 持久化同步 ==========
    kWriteBeforeFdatasync,      // fdatasync 前（数据在缓存中）
    kWriteAfterFdatasync,       // fdatasync 后（已落盘）

    // ========== 索引应用 ==========
    kWriteBeforeIndexApply,     // 更新索引前（需重放WAL恢复）
    kWriteAfterIndexApply,      // 更新索引后（幂等恢复）

    // ========== 批量操作 ==========
    kBatchAfterBegin,           // 批量开始后
    kBatchAfterOpRecord,        // 批量中每条子操作写入后
    kBatchBeforeFdatasync,      // 批量 fdatasync 前
    kBatchAfterFdatasync,       // 批量 fdatasync 后
    kBatchBeforeIndexApply,     // 批量更新索引前
    kBatchAfterIndexApply,      // 批量更新索引后

    // ========== 日志轮转 ==========
    kRotateAfterFooterSync,     // 旧段尾部同步后
    kRotateAfterManifestPublish,// Manifest 发布后

    // ========== 压缩合并 ==========
    kCompactAfterTemporaryCreate,        // 临时文件创建后
    kCompactAfterRecordCopy,             // 记录复制完成后
    kCompactAfterTemporaryFdatasync,     // 临时文件同步后
    kCompactBeforeRename,                // 原子替换前
    kCompactAfterRename,                 // 原子替换后
    kCompactBeforeDirectoryFsync,        // 目录同步前
    kCompactAfterDirectoryFsync,         // 目录同步后
};

#if defined(WAL_KV_ENABLE_FAILPOINTS)
[[nodiscard]] std::string_view failpoint_name(Failpoint point) noexcept;
[[nodiscard]] bool failpoint_is_active(Failpoint point) noexcept;
void hit_failpoint(Failpoint point) noexcept;
#else
[[nodiscard]] inline std::string_view failpoint_name(Failpoint) noexcept {
    return {};
}
[[nodiscard]] inline bool failpoint_is_active(Failpoint) noexcept {
    return false;
}
inline void hit_failpoint(Failpoint) noexcept {}
#endif

}  // namespace wal_kv::detail
