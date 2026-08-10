# wal-kv 项目：十一大问题参考回答

> 与 [top-11-interview-questions.md](./top-11-interview-questions.md) 一一对应。
> 回答基于当前源码（命名空间 `wal_kv::detail`），引用具体实现文件，可作为面试或
> 技术评审的答题模板，也可作为复习提纲。

## 1. 为什么 `fdatasync` 才是提交点？

**结论：因为只有 `fdatasync` 返回才代表数据已被内核保证落盘，`pwritev` 返回只代表
写进了 page cache。**

写路径（[database_engine.cpp](../src/database_engine.cpp) 的 `write_one` /
`write_batch_impl`）严格按顺序执行：

```text
validate key/value and reserve index publication slot
  -> encode record and CRC32C
  -> pwritev complete loop at active data_end
  -> fdatasync(active segment)
  -> publish index, sequence and statistics
  -> return success to caller
```

要点：

- `pwritev` 可能发生 short write 或被 `EINTR` 打断，所以有 `pwritev_all` 完整写入循环
  （[file_io.cpp](../src/file_io.cpp)），保证"字节全部进入内核"；
- 但进入内核 ≠ 落盘。进程崩溃时 page cache 还在（内核没死），数据通常不丢；
  而断电时只有已 `fdatasync` 的数据保证在盘上；
- 因此"已返回"= 已过 `fdatasync` = 断电也存活；"未返回"可能已写全、可能写了一半，
  恢复时由尾部修复逻辑兜底（见第 3 题）；
- `close()` 只关闭 fd，不保证落盘，所以明确它不是提交操作；
- 每次写都同步一次 `fdatasync` 是吞吐的硬成本，`WriteBatch` 用"一批只同步一次"
  来缓解；group commit 是后续可选的优化方向。

## 2. 为什么选 Bitcask 式内存索引 + WAL，而不是 LSM？

**结论：这是用"功能丰富度"换"正确性可穷举 + 实现可完整阅读"。**

- **读路径**：wal-kv 是哈希索引 + 一次随机 `preadv`；LSM 可能要查 memtable + 多层
  SSTable 并归并。live key 能装进内存时，wal-kv 读路径更简单直接；
- **写路径**：append-only，顺序写，天然友好；
- **代价**：索引全量常驻内存、恢复需全量扫描 WAL（有 `RecoveryLimits` 预算保护）、
  没有范围查询/迭代器、单写者、没有后台自动 compaction；
- **收益**：状态机简单到可以把写路径的每个阶段都挂上 failpoint 穷举（第 10 题），
  这是本项目最看重的东西——它的定位是"把持久化语义做到极致简单"，不是"功能更少的
  RocksDB"。

如果数据规模大到内存放不下索引，或需要有序扫描，这个选型就是明显的劣势，应直接
选择 LSM/B+Tree 系存储。

## 3. 恢复时如何区分"可修复的尾部"与"必须拒绝的损坏"？

**结论：判据是"损坏是否位于 active segment 的物理尾部，且是否可确定地截断"。**

扫描器（[wal_scanner.cpp](../src/wal_scanner.cpp)）流式读取并实时算 CRC：

- active segment 末尾的**半条** header/payload/trailer：属于"上次写可能没写完"，
  记录 `tail_start`，恢复时 `ftruncate` 到最后合法 offset 再 `fdatasync`
  （[recovery.cpp](../src/recovery.cpp)）；
- **未提交 batch**：只要 batch 处于 active 状态就遇到 EOF，`tail_start` 回退到
  BEGIN 的 offset，从 BEGIN 整批截断——保证"要么整批可见、要么整批不可见"；
- **完整记录的损坏**：CRC 错、非法 operation、sequence 回退、sealed 段长度不一致、
  UUID/generation 不一致、中间区域损坏，一律 `kCorruption` 拒绝打开。

为什么中间损坏不能静默跳过：一条记录损坏后，你无法确定"该跳过多少字节"来找到下一条
记录边界；强行跳过的结果是后续记录全部错位解析，产生比损坏本身更隐蔽、更危险的状态。
所以项目选择把不确定性显式暴露给调用方。

严格/只读场景（`--no-tail-repair`、`read_only`）连尾部也不修，只报错不落盘；连
"未发布的 rotation footer"也纳入这个开关（这个缺口是开发中实际修过的：footer 截断
原先不受 `truncate_incomplete_tail` 控制，只读打开会悄悄改文件）。

