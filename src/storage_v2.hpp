#pragma once

#include "file_io.hpp"
#include "recovery_budget.hpp"
#include "wal_generation_v2.hpp"
#include "wal_kv/database.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace wal_kv::detail::v2 {

struct OpenedStorage {
    UniqueFd directory_fd;
    UniqueFd lock_fd;
    std::shared_ptr<WalGeneration> generation;
};

[[nodiscard]] OpenedStorage open_or_create_storage(const std::filesystem::path& path,
                                                   const OpenOptions& options,
                                                   RecoveryClock::time_point deadline);
[[nodiscard]] OpenedStorage open_storage_snapshot(const std::filesystem::path& path,
                                                  const OpenOptions& options,
                                                  RecoveryClock::time_point deadline);
[[nodiscard]] std::shared_ptr<SegmentFile> create_segment(int directory_fd,
                                                          const SegmentHeader& header);

// Append and sync the 80-byte segment footer that makes a segment immutable,
// then mark the in-memory metadata as sealed. Used by active-segment rotation
// so the manifest can atomically publish the new topology.
void seal_segment(const DatabaseUuid& database, std::uint64_t generation,
                  SegmentFile& segment);

void publish_manifest(int directory_fd, const Manifest& manifest, bool sync_namespace = true);

[[nodiscard]] Manifest manifest_for_generation(const WalGeneration& generation);

void validate_file_identity(int directory_fd, const SegmentFile& segment, std::string_view context);
void validate_append_target(int directory_fd, const SegmentFile& segment,
                            std::uint64_t expected_size, std::string_view context);

void remove_obsolete_generation_files(int directory_fd, const WalGeneration& generation) noexcept;
void remove_obsolete_revision_files(int directory_fd, std::uint64_t manifest_revision) noexcept;
void remove_unpublished_revision_files(int directory_fd, std::uint64_t manifest_revision);
void remove_unpublished_storage_file(int directory_fd, const std::string& name);
void remove_storage_file_noexcept(int directory_fd, const std::string& name) noexcept;

[[nodiscard]] bool legacy_v1_wal_exists(int directory_fd);

}  // namespace wal_kv::detail::v2
