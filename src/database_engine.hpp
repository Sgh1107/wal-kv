#pragma once

#include "wal_kv/database.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace wal_kv::detail {

class DatabaseEngine final {
public:
    DatabaseEngine(const std::filesystem::path& path, OpenOptions options);
    ~DatabaseEngine() noexcept;  // 析构函数保证不抛异常

    // 禁止拷贝（资源管理类通常不可拷贝）
    DatabaseEngine(const DatabaseEngine&) = delete;
    DatabaseEngine& operator=(const DatabaseEngine&) = delete;

    // ---------- 核心操作 ----------
    // 查询：根据key获取对应的value，返回optional表示可能不存在
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;

    // 写入：插入或更新键值对，返回操作ID（可用于追踪WAL日志）
    [[nodiscard]] OperationId put(std::string_view key, std::string_view value);

    // 批量写入：原子性地执行一批操作
    [[nodiscard]] OperationId write_batch(const wal_kv::WriteBatch& batch);

    // 删除：返回EraseResult（可能包含被删除的值等信息）
    [[nodiscard]] EraseResult erase(std::string_view key);

    // ---------- 维护与元数据 ----------
    // 压缩：回收空间、合并数据文件
    void compact();

    // 获取数据库标识（如版本、UUID等）
    [[nodiscard]] DatabaseIdentity identity() const;

    // 获取统计信息（如数据量、操作次数等）
    [[nodiscard]] Stats stats() const;

private:
    // Pimpl惯用法：隐藏实现细节，保持ABI稳定
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wal_kv::detail