## 4. 原子发布：为什么"要么旧、要么新"？

**结论：CURRENT 是唯一入口指针，任何时刻它只能指向一个完整可用的 manifest；发布顺序
保证这一点，并把每一步都做成可崩溃的。**

发布流程（[storage.cpp](../src/storage.cpp) 的 `publish_manifest`）：

```text
写 MANIFEST-{r+1}.tmp -> fdatasync(文件) -> rename 为 MANIFEST-{r+1}
  -> fsync(目录)
写 CURRENT.tmp -> fdatasync(文件) -> rename 为 CURRENT
  -> fsync(目录)
```

- **先 manifest 后 CURRENT**：CURRENT 一旦指向新 revision，被指向的 manifest 必须
  已经完整落盘；反过来则无所谓，旧 CURRENT 继续指向旧 manifest；
- **rename 后 fsync 目录**：rename 只改目录项，断电时目录项变更本身可能丢失，
  必须 fsync 目录让"改名"持久化；
- **崩溃推演**：
  - 在任何 rename 之前崩溃：CURRENT 仍指向旧 manifest，旧 generation 完整可用，
    残留 `.tmp` / 孤儿 MANIFEST 由下次打开时的 `cleanup_staging_files` 清理；
  - MANIFEST 已 rename、CURRENT 未改：入口仍是旧 manifest，孤儿新 manifest/段被清理；
  - CURRENT 已改：按新 manifest 打开，旧 generation 文件在 compaction 成功后 unlink。
- compaction 还会先 `remove_unpublished_revision_files`，防止崩溃残留导致 revision
  被复用（复用会让 `write_atomic_file` 拒绝写入）。

读侧配合：`get()` 在共享锁内把 `shared_ptr<SegmentFile>` 钉住再释放锁做 I/O，
compaction 即使 unlink 旧文件，已打开的 fd 仍能通过旧 inode 读完。

## 5. 并发模型：单写者 + 共享锁读，为什么锁外 I/O 是安全的？

**结论：共享锁只保护"索引和 generation 指针"这些内存结构，不保护物理读；物理读的
安全性由 fd 的生命周期（shared_ptr）保证。**

- 所有写操作经 `writer_mutex` 串行（`write_one` / `write_batch_impl`）；
- `get()`：`shared_lock state_mutex` → 查 `index_`、拿到 `RecordLocation`、把
  `shared_ptr<SegmentFile>` 拷到局部 → 释放锁 → `preadv` 读 value。索引查询与
  fd 钉住是原子的，物理读与索引状态解耦；
- compaction：`compaction_mutex` + `writer_mutex` 双锁阻塞写；读者仅在索引
  swap 的瞬间被共享锁挡住，I/O 本身不受阻；
- 轮转更新 generation 对象的 `segments / active / manifest_revision` 也在
  `state_mutex` 下进行，读者钉住的旧 segment 依然有效。

为什么不做多写者：多写者需要事务、MVCC、锁升级等一整套机制，正确性验证成本爆炸；
单写者让"每个崩溃点的期望结果"可以被精确枚举——这正是 failpoint 体系能成立的前提。

## 6. WriteBatch：整批原子性在实现层面如何保证？

**结论：编码成一条逻辑记录流，用一次 `fdatasync` 作为唯一确认点；同步之后的所有
操作被设计成"不可能失败"。**

编码（[database_engine.cpp](../src/database_engine.cpp) 的 `write_batch_impl`）：

```text
BEGIN  (sequence = S, batch_id = S, ordinal = 0)
op 0..n-1 (sequence = S+1..S+n, ordinal = i, op_count = n)
COMMIT (sequence = S+n+1, ordinal = n, 存整批累进 CRC32C)
```

关键设计：

- **占位符预插**：规划阶段在 `state_mutex` 下，对 batch 触及的每个新 key 先
  `try_emplace` 一个 sequence=0 的占位符并 `reserve` 容量；apply 阶段（fdatasync
  之后）只做 `index_[key] = location` 或 `erase`，**零分配**——这样同步之后不可能
  因为 `bad_alloc` 失败，也就不可能出现"数据已落盘但索引没跟上"的中间态；
