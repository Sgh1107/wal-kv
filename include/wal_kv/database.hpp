#pragma once

// 错误处理相关的定义（错误码、错误类型等）
#include "wal_kv/error.hpp"
// 操作ID，用于追踪和标识每个写操作的唯一序列号
#include "wal_kv/operation_id.hpp"
// 统计信息结构体，用于监控数据库状态
#include "wal_kv/stats.hpp"

#include <chrono>        // 时间相关（用于恢复超时等）
#include <cstddef>       // size_t 等标准类型
#include <cstdint>       // 固定宽度整数类型
#include <filesystem>    // 文件系统路径操作
#include <functional>    // std::function（用于回调函数）
#include <limits>        // 数值极限
#include <memory>        // 智能指针
#include <optional>      // 可选值类型
#include <string>
#include <string_view>   // 轻量级字符串视图
#include <vector>

namespace wal_kv {

/**
 * 写批处理：一组原子性应用的变更操作集合
 * 
 * 批处理中的所有操作要么全部可见，要么全部不可见。
 * 通过一次 fdatasync 调用实现持久化。
 * 未提交的批处理在崩溃恢复时会被从 BEGIN 标记处截断，
 * 这与旧版 v2 批处理记录的恢复机制完全兼容。
 */
class WriteBatch final {
public:
    // 单个操作条目：包含键、值和操作类型
    struct Entry {
        std::string key;        // 操作的目标键
        std::string value;      // 操作的值（删除操作时为空）
        bool is_delete = false; // 是否为删除操作（false=写入，true=删除）
    };

    WriteBatch() = default;

    /**
     * 向批处理中添加一个写入（PUT）操作
     * @param key   要写入的键
     * @param value 要写入的值
     */
    void put(std::string_view key, std::string_view value) {
        // 将 string_view 转换为 string 存储，确保数据所有权
        entries_.push_back(Entry{std::string(key), std::string(value), false});
    }

    /**
     * 向批处理中添加一个删除（ERASE）操作
     * @param key 要删除的键
     */
    void erase(std::string_view key) {
        // 删除操作的值字段为空，标记 is_delete 为 true
        entries_.push_back(Entry{std::string(key), {}, true});
    }

    // 返回批处理中的操作数量
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    
    // 检查批处理是否为空
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    
    // 清空所有操作
    void clear() noexcept { entries_.clear(); }

    // 获取所有操作的只读引用（用于序列化到 WAL）
    [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

private:
    // 存储所有操作的容器
    std::vector<Entry> entries_;
};

/**
 * 恢复限制配置
 * 
 * 用于控制 WAL 恢复过程中的资源使用上限，防止损坏的 WAL 文件导致内存溢出或恢复时间过长
 */
struct RecoveryLimits {
    // WAL 文件的最大读取字节数限制
    std::uint64_t max_wal_bytes = std::numeric_limits<std::uint64_t>::max();
    
    // 最大恢复记录数（包括所有操作记录）
    std::uint64_t max_records = std::numeric_limits<std::uint64_t>::max();
    
    // 最大活跃键数量（恢复后内存索引的大小限制）
    std::uint64_t max_live_keys = std::numeric_limits<std::uint64_t>::max();
    
    // 索引占用的最大内存字节数
    std::uint64_t max_index_bytes = std::numeric_limits<std::uint64_t>::max();
    
    // 单个批处理允许的最大操作数（默认 65536）
    std::uint64_t max_batch_operations = 65536;
    
    // 单个批处理允许的最大字节数（默认 256 MB）
    std::uint64_t max_batch_bytes = 256U * 1024U * 1024U;
    
    // 最大恢复时间限制（0 表示无限制）
    std::chrono::milliseconds max_recovery_time{0};
    
    // 取消恢复操作的回调函数
    // 如果返回 true，恢复过程将被中断
    std::function<bool()> cancelled;
};

/**
 * 数据库打开选项配置
 */
struct OpenOptions {
    // 如果数据库不存在是否创建（默认 true）
    bool create_if_missing = true;
    
    // 是否截断不完整的数据尾部（默认 true）
    // 用于崩溃恢复时清理未提交的数据
    bool truncate_incomplete_tail = true;
    
