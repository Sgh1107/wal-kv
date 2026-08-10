# wal-kv 项目：高级面试官十一大提问

> 本组问题站在资深技术评审/高级面试官的视角设计，围绕 wal-kv 最核心的正确性主线（持久化确认、崩溃恢复、原子发布、并发、批量写、磁盘格式、轮转、锁、防御性编程、验证体系）逐层深入。每题附带「考察点」，说明提问者真正想听什么。

## 1. 写入确认：为什么 `fdatasync` 才是提交点？

> "你们把 `pwritev` 完整写入、`fdatasync`、索引发布分成三步。为什么确认点是 `fdatasync` 而不是`pwritev` 返回？'已返回的操作崩溃后必须存在，未返回的操作允许存在或不存在'这句话的边界到底在哪？`close()` 算不算提交？"

**考察点：**
- 是否理解用户态写成功 ≠ 内核持久化成功；
- 是否清楚不确定提交边界（torn write / 半条记录）由恢复逻辑兜底；
- 是否理解 short write / EINTR 为什么需要完整写入循环；
- 能否讲出 group commit 与批量同步的关系。

## 2. 架构选型：为什么是 Bitcask 式内存索引 + WAL，而不是 LSM？

> "RocksDB/LevelDB 是 LSM 架构，支持有序扫描、后台 compaction、TB 级数据。wal-kv 用全量内存哈希索引 + append-only WAL。这个取舍的收益是什么？代价是什么？什么场景下这个选择会变成明显的劣势？"

**考察点：**
- 是否真正理解两种架构的读写路径差异（不是背概念）；
- 能否诚实列出代价：内存占用、恢复耗时、无范围查询、无多写者；
- 是否有"正确性可穷举"与"功能丰富"之间的工程权衡意识。

## 3. 崩溃恢复：如何区分"可修复的尾部"和"必须拒绝的损坏"？

> "恢复时扫描 WAL，什么情况允许截断修复，什么情况必须报 corruption 拒绝打开？
> 半条记录和未提交 batch 的处理为什么不同？完整记录的 CRC 错误为什么不能静默跳过？"

**考察点：**
- 是否理解"尾部不确定、中间损坏"的本质区别；
- 是否理解未提交 batch 要从 BEGIN 整批截断的原子性含义；
- 能否解释"静默跳过会错位"这一核心论点；
- 是否知道严格模式（`--no-tail-repair` / 只读）下的行为差异。

## 4. 原子发布：compaction / 轮转如何做到"要么旧、要么新"？

> "compaction 通过临时文件 + rename + 目录 fsync 发布新 MANIFEST 和 CURRENT。
> 为什么必须先写 MANIFEST 再写 CURRENT？为什么每次 rename 后都要 fsync 目录？
> 崩溃发生在发布流程的每一个阶段，分别会看到什么状态？"

**考察点：**
- 是否理解 CURRENT 作为唯一入口指针的作用；
- 是否理解 rename 的原子性与目录 fsync 的必要性（断电语义）；
- 能否逐阶段推演崩溃结果（旧 generation 完整可用 / 孤儿文件清理）；
- 是否知道 `cleanup_staging_files` 与 `remove_unpublished_revision_files` 的职责。

## 5. 并发模型：单写者 + 共享锁读，`get()` 为什么能在锁外做 I/O？

> "`get()` 在共享锁内查索引、拿到 segment 的 shared_ptr，然后释放锁做 `preadv`。
> 为什么这样是安全的？compaction 同时 unlink 旧文件，正在读的线程为什么不受影响？
> 既然读写都能并发，为什么不做多写者？"

**考察点：**
- 是否理解 shared_ptr 钉住 fd / inode 的机制；
- 是否理解共享锁只保护索引与 generation 指针、不保护物理读；
- 能否解释单写者模型对正确性验证（failpoint 穷举）的意义；
- 是否清楚多写者需要事务/MVCC 等额外机制、属于范围外。

## 6. WriteBatch：整批原子性在实现层面如何保证？

> "`WriteBatch` 编码成 BEGIN + operations + COMMIT，只做一次 `fdatasync`。
> 为什么规划阶段要预插'占位符'并 reserve 容量？'apply 阶段零分配'意味着什么？
> 崩溃矩阵怎么证明'要么整批可见、要么整批不可见'？"

