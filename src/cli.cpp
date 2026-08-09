#include "inspection_v2.hpp"
#include "wal_kv/database.hpp"
#include "wal_kv/error.hpp"

#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using wal_kv::Database;
using wal_kv::ErrorKind;
using wal_kv::OpenOptions;
using wal_kv::Stats;
using wal_kv::StorageError;

struct CliOptions {
    std::filesystem::path database;
    OpenOptions open;
    std::vector<std::string> positional;
    bool help = false;
};

[[noreturn]] void usage_error(std::string message) {
    throw StorageError(ErrorKind::kInvalidArgument, {}, std::move(message));
}

void print_help(std::ostream& output) {
    output << "Usage: wal-kv --db <dir> [options] <command> [arguments]\n\n"
              "Commands:\n"
              "  put <key> <value>\n"
              "  put-batch <key> <value> [<key> <value> ...]\n"
              "  get <key>\n"
              "  delete <key>\n"
              "  stats\n"
              "  identity\n"
              "  verify\n"
              "  compact\n"
              "  dump-wal\n\n"
              "Options:\n"
              "  --no-create\n"
              "  --no-tail-repair\n"
              "  --strict-path\n"
              "  --scanner-buffer-bytes <bytes>\n"
              "  --max-segment-bytes <bytes>\n"
              "  --max-wal-bytes <bytes>\n"
              "  --max-records <count>\n"
              "  --max-live-keys <count>\n"
              "  --max-index-bytes <bytes>\n"
              "  --max-batch-operations <count>\n"
              "  --max-batch-bytes <bytes>\n"
              "  --recovery-timeout-ms <milliseconds>\n";
}

template <typename Integer>
Integer parse_unsigned(std::string_view text, std::string_view option) {
    static_assert(std::is_unsigned_v<Integer>);
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value > std::numeric_limits<Integer>::max()) {
        usage_error(std::string(option) + " requires an unsigned integer");
    }
    return static_cast<Integer>(value);
}

std::string_view option_value(int argc, char** argv, int* index, std::string_view option) {
    if (*index + 1 >= argc) {
        usage_error(std::string(option) + " requires a value");
    }
    ++*index;
    return argv[*index];
}

CliOptions parse_options(int argc, char** argv) {
    CliOptions options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            options.help = true;
        } else if (argument == "--db") {
            options.database = option_value(argc, argv, &index, argument);
        } else if (argument == "--no-create") {
            options.open.create_if_missing = false;
        } else if (argument == "--no-tail-repair") {
            options.open.truncate_incomplete_tail = false;
        } else if (argument == "--strict-path") {
            options.open.strict_path_resolution = true;
        } else if (argument == "--scanner-buffer-bytes") {
            options.open.scanner_buffer_bytes =
                parse_unsigned<std::size_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-segment-bytes") {
            options.open.max_segment_bytes =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-wal-bytes") {
            options.open.recovery_limits.max_wal_bytes =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-records") {
            options.open.recovery_limits.max_records =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-live-keys") {
            options.open.recovery_limits.max_live_keys =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-index-bytes") {
            options.open.recovery_limits.max_index_bytes =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-batch-operations") {
            options.open.recovery_limits.max_batch_operations =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--max-batch-bytes") {
            options.open.recovery_limits.max_batch_bytes =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
        } else if (argument == "--recovery-timeout-ms") {
            const auto timeout =
                parse_unsigned<std::uint64_t>(option_value(argc, argv, &index, argument), argument);
            if (timeout > static_cast<std::uint64_t>(std::chrono::milliseconds::max().count())) {
                usage_error("--recovery-timeout-ms is too large");
            }
            options.open.recovery_limits.max_recovery_time =
                std::chrono::milliseconds(static_cast<std::int64_t>(timeout));
        } else if (!argument.empty() && argument.front() == '-') {
            usage_error("unknown option: " + std::string(argument));
        } else {
            options.positional.emplace_back(argument);
        }
    }
    if (!options.help && options.database.empty()) {
        usage_error("--db <dir> is required");
    }
    if (!options.help && options.positional.empty()) {
        usage_error("a command is required");
    }
    return options;
}

void require_arguments(const CliOptions& options, std::size_t count, std::string_view usage) {
    if (options.positional.size() != count + 1U) {
        usage_error(std::string("usage: ") + std::string(usage));
    }
}

