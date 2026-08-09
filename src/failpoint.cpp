#include "failpoint.hpp"

#if defined(WAL_KV_ENABLE_FAILPOINTS)
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unistd.h>
#endif

#if defined(WAL_KV_ENABLE_FAILPOINTS)

namespace wal_kv::detail {

std::string_view failpoint_name(Failpoint point) noexcept {
    switch (point) {
        case Failpoint::kWriteAfterHeaderPrefix:
            return "write.after_header_prefix";
        case Failpoint::kWriteAfterKeyPrefix:
            return "write.after_key_prefix";
        case Failpoint::kWriteAfterValuePrefix:
            return "write.after_value_prefix";
        case Failpoint::kWriteAfterFullRecord:
            return "write.after_full_record";
        case Failpoint::kWriteBeforeFdatasync:
            return "write.before_fdatasync";
        case Failpoint::kWriteAfterFdatasync:
            return "write.after_fdatasync";
        case Failpoint::kWriteBeforeIndexApply:
            return "write.before_index_apply";
        case Failpoint::kWriteAfterIndexApply:
            return "write.after_index_apply";
        case Failpoint::kBatchAfterBegin:
            return "batch.after_begin";
        case Failpoint::kBatchAfterOpRecord:
            return "batch.after_op_record";
        case Failpoint::kBatchBeforeFdatasync:
            return "batch.before_fdatasync";
        case Failpoint::kBatchAfterFdatasync:
            return "batch.after_fdatasync";
        case Failpoint::kBatchBeforeIndexApply:
            return "batch.before_index_apply";
        case Failpoint::kBatchAfterIndexApply:
            return "batch.after_index_apply";
        case Failpoint::kRotateAfterFooterSync:
            return "rotate.after_footer_sync";
        case Failpoint::kRotateAfterManifestPublish:
            return "rotate.after_manifest_publish";
        case Failpoint::kCompactAfterTemporaryCreate:
            return "compact.after_tmp_create";
        case Failpoint::kCompactAfterRecordCopy:
            return "compact.after_record_copy";
        case Failpoint::kCompactAfterTemporaryFdatasync:
            return "compact.after_tmp_fdatasync";
        case Failpoint::kCompactBeforeRename:
            return "compact.before_rename";
        case Failpoint::kCompactAfterRename:
            return "compact.after_rename";
        case Failpoint::kCompactBeforeDirectoryFsync:
            return "compact.before_directory_fsync";
        case Failpoint::kCompactAfterDirectoryFsync:
            return "compact.after_directory_fsync";
    }
    return "unknown";
}

bool failpoint_is_active(Failpoint point) noexcept {
    const char* active = std::getenv("WAL_KV_FAILPOINT");
    return active != nullptr && failpoint_name(point) == active;
}

void hit_failpoint(Failpoint point) noexcept {
    if (!failpoint_is_active(point)) {
        return;
    }

    const char* descriptor = std::getenv("WAL_KV_FAILPOINT_FD");
    if (descriptor != nullptr) {
        char* end = nullptr;
        errno = 0;
        const long parsed = std::strtol(descriptor, &end, 10);
        if (errno == 0 && end != descriptor && *end == '\0' && parsed >= 0 &&
            parsed <= std::numeric_limits<int>::max()) {
            const char marker = 'R';
            while (::write(static_cast<int>(parsed), &marker, 1) < 0 && errno == EINTR) {
            }
        }
    }

    ::unsetenv("WAL_KV_FAILPOINT");
    ::raise(SIGSTOP);
}

}  // namespace wal_kv::detail

#endif
