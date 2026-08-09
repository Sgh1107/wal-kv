#include "wal_kv/database.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Options {
    std::filesystem::path root;
    std::size_t operations = 1000;
    std::size_t key_space = 250;
    std::size_t key_bytes = 24;
    std::size_t value_bytes = 128;
    std::size_t repeats = 5;
};

struct Result {
    std::uint64_t put_ns = 0;
    std::uint64_t read_ns = 0;
    std::uint64_t recovery_ns = 0;
    std::uint64_t compaction_ns = 0;
    std::uint64_t recovery_scanned_bytes = 0;
    std::uint64_t wal_bytes_before = 0;
    std::uint64_t wal_bytes_after = 0;
    std::uint64_t fdatasync_count = 0;
};

template <typename Integer>
Integer parse_integer(std::string_view text, std::string_view option) {
    Integer value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value == 0) {
        throw std::runtime_error(std::string(option) + " requires a positive integer");
    }
    return value;
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        auto value = [&](std::string_view option) {
            if (++index >= argc) {
                throw std::runtime_error(std::string(option) + " requires a value");
            }
            return std::string_view(argv[index]);
        };
        if (argument == "--db-root") {
            options.root = value(argument);
        } else if (argument == "--operations") {
            options.operations = parse_integer<std::size_t>(value(argument), argument);
        } else if (argument == "--key-space") {
            options.key_space = parse_integer<std::size_t>(value(argument), argument);
        } else if (argument == "--key-bytes") {
            options.key_bytes = parse_integer<std::size_t>(value(argument), argument);
        } else if (argument == "--value-bytes") {
            options.value_bytes = parse_integer<std::size_t>(value(argument), argument);
        } else if (argument == "--repeat") {
            options.repeats = parse_integer<std::size_t>(value(argument), argument);
        } else if (argument == "--help") {
            std::cout << "usage: wal-kv-bench --db-root <dir> [--operations N] "
                         "[--key-space N] [--key-bytes N] [--value-bytes N] [--repeat N]\n";
            std::exit(0);
        } else {
            throw std::runtime_error("unknown option: " + std::string(argument));
        }
    }
    if (options.root.empty()) {
        throw std::runtime_error("--db-root is required");
    }
    if (options.key_space > options.operations || options.operations > 10'000'000U) {
        throw std::runtime_error("key-space must not exceed operations (maximum 10000000)");
    }
    if (options.key_bytes < 9U || options.key_bytes > 64U * 1024U ||
        options.value_bytes > 16U * 1024U * 1024U || options.repeats > 1000U) {
        throw std::runtime_error("benchmark dimensions exceed WAL format limits");
    }
    return options;
}

std::uint64_t elapsed_ns(Clock::time_point start) {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    return elapsed <= 0 ? 0U : static_cast<std::uint64_t>(elapsed);
}

std::string make_key(std::size_t index, std::size_t bytes) {
    std::string key(bytes, 'k');
    const auto numeric = static_cast<std::uint64_t>(index);
    for (std::size_t byte = 0; byte < sizeof(numeric); ++byte) {
        key[byte + 1U] = static_cast<char>((numeric >> (byte * 8U)) & 0xffU);
    }
    return key;
}

std::string make_value(std::size_t operation, std::size_t bytes) {
    std::string value(bytes, 'v');
    const auto numeric = static_cast<std::uint64_t>(operation);
    for (std::size_t byte = 0; byte < std::min(bytes, sizeof(numeric)); ++byte) {
        value[byte] = static_cast<char>((numeric >> (byte * 8U)) & 0xffU);
    }
    return value;
}

Result run_once(const Options& options, std::size_t run) {
    const std::filesystem::path path = options.root / ("run-" + std::to_string(run));
    std::error_code error;
    std::filesystem::remove_all(path, error);
    if (error) {
        throw std::runtime_error("remove old benchmark database: " + error.message());
    }

    Result result;
    auto database = wal_kv::Database::open(path);
    auto start = Clock::now();
    for (std::size_t operation = 0; operation < options.operations; ++operation) {
        database->put(make_key(operation % options.key_space, options.key_bytes),
                      make_value(operation, options.value_bytes));
    }
    result.put_ns = elapsed_ns(start);
    result.fdatasync_count = database->stats().fdatasync_count;

    start = Clock::now();
    for (std::size_t operation = 0; operation < options.operations; ++operation) {
        const std::size_t index = (operation * 2654435761ULL) % options.key_space;
        if (!database->get(make_key(index, options.key_bytes))) {
            throw std::runtime_error("random-read key was not found");
        }
    }
    result.read_ns = elapsed_ns(start);

    database.reset();
    start = Clock::now();
    database = wal_kv::Database::open(path);
    result.recovery_ns = elapsed_ns(start);
    result.recovery_scanned_bytes = database->stats().recovery_scanned_bytes;
    result.wal_bytes_before = database->stats().wal_bytes;

    start = Clock::now();
    database->compact();
    result.compaction_ns = elapsed_ns(start);
    result.wal_bytes_after = database->stats().wal_bytes;
    return result;
}

std::uint64_t median(std::vector<std::uint64_t> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2U];
}

Result median_result(const std::vector<Result>& results) {
    auto collect = [&](auto field) {
        std::vector<std::uint64_t> values;
        values.reserve(results.size());
        for (const Result& result : results) {
            values.push_back(result.*field);
        }
        return median(std::move(values));
    };
    return {collect(&Result::put_ns),
            collect(&Result::read_ns),
            collect(&Result::recovery_ns),
            collect(&Result::compaction_ns),
            collect(&Result::recovery_scanned_bytes),
            collect(&Result::wal_bytes_before),
            collect(&Result::wal_bytes_after),
            collect(&Result::fdatasync_count)};
}

std::uint64_t operations_per_second(std::size_t operations, std::uint64_t nanoseconds) {
    if (nanoseconds == 0U ||
        operations > std::numeric_limits<std::uint64_t>::max() / 1'000'000'000U) {
        return 0;
    }
    return static_cast<std::uint64_t>(operations) * 1'000'000'000U / nanoseconds;
}

void print_result(std::string_view kind, std::size_t run, const Options& options,
                  const Result& result) {
    const std::uint64_t reclaimed = result.wal_bytes_before >= result.wal_bytes_after
                                        ? result.wal_bytes_before - result.wal_bytes_after
                                        : 0U;
    std::cout << "kind=" << kind << " run=" << run
              << " put_ops_per_second=" << operations_per_second(options.operations, result.put_ns)
              << " read_ops_per_second="
              << operations_per_second(options.operations, result.read_ns)
              << " recovery_ns=" << result.recovery_ns
              << " recovery_scanned_bytes=" << result.recovery_scanned_bytes
              << " compaction_ns=" << result.compaction_ns
              << " wal_bytes_before=" << result.wal_bytes_before
              << " wal_bytes_after=" << result.wal_bytes_after << " reclaimed_bytes=" << reclaimed
              << " fdatasync_count=" << result.fdatasync_count << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const Options options = parse_options(argc, argv);
        std::error_code error;
        std::filesystem::create_directories(options.root, error);
        if (error) {
            throw std::runtime_error("create benchmark root: " + error.message());
        }
        std::vector<Result> results;
        results.reserve(options.repeats);
        for (std::size_t run = 1; run <= options.repeats; ++run) {
            results.push_back(run_once(options, run));
            print_result("sample", run, options, results.back());
        }
        print_result("median", 0, options, median_result(results));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "wal-kv-bench: " << error.what() << '\n';
        return 1;
    }
}
