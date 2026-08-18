#include "storage.hpp"

#include "checked_arithmetic.hpp"
#include "file_lock.hpp"
#include "wal_kv/error.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__has_include)
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#define WAL_KV_HAS_OPENAT2 1
#endif
#endif

namespace wal_kv::detail {
namespace {

constexpr char kManifestTemporarySuffix[] = ".tmp";
constexpr char kLegacyWalFileName[] = "data.wal";

struct DirectoryCloser {
    void operator()(DIR* directory) const noexcept {
        if (directory != nullptr) {
            static_cast<void>(::closedir(directory));
        }
    }
};

[[noreturn]] void invalid_option(std::string_view message) {
    throw StorageError(ErrorKind::kInvalidArgument, {}, std::string(message));
}

void validate_open_options(const OpenOptions& options) {
    if (options.scanner_buffer_bytes < 4096U ||
        options.scanner_buffer_bytes > 64U * 1024U * 1024U) {
        invalid_option("scanner_buffer_bytes must be between 4 KiB and 64 MiB");
    }
    // A rotated segment must always be able to hold at least one record
    // (segment header + smallest possible 1-byte-key record).
    constexpr std::uint64_t kMinimumSegmentBytes = kSegmentHeaderSize + kRecordHeaderSize + 1U + kRecordTrailerSize;
    if (options.max_segment_bytes != 0U && options.max_segment_bytes < kMinimumSegmentBytes) {
        invalid_option("max_segment_bytes must be 0 or at least " + std::to_string(kMinimumSegmentBytes));
    }
    if (options.recovery_limits.max_batch_operations == 0U ||
        options.recovery_limits.max_batch_operations > std::numeric_limits<std::uint32_t>::max() ||
        options.recovery_limits.max_batch_bytes == 0U ||
        options.recovery_limits.max_recovery_time.count() < 0) {
        invalid_option("recovery limits are outside the supported format range");
    }
}

bool all_decimal(std::string_view value) noexcept {
    // std::all_of 用于判断一个范围内的所有元素是否都满足某个条件
    return !value.empty() && std::all_of(value.begin(), value.end(),
                                         [](char byte) { return byte >= '0' && byte <= '9'; });
}

bool is_segment_name(std::string_view name) noexcept {
    constexpr std::size_t kBaseSize = 47;
    if (name.size() != kBaseSize && name.size() != kBaseSize + 4U) {
        return false;
    }
    if (name[0] != 'g' || name.substr(21, 2) != "-s" || name.substr(43, 4) != ".wal" ||
        !all_decimal(name.substr(1, 20)) || !all_decimal(name.substr(23, 20))) {
        return false;
    }
    return name.size() == kBaseSize || name.substr(kBaseSize) == ".tmp";
}

bool is_manifest_name(std::string_view name) noexcept {
    constexpr std::string_view kPrefix = "MANIFEST-";
    constexpr std::size_t kBaseSize = kPrefix.size() + 20U;
    if (name.size() != kBaseSize && name.size() != kBaseSize + 4U) {
        return false;
    }
    if (name.substr(0, kPrefix.size()) != kPrefix ||
        !all_decimal(name.substr(kPrefix.size(), 20))) {
        return false;
    }
    return name.size() == kBaseSize || name.substr(kBaseSize) == ".tmp";
}

bool is_staging_name(std::string_view name) noexcept {
    constexpr std::string_view kHintPrefix = "HINT-";
    constexpr std::size_t kHintSize = kHintPrefix.size() + 20U;
    const bool hint = (name.size() == kHintSize || name.size() == kHintSize + 4U) &&
                      name.substr(0, kHintPrefix.size()) == kHintPrefix &&
                      all_decimal(name.substr(kHintPrefix.size(), 20U)) &&
                      (name.size() == kHintSize || name.substr(kHintSize) == ".tmp");
    return name == kCurrentTemporaryFileName || is_segment_name(name) || is_manifest_name(name) ||
           hint;
}

bool is_finalized_artifact(std::string_view name) noexcept {
    constexpr std::string_view kHintPrefix = "HINT-";
    constexpr std::size_t kHintSize = kHintPrefix.size() + 20U;
    constexpr std::size_t kSegmentSize = 47U;
    constexpr std::size_t kManifestSize = 9U + 20U;
    const bool finalized_hint = name.size() == kHintSize &&
                                name.substr(0, kHintPrefix.size()) == kHintPrefix &&
                                all_decimal(name.substr(kHintPrefix.size(), 20U));
    const bool finalized_segment = name.size() == kSegmentSize && is_segment_name(name);
    const bool finalized_manifest = name.size() == kManifestSize && is_manifest_name(name);
    return finalized_hint || finalized_segment || finalized_manifest;
}

int openat_retry(int directory_fd, const char* name, int flags, mode_t mode = 0) {
    while (true) {
        const int fd = mode == 0 ? ::openat(directory_fd, name, flags)
                                 : ::openat(directory_fd, name, flags, mode);
        if (fd >= 0 || errno != EINTR) {
            return fd;
        }
    }
}

void unlinkat_if_exists(int directory_fd, const std::string& name) {
    struct stat metadata {};
    int probe = -1;
    do {
        probe = ::fstatat(directory_fd, name.c_str(), &metadata, AT_SYMLINK_NOFOLLOW);
    } while (probe != 0 && errno == EINTR);
    if (probe != 0) {
        if (errno == ENOENT) {
            return;
        }
        throw_errno(ErrorKind::kIo, "inspect " + name + " before removal");
    }
    if (!S_ISREG(metadata.st_mode)) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           name + " is not a regular staging file");
    }
    while (::unlinkat(directory_fd, name.c_str(), 0) != 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == ENOENT) {
            return;
        }
        throw_errno(ErrorKind::kIo, "unlink " + name);
    }
}

