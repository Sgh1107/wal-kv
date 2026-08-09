#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace {

void check_batch_commit_and_reopen() {
    wal_kv::test::TempDirectory temporary("batch");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        wal_kv::WriteBatch batch;
        batch.put("alpha", "one");
        batch.put("beta", "two");
        batch.erase("missing");
        wal_kv::test::check(batch.size() == 3U && !batch.empty(), "batch size mismatch");

        const auto operation = database->write_batch(std::move(batch));
        wal_kv::test::check(operation.sequence == 5, "batch commit sequence is not 5");
        wal_kv::test::check(database->get("alpha") == std::optional<std::string>("one") &&
                                database->get("beta") == std::optional<std::string>("two") &&
                                !database->get("missing"),
                            "batch state is wrong after commit");

        const auto stats = database->stats();
        wal_kv::test::check(stats.wal_records == 3, "batch logical record count");
        wal_kv::test::check(stats.physical_records == 5, "batch physical record count");
        wal_kv::test::check(stats.tombstones == 1, "batch tombstone count");
        wal_kv::test::check(stats.last_sequence == 5, "batch last sequence");
        wal_kv::test::check(stats.fdatasync_count == 1, "batch fdatasync count");

        database->put("after", "batch");
        wal_kv::test::check(database->stats().last_sequence == 6,
                            "sequence did not continue after batch");
    }

    auto reopened = wal_kv::Database::open(path);
    wal_kv::test::check(reopened->get("alpha") == std::optional<std::string>("one") &&
                            reopened->get("beta") == std::optional<std::string>("two") &&
                            reopened->get("after") == std::optional<std::string>("batch") &&
                            !reopened->get("missing"),
                        "batch state did not recover");
}

void check_batch_overwrite_and_delete() {
    wal_kv::test::TempDirectory temporary("batch-overwrite");
    const auto path = temporary.database();
    auto database = wal_kv::Database::open(path);
    database->put("alpha", "old");
    database->put("beta", "two");

    wal_kv::WriteBatch batch;
    batch.put("alpha", "new");
    batch.erase("beta");
    batch.put("gamma", "three");
    static_cast<void>(database->write_batch(std::move(batch)));

    wal_kv::test::check(database->get("alpha") == std::optional<std::string>("new") &&
                            !database->get("beta") &&
                            database->get("gamma") == std::optional<std::string>("three"),
                        "overwrite batch produced wrong state");
    const auto stats = database->stats();
    wal_kv::test::check(stats.live_keys == 2, "overwrite batch live keys");
    wal_kv::test::check(stats.wal_records == 5, "overwrite batch records");
    wal_kv::test::check(stats.last_sequence == 7, "overwrite batch last sequence");
}

void check_batch_duplicate_keys() {
    wal_kv::test::TempDirectory temporary("batch-duplicates");
    const auto path = temporary.database();
    auto database = wal_kv::Database::open(path);
    database->put("k", "base");

    {
        wal_kv::WriteBatch batch;
        batch.put("k", "one");
        batch.put("k", "two");
        batch.erase("k");
        static_cast<void>(database->write_batch(std::move(batch)));
        wal_kv::test::check(!database->get("k"), "put+erase in one batch left a key");
        wal_kv::test::check(database->stats().live_keys == 0, "put+erase live keys");
    }
    {
        wal_kv::WriteBatch batch;
        batch.erase("k");
        batch.put("k", "restored");
        static_cast<void>(database->write_batch(std::move(batch)));
        wal_kv::test::check(database->get("k") == std::optional<std::string>("restored"),
                            "erase+put in one batch did not restore");
        wal_kv::test::check(database->stats().live_keys == 1, "erase+put live keys");
    }
}

void check_batch_binary_data() {
    wal_kv::test::TempDirectory temporary("batch-binary");
    const auto path = temporary.database();
    auto database = wal_kv::Database::open(path);
    const std::string key("binary\0key", 10);
    const std::string value("value\0bytes", 11);
    wal_kv::WriteBatch batch;
    batch.put(key, value);
    batch.put("empty", "");
    static_cast<void>(database->write_batch(std::move(batch)));
    wal_kv::test::check(database->get(key) == std::optional<std::string>(value) &&
                            database->get("empty") == std::optional<std::string>(""),
                        "binary batch data changed");
}

void check_batch_validation() {
    wal_kv::test::TempDirectory temporary("batch-errors");
    const auto path = temporary.database();
    auto database = wal_kv::Database::open(path);

    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { database->write_batch(wal_kv::WriteBatch{}); },
        "empty batch");

    wal_kv::WriteBatch empty_key;
    empty_key.put({}, "value");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { database->write_batch(std::move(empty_key)); },
        "batch empty key");

    wal_kv::WriteBatch oversized;
    oversized.put("key", std::string(16U * 1024U * 1024U + 1U, 'v'));
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { database->write_batch(std::move(oversized)); },
        "batch oversized value");

    wal_kv::OpenOptions limited;
    limited.recovery_limits.max_batch_operations = 2;
    auto limited_db = wal_kv::Database::open(temporary.database("limited"), limited);
    wal_kv::WriteBatch too_many;
    too_many.put("a", "1");
    too_many.put("b", "2");
    too_many.put("c", "3");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { limited_db->write_batch(std::move(too_many)); },
        "batch over operation limit");
}

void check_batch_compaction() {
    wal_kv::test::TempDirectory temporary("batch-compact");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        wal_kv::WriteBatch first;
        first.put("a", "1");
        first.put("b", "2");
        static_cast<void>(database->write_batch(std::move(first)));
        database->put("a", "replaced");
        wal_kv::WriteBatch second;
        second.put("c", "3");
        second.erase("b");
        static_cast<void>(database->write_batch(std::move(second)));
        const auto before = database->stats();
        database->compact();
        const auto after = database->stats();
        wal_kv::test::check(after.live_keys == 2 && after.wal_records == 2 &&
                                after.tombstones == 0 && after.segment_count == 1,
                            "compaction after batches did not converge");
        wal_kv::test::check(after.wal_bytes < before.wal_bytes, "batch WAL did not shrink");
        wal_kv::test::check(database->get("a") == std::optional<std::string>("replaced") &&
                                !database->get("b") &&
                                database->get("c") == std::optional<std::string>("3"),
                            "compaction changed batch state");
    }
    auto reopened = wal_kv::Database::open(path);
    wal_kv::test::check(reopened->get("a") == std::optional<std::string>("replaced") &&
                            !reopened->get("b") &&
                            reopened->get("c") == std::optional<std::string>("3"),
                        "compacted batch state did not recover");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_batch_commit_and_reopen();
        check_batch_overwrite_and_delete();
        check_batch_duplicate_keys();
        check_batch_binary_data();
        check_batch_validation();
        check_batch_compaction();
    });
}
