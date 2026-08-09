#include "test_support.hpp"
#include "wal_kv/database.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

void run_concurrent_writes() {
    wal_kv::test::TempDirectory temporary("concurrent-writes");
    const auto path = temporary.database();
    auto database = wal_kv::Database::open(path);
    database->put("anchor", "stable");

    constexpr std::size_t kWriters = 6;
    constexpr std::size_t kReaders = 3;
    constexpr std::size_t kWritesPerThread = 40;
    std::atomic<bool> start{false};
    std::mutex failure_mutex;
    std::exception_ptr failure;
    auto capture = [&](auto&& body) {
        try {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            body();
        } catch (...) {
            std::lock_guard lock(failure_mutex);
            if (!failure) {
                failure = std::current_exception();
            }
        }
    };

    std::vector<std::thread> threads;
    for (std::size_t writer = 0; writer < kWriters; ++writer) {
        threads.emplace_back([&, writer] {
            capture([&] {
                for (std::size_t write = 0; write < kWritesPerThread; ++write) {
                    database->put("writer-" + std::to_string(writer) + "-" + std::to_string(write),
                                  "value-" + std::to_string(write));
                }
            });
        });
    }
    for (std::size_t reader = 0; reader < kReaders; ++reader) {
        threads.emplace_back([&] {
            capture([&] {
                for (std::size_t read = 0; read < 500; ++read) {
                    const auto value = database->get("anchor");
                    wal_kv::test::check(value && *value == "stable",
                                        "concurrent reader saw bad value");
                }
            });
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& thread : threads) {
        thread.join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }

    const std::uint64_t expected = 1U + kWriters * kWritesPerThread;
    const auto stats = database->stats();
    wal_kv::test::check(stats.live_keys == expected, "concurrent live key mismatch");
    wal_kv::test::check(stats.wal_records == expected, "concurrent record mismatch");
    wal_kv::test::check(stats.fdatasync_count == expected, "synchronous write count mismatch");

    database->compact();
    wal_kv::test::check(database->stats().wal_records == expected,
                        "concurrent database compacted to wrong size");
    database.reset();

    auto reopened = wal_kv::Database::open(path);
    wal_kv::test::check(reopened->stats().live_keys == expected,
                        "concurrent writes did not recover");
    wal_kv::test::check(reopened->get("writer-5-39") == std::optional<std::string>("value-39"),
                        "last concurrent key did not recover");
}

}  // namespace

int main() {
    return wal_kv::test::run([] { run_concurrent_writes(); });
}