- **失败回滚**：append/sync 失败时按占位符列表回滚；规划阶段失败也会回滚，避免
  占位符泄漏导致后续写被误判为 corruption；
- **同批重复 key**：只按最终状态生效（后写覆盖前写、put+erase 归零），live-byte
  记账按"首次触碰前的 committed 值"计算一次；
- **record_count 语义**：segment 元数据的 `record_count` 是**逻辑操作数 n**，
  `first_sequence` 是**第一个操作的序号（BEGIN+1）**，`last_sequence` 是 COMMIT。
  这是因为 sealed 校验和 footer 校验与扫描器统计的 logical records 对齐——这个坑
  在开发中真实踩过（最初写成物理计数 n+2，轮转后重开会误报 corruption）；
- **崩溃验证**：failpoint `batch.after_begin` / `after_op_record` /
  `before_fdatasync` 属于"不确定边界"（SIGKILL 后 page cache 可能保留数据），断言
  只允许"整批可见或整批不可见"；`after_fdatasync` / `before_index_apply` /
  `after_index_apply` 必须整批可见。

## 7. 磁盘格式：为什么逐字段编码而不是序列化 struct？

**结论：struct 的内存布局依赖编译器、ABI、padding 和字节序，直接落盘是隐性地雷；
逐字段 little-endian 编码是自描述、稳定、可校验的格式。**

格式要点（[storage_format.hpp](../src/storage_format.hpp) /
[storage_format.cpp](../src/storage_format.cpp)）：

- **记录**：64B header（magic `WKR2` + version + record/key/value 大小 + 操作类型 +
  sequence + batch 字段）+ key/value + 8B trailer（CRC32C + `END2`）；
- **CRC32C 覆盖 header + key + value**，校验值存 trailer；`decode` 时逐字段校验
  reserved 区、大小一致性、sequence 合法性；
- **segment header/footer、manifest、CURRENT** 各有 magic、版本号与 CRC：
  - segment header 64B、footer 80B（含 data_end / record_count / last_sequence）；
  - manifest = 64B header + 48B×segment 数 + 8B trailer；
  - CURRENT 固定 40B，只存 database UUID + revision + feature flags；
- **版本与 feature flags**：`kFormatVersion = 2` 用于识别格式；required flag
  缺失或存在未知 required flag 都会以 `kUnsupportedFormat` 拒绝打开，保证向前
  兼容可检测；
- **legacy v1**：目录里发现旧 `data.wal` 时明确报 `kMigrationRequired`，不猜测。

补充：`kFormatVersion = 2` 与 magic 里的 `'2'` 是**真实的磁盘格式版本标记**（用来
区分 legacy v1 与当前格式），不是命名残留，因此"去 v2 化"时保留不动——改掉它会让
既有数据库无法打开。

## 8. segment 轮转：两个崩溃窗口分别怎么恢复？

**结论：窗口一靠"截断未发布 footer"，窗口二靠"按新 manifest 打开"；孤儿文件统一在
下次打开时清理。**

触发与流程（`maybe_rotate_active_segment`）：写提交后若 `data_end >= max_segment_bytes`
（最小合法 137 字节，0 表示关闭）：

```text
seal 旧段（写 footer + fdatasync）
  -> 创建新段（写 header + fdatasync）
  -> 内存 generation 追加新段、active 指向新段、revision +1
  -> manifest_for_generation -> publish_manifest（原子发布）
  -> 更新 stats / wal_bytes
```

两个崩溃窗口：

- **footer 已写、manifest 未发布**：CURRENT 仍指向旧 manifest，旧段还是 active；
  recovery 扫描时看到未发布 footer，校验 footer 与扫描结果一致后截断 footer（受 `truncate_incomplete_tail` 控制；只读/严格模式报 corruption 不落盘）；
  新段文件不在 manifest 里，下次打开被 `cleanup_staging_files` 删除；
- **manifest 已发布**：按新 manifest 打开，旧段作为 sealed 段做 footer vs manifest 全量校验，新 active 段正常续写。

轮转只推 `manifest_revision` 而不推 `generation`：generation 是"空间回收/重编号"的单元（compaction 才推进），轮转只是同一 generation 内部的拓扑变更；sequence 跨段连续（`next_sequence` 不变，新段为空）。compaction 会把多段收敛回单段。

## 9. 只读模式、锁与故障状态机

