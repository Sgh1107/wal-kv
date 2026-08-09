#pragma once

#include "file_io.hpp"
#include "storage_format_v2.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace wal_kv::test {

class TempDirectory {
public:
    explicit TempDirectory(std::string_view label) {
        std::string pattern = "/tmp/wal-kv-" + std::string(label) + "-XXXXXX";
        pattern.push_back('\0');
        char* created = ::mkdtemp(pattern.data());
        if (created == nullptr) {
            throw std::system_error(errno, std::system_category(), "mkdtemp");
        }
        path_ = created;
    }

    ~TempDirectory() noexcept {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] std::filesystem::path database(std::string_view name = "db") const {
        return path_ / std::string(name);
    }

private:
    std::filesystem::path path_;
};

inline void check(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

inline std::vector<std::byte> read_file(const std::filesystem::path& path) {
    detail::UniqueFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    check(static_cast<bool>(fd), "cannot open fixture file: " + path.string());
    const std::uint64_t size = detail::regular_file_size(fd.get(), path.string());
    check(size <= std::numeric_limits<std::size_t>::max(), "fixture file is too large");
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    std::size_t completed = 0;
    check(detail::pread_exact(fd.get(), bytes.data(), bytes.size(), 0, &completed) ==
              detail::ExactReadResult::kComplete,
          "cannot read complete fixture file: " + path.string());
    return bytes;
}

struct ActiveSegmentFixture {
    std::filesystem::path path;
    detail::v2::Manifest manifest;
    detail::v2::ManifestSegment metadata;
};

inline ActiveSegmentFixture active_segment(const std::filesystem::path& database) {
    const std::vector<std::byte> current_file = read_file(database / detail::v2::kCurrentFileName);
    check(current_file.size() == detail::v2::kCurrentSize, "CURRENT has the wrong size");
    std::array<std::byte, detail::v2::kCurrentSize> current_bytes{};
    std::copy(current_file.begin(), current_file.end(), current_bytes.begin());
    const detail::v2::CurrentPointer current =
        detail::v2::decode_current(current_bytes, "test CURRENT");
    const std::string manifest_name = detail::v2::manifest_file_name(current.manifest_revision);
    detail::v2::Manifest manifest =
        detail::v2::decode_manifest(read_file(database / manifest_name), "test manifest");
    const auto entry = std::find_if(
        manifest.segments.begin(), manifest.segments.end(),
        [&](const auto& segment) { return segment.segment_id == manifest.active_segment_id; });
    check(entry != manifest.segments.end(), "manifest has no active segment");
    ActiveSegmentFixture fixture;
    fixture.path = database / detail::v2::segment_file_name(manifest.generation, entry->segment_id);
    fixture.metadata = *entry;
    fixture.manifest = std::move(manifest);
    return fixture;
}

inline std::vector<std::byte> flatten_record(const detail::v2::EncodedRecordParts& record) {
    std::vector<std::byte> bytes;
    bytes.reserve(record.size());
    for (const detail::IoSlice& slice : record.slices()) {
        if (slice.size == 0U) {
            continue;
        }
        const auto* begin = static_cast<const std::byte*>(slice.data);
        bytes.insert(bytes.end(), begin, begin + slice.size);
    }
    check(bytes.size() == record.size(), "flattened record has the wrong size");
    return bytes;
}

template <typename Callable>
void expect_storage_error(ErrorKind expected, Callable&& callable, const std::string& context) {
    try {
        std::forward<Callable>(callable)();
    } catch (const StorageError& error) {
        if (error.kind() == expected) {
            return;
        }
        throw std::runtime_error(context + ": wrong StorageError kind: " + error.what());
    }
    throw std::runtime_error(context + ": expected StorageError");
}

template <typename Callable>
int run(Callable&& callable) {
    try {
        std::forward<Callable>(callable)();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "test failure: " << error.what() << '\n';
        return 1;
    }
}

}  // namespace wal_kv::test