FileIdentity file_identity(int fd, std::string_view context) {
    struct stat metadata {};
    while (::fstat(fd, &metadata) != 0) {
        if (errno == EINTR) {
            continue;
        }
        throw_errno(ErrorKind::kIo, std::string(context) + " fstat");
    }
    if (!S_ISREG(metadata.st_mode)) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           std::string(context) + " is not a regular file");
    }
    return {static_cast<std::uint64_t>(metadata.st_dev),
            static_cast<std::uint64_t>(metadata.st_ino)};
}

UniqueFd open_root_directory() {
    UniqueFd root(openat_retry(AT_FDCWD, "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!root) {
        throw_errno(ErrorKind::kIo, "open filesystem root");
    }
    return root;
}

std::filesystem::path absolute_database_path(const std::filesystem::path& input) {
    if (input.empty()) {
        throw StorageError(ErrorKind::kInvalidArgument, {}, "database path must not be empty");
    }
    if (input.native().find('\0') != std::filesystem::path::string_type::npos) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "database path must not contain a NUL byte");
    }
    std::error_code error;
    std::filesystem::path absolute = std::filesystem::absolute(input, error).lexically_normal();
    if (error) {
        throw StorageError(ErrorKind::kInvalidArgument, error,
                           "cannot make database path absolute: " + error.message());
    }
    if (absolute.empty() || absolute == absolute.root_path()) {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "database path must not be the filesystem root");
    }
    return absolute;
}

