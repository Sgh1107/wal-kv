#include "file_io.hpp"

#include "checked_arithmetic.hpp"

#include <array>
#include <cerrno>
#include <string>
#include <sys/stat.h>
#include <sys/uio.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace wal_kv::detail {

namespace {

std::string with_suffix(std::string_view context, std::string_view suffix) {
    std::string message;
    message.reserve(context.size() + suffix.size());
    if (!context.empty()) {
        message.append(context.data(), context.size());
    }
    if (!suffix.empty()) {
        message.append(suffix.data(), suffix.size());
    }
    return message;
}

[[noreturn]] void throw_saved_errno(ErrorKind kind, int saved_errno, std::string_view context,
                                    std::string_view operation_suffix) {
    const std::error_code code(saved_errno, std::system_category());
    throw StorageError(kind, code, with_suffix(context, operation_suffix) + ": " + code.message());
}

}  // namespace

UniqueFd::UniqueFd(int fd) noexcept : fd_(fd) {}

UniqueFd::~UniqueFd() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

UniqueFd::UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}

UniqueFd& UniqueFd::operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
        reset(other.release());
    }
    return *this;
}

int UniqueFd::get() const noexcept {
    return fd_;
}

UniqueFd::operator bool() const noexcept {
    return fd_ >= 0;
}

int UniqueFd::release() noexcept {
    return std::exchange(fd_, -1);
}

void UniqueFd::reset(int fd) noexcept {
    if (fd == fd_) {
        return;
    }
    const int old_fd = std::exchange(fd_, fd);
    if (old_fd >= 0) {
        ::close(old_fd);
    }
}

[[noreturn]] void throw_errno(ErrorKind kind, std::string_view context) {
    throw_saved_errno(kind, errno, context, {});
}

ExactReadResult pread_exact(int fd, void* buffer, std::size_t size, std::uint64_t offset,
                            std::size_t* bytes_read) {
    auto* output = static_cast<unsigned char*>(buffer);
    std::size_t completed = 0;

    while (completed < size) {
        const auto current_offset =
            checked_add_u64(offset, static_cast<std::uint64_t>(completed), "pread");
        const ssize_t result = ::pread(fd, output + completed, size - completed,
                                       checked_off_t(current_offset, "pread"));
        if (result > 0) {
            completed += static_cast<std::size_t>(result);
            continue;
        }
        if (result == 0) {
            *bytes_read = completed;
            return completed == 0 ? ExactReadResult::kEofBeforeAnyByte
                                  : ExactReadResult::kShortReadAtEof;
        }
        if (errno == EINTR) {
            continue;
        }
        throw_errno(ErrorKind::kIo, "pread");
    }

    *bytes_read = completed;
    return ExactReadResult::kComplete;
}

void pwrite_all(int fd, const void* buffer, std::size_t size, std::uint64_t offset) {
    const std::uint64_t end = checked_add_u64(offset, size, "pwrite end");
    static_cast<void>(checked_off_t(end, "pwrite end"));
    const auto* input = static_cast<const unsigned char*>(buffer);
    std::size_t completed = 0;

    while (completed < size) {
        const auto current_offset =
            checked_add_u64(offset, static_cast<std::uint64_t>(completed), "pwrite");
        const ssize_t result = ::pwrite(fd, input + completed, size - completed,
                                        checked_off_t(current_offset, "pwrite"));
        if (result > 0) {
            completed += static_cast<std::size_t>(result);
            continue;
        }
        if (result == 0) {
            throw StorageError(ErrorKind::kIo, {},
                               "pwrite returned zero before completing the record");
        }
        if (errno == EINTR) {
            continue;
        }
        throw_errno(ErrorKind::kIo, "pwrite");
    }
}

