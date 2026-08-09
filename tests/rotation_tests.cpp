#include "inspection_v2.hpp"
#include "storage_format_v2.hpp"
#include "storage_v2.hpp"
#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>

namespace {

wal_kv::OpenOptions rotation_options(std::uint64_t max_segment_bytes) {
    wal_kv::OpenOptions options;
    options.max_segment_bytes = max_segment_bytes;
    return options;
}

void check_rotation_seals_segments() {
    wal_kv::test::TempDirectory temporary("rotation");
    const auto path = temporary.database();
    constexpr std::uint64_t kTotalWrites = 20;
    {
        auto database = wal_kv::Database::open(path, rotation_options(512));
        for (std::uint64_t index = 0; index < kTotalWrites; ++index) {
            database->put("key-" + std::to_string(index),
                          std::string(128, static_cast<char>('a' + (index % 26))));
        }
        const auto stats = database->stats();
        wal_kv::test::check(stats.segment_count >= 2, "rotation did not create segments");
        wal_kv::test::check(stats.sealed_segment_count == stats.segment_count - 1U,
                            "rotation did not seal all old segments");
        wal_kv::test::check(stats.last_sequence == kTotalWrites,
                            "rotation changed sequence accounting");
        for (std::uint64_t index = 0; index < kTotalWrites; ++index) {
            const std::string expected(128, static_cast<char>('a' + (index % 26)));
            wal_kv::test::check(
                database->get("key-" + std::to_string(index)) ==
                    std::optional<std::string>(expected),
                "rotated value is wrong");
        }
    }

    auto reopened = wal_kv::Database::open(path, rotation_options(512));
    for (std::uint64_t index = 0; index < kTotalWrites; ++index) {
        const std::string expected(128, static_cast<char>('a' + (index % 26)));
        wal_kv::test::check(
            reopened->get("key-" + std::to_string(index)) ==
                std::optional<std::string>(expected),
            "rotated value did not recover");
    }
    reopened->compact();
    const auto after = reopened->stats();
    wal_kv::test::check(after.segment_count == 1 && after.sealed_segment_count == 0,
                        "compaction did not converge rotated segments");
}

void check_rotation_min_boundary() {
    wal_kv::test::TempDirectory temporary("rotation-min");
    const auto path = temporary.database();
    auto database = wal_kv::Database::open(path, rotation_options(137));
    // Every write fills the minimum-size segment exactly, so each write seals
    // the previous segment and starts a new one: N writes -> N+1 segments.
    for (int index = 0; index < 4; ++index) {
        database->put(std::string(1, static_cast<char>('a' + index)), "");
    }
    const auto stats = database->stats();
    wal_kv::test::check(stats.segment_count == 5, "minimum-boundary rotation count");
    wal_kv::test::check(stats.sealed_segment_count == 4, "minimum-boundary sealed count");
    for (int index = 0; index < 4; ++index) {
        const std::string key(1, static_cast<char>('a' + index));
        wal_kv::test::check(database->get(key) == std::optional<std::string>(""),
                            "minimum-boundary value missing");
    }
}

void check_interrupted_rotation_footer_repair() {
    wal_kv::test::TempDirectory temporary("rotation-footer");
    const auto path = temporary.database();
    std::uint64_t baseline_size = 0;
    {
        auto database = wal_kv::Database::open(path);
        database->put("stable", "committed");
        baseline_size = database->stats().wal_bytes;
    }

    // Simulate a crash that sealed the active segment (wrote a footer) but
    // never published the manifest that marks the segment as sealed.
    const auto active = wal_kv::test::active_segment(path);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot open footer fixture");
    const auto footer = wal_kv::detail::v2::encode_segment_footer(
        {active.manifest.database, active.manifest.generation, active.metadata.segment_id,
         baseline_size, 1, 1});
    wal_kv::detail::pwrite_all(fd.get(), footer.data(), footer.size(), baseline_size);
    wal_kv::detail::sync_data(fd.get(), "persist interrupted footer");
    fd.reset();

    auto reopened = wal_kv::Database::open(path);
    wal_kv::test::check(reopened->get("stable") == std::optional<std::string>("committed"),
                        "interrupted rotation lost data");
    wal_kv::test::check(
        reopened->stats().recovered_tail_bytes == wal_kv::detail::v2::kSegmentFooterSize,
        "interrupted rotation footer was not repaired");
    wal_kv::test::check(reopened->stats().wal_bytes == baseline_size,
                        "interrupted rotation left footer bytes");
    reopened->put("after-repair", "one");
    wal_kv::test::check(reopened->get("after-repair") == std::optional<std::string>("one"),
                        "write after footer repair failed");
}

void check_read_only_rejects_unpublished_footer() {
    wal_kv::test::TempDirectory temporary("rotation-ro-footer");
    const auto path = temporary.database();
    std::uint64_t baseline_size = 0;
    {
        auto database = wal_kv::Database::open(path);
        database->put("stable", "committed");
        baseline_size = database->stats().wal_bytes;
    }
    const auto active = wal_kv::test::active_segment(path);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot open read-only footer fixture");
    const auto footer = wal_kv::detail::v2::encode_segment_footer(
        {active.manifest.database, active.manifest.generation, active.metadata.segment_id,
         baseline_size, 1, 1});
    wal_kv::detail::pwrite_all(fd.get(), footer.data(), footer.size(), baseline_size);
    wal_kv::detail::sync_data(fd.get(), "persist read-only footer fixture");
    fd.reset();

    wal_kv::OpenOptions read_only;
    read_only.read_only = true;
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kCorruption,
        [&] { static_cast<void>(wal_kv::Database::open(path, read_only)); },
        "read-only unpublished footer");
    wal_kv::test::check(std::filesystem::file_size(active.path) == baseline_size + 80U,
                        "read-only open modified the unpublished footer");
}