UniqueFd open_parent_default(const std::filesystem::path& parent) {
    int raw_fd = -1;
    do {
        raw_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (raw_fd < 0 && errno == EINTR);
    UniqueFd fd(raw_fd);
    if (!fd) {
        throw_errno(ErrorKind::kIo, "open database parent directory");
    }
    return fd;
}

UniqueFd open_parent_strict_fallback(const std::filesystem::path& parent) {
    UniqueFd current = open_root_directory();
    for (const auto& component_path : parent.relative_path()) {
        const std::string component = component_path.string();
        if (component.empty() || component == ".") {
            continue;
        }
        if (component == "..") {
            throw StorageError(ErrorKind::kInvalidArgument, {},
                               "strict database path must not contain '..'");
        }
        UniqueFd next(openat_retry(current.get(), component.c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!next) {
            throw_errno(ErrorKind::kIo, "open strict database parent component " + component);
        }
        current = std::move(next);
    }
    return current;
}

UniqueFd open_parent_strict(const std::filesystem::path& parent) {
#if defined(WAL_KV_HAS_OPENAT2) && defined(SYS_openat2)
    UniqueFd root = open_root_directory();
    const std::string relative = parent.relative_path().string();
    if (relative.empty()) {
        return root;
    }
    open_how how{};
    how.flags = static_cast<std::uint64_t>(O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    long result = -1;
    do {
        result = ::syscall(SYS_openat2, root.get(), relative.c_str(), &how, sizeof(how));
    } while (result < 0 && errno == EINTR);
    if (result >= 0) {
        return UniqueFd(static_cast<int>(result));
    }
    if (errno != ENOSYS && errno != EINVAL && errno != E2BIG) {
        throw_errno(ErrorKind::kIo, "open strict database parent with openat2");
    }
#endif
    return open_parent_strict_fallback(parent);
}

UniqueFd open_database_directory(const std::filesystem::path& input, bool create_if_missing,
                                 bool strict_path_resolution) {
    const std::filesystem::path absolute = absolute_database_path(input);
    const std::filesystem::path parent_path = absolute.parent_path();
    const std::string directory_name = absolute.filename().string();
    if (directory_name.empty() || directory_name == "." || directory_name == "..") {
        throw StorageError(ErrorKind::kInvalidArgument, {},
                           "invalid final database directory component");
    }

    UniqueFd parent =
        strict_path_resolution ? open_parent_strict(parent_path) : open_parent_default(parent_path);
    bool created = false;
    if (create_if_missing) {
        int result = -1;
        do {
            result = ::mkdirat(parent.get(), directory_name.c_str(), 0750);
        } while (result != 0 && errno == EINTR);
        if (result != 0 && errno != EEXIST) {
            throw_errno(ErrorKind::kIo, "create database directory");
        }
        created = result == 0;
    }

    UniqueFd directory(openat_retry(parent.get(), directory_name.c_str(),
                                    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!directory) {
        throw_errno(ErrorKind::kIo, "open database directory");
    }
    if (created) {
        sync_directory(parent.get(), "stabilize database directory entry");
    }
    return directory;
}

template <std::size_t Size>
std::array<std::byte, Size> read_fixed_file(int directory_fd, const std::string& name) {
    UniqueFd file(
        openat_retry(directory_fd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!file) {
        throw_errno(ErrorKind::kIo, "open " + name);
    }
    const std::uint64_t size = regular_file_size(file.get(), name);
    if (size != Size) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " has an invalid size");
    }
    std::array<std::byte, Size> bytes{};
    std::size_t read = 0;
    if (pread_exact(file.get(), bytes.data(), bytes.size(), 0, &read) !=
        ExactReadResult::kComplete) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " is truncated");
    }
    return bytes;
}

std::vector<std::byte> read_manifest_file(int directory_fd, std::uint64_t revision) {
    const std::string name = manifest_file_name(revision);
    UniqueFd file(
        openat_retry(directory_fd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!file) {
        throw_errno(ErrorKind::kIo, "open " + name);
    }
    const std::uint64_t size = regular_file_size(file.get(), name);
    if (size < kManifestHeaderSize + kManifestTrailerSize || size > kMaximumManifestBytes ||
        size > std::numeric_limits<std::size_t>::max()) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " has an invalid size");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    std::size_t read = 0;
    if (pread_exact(file.get(), bytes.data(), bytes.size(), 0, &read) !=
        ExactReadResult::kComplete) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " is truncated");
    }
    return bytes;
}

