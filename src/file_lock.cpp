#include "file_lock.hpp"

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>

namespace wal_kv::detail {
namespace {

constexpr char kLockFileName[] = "LOCK";

UniqueFd acquire_lock(int fd, int operation) {
    UniqueFd lock_fd(fd);
    if (!lock_fd) {
        throw_errno(ErrorKind::kIo, "open database LOCK");
    }
    require_regular_file(lock_fd.get(), "database LOCK");
    while (::flock(lock_fd.get(), operation | LOCK_NB) != 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            throw_errno(ErrorKind::kLockBusy, "database is already open by another process");
        }
        throw_errno(ErrorKind::kIo, "flock database LOCK");
    }
    return lock_fd;
}

int open_lock_file(int directory_fd, int flags, mode_t mode = 0) {
    while (true) {
        const int fd = mode == 0 ? ::openat(directory_fd, kLockFileName, flags)
                                 : ::openat(directory_fd, kLockFileName, flags, mode);
        if (fd >= 0 || errno != EINTR) {
            return fd;
        }
    }
}

}  // namespace

UniqueFd open_database_lock(int directory_fd, bool create_if_missing) {
    if (create_if_missing) {
        const int created_fd = open_lock_file(
            directory_fd, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0640);
        if (created_fd >= 0) {
            return acquire_lock(created_fd, LOCK_EX);
        }
        if (errno != EEXIST) {
            throw_errno(ErrorKind::kIo, "create database LOCK");
        }
    }
    return acquire_lock(open_lock_file(directory_fd, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK),
                        LOCK_EX);
}

UniqueFd open_database_snapshot_lock(int directory_fd) {
    return acquire_lock(
        open_lock_file(directory_fd, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK), LOCK_SH);
}

}  // namespace wal_kv::detail
