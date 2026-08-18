/**
写入阶段：
┌─────────────────────────────────────────────┐
│ put("alpha", "one")   → WAL: [alpha=one]   │
│ put("beta", "two")    → WAL: [beta=two]    │
│ put("alpha", "three") → WAL: [alpha=three] │
│ erase("beta")         → WAL: [beta=DEL]    │
│                                              │
│ 有效数据：alpha=three                        │
│ 垃圾数据：alpha=one, beta=two, beta=DEL     │
└─────────────────────────────────────────────┘

重新打开（恢复）：
┌─────────────────────────────────────────────┐
│ 重放WAL → 恢复alpha=three，beta不存在      │
└─────────────────────────────────────────────┘

压缩后：
┌─────────────────────────────────────────────┐
│ 新WAL：只有 alpha=three                     │
│ 旧WAL文件被删除，空间回收                   │
└─────────────────────────────────────────────┘
*/

#include "wal_kv/database.hpp"
#include "wal_kv/error.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: wal-kv-basic-demo <database-directory>\n";
        return 2;
    }

    try {
        const std::filesystem::path path(argv[1]);
        {
            auto database = wal_kv::Database::open(path);
            database->put("alpha", "one");
            database->put("beta", "two");
            database->put("alpha", "three");
            const auto alpha = database->get("alpha");
            if (!database->erase("beta") || !alpha || *alpha != "three" || database->get("beta")) {
                std::cerr << "CRUD state did not match the expected values\n";
                return 1;
            }

            const wal_kv::Stats stats = database->stats();
            std::cout << "before reopen: live_keys=" << stats.live_keys
                      << " records=" << stats.wal_records << " sequence=" << stats.last_sequence
                      << " wal_bytes=" << stats.wal_bytes
                      << " reclaimable_bytes=" << stats.reclaimable_bytes
                      << " durable_syncs=" << stats.fdatasync_count << '\n';
        }

        auto reopened = wal_kv::Database::open(path);
        const auto recovered_alpha = reopened->get("alpha");
        if (!recovered_alpha || *recovered_alpha != "three" || reopened->get("beta")) {
            std::cerr << "recovery did not reproduce the committed values\n";
            return 1;
        }
        const wal_kv::Stats before_compaction = reopened->stats();
        reopened->compact();
        const wal_kv::Stats after_compaction = reopened->stats();
        const auto compacted_alpha = reopened->get("alpha");
        if (!compacted_alpha || *compacted_alpha != "three" || reopened->get("beta")) {
            std::cerr << "compaction changed the logical values\n";
            return 1;
        }
        const std::uint64_t reclaimed =
            before_compaction.wal_bytes >= after_compaction.wal_bytes
                ? before_compaction.wal_bytes - after_compaction.wal_bytes
                : 0;
        std::cout << "after reopen: alpha=" << *compacted_alpha
                  << " beta=not-found sequence=" << before_compaction.last_sequence << '\n'
                  << "after compact: wal_bytes=" << after_compaction.wal_bytes
                  << " reclaimed=" << reclaimed << " records=" << after_compaction.wal_records
                  << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "wal-kv demo: " << error.what() << '\n';
        return 1;
    }
}