**结论：锁决定谁能进，故障状态机决定进去后敢不敢继续操作。**

- **flock 语义**（[file_lock.cpp](../src/file_lock.cpp)）：`LOCK` 文件上，写实例持独占锁，`read_only` / `verify` / `dump-wal` 持共享锁；第二个写实例或"写者占用时的只读打开"都得到 `kLockBusy`，多个只读实例可并存；
- **只读契约**：`bootstrap_database` 对只读打开强制 `create_if_missing = false` 与 `truncate_incomplete_tail = false`——不创建、不修复、不落盘；包括未发布 footer 在内的一切"需要修改文件才能恢复"的情况都报 corruption（这正是第 3 题提到的修复）；
- **故障状态机**：
  - `poisoned`：写路径（append / fdatasync / 一致性检查）失败后置位，拒绝后续写，避免在不确定尾部上继续追加；
  - `read_failure`：读路径检测到 I/O 或损坏后置位，拒绝后续读写；
  - `stats()` 不 gate 故障标志，仍可读取 `poisoned / read_failure` 用于诊断。
- 哲学：**在未知状态上继续操作比报错更危险**，所以宁可让实例"坏掉"并要求 close + reopen。

## 10. 验证体系：failpoint、crash matrix、块设备故障实验

**结论：三层故障注入（进程内崩溃点 → 进程级崩溃 → 设备级故障），并且坚持"没跑过的测试不许宣称通过"。**

- **failpoint**（[failpoint.cpp](../src/failpoint.cpp)）：编译期开启后，写路径的每个关键阶段（记录前缀、完整写、fdatasync 前后、索引应用前后、batch、轮转、compaction）都有可选崩溃点；通过环境变量选择，命中时子进程向管道写 `'R'` 标记并 `SIGSTOP`，父进程读到标记后 `SIGKILL`，再重开数据库断言确认边界；
- **crash matrix**（[crash_recovery.cpp](../tests/crash_recovery.cpp)）：覆盖单条写、batch、轮转、compaction 的全部崩溃点；batch 断言"整批可见或整批不可见"，轮转断言崩溃后段拓扑正确（1 段或 2 段）；
- **块设备实验**（[run_block_fault_experiment.sh](../scripts/run_block_fault_experiment.sh)）：
  sparse image + loop + device-mapper，三种模式：
  - `error`：写入报错，验证已确认数据不丢、未确认尾部可定位；
  - `flakey-error`：间歇性错误；
  - `flakey-drop`：设备**假装写入成功但实际丢弃**——验证"设备假确认"连 `fdatasync` 也无法防御，这正是诚实文档要讲清楚的边界；
- **测试纪律**：默认构建 failpoint 关闭，`wal-kv-crash-recovery` 按约定返回 77 SKIP，而不是写成 passed——避免"没真正执行却宣称通过"；
- **防御性编程**：所有偏移/大小运算走 checked arithmetic；`pwrite/pread/fsync` 全部处理 EINTR 与 short I/O；`off_t` 范围、regular file、inode 一致性都有校验； `RecoveryLimits` 用字节数/记录数/key 数/内存/时间/取消回调限制恢复开销；`strict_path_resolution` 用 `openat2` + 逐组件 `O_NOFOLLOW` + fd inode 核对防目录替换攻击（定位是加固，不是安全沙箱）。

如果作为 reviewer 先查薄弱点，我会优先看：

1. **batch × 轮转交互**：batch 恰好写满触发轮转时，sealed footer 的 record_count /
   first_sequence 是否与逻辑记录数一致（这是踩过的坑）；
2. **sequence 边界**：`UINT64_MAX` 附近的耗尽判断、`WriteBatch` 的
   `begin + n + 1` 溢出是否报 `kSequenceExhausted`；
3. **占位符回滚路径**：规划阶段在插入占位符后抛异常（如 bad_alloc）是否会泄漏
   占位符污染索引；
4. **严格/只读模式的修复开关**：所有"会改文件"的恢复路径是否都被
   `truncate_incomplete_tail` 覆盖；
5. **32 位平台**：`size_t`/`off_t`/`uint64_t` 之间的隐式转换与范围检查。

## 11. 与普通/其他 KV 存储相比，详细差异在哪？

