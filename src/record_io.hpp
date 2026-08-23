#pragma once

#include "storage_format.hpp"
#include "wal_generation.hpp"

#include <string>
#include <string_view>

namespace wal_kv::detail {

/*
[应用层发起 PUT 操作]
        ↓
[1. 构建 Record 结构]
   - 操作类型: kPut
   - Key: "user:123"
   - Value: "Alice"
   - Sequence: 1001
   - Batch ID: 0（单条操作）
        ↓
[2. 编码为 EncodedRecordParts]
   ┌──────────────────────────────────────────┐
   │  Header  │  Key  │  Value  │  CRC32  │  │
   │  (固定)  │       │         │  + END2 │  │
   └──────────────────────────────────────────┘
   编码后的数据被分成多个 IoSlice（零拷贝友好）
        ↓
[3. append_record 写入文件]
   ┌─────────────────────────────────────────────────┐
   │ 检查是否有激活的故障注入点                      │
   │   ├─ 无 → pwritev_all 一次性写入所有分片       │
   │   └─ 有 → write_prefix + hit_failpoint +       │
   │            write_suffix（模拟崩溃）             │
   └─────────────────────────────────────────────────┘
        ↓
[4. 更新内存索引]
   Key → RecordLocation { offset, value_offset, ... }
        ↓
[5. fdatasync 刷盘（可选）]
        ↓
[返回成功]    
*/
void append_record(int fd, const EncodedRecordParts& record, std::uint64_t offset);


/*
[应用层要读取 Key="user:123" 的值]
        ↓
[1. 查询内存索引]
   Key "user:123" → RecordLocation {
       record_offset: 1024,
       value_offset: 1088,
       value_size: 5,
       record_size: 29,
       sequence: 1001
   }
        ↓
[2. read_put_value 执行 6 层校验]
   ┌─────────────────────────────────────────────────────┐
   │ 校验1: 读取记录头 (16 字节)                       │
   │   pread_exact(offset=1024) → 解码 RecordHeader    │
   │   失败 → mismatch("partial record header")         │
   ├─────────────────────────────────────────────────────┤
   │ 校验2: 元数据一致性                                │
   │   operation == kPut ✓                              │
   │   key_size == expected_key.size() ✓               │
   │   value_size == location.value_size ✓             │
   │   record_size == location.record_size ✓           │
   │   sequence == location.sequence ✓                 │
   │   batch 操作合法性检查 ✓                          │
   │   失败 → mismatch("index metadata mismatch")       │
   ├─────────────────────────────────────────────────────┤
   │ 校验3: 值偏移量                                    │
   │   expected = 1024 + 16 + key_size(8) = 1048       │
   │   location.value_offset == 1048 ✓                 │
   │   失败 → mismatch("value offset mismatch")         │
   ├─────────────────────────────────────────────────────┤
   │ 校验4: 读取完整负载                                │
   │   preadv_exact 一次性读取:                         │
   │   ┌───────┬─────────┬──────────────┐              │
   │   │ Key   │ Value   │  Trailer     │              │
   │   │ 8字节 │ 5字节   │  8字节       │              │
   │   │       │         │  CRC32+END2  │              │
   │   └───────┴─────────┴──────────────┘              │
   │   失败 → mismatch("partial record payload")        │
   ├─────────────────────────────────────────────────────┤
   │ 校验5: Key 和魔数                                  │
   │   key == "user:123" ✓                             │
   │   trailer[4:8] == "END2" ✓                        │
   │   失败 → mismatch("record key or trailer")         │
   ├─────────────────────────────────────────────────────┤
   │ 校验6: CRC32                                       │
   │   computed = CRC32(header + key + value)           │
   │   stored = load_u32_le(trailer[0:4])              │
   │   computed == stored ✓                            │
   │   失败 → mismatch("CRC32 mismatch")                │
   └─────────────────────────────────────────────────────┘
        ↓
[3. 返回 Value = "Alice"]
*/
[[nodiscard]] std::string 
read_put_value(const SegmentFile& segment, std::uint64_t generation,
               const RecordLocation& location, std::string_view expected_key);

}  // namespace wal_kv::detail
