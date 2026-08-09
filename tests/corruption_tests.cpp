#include "file_io.hpp"
#include "storage_format_v2.hpp"
#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <cstddef>
#include <fcntl.h>
#include <filesystem>
#include <vector>

namespace {

std::filesystem::path empty_database(wal_kv::test::TempDirectory& temporary) {
    const auto path = temporary.database();
    static_cast<void>(wal_kv::Database::open(path));
    return path;
}

void replace_active_records(const std::filesystem::path& path,
                            const std::vector<std::byte>& bytes) {
    const auto active = wal_kv::test::active_segment(path);
    wal_kv::detail::UniqueFd fd(::open(active.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    wal_kv::test::check(static_cast<bool>(fd), "cannot replace WAL fixture");
    wal_kv::detail::truncate_file(fd.get(), wal_kv::detail::v2::kSegmentHeaderSize,
                                  "reset active segment fixture");
    wal_kv::detail::pwrite_all(fd.get(), bytes.data(), bytes.size(),
                               wal_kv::detail::v2::kSegmentHeaderSize);
    wal_kv::detail::sync_data(fd.get(), "persist corruption fixture");
}

void expect_open_error(const std::vector<std::byte>& bytes, wal_kv::ErrorKind kind,
                       const std::string& label) {
    wal_kv::test::TempDirectory temporary("corruption");
    const auto path = empty_database(temporary);
    replace_active_records(path, bytes);
    wal_kv::test::expect_storage_error(
        kind, [&] { static_cast<void>(wal_kv::Database::open(path)); }, label);
}

void check_crc_corruption() {
    const auto encoded = wal_kv::detail::v2::encode_record(
        wal_kv::detail::v2::RecordOperation::kPut, "key", "value", 1);
    auto record = wal_kv::test::flatten_record(encoded);
    record[record.size() - wal_kv::detail::v2::kRecordTrailerSize] ^= std::byte{0x80};
    expect_open_error(record, wal_kv::ErrorKind::kCorruption, "CRC mismatch");
}

void check_header_corruption() {
    const auto encoded = wal_kv::detail::v2::encode_record(
        wal_kv::detail::v2::RecordOperation::kPut, "key", "value", 1);
    auto version = wal_kv::test::flatten_record(encoded);
    version[4] = std::byte{3};
    expect_open_error(version, wal_kv::ErrorKind::kUnsupportedFormat, "unsupported version");

    auto operation = wal_kv::test::flatten_record(encoded);
    operation[20] = std::byte{99};
    expect_open_error(operation, wal_kv::ErrorKind::kCorruption, "invalid operation");

    std::vector<std::byte> bad_magic(wal_kv::detail::v2::kRecordHeaderSize, std::byte{0});
    expect_open_error(bad_magic, wal_kv::ErrorKind::kCorruption, "full invalid trailing header");
}

void check_sequence_regression() {
    const auto first = wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut,
                                                         "first", "1", 1);
    const auto second = wal_kv::detail::v2::encode_record(wal_kv::detail::v2::RecordOperation::kPut,
                                                          "second", "2", 1);
    std::vector<std::byte> bytes = wal_kv::test::flatten_record(first);
    const std::vector<std::byte> second_bytes = wal_kv::test::flatten_record(second);
    bytes.insert(bytes.end(), second_bytes.begin(), second_bytes.end());
    expect_open_error(bytes, wal_kv::ErrorKind::kCorruption, "sequence regression");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_crc_corruption();
        check_header_corruption();
        check_sequence_regression();
    });
}