void check_orphan_segment_cleanup() {
    wal_kv::test::TempDirectory temporary("rotation-orphan");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("stable", "committed");
    }

    // An unpublished segment from an interrupted rotation must be removed on
    // the next open rather than being mistaken for database data.
    wal_kv::detail::UniqueFd directory(
        ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(directory), "cannot open rotation directory");
    const auto active = wal_kv::test::active_segment(path);
    const auto orphan_name =
        wal_kv::detail::v2::segment_file_name(active.manifest.generation, 2);
    auto orphan = wal_kv::detail::v2::create_segment(
        directory.get(),
        {active.manifest.database, active.manifest.generation, 2,
         active.manifest.revision + 1U, active.manifest.feature_flags});
    orphan.reset();

    auto reopened = wal_kv::Database::open(path);
    wal_kv::test::check(reopened->get("stable") == std::optional<std::string>("committed"),
                        "orphan cleanup lost data");
    wal_kv::test::check(reopened->stats().segment_count == 1, "orphan segment remained");
    wal_kv::test::check(!std::filesystem::exists(path / orphan_name),
                        "orphan segment file was not removed");
}

void check_rotation_inspection() {
    wal_kv::test::TempDirectory temporary("rotation-inspect");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path, rotation_options(512));
        for (int index = 0; index < 10; ++index) {
            database->put("key-" + std::to_string(index), std::string(128, 'v'));
        }
    }
    wal_kv::detail::v2::InspectionOptions options;
    const auto report = wal_kv::detail::v2::inspect_database(path, options);
    wal_kv::test::check(report.segments >= 2, "inspection did not see rotated segments");
    wal_kv::test::check(report.sealed_segments == report.segments - 1U,
                        "inspection sealed count is wrong");
    wal_kv::test::check(report.records == 10 && report.physical_records == 10,
                        "inspection rotated records are wrong");
}

void check_rotation_option_validation() {
    wal_kv::test::TempDirectory temporary("rotation-invalid");
    wal_kv::OpenOptions options;
    options.max_segment_bytes = 100;
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [&] { static_cast<void>(wal_kv::Database::open(temporary.database(), options)); },
        "small rotation threshold");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_rotation_seals_segments();
        check_rotation_min_boundary();
        check_interrupted_rotation_footer_repair();
        check_read_only_rejects_unpublished_footer();
        check_orphan_segment_cleanup();
        check_rotation_inspection();
        check_rotation_option_validation();
    });
}
