#include "storage_format_v2.hpp"
#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>

namespace {

void check_compaction_preserves_state() {
    wal_kv::test::TempDirectory temporary("compaction");
    const auto path = temporary.database();
    std::unordered_map<std::string, std::string> expected;
    {
        auto database = wal_kv::Database::open(path);
        for (int round = 0; round < 4; ++round) {
            for (int key = 0; key < 40; ++key) {
                const std::string name = "key-" + std::to_string(key);
                const std::string value =
                    "round-" + std::to_string(round) + "-" + std::string(64, 'v');
                database->put(name, value);
                expected[name] = value;
            }
        }
        for (int key = 0; key < 40; key += 2) {
            const std::string name = "key-" + std::to_string(key);
            wal_kv::test::check(database->erase(name), "compaction erase failed");
            expected.erase(name);
        }

        const auto before = database->stats();
        database->compact();
        const auto after = database->stats();
        wal_kv::test::check(after.live_keys == expected.size(), "live key count changed");
        wal_kv::test::check(after.wal_records == expected.size(), "WAL not compacted");
        wal_kv::test::check(after.tombstones == 0, "tombstones remained");
        wal_kv::test::check(after.reclaimable_bytes < before.reclaimable_bytes,
                            "reclaimable upper bound did not shrink");
        wal_kv::test::check(after.wal_bytes < before.wal_bytes, "WAL did not shrink");
        wal_kv::test::check(after.last_sequence == expected.size(),
                            "compacted sequence is not dense");
        for (const auto& item : expected) {
            wal_kv::test::check(
                database->get(item.first) == std::optional<std::string>(item.second),
                "value changed during compaction");
        }
    }

    auto reopened = wal_kv::Database::open(path);
    for (const auto& item : expected) {
        wal_kv::test::check(reopened->get(item.first) == std::optional<std::string>(item.second),
                            "compacted value did not recover");
    }
}

void check_empty_and_stale_temp() {
    wal_kv::test::TempDirectory temporary("compaction-empty");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->compact();
        wal_kv::test::check(database->stats().wal_bytes == wal_kv::detail::v2::kSegmentHeaderSize,
                            "empty compact has unexpected structural bytes");
    }

    const auto temporary_wal = path / wal_kv::detail::v2::kCurrentTemporaryFileName;
    {
        std::ofstream stale(temporary_wal, std::ios::binary);
        stale << "stale";
    }
    static_cast<void>(wal_kv::Database::open(path));
    wal_kv::test::check(!std::filesystem::exists(temporary_wal), "stale compaction file remained");
}

void check_non_regular_stale_temp_is_rejected() {
    wal_kv::test::TempDirectory temporary("compaction-invalid-temp");
    const auto path = temporary.database();
    static_cast<void>(wal_kv::Database::open(path));
    std::filesystem::create_directory(path / wal_kv::detail::v2::kCurrentTemporaryFileName);
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { static_cast<void>(wal_kv::Database::open(path)); },
        "non-regular stale compaction path");
}

void check_compaction_recovers_exhausted_sequence() {
    wal_kv::test::TempDirectory temporary("compaction-exhausted-sequence");
    const auto path = temporary.database();
    static_cast<void>(wal_kv::Database::open(path));

    const auto active = wal_kv::test::active_segment(path);
    const auto record =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut, "boundary",
                                          "value", std::numeric_limits<std::uint64_t>::max() - 1U);
    const auto bytes = wal_kv::test::flatten_record(record);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot open exhausted-sequence fixture");
    wal_kv::detail::pwrite_all(fd.get(), bytes.data(), bytes.size(),
                               wal_kv::detail::v2::kSegmentHeaderSize);
    wal_kv::detail::sync_data(fd.get(), "persist exhausted-sequence fixture");
    fd.reset();

    auto database = wal_kv::Database::open(path);
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kSequenceExhausted,
        [&] { database->put("blocked", "before-compaction"); },
        "write before exhausted-sequence compaction");
    const auto old_identity = database->identity();
    database->compact();
    wal_kv::test::check(database->identity().generation == old_identity.generation + 1U,
                        "compaction did not advance the exhausted generation");
    wal_kv::test::check(database->stats().last_sequence == 1U &&
                            database->get("boundary") == std::optional<std::string>("value"),
                        "compaction did not renumber the exhausted generation");
    database->put("unblocked", "after-compaction");
    wal_kv::test::check(database->stats().last_sequence == 2U,
                        "compaction did not restore write availability");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_compaction_preserves_state();
        check_empty_and_stale_temp();
        check_non_regular_stale_temp_is_rejected();
        check_compaction_recovers_exhausted_sequence();
    });
}
