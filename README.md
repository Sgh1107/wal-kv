# wal-kv

`wal-kv` 是一个面向 Linux 的轻量级嵌入式持久化 KV 引擎（C++17，无第三方依赖，构建只需要 CMake 与系统 Threads 库）。它用 append-only WAL、`pwritev`、`fdatasync`、CRC32C、启动 replay 与原子 generation 发布，把一次写入从"内存里改好了"推进到"进程崩溃后仍能恢复"。

它不试图替代 LevelDB/RocksDB。这个项目专注于存储引擎最容易说错、也最值得亲手实现的主线：

- 什么时候可以确认一次写成功？
- 半条 WAL（torn write）怎么处理？
- 完整坏记录为什么不能静默修复？
- compaction 如何原子切换 generation？
- 旧读者如何在文件被替换后继续安全读完？

> 本项目属于 `cpp-sys-labs` 第 3 层「造运行时」，覆盖操作系统三大支柱中的持久化；思路对标 Bitcask 的内存索引与数据库 WAL，但保持单机、小型、可完整阅读。当前版本 0.3.0。

## 目录

- [特性一览](#特性一览)
- [快速开始](#快速开始)
- [正确性契约](#正确性契约)
- [项目架构](#项目架构)
- [磁盘布局](#磁盘布局)
- [代码文件结构](#代码文件结构)
- [C++ 库 API](#c-库-api)
- [命令行参数](#命令行参数)
- [使用场景与实战](#使用场景与实战)
- [错误与诊断](#错误与诊断)
- [测试与性能基线](#测试与性能基线)
- [权限与文件系统假设](#权限与文件系统假设)
- [边界与不做什么](#边界与不做什么)
- [阅读建议](#阅读建议)

## 特性一览

| 能力 | 当前行为 | 关键机制 |
| --- | --- | --- |
| **持久化写入** | `put/delete` 成功返回后可在进程重启时恢复 | `pwritev -> fdatasync -> index publish` |
| **启动恢复** | 顺序扫描 WAL，重建 key 到 record offset 的内存索引 | buffered scanner + streaming CRC32C |
| **残缺尾部修复** | 只截断 active segment 最后的半条 record 或未提交旧 batch | last-valid offset + `ftruncate` + `fdatasync` |
| **坏数据诊断** | CRC、magic、identity、sequence、manifest 错误会拒绝打开 | `StorageError` + file/segment/offset context |
| **空间回收** | 重写 live key 到新 generation，清除旧版本和 tombstone | blocking compaction + atomic CURRENT publication |
| **并发访问** | 多线程 `get/put/delete` 安全；写入串行，读取短暂持共享锁 | writer mutex + generation-pinned fd |
| **原子批量写** | `WriteBatch` 一次提交多条 put/delete，单次 `fdatasync` 整体确认 | BEGIN/COMMIT batch record |
| **WAL 分段轮转** | 可配置 active segment 上限，写满后 seal 并原子切换新段 | segment footer + MANIFEST/CURRENT 原子发布 |
| **只读打开** | 共享锁只读实例，可与多个读者并存且不修改文件 | `OpenOptions::read_only` |
| **数据库身份** | 操作可用 UUID、generation、sequence 唯一标识 | `OperationId` |
| **资源保护** | 可限制 WAL 大小、record 数、live key、索引内存和恢复时间 | `RecoveryLimits` |
| **路径加固** | 可拒绝父路径 symlink/magic-link，并核对打开文件的 inode | `--strict-path` + `openat`/file identity |
| **离线检查** | 不修改数据库地验证或转储物理 WAL | `verify` / `dump-wal` + shared `flock` |

## 快速开始

### 编译

本项目是独立 CMake 工程，也可由上层仓库通过 `add_subdirectory` 引入：

```bash
cd wal-kv
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```

要求：Linux、CMake 3.20+、C++17、GCC 12+ 或 Clang 15+（项目在 CMake 配置阶段就会拒绝非 Linux 平台）。

构建开关：

| CMake 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `WAL_KV_BUILD_TESTS` | `ON` | 构建自包含 CTest |
| `WAL_KV_BUILD_DEMOS` | `ON` | 构建 basic demo；测试开启时 crash worker 仍会构建 |
| `WAL_KV_BUILD_BENCHMARKS` | `ON` | 构建可选性能基线程序 |
| `WAL_KV_ENABLE_FAILPOINTS` | `OFF` | 编译确定性崩溃点；生产构建保持关闭 |

主要产物：

```text
build/libwal_kv.a
build/wal-kv
build/demos/wal-kv-basic-demo
build/demos/wal-kv-crash-worker
build/benchmarks/wal-kv-bench
build/tests/wal-kv-*-tests
```

只构建生产库和 CLI：

```bash
cmake -S . -B build-minimal -DCMAKE_BUILD_TYPE=Release \
  -DWAL_KV_BUILD_TESTS=OFF \
  -DWAL_KV_BUILD_DEMOS=OFF \
  -DWAL_KV_BUILD_BENCHMARKS=OFF
cmake --build build-minimal -j$(nproc)
```

安装后可通过 CMake package 使用：

```bash
cmake --install build-minimal --prefix /tmp/wal-kv-install
```

```cmake
find_package(wal_kv CONFIG REQUIRED)
target_link_libraries(my_program PRIVATE wal_kv::wal_kv)
```

### 命令行快速体验

```bash
BIN=./build/wal-kv
DB=/tmp/wal-kv-example
rm -rf "$DB"

$BIN --db "$DB" put language C++17
$BIN --db "$DB" put mode durable
$BIN --db "$DB" put-batch alpha one beta two
$BIN --db "$DB" get language
$BIN --db "$DB" stats
$BIN --db "$DB" verify
```

典型输出：

```text
ok operation=<database-uuid>:1:1
C++17
verify ok database_uuid=<database-uuid> generation=1 segments=1 logical_records=2 ...
```

每条 CLI 命令都会重新打开数据库，因此上面的 `get` 和 `verify` 同时也是最小重启恢复演示。

## 正确性契约

### 写入确认

一次普通写入严格按以下顺序执行：

```text
validate key/value and reserve index publication slot
  -> encode v2 record and CRC32C
  -> pwritev complete loop at active data_end
  -> fdatasync(active segment)
  -> publish index, sequence and statistics
  -> return success to caller
```

- 已成功返回的操作，进程崩溃并重新打开后必须存在。
- 尚未返回的操作允许存在或不存在，这是同步存储也无法消除的不确定提交边界。
- append 或同步失败后实例进入 poisoned 状态，拒绝继续写入，避免在不确定尾部后追加。
- `close()` 不是提交操作；真正的确认点是写路径中的 `fdatasync()`。

### 批量写确认

`WriteBatch` 把多条 put/delete 编码为 `BEGIN + operations + COMMIT` 三段记录，只做一次
`fdatasync`：

- 成功返回后整批立即可见，返回的 `OperationId` 是 COMMIT 记录的 sequence。
- 崩溃后要么整批可见、要么整批不可见；未提交 batch 从 BEGIN 起整批截断（与旧 v2 batch 相同）。
- 一批只产生一次 `fdatasync`，`wal_records` 只统计操作数，`physical_records` 额外计入
  BEGIN/COMMIT。
- batch 大小受 `RecoveryLimits::max_batch_operations` / `max_batch_bytes` 约束。

### 恢复与损坏分类

- active segment 末尾的 incomplete header/payload/trailer 可以截断到最后合法 offset。
- 旧 v2 batch 只有完整 `BEGIN + operations + COMMIT` 才一次性应用；缺 COMMIT 时从 BEGIN 整批截断。
- 完整 record 的 CRC 错误、非法 operation、sequence 回退、sealed segment 长度不一致、UUID/generation 不一致和中间区域损坏都属于 corruption，不能静默跳过。
- `--no-tail-repair` 可把恢复切换为严格模式，发现残缺尾部时只报错、不修改文件。
- generation 内 sequence 耗尽后普通写入拒绝，但可读实例仍可 `compact()` 到新 generation，从 sequence 1 恢复写能力。

### 分段轮转

`OpenOptions::max_segment_bytes > 0` 时，写路径在每次提交后检查 active segment，一旦
`data_end` 达到阈值就执行一次原子轮转：

```text
write footer + fdatasync(old segment)
  -> create new active segment + fdatasync
  -> publish MANIFEST/CURRENT atomically
  -> swap in-memory generation
```

- 崩溃发生在 manifest 发布前：recovery 截断未发布的 footer，孤儿 segment/manifest 在下次打开时清理。
- 崩溃发生在发布后：按新 manifest 打开，旧段按 sealed 校验，数据不丢失。
- 轮转不改变 generation 号，只推进 manifest revision；sequence 跨段连续。

### Compaction 发布

```text
pin old generation and collect live index entries
  -> write one new active segment
  -> fdatasync(new segment)
  -> publish MANIFEST and CURRENT through temporary files + rename
  -> fsync(database directory)
  -> swap in-memory generation/index
  -> unlink obsolete generation files
```

`get()` 先用 `shared_ptr<SegmentFile>` 固定 generation 的打开 fd，再释放状态锁执行 `preadv`。因此 compaction 即使切换并 unlink 旧文件，已经开始的读取仍能通过旧 inode 安全读完。

## 项目架构

```text
 C++ consumer                     wal-kv CLI
      |                               |
      | Database API                  | command/options
      v                               v
+--------------------- wal_kv static library ----------------------+
| database.cpp        public PImpl forwarding                       |
| database_engine_v2  get / sync writer / stats / compaction        |
|                                                                  |
| write path                   open/read path                      |
| storage_format_v2            storage_v2                          |
| record_io_v2                 wal_scanner_v2                      |
| file_io + crc32c             recovery_v2 -> in-memory index      |
|                                                                  |
| generation_builder_v2        inspection_v2                       |
| compacted generation         verify / dump-wal                   |
+------------------------------------------------------------------+
          | WAL segment fd                 | MANIFEST / CURRENT
          +-------------------- filesystem -------------------------+
```

## 磁盘布局

```text
<database-directory>/
├── LOCK
├── CURRENT
├── MANIFEST-00000000000000000007
└── g00000000000000000003-s00000000000000000001.wal
```

| 文件 | 作用 |
| --- | --- |
| `LOCK` | `flock` 锁文件；普通数据库实例使用独占锁，inspection 使用共享锁 |
| `CURRENT` | 带校验的固定大小指针，选择当前 manifest revision |
| `MANIFEST-*` | 绑定 database UUID、generation、feature flags 和有序 segment 清单 |
| `g*-s*.wal` | 带 segment identity 的 append-only WAL；默认只有一个 active segment，启用轮转后同一 generation 可含多个 sealed segment 与一个 active segment |

v2 record 由 64-byte header、key/value payload 和 8-byte trailer 组成。所有整数逐字段按 little-endian 编码，不直接序列化 C++ struct；CRC32C 覆盖 header 与 payload，校验值连同 `END2` magic 放在 trailer。sequence 在 generation 内严格递增，`UINT64_MAX` 保留为 exhausted sentinel。segment header/footer、manifest、CURRENT 同样带 magic、版本号与 CRC32C。v2 格式用 `BEGIN/COMMIT` batch 记录表达原子批量写入：公开 API 的 `WriteBatch` 直接写出这种 batch，recovery 也能正确重放旧版本写入的 batch。

## 代码文件结构

```text
wal-kv/
├── CMakeLists.txt                    # 静态库、CLI、可选 demo/test/benchmark、安装导出
├── README.md                         # 项目文档
├── include/wal_kv/
│   ├── database.hpp                  # Database、OpenOptions、RecoveryLimits
│   ├── error.hpp                     # StorageError、ErrorKind、ErrorContext
│   ├── operation_id.hpp              # UUID、OperationId、DatabaseIdentity
│   └── stats.hpp                     # 运行、恢复、空间与故障统计
├── src/
│   ├── database.cpp                  # public PImpl 包装
│   ├── database_engine_v2.cpp        # CRUD、锁、poison、stats、阻塞式 compaction
│   ├── storage_v2.cpp                # 目录/路径、LOCK、segment、MANIFEST/CURRENT 发布
│   ├── storage_format_v2.cpp         # little-endian v2 codec 与格式校验
│   ├── wal_scanner_v2.cpp            # buffered scan、streaming CRC、旧 batch 原子 replay
│   ├── recovery_v2.cpp               # replay、索引重建、尾部修复与资源预算
│   ├── generation_builder_v2.cpp     # compaction 新 generation 构建
│   ├── record_io_v2.cpp              # record append、validated value read
│   ├── inspection_v2.cpp             # verify / dump-wal 共用检查器
│   ├── file_io.cpp                   # RAII fd、short I/O、EINTR、sync、checked offset
│   ├── file_lock.cpp                 # 独占/共享 flock
│   ├── crc32c.cpp                    # portable table-driven CRC32C
│   ├── failpoint.cpp                 # 可选确定性崩溃点
│   ├── cli.cpp                       # 文本 CLI 与稳定退出码
│   └── *.hpp                         # 内部模型、checked arithmetic、endian、recovery budget 等
├── demos/
│   ├── basic_demo.cpp                # CRUD -> reopen -> compact 完整示例
│   └── crash_worker.cpp              # crash matrix 的受控子进程
├── tests/                            # codec/CRUD/batch/rotation/recovery/corruption/compact/concurrency/CLI/crash
├── benchmarks/wal_kv_bench.cpp       # 同步写、随机读、恢复、compaction 性能基线
├── scripts/
│   ├── run_crash_matrix.sh           # failpoint crash-recovery
│   ├── run_block_fault_experiment.sh # disposable loop + dm 故障实验
│   └── run_benchmarks.sh             # 多轮 benchmark 入口
└── cmake/wal_kvConfig.cmake.in       # find_package 安装配置
```

## C++ 库 API

```cpp
#include <wal_kv/database.hpp>

auto db = wal_kv::Database::open("/var/lib/example.wkv");

const wal_kv::OperationId put_id = db->put_with_id("language", "C++17");
if (const auto value = db->get("language")) {
    // *value == "C++17"
}

wal_kv::WriteBatch batch;
batch.put("alpha", "one");
batch.put("beta", "two");
batch.erase("obsolete");
const wal_kv::OperationId batch_id = db->write_batch(std::move(batch));  // one fdatasync

const wal_kv::EraseResult erased = db->erase_with_id("language");
db->compact();
const wal_kv::Stats stats = db->stats();
```

key/value 都是二进制字节串：key 为 1 到 64 KiB，value 可以为空且最大 16 MiB。CLI 参数不能携带 NUL，因此完整二进制输入应使用库 API。

公共操作：

| API | 语义 |
| --- | --- |
| `Database::open(path, options)` | 加锁、打开或创建 v2 数据库、replay WAL |
| `get(key)` | 返回 `std::optional<std::string>`；不存在时为 `std::nullopt` |
| `put/put_with_id` | 同步持久化 value；后者返回稳定 `OperationId` |
| `write_batch(batch)` | 原子提交整批 put/delete，单次同步；返回 COMMIT 的 `OperationId` |
| `erase/erase_with_id` | 写入 tombstone；后者同时返回 key 是否存在和操作 ID |
| `compact()` | 阻塞式重写 live records 并原子推进 generation |
| `identity()` | 返回 database UUID 与当前 generation |
| `stats()` | 返回逻辑、物理、恢复、空间、同步与故障状态 |

`OperationId` 是 `{database_uuid, generation, sequence}`，文本形式为 `<uuid>:<generation>:<sequence>`。compaction 创建新 generation 并重新编号，因此 ID 不会与旧 generation 中的操作冲突。

### OpenOptions 与恢复预算

```cpp
wal_kv::OpenOptions options;
options.create_if_missing = false;
options.truncate_incomplete_tail = false;
options.strict_path_resolution = true;
options.scanner_buffer_bytes = 2U << 20;
options.max_segment_bytes = 64ULL << 20;  // 0 = 不轮转（默认）
options.read_only = false;
options.recovery_limits.max_wal_bytes = 8ULL << 30;
options.recovery_limits.max_records = 20'000'000;
options.recovery_limits.max_live_keys = 5'000'000;
options.recovery_limits.max_index_bytes = 1ULL << 30;
options.recovery_limits.max_recovery_time = std::chrono::seconds(30);
```

- `scanner_buffer_bytes`：scan/replay 复用的读缓冲，默认 2 MiB，合法范围 4 KiB – 64 MiB。
- `max_segment_bytes`：active segment 轮转阈值；0 表示不轮转，最小合法值为 137 字节
  （segment header + 一条最小 record）。
- `read_only`：以共享锁只读打开，不创建/修复任何文件；`put/erase/compact` 会以
  `kInvalidArgument` 失败。写者持有独占锁时只读打开会得到 `kLockBusy`。
- `RecoveryLimits` 中 `max_batch_operations`（默认 65536）与 `max_batch_bytes`（默认 256 MiB）同时约束 `WriteBatch` 写入与旧 v2 batch 恢复的上限；`max_recovery_time` 为 0 表示不限时。
- `RecoveryLimits::cancelled` 还可接收回调，让嵌入式宿主主动取消超时之外的长恢复。

同一 `Database` 实例支持多线程调用。写操作由单 writer mutex 串行；读取只在查索引和固定 generation 时持共享锁，物理 I/O 在锁外完成。析构不能与成员调用并发，实例也不应在多线程进程 `fork()` 后继续使用。

### Stats 字段

| 字段 | 含义 |
| --- | --- |
| `live_keys` | 当前索引中的 live key 数 |
| `wal_records` | 逻辑 record 总数（含历史版本与 tombstone） |
| `physical_records` | 物理 record 数（兼容旧 batch 时可能大于逻辑数） |
| `tombstones` | 尚未回收的 delete record 数 |
| `wal_bytes` | 当前 WAL 文件字节数 |
| `live_value_bytes` | live key 的 value 字节数 |
| `reclaimable_bytes` | `wal_bytes - live_record_bytes` 的可回收估算上界 |
| `last_sequence` | 当前 generation 内最后分配的 sequence |
| `fdatasync_count` | 已确认同步写次数（compaction/轮转的同步也会计入） |
| `generation` | 当前 generation 号 |
| `segment_count` / `sealed_segment_count` | 当前 generation 的 segment 数与已 sealed 数 |
| `recovered_tail_bytes` | 上次打开时修复的尾部/未发布 footer 字节数 |
| `recovery_scanned_bytes` / `recovery_latency_ns` | 上次打开的扫描量与耗时 |
| `poisoned` / `read_failure` | 实例故障状态 |

## 命令行参数

命令：

| 命令 | 说明 |
| --- | --- |
| `put <key> <value>` | 同步写入并打印 `OperationId` |
| `put-batch <key> <value> [<key> <value> ...]` | 原子批量 put（成对参数），单次同步 |
| `get <key>` | 输出 value；key 不存在返回退出码 3 |
| `delete <key>` | 写 tombstone，输出此前是否存在及 `OperationId` |
| `stats` | 输出 key、record、空间、恢复、generation 和故障统计 |
| `identity` | 输出 database UUID 和 generation |
| `verify` | 共享锁下严格扫描，不修复尾部 |
| `dump-wal` | 严格扫描并输出每条物理 record 的文本预览 |
| `compact` | 阻塞式压缩并输出新 generation |

全局选项：

| 参数 | 说明 |
| --- | --- |
| `--db <dir>` | 数据库目录，除 `--help` 外必填 |
| `--no-create` | 目录或数据库不存在时拒绝创建 |
| `--no-tail-repair` | active tail 不完整时只报 corruption，不截断 |
| `--strict-path` | 拒绝父路径 symlink/magic-link，并核对 segment identity |
| `--scanner-buffer-bytes <n>` | scanner 复用 buffer 大小（4 KiB – 64 MiB） |
| `--max-segment-bytes <n>` | active segment 轮转阈值；0 表示不轮转（默认） |
| `--max-wal-bytes <n>` | 恢复最多接受的 WAL 字节数 |
| `--max-records <n>` | 恢复最多接受的逻辑 record 数 |
| `--max-live-keys <n>` | 最多重建的 live key 数 |
| `--max-index-bytes <n>` | 内存索引估算上限 |
| `--max-batch-operations <n>` | 兼容旧 v2 batch 的 operation 上限 |
| `--max-batch-bytes <n>` | 兼容旧 v2 batch 的 payload 上限 |
| `--recovery-timeout-ms <n>` | open/inspection 的恢复时间预算；0 表示不限制 |

CLI 只提供稳定文本输出，不支持 JSON/JSONL。`get` 在 value 后补换行；需要逐字节无附加输出时使用库 API。

退出码：

| code | 含义 |
| ---: | --- |
| 0 | 成功 |
| 1 | 未分类运行错误 |
| 2 | 参数或命令错误 |
| 3 | `get` key 不存在 |
| 4 | 数据库锁冲突 |
| 5 | I/O 错误 |
| 6 | corruption、unsupported format 或 migration required |
| 7 | poisoned 或 sequence exhausted |
| 8 | recovery resource exhausted 或 cancelled |

## 使用场景与实战

### 场景 1：验证 durable CRUD、重启恢复和空间回收

`basic_demo` 会覆盖写 `alpha`、删除 `beta`、关闭并重新打开数据库，再执行 compaction：

```bash
cmake --build build --target wal-kv-basic-demo
rm -rf /tmp/wal-kv-basic
./build/demos/wal-kv-basic-demo /tmp/wal-kv-basic
```

看什么：

- reopen 后 `alpha=three`、`beta=not-found`，说明 replay 恢复了最终逻辑状态。
- compaction 后 `wal_bytes` 和 record 数下降，但 key/value 不变。
- `fdatasync_count` 与已确认的同步写次数一致。

### 场景 2：检查 WAL 中实际写了什么

```bash
$BIN --db "$DB" put alpha one
$BIN --db "$DB" put alpha two
$BIN --db "$DB" delete mode
$BIN --db "$DB" dump-wal
```

输出按物理顺序展示 segment、offset、sequence、operation、key、value 大小和受限预览：

```text
record=0 segment=1 offset=64 sequence=1 operation=put key="language" value_bytes=5 ...
record=1 segment=1 offset=... sequence=2 operation=put key="mode" value_bytes=7 ...
dump ok database_uuid=<database-uuid> generation=1 segments=1 ...
```

`dump-wal` 对不可打印字节使用 `\xNN`，value 默认最多预览 64 bytes；它不会执行目标代码，也不会修改数据库。

### 场景 3：判断是否值得 compact

覆盖写和 delete 会留下旧 record/tombstone。先看统计，再压缩：

```bash
$BIN --db "$DB" stats | grep -E 'wal_records|tombstones|wal_bytes|reclaimable_bytes|generation'
$BIN --db "$DB" compact
$BIN --db "$DB" stats | grep -E 'wal_records|tombstones|wal_bytes|reclaimable_bytes|generation'
```

看什么：`generation` 增加，`tombstones` 归零，`wal_records` 收敛到 live key 数，`reclaimable_bytes` 明显下降。compaction 会阻塞写入，因此它是显式维护操作，不是后台任务。

### 场景 4：验证残缺尾部与完整损坏的区别

恢复测试覆盖 header、payload、trailer 的不同截断位置、严格不修复模式、旧 batch 和旧多 segment：

```bash
ctest --test-dir build -R '^wal-kv-recovery-tests$' --output-on-failure
```

损坏测试会翻转 CRC/header 并制造 sequence 回退，确认这些情况被拒绝而不是跳过：

```bash
ctest --test-dir build -R '^wal-kv-corruption-tests$' --output-on-failure
```

生产环境只做只读检查时使用：

```bash
$BIN --db "$DB" --no-create --no-tail-repair verify
```

### 场景 5：精确控制崩溃位置

failpoint 构建会在单条写入、批量写入、segment 轮转和 compaction 的关键点让受控 worker 立即退出，再由父测试重新打开数据库检查确认边界：

```bash
scripts/run_crash_matrix.sh
```

脚本把构建放在 `${TMPDIR:-/tmp}/wal-kv-failpoint-build`，不会污染源码目录。默认构建未启用 failpoint，因此普通 CTest 中 crash-recovery 用例按约定 skip，不应写成 passed。

### 场景 6：块设备错误实验

需要观察 `fdatasync` 之外的块设备故障时，可在一次性 sparse image + loop + device-mapper 上运行：

```bash
sudo scripts/run_block_fault_experiment.sh \
  --wal-kv "$PWD/build/wal-kv" \
  --crash-worker "$PWD/build/demos/wal-kv-crash-worker" \
  --confirm LOOP_DEVICE_ONLY \
  --fault-mode error \
  --filesystem ext4
```

该脚本拒绝真实块设备路径，只接受自己创建的 disposable loop 环境。它需要 root、`dmsetup`、`losetup` 和对应文件系统工具，不进入默认 CTest，也不能在未实际执行时宣称通过。

### 场景 7：批量写与 segment 轮转

批量写把多条操作合并为一次同步确认：

```bash
$BIN --db "$DB" put-batch alpha one beta two
$BIN --db "$DB" stats | grep -E 'wal_records|physical_records|fdatasync_count'
```

`wal_records` 计入 2 条操作、`physical_records` 计入 4 条（BEGIN/COMMIT + 2 操作）、
`fdatasync_count` 只增加 1。库 API 的 `WriteBatch` 还支持在批量中混入 delete。

启用 segment 轮转后，同一 generation 会包含多个 sealed segment 与一个 active segment，
reopen/verify/compact 都无需特殊处理：

```bash
$BIN --db "$DB" --max-segment-bytes 67108864 stats | grep -E 'segment_count|sealed_segment_count'
$BIN --db "$DB" compact
$BIN --db "$DB" stats | grep -E 'segment_count|sealed_segment_count'
```

`compact` 会把所有段收敛回单个 active segment。

## 错误与诊断

库错误使用 `wal_kv::StorageError`：

- `kind()` 给出稳定的 `ErrorKind` 分类。
- `code()` 在系统调用失败时携带 `std::error_code`。
- `context()` 可携带 file、generation、segment id、offset、record ordinal、field、expected/actual。
- `std::bad_alloc` 保持标准 C++ 异常语义，不伪装成存储错误。

CLI 会把类型和关键位置写到 stderr，例如：

```text
wal-kv: kind=corruption record CRC32C is invalid [file=g...-s....wal offset=4096]
```

实例一旦进入 `poisoned=true` 或 `read_failure=true`，读写类操作会明确失败，不会继续在未知状态上读写；`stats()` 仍可用来读取故障标志。

## 测试与性能基线

项目使用 CTest 和自包含 C++ 测试：

| CTest target | 覆盖重点 |
| --- | --- |
| `wal-kv-codec-tests` | CRC32C vector、v2 codec round-trip、长度边界 |
| `wal-kv-database-tests` | CRUD、binary data、reopen、参数/锁/迁移错误 |
| `wal-kv-batch-tests` | 原子批量提交、同批重复 key、二进制数据、限额与 compaction |
| `wal-kv-rotation-tests` | 分段 seal、最小阈值、中断轮转修复、孤儿文件清理与 inspection |
| `wal-kv-recovery-tests` | 多位置截断、严格模式、旧 batch、旧多 segment |
| `wal-kv-corruption-tests` | CRC、header 和 sequence regression 拒绝 |
| `wal-kv-compaction-tests` | live state、空库、stale temp、sequence exhausted 自救 |
| `wal-kv-concurrency-tests` | 多线程 get/put/delete 与同步计数 |
| `wal-kv-cli-smoke` | 文本命令、退出码、已移除选项拒绝 |
| `wal-kv-crash-recovery` | failpoint 下单条写入、批量写入、segment 轮转和 compaction 的崩溃边界 |

benchmark 不是正确性测试，它只记录同步写吞吐、随机读吞吐、reopen 恢复耗时、compaction 耗时、扫描字节和回收空间，用来发现优化前后的性能退化：

```bash
./build/benchmarks/wal-kv-bench \
  --db-root /tmp/wal-kv-bench \
  --operations 1000 \
  --key-space 250 \
  --key-bytes 24 \
  --value-bytes 128 \
  --repeat 5
```

它输出每轮 `kind=sample` 和跨轮 `kind=median`。结果受 page cache、文件系统、设备缓存和 `fdatasync` 实现影响，不能冒充 cold-cache 或真实断电性能。

## 权限与文件系统假设

- 普通 CRUD、恢复、inspection 和 compaction 不需要 root，只需要数据库父目录的相应权限。
- 一个普通 `Database` 实例持有独占 `flock`；第二个写实例会得到 `kLockBusy`。
- `OpenOptions::read_only` 实例持有共享锁，可多个并存；写者占用独占锁期间只读打开同样得到 `kLockBusy`。
- `verify/dump-wal` 使用共享锁，但不能越过正在持有独占锁的 writer。
- 默认承诺受信任目录上的本地 Linux 文件系统；不承诺 NFS、多主机共享目录或失信硬件缓存。
- `strict_path_resolution` 是可选 hardening，不把本项目提升为对抗恶意目录所有者的安全沙箱。
- device-mapper 块故障实验需要 root，且只能在脚本创建的一次性 loop image 上运行。

## 边界与不做什么

- Linux only：CMake 在非 Linux 平台直接报错。
- 单机单写者：一个数据库目录同一时刻只能有一个独占写实例；共享锁只读实例可多个并存；没有多进程并发写、没有跨主机复制。
- 没有后台/自动 compaction、没有快照与备份工具、没有数据加密。
- 内存索引全量常驻：live key 越多，索引越大，可用 `RecoveryLimits` 在打开时限制。
- 没有提供 legacy v1 → v2 的迁移工具；发现旧 `data.wal` 会明确报 `kMigrationRequired`。

## 阅读建议

建议按以下顺序阅读源码（从公共接口到内部实现）：

1. `include/wal_kv/database.hpp` —— 公共 API、`OpenOptions`、`RecoveryLimits`
2. `src/storage_format_v2.*` —— 磁盘格式：segment/manifest/CURRENT/record 的编解码与校验
3. `src/wal_scanner_v2.*` —— buffered 顺序扫描、streaming CRC、旧 batch 原子重放
4. `src/recovery_v2.*` —— 启动 replay、索引重建、尾部修复与资源预算
5. `src/database_engine_v2.*` —— CRUD 主路径、writer mutex、poison、stats、compaction 编排
6. `src/storage_v2.*` —— 目录/路径、LOCK、segment、MANIFEST+CURRENT 发布与清理
7. `src/generation_builder_v2.*` —— compaction 新 generation 构建
8. `src/record_io_v2.*` —— record append 与 indexed read
9. `src/inspection_v2.*` —— verify / dump-wal
