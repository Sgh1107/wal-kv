# wal-kv 与传统 KV 存储的差异

> 本文面向已经熟悉 README 的读者，回答一个更"为什么"的问题：wal-kv 和传统/常见的
> KV 存储到底差在哪、这些差异是优点还是刻意取舍，以及什么场景适合用它。

## 1. 先定义"传统 KV"

传统普通 KV"通常指下面几类，它们的设计目标各不相同：

| 类型 | 代表 | 核心思路 |
| --- | --- | --- |
| LSM 系工业 KV | RocksDB / LevelDB | memtable（内存索引） + WAL（Write-Ahead Log，预写日志） + 分层 SSTable，后台 compaction，天然支持有序扫描 |
| 日志型内存索引 KV | Bitcask | 全量内存哈希 + append-only 数据文件，compact 时重写文件 |
| 朴素 KV | 自己写的 `map + fwrite` | 内存结构直接落盘或定时落盘，通常没有 WAL/校验/崩溃语义 |
| 服务型 KV | Redis（AOF/RDB） | 常驻内存，持久化作为旁路 |

wal-kv 更接近 **Bitcask 的思想**：内存索引 + append-only WAL。但它在"写多久算成功、崩溃后怎么恢复、坏数据怎么处理"这三个问题上，比大多数"传统普通 KV"严谨得多，同时刻意放弃了 LSM 系最常见的功能（有序扫描、后台 compaction、大规模数据）。

## 2. 差异总览

| 维度 | wal-kv | LSM 系（RocksDB/LevelDB） | Bitcask | 朴素 KV（map + 直接写文件） |
| --- | --- | --- | --- | --- |
| 数据组织 | 内存哈希索引 + 单/多段 append-only WAL | memtable + 多层 SSTable | 内存哈希 + 单数据文件 | 内存结构 + 普通文件 |
| 写入确认点 | `fdatasync` 返回才算成功 | WAL 写入（可配置 group commit / no-sync） | 写文件即成功（通常不同步） | 通常没有确认语义 |
| 崩溃恢复 | 全量扫描 WAL 重建索引 | 回放 WAL + 读 SSTable 元数据 | 全量扫描日志 | 依赖外部行为，通常不可靠 |
| 损坏处理 | 明确分类：尾部可修、中间损坏拒绝打开 | 尽力而为，可能跳过坏块 | 无统一机制 | 无 |
| 空间回收 | 显式阻塞式 compaction（原子 generation 切换） | 后台自动 compaction | 显式 merge/compact | 无 |
| 原子性 | 单条写 + `WriteBatch` 原子批量 | 单条写 + WriteBatch | 单条写 | 无 |
| 范围查询 | 不支持（只有点查） | 原生支持有序迭代 | 不支持 | 取决于数据结构 |
| 并发模型 | 单写者 + 多读者（共享锁只读） | 多线程读写、事务 | 单写者 + 多读者 | 通常无并发保护 |
| 内存占用 | 索引全量常驻，随 live key 增长 | 与 key 数基本无关（有布隆过滤） | 索引全量常驻 | 全量常驻 |
| 可观测/运维 | stats、verify、dump-wal、资源预算、只读 | 丰富 metrics/工具链 | 简单 | 无 |
| 正确性验证 | failpoint + crash matrix + dm 故障实验 | 成熟测试体系 | 简单 | 无 |

下面逐项展开。

## 3. 逐项差异

### 3.1 数据组织：Bitcask 式"日志即数据库"

wal-kv 没有索引文件。磁盘上只有 WAL 段（`g*-s*.wal`）、MANIFEST 和 CURRENT：

```text
<database-directory>/
├── LOCK
├── CURRENT
├── MANIFEST-00000000000000000007
└── g00000000000000000003-s00000000000000000001.wal
```

- 读路径：先查内存索引拿到 `{segment_id, offset, size}`，再 `preadv` 直接读那一段数据。
- 写路径：追加到 active segment，`fdatasync` 后更新内存索引。

这与 LSM 系的区别是结构性的：LSM 把数据分层放在多个 SSTable 里，读可能要查多层并合并；
wal-kv 的读是"哈希索引 + 一次随机读"，在内存放得下 live key 的场景下读路径更简单直接。
代价是索引全量常驻内存，这正是 Bitcask 家族的固有取舍。

### 3.2 写入确认：`fdatasync` 才是提交点

这是 wal-kv 与传统 KV 差异最大、也最"较真"的地方。

一次写严格按照：

```text
validate key/value and reserve index publication slot
  -> encode v2 record and CRC32C
  -> pwritev complete loop at active data_end
  -> fdatasync(active segment)
  -> publish index, sequence and statistics
  -> return success to caller
```

由此得到两个明确的语义：

- **成功返回的操作，进程崩溃后必须存在**（因为确认点在 `fdatasync` 之后）。
- **尚未返回的操作允许存在或不存在**，这是同步存储也无法消除的不确定提交边界。
- `close()` 不是提交操作；真正让数据"活下来"的是 `fdatasync()`。

