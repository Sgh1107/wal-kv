#pragma once

#include "file_io.hpp"

namespace wal_kv::detail {

[[nodiscard]] UniqueFd open_database_lock(int directory_fd, bool create_if_missing);
[[nodiscard]] UniqueFd open_database_snapshot_lock(int directory_fd);

}  // namespace wal_kv::detail