void renameat_retry(int directory_fd, const std::string& from, const std::string& to) {
    while (::renameat(directory_fd, from.c_str(), directory_fd, to.c_str()) != 0) {
        if (errno == EINTR) {
            continue;
        }
        throw_errno(ErrorKind::kIo, "rename " + from + " to " + to);
    }
}

/**
 * @param final_name 最终的文件名
 * @param bytes 要写入的数据和大小
 * @param replace_existing 是否允许替换
 */
void write_atomic_file(int directory_fd, const std::string& final_name, const std::byte* bytes,
                       std::size_t size, bool replace_existing) {
    if (!replace_existing) {
        UniqueFd existing(openat_retry(directory_fd, final_name.c_str(),
                                       O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (existing) {
            throw StorageError(ErrorKind::kCorruption, {},
                               final_name + " already exists; revision would be reused");
        }
        if (errno != ENOENT) {
            throw_errno(ErrorKind::kIo, "probe " + final_name);
        }
    }
    const std::string temporary_name = final_name + kManifestTemporarySuffix;   // MANIFEST-000001.tmp
    unlinkat_if_exists(directory_fd, temporary_name);   // 清理旧临时文件
    UniqueFd file(openat_retry(directory_fd, temporary_name.c_str(),
                               O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
                               0640));
    if (!file) {
        throw_errno(ErrorKind::kIo, "create " + temporary_name);
    }
    pwrite_all(file.get(), bytes, size, 0);
    sync_data(file.get(), "publish " + final_name);     // fdatasync() 持久化
    renameat_retry(directory_fd, temporary_name, final_name);
}

template <typename Visitor>
void visit_directory_entries(int directory_fd, std::string_view context, Visitor&& visitor) {
    int duplicate = -1;
    do {
        duplicate = ::fcntl(directory_fd, F_DUPFD_CLOEXEC, 0);
    } while (duplicate < 0 && errno == EINTR);
    if (duplicate < 0) {
        throw_errno(ErrorKind::kIo, "dup database directory for " + std::string(context));
    }
    DIR* raw_directory = ::fdopendir(duplicate);
    if (raw_directory == nullptr) {
        const int saved_errno = errno;
        ::close(duplicate);
        errno = saved_errno;
        throw_errno(ErrorKind::kIo, "enumerate database directory for " + std::string(context));
    }
    std::unique_ptr<DIR, DirectoryCloser> directory(raw_directory);
    while (true) {
        errno = 0;
        dirent* entry = ::readdir(directory.get());
        if (entry == nullptr) {
            if (errno != 0) {
                throw_errno(ErrorKind::kIo,
                            "read database directory during " + std::string(context));
            }
            break;
        }
        visitor(std::string_view(entry->d_name));
    }
}

bool has_finalized_artifacts(int directory_fd) {
    bool found = false;
    visit_directory_entries(directory_fd, "artifact detection", [&](std::string_view name) {
        found = found || is_finalized_artifact(name);
    });
    return found;
}

void cleanup_staging_files(int directory_fd, const std::unordered_set<std::string>& keep) {
    visit_directory_entries(directory_fd, "staging cleanup", [&](std::string_view name) {
        const std::string owned_name(name);
        if (keep.find(owned_name) == keep.end() && is_staging_name(name)) {
            unlinkat_if_exists(directory_fd, owned_name);
        }
    });
}

void cleanup_temporary_files(int directory_fd) {
    visit_directory_entries(directory_fd, "temporary file cleanup", [&](std::string_view name) {
        if (name == kCurrentTemporaryFileName ||
            (name.size() > 4U && name.substr(name.size() - 4U) == ".tmp" &&
             is_staging_name(name))) {
            unlinkat_if_exists(directory_fd, std::string(name));
        }
    });
}

void refuse_ambiguous_missing_current(int directory_fd) {
    if (has_finalized_artifacts(directory_fd)) {
        throw StorageError(ErrorKind::kCorruption, {},
                           "CURRENT is missing while durable storage artifacts exist; "
                           "refusing to create an empty database");
    }
}

std::shared_ptr<SegmentFile> open_segment(int directory_fd, const Manifest& manifest,
                                          const ManifestSegment& metadata,
                                          std::uint64_t* total_bytes, bool read_only) {
    const std::string name = segment_file_name(manifest.generation, metadata.segment_id);
    const bool active = metadata.segment_id == manifest.active_segment_id;
    UniqueFd fd(openat_retry(
        directory_fd, name.c_str(),
        (!read_only && active ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!fd) {
        throw_errno(ErrorKind::kIo, "open " + name);
    }
    const std::uint64_t size = regular_file_size(fd.get(), name);
    *total_bytes = checked_add_u64(*total_bytes, size, "total WAL bytes");
    if (size < kSegmentHeaderSize || size < metadata.data_end) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " is shorter than its manifest");
    }

    std::array<std::byte, kSegmentHeaderSize> header_bytes{};
    std::size_t read = 0;
    if (pread_exact(fd.get(), header_bytes.data(), header_bytes.size(), 0, &read) !=
        ExactReadResult::kComplete) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " has a truncated header");
    }
    const SegmentHeader header = decode_segment_header(header_bytes, name);
    if (header.database != manifest.database || header.generation != manifest.generation ||
        header.segment_id != metadata.segment_id ||
        header.created_manifest_revision > manifest.revision ||
        header.feature_flags != manifest.feature_flags) {
        throw StorageError(ErrorKind::kCorruption, {}, name + " identity does not match manifest");
    }

    if (metadata.sealed) {
        const std::uint64_t expected_size =
            checked_add_u64(metadata.data_end, kSegmentFooterSize, "sealed segment size");
        if (size != expected_size) {
            throw StorageError(ErrorKind::kCorruption, {}, name + " has an invalid sealed size");
        }
        std::array<std::byte, kSegmentFooterSize> footer_bytes{};
        if (pread_exact(fd.get(), footer_bytes.data(), footer_bytes.size(), metadata.data_end,
                        &read) != ExactReadResult::kComplete) {
            throw StorageError(ErrorKind::kCorruption, {}, name + " has a truncated footer");
        }
        const SegmentFooter footer = decode_segment_footer(footer_bytes, name + " footer");
        if (footer.database != manifest.database || footer.generation != manifest.generation ||
            footer.segment_id != metadata.segment_id || footer.data_end != metadata.data_end ||
            footer.record_count != metadata.record_count ||
            footer.last_sequence != metadata.last_sequence) {
            throw StorageError(ErrorKind::kCorruption, {},
                               name + " footer does not match manifest");
        }
    }

    auto segment = std::make_shared<SegmentFile>();
    segment->fd = std::move(fd);
    segment->name = name;
    segment->identity = file_identity(segment->fd.get(), name);
    segment->metadata = metadata;
    return segment;
}

