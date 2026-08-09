#pragma once

#include <string_view>

namespace wal_kv::detail {

enum class Failpoint {
    kWriteAfterHeaderPrefix,
    kWriteAfterKeyPrefix,
    kWriteAfterValuePrefix,
    kWriteAfterFullRecord,
    kWriteBeforeFdatasync,
    kWriteAfterFdatasync,
    kWriteBeforeIndexApply,
    kWriteAfterIndexApply,
    kBatchAfterBegin,
    kBatchAfterOpRecord,
    kBatchBeforeFdatasync,
    kBatchAfterFdatasync,
    kBatchBeforeIndexApply,
    kBatchAfterIndexApply,
    kRotateAfterFooterSync,
    kRotateAfterManifestPublish,
    kCompactAfterTemporaryCreate,
    kCompactAfterRecordCopy,
    kCompactAfterTemporaryFdatasync,
    kCompactBeforeRename,
    kCompactAfterRename,
    kCompactBeforeDirectoryFsync,
    kCompactAfterDirectoryFsync,
};

#if defined(WAL_KV_ENABLE_FAILPOINTS)
[[nodiscard]] std::string_view failpoint_name(Failpoint point) noexcept;
[[nodiscard]] bool failpoint_is_active(Failpoint point) noexcept;
void hit_failpoint(Failpoint point) noexcept;
#else
[[nodiscard]] inline std::string_view failpoint_name(Failpoint) noexcept {
    return {};
}
[[nodiscard]] inline bool failpoint_is_active(Failpoint) noexcept {
    return false;
}
inline void hit_failpoint(Failpoint) noexcept {}
#endif

}  // namespace wal_kv::detail
