#include "crc32c.hpp"
#include "file_io.hpp"
#include "storage_format_v2.hpp"
#include "storage_v2.hpp"
#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <string>
#include <vector>

namespace {

std::uint64_t create_baseline(const std::filesystem::path& path) {
    auto database = wal_kv::Database::open(path);
    database->put("stable", "committed");
    return database->stats().wal_bytes;
}

void append_prefix(const std::filesystem::path& path,
                   const wal_kv::detail::v2::EncodedRecordParts& record, std::size_t prefix) {
    const auto bytes = wal_kv::test::flatten_record(record);
    const auto active = wal_kv::test::active_segment(path);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot open WAL fixture");
    const auto offset = wal_kv::detail::regular_file_size(fd.get(), active.path.string());
    wal_kv::detail::pwrite_all(fd.get(), bytes.data(), prefix, offset);
    wal_kv::detail::sync_data(fd.get(), "persist recovery fixture");
}

void check_repair_at_prefix(std::size_t prefix) {
    wal_kv::test::TempDirectory temporary("recovery-prefix");
    const auto path = temporary.database();
    const std::uint64_t baseline_size = create_baseline(path);
    const auto record =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut, "candidate",
                                          "a-value-long-enough-for-payload-truncation", 2);
    wal_kv::test::check(prefix < record.size(), "prefix must be incomplete");
    append_prefix(path, record, prefix);

    auto recovered = wal_kv::Database::open(path);
    const auto stats = recovered->stats();
    wal_kv::test::check(stats.recovered_tail_bytes == prefix,
                        "recovery reported wrong truncated byte count");
    wal_kv::test::check(stats.wal_bytes == baseline_size, "WAL tail was not truncated");
    wal_kv::test::check(recovered->get("stable") == std::optional<std::string>("committed"),
                        "committed baseline disappeared");
    wal_kv::test::check(!recovered->get("candidate"), "partial record became visible");
    recovered->put("after-repair", "two");
    wal_kv::test::check(recovered->stats().last_sequence == 2,
                        "sequence was not resumed from the last complete record");
}

void check_all_tail_boundaries() {
    const auto record =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut, "candidate",
                                          "a-value-long-enough-for-payload-truncation", 2);
    const std::vector<std::size_t> prefixes{
        1,
        wal_kv::detail::v2::kRecordHeaderSize / 2U,
        wal_kv::detail::v2::kRecordHeaderSize,
        wal_kv::detail::v2::kRecordHeaderSize + std::string("candidate").size() + 3U,
        record.size() - 1U,
    };
    for (const std::size_t prefix : prefixes) {
        check_repair_at_prefix(prefix);
    }
}

void check_strict_open_does_not_repair() {
    wal_kv::test::TempDirectory temporary("recovery-strict");
    const auto path = temporary.database();
    const std::uint64_t baseline_size = create_baseline(path);
    const auto record = wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut,
                                                          "partial", "value", 2);
    constexpr std::size_t kPrefix = 13;
    append_prefix(path, record, kPrefix);

    wal_kv::OpenOptions strict;
    strict.create_if_missing = false;
    strict.truncate_incomplete_tail = false;
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kCorruption,
        [&] { static_cast<void>(wal_kv::Database::open(path, strict)); }, "strict incomplete tail");

    const auto active = wal_kv::test::active_segment(path);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(wal_kv::detail::regular_file_size(fd.get(), active.path.string()) ==
                            baseline_size + kPrefix,
                        "strict recovery modified the WAL");
}

void append_records(const std::filesystem::path& path,
                    const std::vector<wal_kv::detail::v2::EncodedRecordParts>& records) {
    const auto active = wal_kv::test::active_segment(path);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot open compatibility fixture");
    std::uint64_t offset = wal_kv::detail::regular_file_size(fd.get(), active.path.string());
    for (const auto& record : records) {
        const auto bytes = wal_kv::test::flatten_record(record);
        wal_kv::detail::pwrite_all(fd.get(), bytes.data(), bytes.size(), offset);
        offset += bytes.size();
    }
    wal_kv::detail::sync_data(fd.get(), "persist compatibility fixture");
}

void check_legacy_v2_batch_recovery() {
    wal_kv::test::TempDirectory temporary("recovery-batch");
    const auto path = temporary.database();
    static_cast<void>(wal_kv::Database::open(path));

    constexpr std::uint64_t kBatchId = 1;
    constexpr std::uint32_t kOperations = 2;
    const std::uint64_t payload_bytes =
        2U * (wal_kv::detail::v2::kRecordHeaderSize + wal_kv::detail::v2::kRecordTrailerSize) +
        std::string_view("legacy-batch").size() + std::string_view("value").size() +
        std::string_view("missing").size();
    const auto begin =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kBatchBegin, {}, {},
                                          1, kBatchId, 0, kOperations, payload_bytes);
    const auto put =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut, "legacy-batch",
                                          "value", 2, kBatchId, 0, kOperations, payload_bytes);
    const auto erase =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kDelete, "missing",
                                          {}, 3, kBatchId, 1, kOperations, payload_bytes);
    wal_kv::detail::Crc32c checksum;
    put.update_batch_checksum(checksum);
    erase.update_batch_checksum(checksum);
    const auto commit = wal_kv::detail::v2::encode_record(
        wal_kv::detail::v2::RecordOperation::kBatchCommit, {}, {}, 4, kBatchId, kOperations,
        kOperations, payload_bytes, checksum.finish());
    append_records(path, {begin, put, erase, commit});

    auto database = wal_kv::Database::open(path);
    wal_kv::test::check(database->get("legacy-batch") == std::optional<std::string>("value"),
                        "legacy v2 batch did not recover atomically");
    const auto stats = database->stats();
    wal_kv::test::check(
        stats.wal_records == 2 && stats.physical_records == 4 && stats.last_sequence == 4,
        "legacy v2 batch counters changed");
    database->put("after-batch", "five");
    wal_kv::test::check(database->stats().last_sequence == 5,
                        "writer did not continue after legacy batch sequence");
}