std::string escape_bytes(std::string_view value) {
    constexpr char kHex[] = "0123456789abcdef";
    std::string result;
    result.reserve(value.size());
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == '\\' || byte == '"') {
            result.push_back('\\');
            result.push_back(static_cast<char>(byte));
        } else if (std::isprint(byte) != 0) {
            result.push_back(static_cast<char>(byte));
        } else {
            result.append("\\x");
            result.push_back(kHex[byte >> 4U]);
            result.push_back(kHex[byte & 0x0fU]);
        }
    }
    return result;
}

std::string_view operation_name(wal_kv::detail::v2::RecordOperation operation) {
    using wal_kv::detail::v2::RecordOperation;
    switch (operation) {
        case RecordOperation::kPut:
            return "put";
        case RecordOperation::kDelete:
            return "delete";
        case RecordOperation::kBatchBegin:
            return "batch-begin";
        case RecordOperation::kBatchCommit:
            return "batch-commit";
    }
    return "unknown";
}

void print_stats(const Stats& stats) {
    std::cout << "live_keys=" << stats.live_keys << '\n'
              << "wal_records=" << stats.wal_records << '\n'
              << "physical_records=" << stats.physical_records << '\n'
              << "tombstones=" << stats.tombstones << '\n'
              << "wal_bytes=" << stats.wal_bytes << '\n'
              << "live_value_bytes=" << stats.live_value_bytes << '\n'
              << "reclaimable_bytes=" << stats.reclaimable_bytes << '\n'
              << "last_sequence=" << stats.last_sequence << '\n'
              << "recovered_tail_bytes=" << stats.recovered_tail_bytes << '\n'
              << "fdatasync_count=" << stats.fdatasync_count << '\n'
              << "generation=" << stats.generation << '\n'
              << "segment_count=" << stats.segment_count << '\n'
              << "sealed_segment_count=" << stats.sealed_segment_count << '\n'
              << "recovery_scanned_bytes=" << stats.recovery_scanned_bytes << '\n'
              << "recovery_latency_ns=" << stats.recovery_latency_ns << '\n'
              << "poisoned=" << (stats.poisoned ? "true" : "false") << '\n'
              << "read_failure=" << (stats.read_failure ? "true" : "false") << '\n';
}

int inspect(const CliOptions& options, bool dump) {
    wal_kv::detail::v2::InspectionOptions inspection;
    inspection.open = options.open;
    inspection.value_mode = dump ? wal_kv::detail::v2::ScanValueMode::kPreviewValues
                                 : wal_kv::detail::v2::ScanValueMode::kSkipValues;
    std::uint64_t ordinal = 0;
    const auto report = wal_kv::detail::v2::inspect_database(
        options.database, inspection,
        dump ? wal_kv::detail::v2::InspectionVisitor(
                   [&](const wal_kv::detail::v2::ScannedRecord& record) {
                       std::cout << "record=" << ordinal++ << " segment=" << record.segment_id
                                 << " offset=" << record.record_offset
                                 << " sequence=" << record.header.sequence
                                 << " operation=" << operation_name(record.header.operation)
                                 << " key=\"" << escape_bytes(record.key) << '"'
                                 << " value_bytes=" << record.header.value_size;
                       if (record.value) {
                           std::cout << " value=\"" << escape_bytes(*record.value) << '"';
                           if (record.value->size() < record.header.value_size) {
                               std::cout << " value_truncated=true";
                           }
                       }
                       if (record.header.batch_id != 0U) {
                           std::cout << " batch_id=" << record.header.batch_id
                                     << " batch_ordinal=" << record.header.batch_ordinal
                                     << " batch_operations=" << record.header.batch_operation_count;
                       }
                       std::cout << '\n';
                   })
             : wal_kv::detail::v2::InspectionVisitor{});
    std::cout << (dump ? "dump" : "verify") << " ok"
              << " database_uuid=" << report.identity.database.to_hex()
              << " generation=" << report.identity.generation << " segments=" << report.segments
              << " logical_records=" << report.records
              << " physical_records=" << report.physical_records << " bytes=" << report.bytes
              << '\n';
    return 0;
}

