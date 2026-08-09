#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

#if defined(WAL_KV_ENABLE_FAILPOINTS)

void wait_for_failpoint_and_kill(const std::string& worker, const std::filesystem::path& database,
                                 std::string_view failpoint,
                                 const std::vector<std::string>& command) {
    int ready_pipe[2]{};
    if (::pipe(ready_pipe) != 0) {
        throw std::system_error(errno, std::system_category(), "pipe");
    }

    const pid_t child = ::fork();
    if (child < 0) {
        const int error = errno;
        ::close(ready_pipe[0]);
        ::close(ready_pipe[1]);
        throw std::system_error(error, std::system_category(), "fork");
    }
    if (child == 0) {
        ::close(ready_pipe[0]);
        const std::string descriptor = std::to_string(ready_pipe[1]);
        ::setenv("WAL_KV_FAILPOINT", std::string(failpoint).c_str(), 1);
        ::setenv("WAL_KV_FAILPOINT_FD", descriptor.c_str(), 1);
        std::vector<std::string> owned;
        owned.reserve(command.size() + 1U);
        owned.push_back(database.string());
        owned.insert(owned.end(), command.begin(), command.end());
        std::vector<char*> argv;
        argv.reserve(owned.size() + 2U);
        argv.push_back(const_cast<char*>(worker.c_str()));
        for (auto& argument : owned) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        ::execv(worker.c_str(), argv.data());
        _exit(127);
    }

    ::close(ready_pipe[1]);
    struct pollfd ready {
        ready_pipe[0], POLLIN, 0
    };
    int poll_result = 0;
    do {
        poll_result = ::poll(&ready, 1, 5000);
    } while (poll_result < 0 && errno == EINTR);
    if (poll_result <= 0 || (ready.revents & POLLIN) == 0) {
        ::close(ready_pipe[0]);
        ::kill(child, SIGKILL);
        static_cast<void>(::waitpid(child, nullptr, 0));
        throw std::runtime_error("worker did not reach failpoint " + std::string(failpoint));
    }
    char marker = 0;
    const ssize_t marker_bytes = ::read(ready_pipe[0], &marker, 1);
    ::close(ready_pipe[0]);
    wal_kv::test::check(marker_bytes == 1 && marker == 'R', "bad failpoint marker");

    if (::kill(child, SIGKILL) != 0) {
        throw std::system_error(errno, std::system_category(), "kill crash worker");
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::system_category(), "wait crash worker");
        }
    }
    wal_kv::test::check(WIFSIGNALED(status), "crash worker was not killed");
}

void create_write_baseline(const std::filesystem::path& path) {
    auto database = wal_kv::Database::open(path);
    database->put("stable", "committed");
}

void create_batch_baseline(const std::filesystem::path& path) {
    auto database = wal_kv::Database::open(path);
    database->put("stable", "committed");
    // The batch deletes this key, so a non-atomic partial commit would be
    // visible as a missing value while the batch's other key is present.
    database->put("batch-b", "old");
}

std::string hex_encode(std::string_view input) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string output;
    output.reserve(input.size() * 2U);
    for (char character : input) {
        const auto byte = static_cast<unsigned char>(character);
        output.push_back(kHex[byte >> 4U]);
        output.push_back(kHex[byte & 0x0fU]);
    }
    return output;
}

void check_write_failpoint(const std::string& worker, std::string_view failpoint,
                           bool must_be_visible) {
    wal_kv::test::TempDirectory temporary("crash-write");
    const auto path = temporary.database();
    create_write_baseline(path);
    wait_for_failpoint_and_kill(worker, path, failpoint, {"put", "candidate", "durable-value"});

    auto recovered = wal_kv::Database::open(path);
    wal_kv::test::check(recovered->get("stable") == std::optional<std::string>("committed"),
                        "acknowledged baseline was lost at " + std::string(failpoint));
    const auto candidate = recovered->get("candidate");
    if (must_be_visible) {
        wal_kv::test::check(candidate == std::optional<std::string>("durable-value"),
                            "fdatasync-complete write was lost at " + std::string(failpoint));
    } else if (candidate) {
        wal_kv::test::check(*candidate == "durable-value",
                            "uncertain write recovered with wrong value");
    }
}

