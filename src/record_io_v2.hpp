#pragma once

#include "storage_format_v2.hpp"
#include "wal_generation_v2.hpp"

#include <string>
#include <string_view>

namespace wal_kv::detail::v2 {

void append_record(int fd, const EncodedRecordParts& record, std::uint64_t offset);

[[nodiscard]] std::string read_put_value(const SegmentFile& segment, std::uint64_t generation,
                                         const RecordLocationV2& location,
                                         std::string_view expected_key);

}  // namespace wal_kv::detail::v2