**一句话结论：wal-kv 架构上继承 Bitcask（内存索引 + append-only WAL），但把"写多久算
成功"从"写进内核"推后到"`fdatasync` 落盘"，并对损坏、并发、验证给出了比多数 KV 更
严格的答案；能力上则主动放弃范围查询、多写者、后台 compaction 和大数据量。**

先把"普通/其他 KV"分成四类，再逐维度对比：

| 维度 | 朴素 KV（map + fwrite） | 服务型 KV（Redis） | LSM 系（RocksDB/LevelDB） | Bitcask | wal-kv |
| --- | --- | --- | --- | --- | --- |
| 数据组织 | 内存结构 + 普通文件 | 常驻内存，持久化是旁路 | memtable + 分层 SSTable | 内存哈希 + 日志文件 | 内存哈希 + WAL 段 |
| 写入确认 | 无明确语义 | 可配置（RDB 快照 / AOF 秒级或每次） | WAL，可 group commit / no-sync | 写文件即成功 | `fdatasync` 返回才算成功 |
| 崩溃恢复 | 基本不可靠 | RDB 丢增量 / AOF 重放 | 回放 WAL + 读 SSTable 元数据 | 全量扫描日志 | 全量扫描 WAL，带资源预算 |
| 损坏处理 | 无 | 尽力而为 | 尽力而为，可能跳过 | 无统一机制 | 尾部可修、中间损坏拒绝打开 |
| 空间回收 | 无 | 过期删除 / 压缩 | 后台自动 compaction | 显式 merge/compact | 显式阻塞 compaction，原子发布 |
| 原子性 | 无 | 单命令 / 事务 | WriteBatch | 单条写 | 单条写 + `WriteBatch` |
| 范围查询 | 取决于结构 | 有 | 原生有序迭代 | 无 | 无（只有点查） |
| 并发模型 | 通常无保护 | 单线程 + 多路复用 | 多线程读写、事务 | 单写多读 | 单写多读（共享锁只读实例） |
| 内存占用 | 全量常驻 | 全量常驻 | 与 key 数基本无关 | 索引全量常驻 | 索引全量常驻 |
| 验证手段 | 无 | 成熟测试体系 | 成熟测试体系 | 简单 | failpoint + crash matrix + dm 设备故障 |

展开讲四个"最不同"：

1. **和朴素 KV 的差异是"正确性升级"**：朴素 KV 把持久化当副作用，wal-kv 把它当契约。
   - WAL 追加 + 每条记录 CRC32C，半条记录按尾部修复；
   - 确认点从 `fwrite` 返回推到 `pwritev` 完整写 + `fdatasync`；
   - CURRENT/MANIFEST 原子发布，崩溃后能判定"最后成功到哪"；
   - `flock` 拒绝第二写者；索引由 WAL 全量 replay 重建；中间损坏拒绝打开而不是错位跳过。

2. **和服务型 KV（Redis）的差异是"语义严格度"**：Redis 持久化是可配置的旁路——
   RDB 是快照、会丢增量，AOF 默认每秒 fsync、断电最多丢约 1 秒；wal-kv 默认每次写
   同步落盘、确认即存活。另外 Redis 是进程服务，wal-kv 是嵌入式库
   （`find_package` 链接即用）。

3. **和 LSM 系的差异一半是"严格"、一半是"取舍"**：
   - 严格：显式阻塞 compaction 行为可预测；损坏分类宁可拒绝不静默跳过；单写者让崩溃点可穷举（failpoint 才有意义）；
   - 取舍：无范围查询/迭代器、索引全量常驻内存、恢复全量扫描、无后台自动 compaction、无多写者事务。

4. **和 Bitcask 的差异是"把同源思想补完"**：
   - 同源：内存哈希 + append-only 文件、显式 compact；
   - 补完：`fdatasync` 确认点、segment 轮转（`max_segment_bytes`）、`WriteBatch`、`read_only` 共享锁、`RecoveryLimits` 资源预算、strict-path 加固、以及 failpoint / crash matrix / dm 三层故障注入。

完整的逐项对比见仓库内 [compared-with-traditional-kv.md](./compared-with-traditional-kv.md)，本文只提炼面试答题的骨架。答题时建议先给"分类 + 一张表"，再挑两类最相关的展开（通常面试官关心的是朴素 KV 的正确性升级和 LSM 的能力取舍）。