**考察点：**
- 是否理解"同步之后不允许再发生可能失败的操作（如分配内存）"这一关键设计；
- 是否理解占位符回滚与索引一致性的关系；
- 是否知道 batch 的 record_count / first_sequence 语义（逻辑记录数、第一个操作序号）与 sealed 校验的关系；
- 能否区分"未同步但可能残留在 page cache"的不确定边界。

## 7. 磁盘格式：为什么逐字段 little-endian 编码而不是直接序列化 struct？

> "v2 记录由 64 字节 header、payload 和 8 字节 trailer 组成，所有整数逐字段 little-endian 编码。为什么不直接 `memcpy` 一个 struct？CRC32C 覆盖哪些字节？
> magic / 版本号 / feature flags 各承担什么职责？"

**考察点：**
- 是否理解 struct 布局受编译器、ABI、padding、字节序影响、不稳定；
- 是否知道校验覆盖范围与 trailer 存校验值的设计；
- 是否理解 feature flags 的向前兼容策略（未知必选 flag 拒绝打开）；
- 是否理解磁盘格式版本（`kFormatVersion = 2`）与 legacy v1 的区分。

## 8. segment 轮转：两个崩溃窗口分别怎么恢复？

> "`max_segment_bytes` 触发轮转：seal 旧段、建新段、发布新 manifest。崩溃在'footer 已写但 manifest 未发布'和'manifest 已发布'两个窗口分别发生，恢复路径有什么不同？孤儿段文件怎么处理？轮转为什么只推 manifest revision 而不推 generation？"

**考察点：**
- 是否理解 seal footer 与 manifest 发布之间的依赖顺序；
- 是否知道 recovery 对"未发布 footer"的截断逻辑（且受严格/只读模式约束）；
- 是否理解孤儿文件在下次打开时的清理机制；
- 是否理解 generation（空间回收单元）与 revision（拓扑指针）的语义区别。

## 9. 只读模式、锁与故障状态机

> "`flock` 独占锁与共享锁分别给谁用？只读打开为什么必须禁止创建和修复文件？
> 如果 active 段带着一个未发布的 footer，只读打开会怎样？
> poisoned 与 read_failure 有什么区别，为什么失败后要拒绝继续操作？"

**考察点：**
- 是否理解独占/共享锁与写者/读者的对应关系；
- 是否理解只读打开"不落盘"的契约及其实现（强制关闭修复开关）；
- 是否能讲清"在未知状态上继续写比报错更危险"的设计哲学；
- 是否知道 `stats()` 仍可读故障标志。

## 10. 验证体系：failpoint、crash matrix、块设备故障实验

> "这个项目的正确性论证依赖什么测试手段？
> failpoint 为什么用'子进程写标记再 SIGSTOP、父进程 SIGKILL'这套机制？
> dm 故障实验的三种模式各自验证什么？
> 普通构建为什么让 crash-recovery 测试 SKIP 而不是通过？如果让你作为 reviewer 先查这个项目的薄弱点，你会查哪里？"

**考察点：**
- 是否理解故障注入的分层：进程内崩溃点 → 进程级崩溃 → 设备级故障；
- 是否理解"SKIP 而非假通过"的测试纪律；
- 是否知道 flakey-drop 验证的是"设备假确认"这种 fdatasync 无法防御的场景；
- 能否提出具体的薄弱点/边界（batch×轮转交互、sequence 耗尽、占位符回滚、严格模式 footer、32 位平台等）。

## 11. 与普通/其他 KV 存储相比，详细差异在哪？

> "你们经常说 wal-kv 和'传统 KV'不一样。请具体说清楚：和最简单的'内存 map + 直接写文件'、和 Redis 这类服务型 KV、和 RocksDB/LevelDB 这类 LSM 存储相比，这个项目到底详细不同在哪里？哪些差异是'刻意做得更严格'，哪些是'能力上的取舍'？"

**考察点：**
- 能否分层对比（朴素 KV / 服务型 KV / LSM 系 / Bitcask 系），而不是泛泛而谈；
- 能否区分"持久化语义更严格"（fdatasync 确认点、损坏处理、原子发布）与 "功能更少"（无范围查询、单写者、无后台 compaction）；
- 能否把差异落到具体机制：WAL + 确认点、CRC/尾部修复、CURRENT/MANIFEST 原子发布、flock 锁、WriteBatch、segment 轮转、RecoveryLimits、failpoint 验证；
- 是否清楚哪些差异来自"Bitcask 同源思想"，哪些是 wal-kv 自己的补完。