    // 恢复过程的资源限制
    RecoveryLimits recovery_limits;
    
    // 扫描器缓冲区大小（默认 2 MB）
    // 用于迭代操作时的内部缓冲
    std::size_t scanner_buffer_bytes = 2U * 1024U * 1024U;
    
    // 严格路径解析模式
    // 启用后会对路径进行更严格的验证
    bool strict_path_resolution = false;
    
    /**
     * 只读模式
     * 
     * 以共享锁方式打开数据库句柄。
     * 不会创建或修复文件，所有修改操作都会失败并返回 kInvalidArgument。
     */
    bool read_only = false;
    
    /**
     * 活动段自动轮转阈值（字节）
     * 
     * 0 表示禁用轮转（使用单一活动段，历史行为）。
     * 非零时，当活动段数据末尾达到此大小时，写路径会封存当前段
     * 并原子性地切换到新段，避免单个 WAL 文件过大。
     */
    std::uint64_t max_segment_bytes = 0;
};

/**
 * WAL 键值存储数据库
 * 
 * 提供基于 Write-Ahead Log 的持久化键值存储，
 * 支持原子批处理操作，保证数据的一致性和持久性。
 */
class Database final {
public:
    /**
     * 打开或创建数据库实例
     * 
     * @param path    数据库文件路径
     * @param options 打开选项配置
     * @return 数据库实例的智能指针
     * @throws 可能抛出文件系统或资源相关异常
     */
    static std::unique_ptr<Database> open(const std::filesystem::path& path,
                                          const OpenOptions& options = {});

    // 析构函数：确保资源正确释放
    ~Database() noexcept;

    // 禁止拷贝和移动（独占资源管理）
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) = delete;
    Database& operator=(Database&&) = delete;

    /**
     * 读取键对应的值
     * 
     * @param key 要读取的键
     * @return 如果键存在返回对应的值，否则返回 std::nullopt
     */
    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;

    /**
     * 写入键值对
     * 
     * @param key   要写入的键
     * @param value 要写入的值
     */
    void put(std::string_view key, std::string_view value);

    /**
     * 写入键值对并返回操作 ID
     * 
     * @param key   要写入的键
     * @param value 要写入的值
     * @return 唯一标识此次写操作的操作 ID
     */
    [[nodiscard]] OperationId put_with_id(std::string_view key, std::string_view value);

    /**
     * 原子提交批处理操作
     * 
     * 通过一次 fdatasync 调用持久化批处理中的所有变更，
     * 返回批处理最后一条记录的 COMMIT 标记对应的操作 ID（最终序列号）。
     * 
     * @param batch 要提交的批处理对象
     * @return 批处理提交后的最终操作 ID
     */
    [[nodiscard]] OperationId write_batch(WriteBatch batch);

    /**
     * 删除指定键
     * 
     * @param key 要删除的键
     * @return 如果键存在并成功删除返回 true，否则返回 false
     */
    [[nodiscard]] bool erase(std::string_view key);

    /**
     * 删除键并返回删除结果详情
     * 
     * @param key 要删除的键
     * @return 包含操作 ID 等详细信息的删除结果
     */
    [[nodiscard]] EraseResult erase_with_id(std::string_view key);

    /**
     * 执行压缩操作
     * 
     * 合并和压缩 WAL 文件，回收空间，优化读取性能
     */
    void compact();

    /**
     * 获取数据库身份标识信息
     * 
     * @return 包含数据库唯一标识的信息结构
     */
    [[nodiscard]] DatabaseIdentity identity() const;

    /**
     * 获取数据库运行统计信息
     * 
     * @return 包含各种性能指标和状态数据的统计结构
     */
    [[nodiscard]] Stats stats() const;

private:
    // 前向声明实现类（Pimpl 模式）
    class Impl;

    // 构造函数：接收实现类的智能指针（只能通过静态工厂方法创建）
    explicit Database(std::unique_ptr<Impl> impl);

    // Pimpl 模式：隐藏实现细节，保持 ABI 稳定性
    std::unique_ptr<Impl> impl_;
};

}  // namespace wal_kv