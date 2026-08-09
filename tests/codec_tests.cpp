#include "crc32c.hpp"
#include "file_io.hpp"
#include "storage_format_v2.hpp"
#include "test_support.hpp"
#include "wal_scanner_v2.hpp"

#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <string>
#include <vector>

namespace {

using wal_kv::detail::v2::RecordOperation;

void check_crc32c_vector() {
    constexpr char kInput[] = "123456789";
    wal_kv::test::check(wal_kv::detail::crc32c(kInput, sizeof(kInput) - 1U) == 0xe3069283U,
                        "CRC32C known vector mismatch");
}

void check_round_trip() {
    wal_kv::test::TempDirectory temporary("codec");
    const auto path = temporary.path() / "segment.wal";
    wal_kv::detail::UniqueFd fd(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600));
    wal_kv::test::check(static_cast<bool>(fd), "cannot create codec fixture");

    const wal_kv::DatabaseUuid database = wal_kv::detail::v2::generate_database_uuid();
    const auto segment_header = wal_kv::detail::v2::encode_segment_header({database, 1, 1, 1});
    wal_kv::detail::pwrite_all(fd.get(), segment_header.data(), segment_header.size(), 0);

    const std::string key("key\0bytes", 9);
    const std::string value("value\0bytes", 11);
    const auto put = wal_kv::detail::v2::encode_record(RecordOperation::kPut, key, value, 1);
    const auto erase = wal_kv::detail::v2::encode_record(RecordOperation::kDelete, "gone", {}, 2);
    const auto put_bytes = wal_kv::test::flatten_record(put);
    const auto erase_bytes = wal_kv::test::flatten_record(erase);
    std::uint64_t offset = segment_header.size();
    wal_kv::detail::pwrite_all(fd.get(), put_bytes.data(), put_bytes.size(), offset);
    offset += put_bytes.size();
    wal_kv::detail::pwrite_all(fd.get(), erase_bytes.data(), erase_bytes.size(), offset);
    offset += erase_bytes.size();

    wal_kv::detail::v2::ScanOptions options;
    options.value_mode = wal_kv::detail::v2::ScanValueMode::kMaterializeValues;
    std::vector<wal_kv::detail::v2::ScannedRecord> records;
    const auto result = wal_kv::detail::v2::scan_segment(
        fd.get(), 1, wal_kv::detail::v2::kSegmentHeaderSize, offset, options,
        [&](wal_kv::detail::v2::ScannedRecord&& record) { records.push_back(std::move(record)); });
    wal_kv::test::check(result.logical_records == 2 && records.size() == 2,
                        "v2 scanner did not decode both records");
    wal_kv::test::check(records[0].key == key && records[0].value && *records[0].value == value,
                        "binary PUT changed during round trip");
    wal_kv::test::check(records[1].header.operation == RecordOperation::kDelete &&
                            (!records[1].value || records[1].value->empty()),
                        "DELETE changed during round trip");
}

void check_limits() {
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [] {
            static_cast<void>(wal_kv::detail::v2::encode_record(RecordOperation::kPut, {}, {}, 1));
        },
        "empty key");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [] {
            static_cast<void>(
                wal_kv::detail::v2::encode_record(RecordOperation::kDelete, "key", "value", 1));
        },
        "DELETE value");
    wal_kv::test::expect_storage_error(
        wal_kv::ErrorKind::kInvalidArgument,
        [] {
            static_cast<void>(
                wal_kv::detail::v2::encode_record(RecordOperation::kPut, "key", {}, 0));
        },
        "zero sequence");
}

}  // namespace

int main() {
    return wal_kv::test::run([] {
        check_crc32c_vector();
        check_round_trip();
        check_limits();
    });
}