OpenedStorage create_initial_storage(UniqueFd directory_fd, UniqueFd lock_fd,
                                     const OpenOptions& options,
                                     RecoveryClock::time_point deadline) {
    enforce_recovery_budget(options.recovery_limits, deadline, "database creation");
    const DatabaseUuid database = generate_database_uuid();
    Manifest manifest;
    manifest.database = database;
    manifest.generation = 1;
    manifest.revision = 1;
    manifest.active_segment_id = 1;
    manifest.next_segment_id = 2;
    manifest.segments.push_back({1, kSegmentHeaderSize, 0, 0, 0, false});

    auto segment =
        create_segment(directory_fd.get(), {database, manifest.generation, 1, manifest.revision});
    sync_data(segment->fd.get(), "create initial WAL segment");
    enforce_recovery_budget(options.recovery_limits, deadline, "database creation");
    publish_manifest(directory_fd.get(), manifest);
    sync_directory(directory_fd.get(), "create database");
    enforce_recovery_budget(options.recovery_limits, deadline, "database creation");

    auto generation = std::make_shared<WalGeneration>();
    generation->database = database;
    generation->generation = manifest.generation;
    generation->manifest_revision = manifest.revision;
    generation->feature_flags = manifest.feature_flags;
    generation->segments.push_back(segment);
    generation->by_id.emplace(segment->metadata.segment_id, segment);
    generation->active = segment;
    return {std::move(directory_fd), std::move(lock_fd), std::move(generation)};
}

