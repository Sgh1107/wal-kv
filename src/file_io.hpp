#pragma once

#include "wal_kv/error.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace wal_kv::detail {

class UniqueFd {
public:
    explicit UniqueFd(int fd = -1) noexcept;
    ~UniqueFd() noexcept;

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept;
    UniqueFd& operator=(UniqueFd&& other) noexcept;

    [[nodiscard]] int get() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept;
    [[nodiscard]] int release() noexcept;
    void reset(int fd = -1) noexcept;

private:
    int fd_;
};

struct IoSlice {
    const void* data = nullptr;
    std::size_t size = 0;
};

struct MutableIoSlice {
    void* data = nullptr;
    std::size_t size = 0;
};

enum class ExactReadResult {
    kComplete,
    kEofBeforeAnyByte,
    kShortReadAtEof,
};

[[noreturn]] void throw_errno(ErrorKind kind, std::string_view context);

ExactReadResult pread_exact(int fd, void* buffer, std::size_t size, std::uint64_t offset,
                            std::size_t* bytes_read);

void pwrite_all(int fd, const void* buffer, std::size_t size, std::uint64_t offset);
void pwritev_all(int fd, const IoSlice* slices, std::size_t slice_count, std::uint64_t offset);
ExactReadResult preadv_exact(int fd, const MutableIoSlice* slices, std::size_t slice_count,
                             std::uint64_t offset, std::size_t* bytes_read);

void sync_data(int fd, std::string_view context);
void sync_directory(int fd, std::string_view context);
void truncate_file(int fd, std::uint64_t size, std::string_view context);

[[nodiscard]] std::uint64_t regular_file_size(int fd, std::string_view context);
void require_regular_file(int fd, std::string_view context);

}  // namespace wal_kv::detail
