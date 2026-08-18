# wal-kv TODO

> 本文档由通读代码与文档后整理，按主题分组（组内不表示优先级）。
> 每条尽量给出文件/行号引用，便于后续逐项跟进。

## 1. 版本语义与文档「去 v2 化」收尾

项目磁盘格式目前只有一套（`kFormatVersion = 2` + magic 中的 `'2'` 只是格式自标识，
并非「v1/v2 两套并存」）。README 中的命名残留已清理，但代码与其余文档还有收尾项：

- [x] 统一 `docs/` 下残留的「v2 / legacy v1」表述（README 已清理）：
  - `docs/compared-with-traditional-kv.md` L66（`encode v2 record`）
  - `docs/top-11-interview-questions.md` L73、L80（`v2 记录`、`kFormatVersion = 2 与 legacy v1`）
  - `docs/top-11-interview-answers.md` L160-175（magic 里的 `'2'`、`legacy v1`）
- [ ] 明确磁盘格式版本标记的去留：`kFormatVersion = 2`（`src/storage_format.hpp` L21）与
  magic 中的 `'2'`（`WKS2/WKF2/WKR2/END2/WKM2/WKC2`，`src/storage_format.cpp` L22-28）
  是真实落盘标记。推荐保留（改掉会让既有数据库无法打开），并统一口径为
  「版本号只是格式自标识，项目只有一套格式」。`docs/top-11-interview-answers.md`
  L173-175 已给出这一结论，需回写到 README 与其他文档。
- [x] 澄清 `src/storage.hpp` L53 的 `/// @todo all version v2`（挂在
  `legacy_v1_wal_exists` 声明上）：含义不明，需确认是「计划删除 legacy 检测」还是仅作记录。
- [ ] 决定 legacy `data.wal` 探测的去留：`legacy_v1_wal_exists`（`src/storage.cpp`
  L774-785）只在打开时探测并抛 `kMigrationRequired`（L617-620），但没有任何迁移工具/路径。
  可选：补充迁移工具或迁移文档；或整体移除该探测及 `ErrorKind::kMigrationRequired`
  （`include/wal_kv/error.hpp` L17、`src/cli.cpp` L317、L343-344）。

## 2. 代码质量与性能

- [ ] `src/recovery.cpp` L231 的 `// TODO 考虑到性能这里用右值避免值拷贝` 未完成，且可能已过时
  （`scan = scan_segment(...)` 是按值返回 + RVO，lambda 内也已经 `std::move(record)`）。
  确认后处理或删除该注释。
- [ ] 索引内存统计是启发式：`index_entry_bytes`（`src/recovery.cpp` L21-23）用
  `sizeof(Index::value_type) + 64` 估算单键开销，`max_index_bytes` 因此只是估算上界。
  可考虑更精确的测量，或在文档中注明这是估算。
- [ ] 读放大优化：`get()` 每次一次 `preadv`，compaction 逐条 `read_put_value`
  （`src/database_engine.cpp` L233）读旧值；大数据量下可考虑顺序预读/批量读。
- [ ] `src/database_engine.cpp` L860-868 的轮转说明注释与实现内容重复、篇幅偏大，可精简。

## 3. 构建与仓库卫生

- [ ] 根 `.gitignore` 的 `demos`、`scripts` 两行会忽略这两个目录下任何**新增**文件
  （当前已跟踪的文件不受影响，但新增 demo/script 会被静默忽略）。建议删除这两行，
  改为精确规则。
- [ ] `.gitignore` 的 `./build` 带 `./` 前缀，不规范，应改为 `build/`。
- [ ] 工作区存在未提交的 `src/generation_builder.cpp` / `src/generation_builder.hpp` 改动
  （仅新增中文注释与一张对比表格，与本次任务无关），需确认是否提交。
- [ ] 检出时出现 LF→CRLF 行尾告警（Windows 环境）；如需统一行尾，可添加 `.gitattributes`。

## 4. 功能与 API

- [ ] CLI 已移除 `--json`（`tests/cli_smoke.cpp` L122 显式断言其被拒绝），README 也声明
  不支持 JSON/JSONL。若后续需要机器可读输出，可重新加入 JSON/JSONL 模式。
- [ ] 公开 API 无显式 `close()`（只有析构），README 中「`close()` 不是提交操作」与实际 API
  略有出入。可选：增加显式 `close()`，或将文档措辞改为「析构」。
- [ ] （可选演进）范围查询/迭代器、后台 compaction、快照/备份、数据加密——README
  「边界与不做什么」已声明为不做，如需扩展可作为后续路线图。