OpenedStorage open_existing_storage(UniqueFd directory_fd, UniqueFd lock_fd,
                                    const OpenOptions& options, bool read_only,
                                    RecoveryClock::time_point deadline) {
    enforce_recovery_budget(options.recovery_limits, deadline, "storage open");
    const auto current_bytes = read_fixed_file<kCurrentSize>(directory_fd.get(), kCurrentFileName);
    const CurrentPointer current = decode_current(current_bytes, kCurrentFileName);
    enforce_recovery_budget(options.recovery_limits, deadline, "storage open");
    const std::vector<std::byte> manifest_bytes =
        read_manifest_file(directory_fd.get(), current.manifest_revision);
    const Manifest manifest = decode_manifest(manifest_bytes, "active manifest");
    enforce_recovery_budget(options.recovery_limits, deadline, "storage open");
    if (manifest.database != current.database || manifest.revision != current.manifest_revision ||
        manifest.feature_flags != current.feature_flags) {
        throw StorageError(ErrorKind::kCorruption, {},
                           "CURRENT identity does not match active manifest");
    }

    auto generation = std::make_shared<WalGeneration>();
    generation->database = manifest.database;
    generation->generation = manifest.generation;
    generation->manifest_revision = manifest.revision;
    generation->feature_flags = manifest.feature_flags;
    generation->segments.reserve(manifest.segments.size());
    std::uint64_t total_bytes = 0;
    std::uint64_t previous_sequence = 0;
    for (const ManifestSegment& metadata : manifest.segments) {
        enforce_recovery_budget(options.recovery_limits, deadline, "storage open");
        if (metadata.record_count != 0U && metadata.first_sequence <= previous_sequence) {
            throw StorageError(ErrorKind::kCorruption, {},
                               "manifest segment sequence ranges overlap");
        }
        auto segment =
            open_segment(directory_fd.get(), manifest, metadata, &total_bytes, read_only);
        if (total_bytes > options.recovery_limits.max_wal_bytes) {
            throw StorageError(ErrorKind::kResourceExhausted, {},
                               "WAL bytes exceed recovery limit");
        }
        previous_sequence = std::max(previous_sequence, metadata.last_sequence);
        generation->by_id.emplace(metadata.segment_id, segment);
        generation->segments.push_back(std::move(segment));
    }
    generation->active = generation->segment(manifest.active_segment_id);
    if (!generation->active) {
        throw StorageError(ErrorKind::kCorruption, {}, "active WAL segment is missing");
    }
    if (!read_only) {
        enforce_recovery_budget(options.recovery_limits, deadline, "storage cleanup");
        std::unordered_set<std::string> keep;
        keep.insert(kCurrentFileName);
        keep.insert(manifest_file_name(manifest.revision));
        for (const auto& segment : generation->segments) {
            keep.insert(segment->name);
        }
        cleanup_staging_files(directory_fd.get(), keep);
        enforce_recovery_budget(options.recovery_limits, deadline, "storage cleanup");
    }
    return {std::move(directory_fd), std::move(lock_fd), std::move(generation)};
}

}  // namespace