int run_command(const CliOptions& options) {
    const std::string& command = options.positional.front();
    if (command == "put") {
        require_arguments(options, 2, "wal-kv --db <dir> put <key> <value>");
        auto database = Database::open(options.database, options.open);
        std::cout << "ok operation="
                  << database->put_with_id(options.positional[1], options.positional[2]).to_string()
                  << '\n';
    } else if (command == "put-batch") {
        const std::size_t argument_count = options.positional.size() - 1U;
        if (argument_count == 0U || argument_count % 2U != 0U) {
            usage_error("usage: wal-kv --db <dir> put-batch <key> <value> [<key> <value> ...]");
        }
        wal_kv::WriteBatch batch;
        for (std::size_t index = 1; index + 1U < options.positional.size(); index += 2U) {
            batch.put(options.positional[index], options.positional[index + 1U]);
        }
        auto database = Database::open(options.database, options.open);
        std::cout << "ok operation=" << database->write_batch(std::move(batch)).to_string()
                  << '\n';
    } else if (command == "get") {
        require_arguments(options, 1, "wal-kv --db <dir> get <key>");
        auto database = Database::open(options.database, options.open);
        const auto value = database->get(options.positional[1]);
        if (!value) {
            std::cerr << "key not found\n";
            return 3;
        }
        std::cout.write(value->data(), static_cast<std::streamsize>(value->size()));
        std::cout.put('\n');
    } else if (command == "delete") {
        require_arguments(options, 1, "wal-kv --db <dir> delete <key>");
        auto database = Database::open(options.database, options.open);
        const auto result = database->erase_with_id(options.positional[1]);
        std::cout << "ok existed=" << (result.existed ? "true" : "false")
                  << " operation=" << result.operation.to_string() << '\n';
    } else if (command == "stats") {
        require_arguments(options, 0, "wal-kv --db <dir> stats");
        print_stats(Database::open(options.database, options.open)->stats());
    } else if (command == "identity") {
        require_arguments(options, 0, "wal-kv --db <dir> identity");
        const auto identity = Database::open(options.database, options.open)->identity();
        std::cout << "database_uuid=" << identity.database.to_hex()
                  << " generation=" << identity.generation << '\n';
    } else if (command == "verify") {
        require_arguments(options, 0, "wal-kv --db <dir> verify");
        return inspect(options, false);
    } else if (command == "compact") {
        require_arguments(options, 0, "wal-kv --db <dir> compact");
        auto database = Database::open(options.database, options.open);
        database->compact();
        std::cout << "ok generation=" << database->identity().generation << '\n';
    } else if (command == "dump-wal") {
        require_arguments(options, 0, "wal-kv --db <dir> dump-wal");
        return inspect(options, true);
    } else {
        usage_error("unknown command: " + command);
    }
    return 0;
}

int exit_code(ErrorKind kind) {
    switch (kind) {
        case ErrorKind::kInvalidArgument:
            return 2;
        case ErrorKind::kLockBusy:
            return 4;
        case ErrorKind::kIo:
            return 5;
        case ErrorKind::kCorruption:
        case ErrorKind::kUnsupportedFormat:
        case ErrorKind::kMigrationRequired:
            return 6;
        case ErrorKind::kPoisoned:
        case ErrorKind::kSequenceExhausted:
            return 7;
        case ErrorKind::kResourceExhausted:
        case ErrorKind::kCancelled:
            return 8;
        case ErrorKind::kRuntime:
            return 1;
    }
    return 1;
}

std::string_view error_kind_name(ErrorKind kind) {
    switch (kind) {
        case ErrorKind::kInvalidArgument:
            return "invalid_argument";
        case ErrorKind::kLockBusy:
            return "lock_busy";
        case ErrorKind::kIo:
            return "io";
        case ErrorKind::kCorruption:
            return "corruption";
        case ErrorKind::kUnsupportedFormat:
            return "unsupported_format";
        case ErrorKind::kMigrationRequired:
            return "migration_required";
        case ErrorKind::kPoisoned:
            return "poisoned";
        case ErrorKind::kSequenceExhausted:
            return "sequence_exhausted";
        case ErrorKind::kResourceExhausted:
            return "resource_exhausted";
        case ErrorKind::kRuntime:
            return "runtime";
        case ErrorKind::kCancelled:
            return "cancelled";
    }
    return "unknown";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const CliOptions options = parse_options(argc, argv);
        if (options.help) {
            print_help(std::cout);
            return 0;
        }
        return run_command(options);
    } catch (const StorageError& error) {
        std::cerr << "wal-kv: kind=" << error_kind_name(error.kind()) << ' ' << error.what();
        if (error.code()) {
            std::cerr << ": " << error.code().message();
        }
        const auto& context = error.context();
        if (!context.file.empty()) {
            std::cerr << " [file=" << context.file;
            if (context.offset) {
                std::cerr << " offset=" << *context.offset;
            }
            std::cerr << ']';
        }
        std::cerr << '\n';
        return exit_code(error.kind());
    } catch (const std::exception& error) {
        std::cerr << "wal-kv: " << error.what() << '\n';
        return 1;
    }
}
