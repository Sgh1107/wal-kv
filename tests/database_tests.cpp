#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

void check_crud_and_recovery() {
    wal_kv::test::TempDirectory temporary("database");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("alpha", "one");
        database->put("alpha", "two");
        database->put("empty", "");
        database->put(std::string("binary\0key", 10), std::string("v\0x", 3));
        wal_kv::test::check(database->erase("alpha"), "existing erase returned false");
        wal_kv::test::check(!database->erase("missing"), "missing erase returned true");
        wal_kv::test::check(!database->get("alpha"), "erased key remained visible");

        database->put("alpha", "batch-value");
        database->put("batch-key", "batch-data");
        wal_kv::test::check(database->erase(std::string("binary\0key", 10)),
                            "binary key erase failed");

        const auto stats = database->stats();
        wal_kv::test::check(stats.live_keys == 3, "wrong live key count");
        wal_kv::test::check(stats.wal_records == 9, "wrong WAL record count");
        wal_kv::test::check(stats.physical_records == 9, "wrong physical WAL record count");
        wal_kv::test::check(stats.tombstones == 3, "wrong tombstone count");
        wal_kv::test::check(stats.fdatasync_count == 9, "wrong sync count");
        wal_kv::test::check(stats.reclaimable_bytes > 0, "no reclaimable bytes");
    }

    auto reopened = wal_kv::Database::open(path);
    wal_kv::test::check(reopened->get("alpha") == std::optional<std::string>("batch-value"),
                        "atomic batch PUT did not recover");
    const auto empty = reopened->get("empty");
    wal_kv::test::check(empty && empty->empty(), "empty value did not recover");
    wal_kv::test::check(!reopened->get(std::string("binary\0key", 10)),
                        "atomic batch DELETE did not recover");
    wal_kv::test::check(reopened->get("batch-key") == std::optional<std::string>("batch-data"),
                        "second atomic batch PUT did not recover");
    wal_kv::test::check(reopened->stats().last_sequence == 9,
                        "recovery did not restore next sequence state");
}

void check_open_and_argument_errors() {
    wal_kv::test::TempDirectory temporary("database-errors");
    wal_kv::OpenOptions strict;
    strict.create_if_missing = false;
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kIo,
        [&] { static_cast<void>(wal_kv::Database::open(temporary.database(), strict)); },
        "missing database");

    auto first = wal_kv::Database::open(temporary.database());
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kLockBusy,
        [&] { static_cast<void>(wal_kv::Database::open(temporary.database())); },
        "second process lock");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument, [&] { first->put({}, "value"); }, "empty API key");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { first->put("key", std::string(16U * 1024U * 1024U + 1U, 'v')); },
        "oversize API value");

    const auto legacy_path = temporary.database("legacy");
    std::filesystem::create_directories(legacy_path);
    std::ofstream(legacy_path / "data.wal", std::ios::binary).put('\0');
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kMigrationRequired,
        [&] { static_cast<void>(wal_kv::Database::open(legacy_path)); },
        "legacy v1 migration requirement");
}

void check_read_only_open() {
    wal_kv::test::TempDirectory temporary("read-only");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("alpha", "one");
        database->put("beta", "two");
    }

    wal_kv::OpenOptions read_only;
    read_only.read_only = true;
    auto reader = wal_kv::Database::open(path, read_only);
    wal_kv::test::check(reader->get("alpha") == std::optional<std::string>("one") &&
                            reader->get("beta") == std::optional<std::string>("two"),
                        "read-only reader saw wrong state");
    wal_kv::test::check(reader->stats().live_keys == 2, "read-only stats wrong");

    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument, [&] { reader->put("x", "y"); },
        "read-only put");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { static_cast<void>(reader->erase("alpha")); },
        "read-only erase");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument, [&] { reader->compact(); },
        "read-only compact");

    // A second reader may share the database while the first is open.
    auto second_reader = wal_kv::Database::open(path, read_only);
    wal_kv::test::check(second_reader->get("alpha") == std::optional<std::string>("one"),
                        "second read-only reader failed");

    // A writer cannot open while any reader holds the shared lock.
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kLockBusy,
        [&] { static_cast<void>(wal_kv::Database::open(path)); },
        "writer while read-only open");

    // A read-only open must not create a missing database.
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kIo,
        [&] { static_cast<void>(wal_kv::Database::open(temporary.database("missing"), read_only)); },
        "read-only missing database");
}

void check_read_only_does_not_repair_tail() {
    wal_kv::test::TempDirectory temporary("read-only-tail");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("stable", "committed");
    }
    const auto active = wal_kv::test::active_segment(path);
    const std::uint64_t baseline_size = std::filesystem::file_size(active.path);
    const auto record = wal_kv::detail::v2::encode_record(
        wal_kv::detail::v2::RecordOperation::kPut, "partial", "value", 2);
    const auto bytes = wal_kv::test::flatten_record(record);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot open read-only fixture");
    wal_kv::detail::pwrite_all(fd.get(), bytes.data(), 13, baseline_size);
    wal_kv::detail::sync_data(fd.get(), "persist read-only tail");
    fd.reset();

    wal_kv::OpenOptions read_only;
    read_only.read_only = true;
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kCorruption,
        [&] { static_cast<void>(wal_kv::Database::open(path, read_only)); },
        "read-only incomplete tail");

    wal_kv::detail::UniqueFd check(
        ::open(active.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(wal_kv::detail::regular_file_size(check.get(), "read-only fixture") ==
                            baseline_size + 13,
                        "read-only open modified the WAL");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_crud_and_recovery();
        check_open_and_argument_errors();
        check_read_only_open();
        check_read_only_does_not_repair_tail();
    });
}