OpenedStorage open_or_create_storage(const std::filesystem::path& path, const OpenOptions& options,
                                     RecoveryClock::time_point deadline) {
    validate_open_options(options);
    enforce_recovery_budget(options.recovery_limits, deadline, "database open");
    UniqueFd directory =
        open_database_directory(path, options.create_if_missing, options.strict_path_resolution);
    UniqueFd lock = open_database_lock(directory.get(), options.create_if_missing);

    const int current_fd = openat_retry(directory.get(), kCurrentFileName,
                                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (current_fd >= 0) {
        UniqueFd probe(current_fd);
        require_regular_file(probe.get(), kCurrentFileName);
        return open_existing_storage(std::move(directory), std::move(lock), options, false,
                                     deadline);
    }
    if (errno != ENOENT) {
        throw_errno(ErrorKind::kIo, "probe CURRENT");
    }
    if (legacy_v1_wal_exists(directory.get())) {
        throw StorageError(ErrorKind::kMigrationRequired, {},
                           "legacy v1 data.wal requires explicit migration");
    }
    if (!options.create_if_missing) {
        throw StorageError(ErrorKind::kIo,
                           std::make_error_code(std::errc::no_such_file_or_directory),
                           "database does not contain CURRENT");
    }
    refuse_ambiguous_missing_current(directory.get());
    cleanup_temporary_files(directory.get());
    enforce_recovery_budget(options.recovery_limits, deadline, "database creation");
    return create_initial_storage(std::move(directory), std::move(lock), options, deadline);
}

OpenedStorage open_storage_snapshot(const std::filesystem::path& path, const OpenOptions& options,
                                    RecoveryClock::time_point deadline) {
    validate_open_options(options);
    enforce_recovery_budget(options.recovery_limits, deadline, "storage inspection open");
    UniqueFd directory = open_database_directory(path, false, options.strict_path_resolution);
    UniqueFd lock = open_database_snapshot_lock(directory.get());
    return open_existing_storage(std::move(directory), std::move(lock), options, true, deadline);
}

std::shared_ptr<SegmentFile> create_segment(int directory_fd, const SegmentHeader& header) {
    std::string name = segment_file_name(header.generation, header.segment_id);
    UniqueFd fd(openat_retry(directory_fd, name.c_str(),
                             O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
                             0640));
    if (!fd) {
        throw_errno(ErrorKind::kIo, "create " + name);
    }
    const auto bytes = encode_segment_header(header);
    pwrite_all(fd.get(), bytes.data(), bytes.size(), 0);
    auto segment = std::make_shared<SegmentFile>();
    segment->name = name;
    segment->identity = file_identity(fd.get(), name);
    segment->metadata.segment_id = header.segment_id;
    segment->metadata.data_end = kSegmentHeaderSize;
    segment->fd = std::move(fd);
    return segment;
}

void seal_segment(const DatabaseUuid& database, std::uint64_t generation,
                  SegmentFile& segment) {
    if (segment.metadata.sealed) {
        return;
    }
    const SegmentFooter footer{database, generation, segment.metadata.segment_id,
                               segment.metadata.data_end, segment.metadata.record_count,
                               segment.metadata.last_sequence};
    const auto bytes = encode_segment_footer(footer);
    pwrite_all(segment.fd.get(), bytes.data(), bytes.size(), segment.metadata.data_end);
    sync_data(segment.fd.get(), "seal WAL segment");
    segment.metadata.sealed = true;
}

void publish_manifest(int directory_fd, const Manifest& manifest, bool sync_namespace) {
    const std::vector<std::byte> manifest_bytes = encode_manifest(manifest);
    const std::string manifest_name = manifest_file_name(manifest.revision);
    write_atomic_file(directory_fd, manifest_name, manifest_bytes.data(), manifest_bytes.size(),
                      false);
    sync_directory(directory_fd, "stabilize manifest before CURRENT publication");
    const auto current_bytes =
        encode_current({manifest.database, manifest.revision, manifest.feature_flags});
    write_atomic_file(directory_fd, kCurrentFileName, current_bytes.data(), current_bytes.size(),
                      true);
    if (sync_namespace) {
        sync_directory(directory_fd, "publish active manifest");
    }
}

Manifest manifest_for_generation(const WalGeneration& generation) {
    Manifest manifest;
    manifest.database = generation.database;
    manifest.generation = generation.generation;
    manifest.revision = generation.manifest_revision;
    manifest.feature_flags = generation.feature_flags;
    manifest.active_segment_id = generation.active ? generation.active->metadata.segment_id : 0;
    std::uint64_t maximum_segment = 0;
    for (const auto& segment : generation.segments) {
        manifest.segments.push_back(segment->metadata);
        maximum_segment = std::max(maximum_segment, segment->metadata.segment_id);
    }
    manifest.next_segment_id = checked_add_u64(maximum_segment, 1, "next segment id");
    return manifest;
}

void validate_file_identity(int directory_fd, const SegmentFile& segment,
                            std::string_view context) {
    const FileIdentity actual = file_identity(segment.fd.get(), context);
    if (actual.device != segment.identity.device || actual.inode != segment.identity.inode) {
        throw StorageError(ErrorKind::kCorruption, {},
                           std::string(context) + " file identity changed while open");
    }

    struct stat named {};
    int result = -1;
    do {
        result = ::fstatat(directory_fd, segment.name.c_str(), &named, AT_SYMLINK_NOFOLLOW);
    } while (result != 0 && errno == EINTR);
    if (result != 0) {
        throw_errno(ErrorKind::kIo, std::string(context) + " named-path fstatat");
    }
    if (!S_ISREG(named.st_mode) || static_cast<std::uint64_t>(named.st_dev) != actual.device ||
        static_cast<std::uint64_t>(named.st_ino) != actual.inode) {
        throw StorageError(ErrorKind::kCorruption, {},
                           std::string(context) + " directory entry was replaced");
    }
}

void validate_append_target(int directory_fd, const SegmentFile& segment,
                            std::uint64_t expected_size, std::string_view context) {
    validate_file_identity(directory_fd, segment, context);
    const std::uint64_t actual_size = regular_file_size(segment.fd.get(), context);
    if (actual_size != expected_size) {
        throw StorageError(ErrorKind::kCorruption, {},
                           std::string(context) + " size changed outside wal-kv: expected " +
                               std::to_string(expected_size) + ", found " +
                               std::to_string(actual_size));
    }
}

void remove_obsolete_generation_files(int directory_fd, const WalGeneration& generation) noexcept {
    for (const auto& segment : generation.segments) {
        while (::unlinkat(directory_fd, segment->name.c_str(), 0) != 0 && errno == EINTR) {
        }
    }
    remove_obsolete_revision_files(directory_fd, generation.manifest_revision);
}

void remove_obsolete_revision_files(int directory_fd, std::uint64_t manifest_revision) noexcept {
    const std::string manifest = manifest_file_name(manifest_revision);
    while (::unlinkat(directory_fd, manifest.c_str(), 0) != 0 && errno == EINTR) {
    }
    std::ostringstream hint;
    hint << "HINT-" << std::setw(20) << std::setfill('0') << manifest_revision;
    while (::unlinkat(directory_fd, hint.str().c_str(), 0) != 0 && errno == EINTR) {
    }
}

void remove_unpublished_revision_files(int directory_fd, std::uint64_t manifest_revision) {
    unlinkat_if_exists(directory_fd, manifest_file_name(manifest_revision));
    std::ostringstream hint;
    hint << "HINT-" << std::setw(20) << std::setfill('0') << manifest_revision;
    unlinkat_if_exists(directory_fd, hint.str());
}

void remove_unpublished_storage_file(int directory_fd, const std::string& name) {
    unlinkat_if_exists(directory_fd, name);
}

void remove_storage_file_noexcept(int directory_fd, const std::string& name) noexcept {
    while (::unlinkat(directory_fd, name.c_str(), 0) != 0 && errno == EINTR) {
    }
}

bool legacy_v1_wal_exists(int directory_fd) {
    UniqueFd file(openat_retry(directory_fd, kLegacyWalFileName,
                               O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file) {
        require_regular_file(file.get(), kLegacyWalFileName);
        return true;
    }
    if (errno == ENOENT) {
        return false;
    }
    throw_errno(ErrorKind::kIo, "probe legacy data.wal");
}

}  // namespace wal_kv::detail