很多朴素 KV（甚至部分产品级 KV 的默认配置）把"写进内核缓冲区"当作成功，进程崩溃时数据会丢；wal-kv 把确认点推到了"内核保证已落盘"。代价是每次写都同步一次`fdatasync`，吞吐上限明显低于批量/异步落盘的方案——`WriteBatch` 正是为缓解这个代价而提供的：一批操作只同步一次。

### 3.3 崩溃恢复：全量 replay 是唯一事实来源

wal-kv 打开数据库时：

1. 读 CURRENT → 找 MANIFEST → 校验数据库 UUID / revision / feature flags；
2. 打开所有 segment，sealed 段与 manifest 逐字段核对（长度、footer、sequence 范围）；
3. 顺序扫描 WAL，流式 CRC32C 校验，重建内存索引。

恢复不需要"部分索引 + 后台补建"这类机制，也没有 LSM 那种"哪些 SSTable 需要归并"的复杂度。数据量变大后恢复耗时线性增长，所以提供了 `RecoveryLimits`（WAL 字节数、record 数、live key 数、索引内存、恢复时间预算、取消回调）来保护宿主。

### 3.4 损坏处理：宁可拒绝，也不静默跳过

传统 KV 遇到坏记录时常见策略是"跳过并继续"；wal-kv 把损坏分成两类处理：

| 位置 | 处理 |
| --- | --- |
| active segment 末尾的半条 record / 未提交 batch | 截断到最后一个合法 offset（可配置为严格报错） |
| 完整 record 的 CRC 错误、非法 operation、sequence 回退、sealed 段长度不一致、UUID/generation 不一致、中间区域损坏 | 一律 `corruption`，拒绝打开 |

理由很直接：**中间区域损坏无法确定"该跳过多少字节"，静默跳过会让后面的数据错位，产生比损坏本身更危险的结果**。这也是它和"尽力修复"型存储最哲学性的分歧——它选择把不确定性显式暴露给调用方，而不是悄悄吞掉。

### 3.5 空间回收：显式、阻塞、原子

覆盖写和 delete 不会覆盖旧记录，而是追加新记录并留下 tombstone/旧版本，WAL 会持续
增长。回收方式是 compaction：

```text
pin old generation and collect live index entries
  -> write one new active segment
  -> fdatasync(new segment)
  -> publish MANIFEST and CURRENT through temporary files + rename
  -> fsync(database directory)
  -> swap in-memory generation/index
  -> unlink obsolete generation files
```

与 LSM 的差异：

- LSM 的 compaction 是**后台自动**的，用户基本无感，但也因此有复杂的调度与写放大；
- wal-kv 的 compaction 是**显式调用、阻塞写入**的维护操作，行为可预测、易测试；
- "原子发布"通过临时文件 + rename + 目录 fsync 实现：任何时刻要么旧 generation
  完整可用，要么新 generation 完整可用，崩溃后 recovery 自动收敛。

`get()` 通过 `shared_ptr<SegmentFile>` 固定打开 fd 后再读，所以 compaction 即使unlink 旧文件，已经开始读的请求仍能通过旧 inode 安全读完——这是"旧读者在文件被替换后继续读完"这一正确性主线的实现。

### 3.6 并发模型：单写者 + 多读者

wal-kv 的并发模型非常简单：

- 所有写操作由单个 writer mutex 串行化；
- 读操作只在"查索引 + 固定 generation"的极短窗口持共享锁，物理 I/O 在锁外；
- `OpenOptions::read_only` 提供共享锁只读句柄，多个读者进程可并存；
- 第二个独占写实例会得到 `kLockBusy`。

对比：

- LSM 系支持多写者、事务、MVCC，能力强但并发正确性极难验证；
- wal-kv 用"单写者"换来了可完整推演的正确性——这也是它敢把 failpoint 铺满写路径
  的原因：状态机足够简单，才有底气穷举崩溃点。

### 3.7 原子批量写：`WriteBatch`

`WriteBatch` 把多条 put/delete 编码成 `BEGIN + operations + COMMIT`：

- 只做一次 `fdatasync`，整批原子可见；
- 崩溃后要么整批可见、要么整批不可见，未提交 batch 从 BEGIN 整批截断；
- 返回 COMMIT 记录的 `OperationId`。

这相当于 LSM 系 WriteBatch 的持久化版本，但语义更严格（RocksDB 的 WriteBatch 在
进程崩溃时也依赖 WAL，行为类似；wal-kv 把"必须同步落盘"写进了契约）。

### 3.8 没有范围查询与排序

wal-kv 只有点查（`get`），没有迭代器、前缀扫描、有序遍历。这是与 LSM 系最直观的
能力差距：

- LSM/B-tree 天然有序，支持范围查询；
- Bitcask 系（含 wal-kv）的内存哈希索引不支持有序遍历，要支持需要换索引结构（跳表/B+树），那是另一个项目。