void check_batch_failpoint(const std::string& worker, std::string_view failpoint,
                           bool must_be_visible) {
    wal_kv::test::TempDirectory temporary("crash-batch");
    const auto path = temporary.database();
    create_batch_baseline(path);
    wait_for_failpoint_and_kill(worker, path, failpoint,
                                {"batch", hex_encode("batch-a"), hex_encode("value-a"),
                                 hex_encode("batch-b"), "D"});

    auto recovered = wal_kv::Database::open(path);
    wal_kv::test::check(recovered->get("stable") == std::optional<std::string>("committed"),
                        "acknowledged baseline was lost at " + std::string(failpoint));
    const auto batch_a = recovered->get("batch-a");
    const auto batch_b = recovered->get("batch-b");
    if (must_be_visible) {
        wal_kv::test::check(
            batch_a == std::optional<std::string>("value-a") && !batch_b,
            "durable batch was not atomically visible at " + std::string(failpoint));
    } else {
        // This is an uncertain commit boundary: the killed process's page
        // cache may or may not survive. Either the whole batch is visible or
        // none of it is; a partial application is always a bug.
        if (batch_a) {
            wal_kv::test::check(*batch_a == "value-a" && !batch_b,
                                "uncommitted batch partially applied at " +
                                    std::string(failpoint));
        } else {
            wal_kv::test::check(batch_b == std::optional<std::string>("old"),
                                "batch delete applied without its put at " +
                                    std::string(failpoint));
        }
    }
}

void check_rotation_failpoint(const std::string& worker, std::string_view failpoint,
                              std::uint64_t expected_segments) {
    wal_kv::test::TempDirectory temporary("crash-rotate");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("stable", "committed");
    }
    // A 400-byte value pushes the active segment past a 512-byte threshold,
    // so the triggering write rotates the segment right after committing.
    const std::string value(400, 'v');
    ::setenv("WAL_KV_MAX_SEGMENT_BYTES", "512", 1);
    wait_for_failpoint_and_kill(worker, path, failpoint,
                                {"put", "rotate-key", value});
    ::unsetenv("WAL_KV_MAX_SEGMENT_BYTES");

    auto recovered = wal_kv::Database::open(path);
    wal_kv::test::check(recovered->get("stable") == std::optional<std::string>("committed"),
                        "rotation crash lost the baseline");
    wal_kv::test::check(recovered->get("rotate-key") == std::optional<std::string>(value),
                        "rotation crash lost the committed value");
    wal_kv::test::check(recovered->stats().segment_count == expected_segments,
                        "rotation crash left unexpected segment topology");
}

void check_compaction_failpoint(const std::string& worker, std::string_view failpoint) {
    wal_kv::test::TempDirectory temporary("crash-compact");
    const auto path = temporary.database();
    {
        auto database = wal_kv::Database::open(path);
        database->put("alpha", "old");
        database->put("alpha", "new");
        database->put("beta", "two");
        database->put("removed", "gone");
        wal_kv::test::check(database->erase("removed"), "setup delete failed");
    }
    wait_for_failpoint_and_kill(worker, path, failpoint, {"compact"});

    auto recovered = wal_kv::Database::open(path);
    wal_kv::test::check(recovered->get("alpha") == std::optional<std::string>("new"),
                        "alpha changed across compaction crash");
    wal_kv::test::check(recovered->get("beta") == std::optional<std::string>("two"),
                        "beta changed across compaction crash");
    wal_kv::test::check(!recovered->get("removed"), "deleted key returned after crash");
}

#endif

}  // namespace

int main(int argc, char** argv) {
#if !defined(WAL_KV_ENABLE_FAILPOINTS)
    static_cast<void>(argc);
    static_cast<void>(argv);
    std::cout << "wal-kv crash recovery skipped: failpoints disabled\n";
    return 77;
#else
    return wal_kv::test::run([&] {
        wal_kv::test::check(argc == 2, "crash worker executable is required");
        const std::string worker(argv[1]);

        for (const std::string_view point :
             {"write.after_header_prefix", "write.after_key_prefix", "write.after_value_prefix",
              "write.after_full_record", "write.before_fdatasync"}) {
            check_write_failpoint(worker, point, false);
        }
        for (const std::string_view point :
             {"write.after_fdatasync", "write.before_index_apply", "write.after_index_apply"}) {
            check_write_failpoint(worker, point, true);
        }
        for (const std::string_view point :
             {"batch.after_begin", "batch.after_op_record", "batch.before_fdatasync"}) {
            check_batch_failpoint(worker, point, false);
        }
        for (const std::string_view point :
             {"batch.after_fdatasync", "batch.before_index_apply", "batch.after_index_apply"}) {
            check_batch_failpoint(worker, point, true);
        }
        check_rotation_failpoint(worker, "rotate.after_footer_sync", 1);
        check_rotation_failpoint(worker, "rotate.after_manifest_publish", 2);
        for (const std::string_view point :
             {"compact.after_tmp_create", "compact.after_record_copy",
              "compact.after_tmp_fdatasync", "compact.before_rename", "compact.after_rename",
              "compact.before_directory_fsync", "compact.after_directory_fsync"}) {
            check_compaction_failpoint(worker, point);
        }
    });
#endif
}