void pwritev_all(int fd, const IoSlice* slices, std::size_t slice_count, std::uint64_t offset) {
    if (slice_count > 64U) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "pwritev has too many slices");
    }
    std::array<iovec, 64> vectors{};
    std::size_t vector_count = 0;
    std::uint64_t total = 0;
    for (std::size_t index = 0; index < slice_count; ++index) {
        if (slices[index].size == 0U) {
            continue;
        }
        if (slices[index].data == nullptr) {
            throw StorageError(ErrorKind::kInvalidArgument, {}, "pwritev slice is null");
        }
        total = checked_add_u64(total, slices[index].size, "pwritev total bytes");
        vectors[vector_count++] = {const_cast<void*>(slices[index].data), slices[index].size};
    }
    const std::uint64_t end = checked_add_u64(offset, total, "pwritev end");
    static_cast<void>(checked_off_t(end, "pwritev end"));
    if (vector_count == 0U) {
        return;
    }

    std::size_t first = 0;
    while (first < vector_count) {
        const ssize_t result =
            ::pwritev(fd, vectors.data() + first, static_cast<int>(vector_count - first),
                      checked_off_t(offset, "pwritev"));
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno(ErrorKind::kIo, "pwritev");
        }
        if (result == 0) {
            throw StorageError(ErrorKind::kIo, {},
                               "pwritev returned zero before completing the record");
        }

        std::size_t consumed = static_cast<std::size_t>(result);
        offset = checked_add_u64(offset, consumed, "pwritev progress");
        while (first < vector_count && consumed >= vectors[first].iov_len) {
            consumed -= vectors[first].iov_len;
            ++first;
        }
        if (consumed != 0U) {
            auto* bytes = static_cast<unsigned char*>(vectors[first].iov_base);
            vectors[first].iov_base = bytes + consumed;
            vectors[first].iov_len -= consumed;
        }
    }
}

ExactReadResult preadv_exact(int fd, const MutableIoSlice* slices, std::size_t slice_count,
                             std::uint64_t offset, std::size_t* bytes_read) {
    if (slice_count > 64U || bytes_read == nullptr) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "invalid preadv arguments");
    }
    std::array<iovec, 64> vectors{};
    std::size_t vector_count = 0;
    std::uint64_t total = 0;
    for (std::size_t index = 0; index < slice_count; ++index) {
        if (slices[index].size == 0U) {
            continue;
        }
        if (slices[index].data == nullptr) {
            throw StorageError(ErrorKind::kInvalidArgument, {}, "preadv slice is null");
        }
        total = checked_add_u64(total, slices[index].size, "preadv total bytes");
        vectors[vector_count++] = {slices[index].data, slices[index].size};
    }
    const std::uint64_t end = checked_add_u64(offset, total, "preadv end");
    static_cast<void>(checked_off_t(end, "preadv end"));
    *bytes_read = 0;
    if (vector_count == 0U) {
        return ExactReadResult::kComplete;
    }

    std::size_t first = 0;
    while (first < vector_count) {
        const ssize_t result =
            ::preadv(fd, vectors.data() + first, static_cast<int>(vector_count - first),
                     checked_off_t(offset, "preadv"));
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno(ErrorKind::kIo, "preadv");
        }
        if (result == 0) {
            return *bytes_read == 0U ? ExactReadResult::kEofBeforeAnyByte
                                     : ExactReadResult::kShortReadAtEof;
        }

        std::size_t consumed = static_cast<std::size_t>(result);
        *bytes_read = checked_add_size(*bytes_read, consumed, "preadv bytes read");
        offset = checked_add_u64(offset, consumed, "preadv progress");
        while (first < vector_count && consumed >= vectors[first].iov_len) {
            consumed -= vectors[first].iov_len;
            ++first;
        }
        if (consumed != 0U) {
            auto* bytes = static_cast<unsigned char*>(vectors[first].iov_base);
            vectors[first].iov_base = bytes + consumed;
            vectors[first].iov_len -= consumed;
        }
    }
    return ExactReadResult::kComplete;
}

void sync_data(int fd, std::string_view context) {
    while (::fdatasync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        throw_saved_errno(ErrorKind::kIo, errno, context, " fdatasync");
    }
}

void sync_directory(int fd, std::string_view context) {
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        throw_saved_errno(ErrorKind::kIo, errno, context, " directory fsync");
    }
}

void truncate_file(int fd, std::uint64_t size, std::string_view context) {
    while (::ftruncate(fd, checked_off_t(size, context)) != 0) {
        if (errno == EINTR) {
            continue;
        }
        throw_saved_errno(ErrorKind::kIo, errno, context, " ftruncate");
    }
}

std::uint64_t regular_file_size(int fd, std::string_view context) {
    struct stat metadata {};
    while (::fstat(fd, &metadata) != 0) {
        if (errno == EINTR) {
            continue;
        }
        throw_saved_errno(ErrorKind::kIo, errno, context, " fstat");
    }
    if (!S_ISREG(metadata.st_mode)) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           with_suffix(context, " is not a regular file"));
    }
    if (metadata.st_size < 0) {
        throw StorageError(ErrorKind::kCorruption, {},
                           with_suffix(context, " has a negative size"));
    }
    return static_cast<std::uint64_t>(metadata.st_size);
}

void require_regular_file(int fd, std::string_view context) {
    static_cast<void>(regular_file_size(fd, context));
}

}  // namespace wal_kv::detail