选择点查优先，意味着实现、测试和推理都大幅简化，代价是使用场景受限。

### 3.9 身份与可观测性

传统朴素 KV 通常没有"操作身份"概念。wal-kv 给每次操作分配
`OperationId = {database_uuid, generation, sequence}`：

- 客户端可以把确认过的 `OperationId` 记下来，用于对账/去重；
- compaction 会推进 generation 并重新编号，因此不同 generation 的 ID 不会冲突；
- `stats()` 提供 live keys、WAL 字节、可回收空间、同步次数、恢复耗时、poisoned 状态等；
- `verify` / `dump-wal` 以共享锁只读检查，不修改数据。

### 3.10 路径加固与资源预算

这不是普通 KV 会考虑的事，但 wal-kv 做了：

- `--strict-path`：拒绝父路径 symlink/magic-link，用 `openat2`（或逐组件`O_NOFOLLOW` 回退）打开，并核对打开 fd 的 inode 与目录项一致；
- `RecoveryLimits`：恢复阶段的字节数/记录数/key 数/内存/时间预算 + 取消回调，防止异常数据拖垮宿主。

### 3.11 验证手段：把"崩溃"变成可测试的

大多数 KV 的崩溃行为靠"拔电试试"，wal-kv 提供三层验证：

1. **failpoint**：编译期注入确定性崩溃点（写前缀、fdatasync 前后、索引发布前后、
   batch、轮转、compaction 各阶段），受控 worker 精确停在指定位置；
2. **crash matrix**：每个崩溃点由父进程杀掉子进程再重开，断言确认边界；
3. **块设备故障实验**：sparse image + loop + device-mapper 注入 `error` /`flakey-error` / `flakey-drop`，覆盖 `fdatasync` 之外的设备层故障。

这套东西的根源还是"状态机足够简单"——单写者、append-only、原子发布，让每个崩溃点的期望结果都可以被精确枚举。

## 4. 它刻意不做的事（不是缺陷，是范围）

| 不做 | 原因 |
| --- | --- |
| 范围查询 / 迭代器 | 内存哈希索引不支持，换有序索引是另一个项目 |
| 后台自动 compaction | 显式阻塞式更可预测、可测试；后台调度会引入复杂状态 |
| 多写者 / 事务 / MVCC | 单写者模型是正确性可穷举的前提 |
| 大规模数据（TB 级） | 索引全量常驻内存，恢复全量扫描 |
| 跨主机 / 多副本 | 单机单目录，`flock` 明确拒绝第二写者 |
| 数据加密 | 不承诺安全沙箱，`strict_path` 只是可选加固 |
| Linux 以外的平台 | CMake 直接拒绝，I/O 路径依赖 Linux 系统调用 |

## 5. 适用与不适用场景

**适合：**

- 嵌入式 / 边缘设备上的单机持久化 KV，live key 规模能装进内存；
- 对"崩溃后不丢已确认写入"有硬性要求的场景（状态机、计费、任务队列的幂等锚点）；
- 学习存储引擎：代码量小、正确性契约清晰、崩溃点可穷举，是很好的教学样本；
- 需要"可验证的持久化"而不是"尽力而为的持久化"的组件。

**不适合：**

- 需要范围查询、大数据量、多写者事务的应用——请直接选 RocksDB/SQLite/etcd 等；
- 追求极致写吞吐且能接受异步落盘语义的应用（每次写同步 `fdatasync` 是硬开销）；
- 需要多机复制/容灾的场景。

## 6. 从朴素 KV 到 wal-kv：每一步解决什么问题

一个"内存 map + fwrite"的朴素 KV 存在这些隐患，wal-kv 的每个特性正好对应一个：

| 朴素 KV 的问题 | wal-kv 的解法 |
| --- | --- |
| 崩溃时只写了一半记录 | 每条记录带 64B header + CRC32C trailer，半条记录按尾部修复 |
| fwrite 返回但没落盘，断电丢失 | 确认点改为 `pwritev` 完整写 + `fdatasync` |
| 无法知道哪些是最后成功的数据 | CURRENT/MANIFEST 原子发布，崩溃后恢复可判定 |
| 旧版本和 tombstone 永远占着磁盘 | 显式 compaction + 原子 generation 切换 |
| 多个进程同时写把文件写乱 | `flock` 独占锁，第二个写者直接拒绝 |
| 内存索引和磁盘不一致 | 索引由 WAL 全量 replay 重建，replay 有资源预算保护 |
| 损坏后悄悄跳过，数据错位 | 损坏分类：尾部可修，中间损坏拒绝打开 |

## 7. 一句话总结

wal-kv 不是"功能更少的 RocksDB"，而是"**把持久化语义做到极致简单的 Bitcask 风格引擎**"：它用单写者、append-only WAL、原子 generation 发布和可穷举的崩溃点，换来了传统普通 KV 很少能给出的保证——**确认成功的写入，在进程崩溃后一定还在**；其余能力（范围查询、后台 compaction、多写者）都被有意牺牲掉了。