void check_legacy_v2_uncommitted_batch_tail() {
    wal_kv::test::TempDirectory temporary("recovery-uncommitted-batch");
    const auto path = temporary.database();
    static_cast<void>(wal_kv::Database::open(path));

    constexpr std::uint64_t kBatchId = 1;
    constexpr std::uint32_t kOperations = 1;
    const std::uint64_t payload_bytes =
        wal_kv::detail::v2::kRecordHeaderSize + std::string_view("uncommitted").size() +
        std::string_view("value").size() + wal_kv::detail::v2::kRecordTrailerSize;
    const auto begin =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kBatchBegin, {}, {},
                                          1, kBatchId, 0, kOperations, payload_bytes);
    const auto put =
        wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut, "uncommitted",
                                          "value", 2, kBatchId, 0, kOperations, payload_bytes);
    const std::uint64_t uncommitted_bytes = begin.size() + put.size();
    append_records(path, {begin, put});

    auto database = wal_kv::Database::open(path);
    const auto stats = database->stats();
    wal_kv::test::check(!database->get("uncommitted"), "uncommitted legacy batch became visible");
    wal_kv::test::check(
        stats.wal_records == 0 && stats.physical_records == 0 && stats.last_sequence == 0,
        "uncommitted legacy batch changed recovered counters");
    wal_kv::test::check(stats.recovered_tail_bytes == uncommitted_bytes &&
                            stats.wal_bytes == wal_kv::detail::v2::kSegmentHeaderSize,
                        "uncommitted legacy batch tail was not repaired atomically");
    database->put("after-repair", "one");
    wal_kv::test::check(database->stats().last_sequence == 1,
                        "writer did not resume before an uncommitted legacy batch");
}

void check_legacy_v2_multi_segment_recovery() {
    wal_kv::test::TempDirectory temporary("recovery-segments");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("first", "one");
    }
    const auto first = wal_kv::test::active_segment(path);
    const std::uint64_t first_data_end = std::filesystem::file_size(first.path);
    {
        wal_kv::detail::UniqueFd fd(::open(first.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
        wal_kv::test::check(static_cast<bool>(fd), "cannot open first compatibility segment");
        const auto footer = wal_kv::detail::v2::encode_segment_footer(
            {first.manifest.database, first.manifest.generation, first.metadata.segment_id,
             first_data_end, 1, 1});
        wal_kv::detail::pwrite_all(fd.get(), footer.data(), footer.size(), first_data_end);
        wal_kv::detail::sync_data(fd.get(), "seal compatibility segment");
    }

    wal_kv::detail::UniqueFd directory(
        ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(directory), "cannot open compatibility directory");
    const std::uint64_t revision = first.manifest.revision + 1U;
    auto second = wal_kv::detail::v2::create_segment(
        directory.get(), {first.manifest.database, first.manifest.generation, 2, revision,
                          first.manifest.feature_flags});
    const auto record = wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut,
                                                          "second", "two", 2);
    const auto record_bytes = wal_kv::test::flatten_record(record);
    wal_kv::detail::pwrite_all(second->fd.get(), record_bytes.data(), record_bytes.size(),
                               wal_kv::detail::v2::kSegmentHeaderSize);
    wal_kv::detail::sync_data(second->fd.get(), "persist second compatibility segment");
    second->metadata.data_end = wal_kv::detail::v2::kSegmentHeaderSize + record.size();
    second->metadata.first_sequence = 2;
    second->metadata.last_sequence = 2;
    second->metadata.record_count = 1;

    wal_kv::detail::v2::Manifest manifest;
    manifest.database = first.manifest.database;
    manifest.generation = first.manifest.generation;
    manifest.revision = revision;
    manifest.active_segment_id = 2;
    manifest.next_segment_id = 3;
    manifest.feature_flags = first.manifest.feature_flags;
    manifest.segments.push_back({first.metadata.segment_id, first_data_end, 1, 1, 1, true});
    manifest.segments.push_back(second->metadata);
    wal_kv::detail::v2::publish_manifest(directory.get(), manifest);

    auto database = wal_kv::Database::open(path);
    wal_kv::test::check(database->get("first") == std::optional<std::string>("one") &&
                            database->get("second") == std::optional<std::string>("two"),
                        "legacy v2 multi-segment state did not recover");
    wal_kv::test::check(
        database->stats().segment_count == 2 && database->stats().sealed_segment_count == 1,
        "legacy v2 segment topology changed during open");
    database->compact();
    wal_kv::test::check(
        database->stats().segment_count == 1 && database->stats().sealed_segment_count == 0,
        "compaction did not converge to one active segment");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_all_tail_boundaries();
        check_strict_open_does_not_repair();
        check_legacy_v2_batch_recovery();
        check_legacy_v2_uncommitted_batch_tail();
        check_legacy_v2_multi_segment_recovery();
    });
}
