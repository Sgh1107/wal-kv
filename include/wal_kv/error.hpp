#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace wal_kv {

/**
 * @brief 错误类型枚举
 * 
 * 定义了 WAL 数据库可能遇到的所有错误类别
 * 使用 enum class 保证类型安全，避免隐式转换为整数
 * 
 * 设计理念：错误应该被明确分类，而不是用魔法数字表示，
 * 这样调用者可以根据错误类型做出不同的处理策略（重试、降级、报错等）。
 */
enum class ErrorKind {
    kInvalidArgument,      // 参数无效（路径为空、配置非法等）
    kLockBusy,             // 数据库被其他进程锁定
    kIo,                   // 磁盘IO错误（磁盘满、权限不足等）
    kCorruption,           // 数据损坏（校验和不匹配、格式错误）
    kUnsupportedFormat,    // 文件格式太新，当前版本不支持
    kMigrationRequired,    // 需要执行数据迁移才能使用
    kPoisoned,             // 数据库已损坏标记，拒绝所有操作
    kSequenceExhausted,    // 序列号耗尽（理论上几乎不可能）
    kResourceExhausted,    // 资源耗尽（内存、文件描述符等）
    kRuntime,              // 其他未归类的运行时错误
    kCancelled,            // 操作被用户或系统取消
};


// 错误上下文：记录出错的位置和详细信息
struct ErrorContext {
    std::string file;                              // 出错的文件名
    std::optional<std::uint64_t> generation;       // 数据库代数（可选）
    std::optional<std::uint64_t> segment_id;       // WAL段ID（可选）
    std::optional<std::uint64_t> offset;           // 文件内偏移量（可选）
    std::optional<std::uint64_t> record_ordinal;   // 记录序号（可选）
    std::string field;          // 出错的字段名（如 "checksum"）
    std::string expected;       // 期望值是什么
    std::string actual;         // 实际值是什么

    [[nodiscard]] bool empty() const noexcept;  // 判断上下文是否为空
};

class StorageError final : public std::runtime_error {
public:
    StorageError(ErrorKind kind, std::error_code code, std::string message,
                 ErrorContext context = {});

    [[nodiscard]] ErrorKind kind() const noexcept;
    [[nodiscard]] const std::error_code& code() const noexcept;
    [[nodiscard]] const ErrorContext& context() const noexcept;

private:
    ErrorKind kind_;
    std::error_code code_;
    ErrorContext context_;
};

}  // namespace wal_kv
