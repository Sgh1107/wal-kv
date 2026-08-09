#include "wal_kv/database.hpp"
#include "wal_kv/error.hpp"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace {

struct StreamOptions {
    std::filesystem::path database_path;
    std::string command_source;
    int acknowledgement_fd = STDOUT_FILENO;
};

constexpr std::size_t kMaxKeyBytes = 64U * 1024U;
constexpr std::size_t kMaxValueBytes = 16U * 1024U * 1024U;

int parse_descriptor(std::string_view input) {
    unsigned int value = 0;
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() ||
        value > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("--ack-fd requires a non-negative file descriptor");
    }
    return static_cast<int>(value);
}

wal_kv::OpenOptions open_options_from_environment() {
    wal_kv::OpenOptions options;
    // The crash matrix needs to trigger active-segment rotation from a child
    // process; the harness passes the rotation threshold through the
    // environment because the worker deliberately keeps its CLI minimal.
    if (const char* raw = std::getenv("WAL_KV_MAX_SEGMENT_BYTES");
        raw != nullptr && *raw != '\0') {
        unsigned long long value = 0;
        const std::string_view text(raw);
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
            value > std::numeric_limits<std::uint64_t>::max()) {
            throw std::runtime_error(
                "WAL_KV_MAX_SEGMENT_BYTES requires a valid unsigned integer");
        }
        options.max_segment_bytes = static_cast<std::uint64_t>(value);
    }
    return options;
}

void validate_acknowledgement_fd(int fd) {
    int flags = -1;
    do {
        flags = ::fcntl(fd, F_GETFL);
    } while (flags < 0 && errno == EINTR);
    if (flags < 0) {
        throw std::system_error(errno, std::system_category(),
                                "inspect acknowledgement descriptor");
    }
    if ((flags & O_ACCMODE) == O_RDONLY) {
        throw std::runtime_error("acknowledgement descriptor is not writable");
    }
}

StreamOptions parse_stream_options(int argc, char** argv) {
    StreamOptions options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        auto value = [&](const char* option) -> std::string_view {
            if (++index >= argc) {
                throw std::runtime_error(std::string(option) + " requires a value");
            }
            return argv[index];
        };
        if (argument == "--db") {
            options.database_path = value("--db");
        } else if (argument == "--commands") {
            options.command_source = value("--commands");
        } else if (argument == "--ack-fd") {
            options.acknowledgement_fd = parse_descriptor(value("--ack-fd"));
        } else {
            throw std::runtime_error("unknown option: " + std::string(argument));
        }
    }
    if (options.database_path.empty() || options.command_source.empty()) {
        throw std::runtime_error("--db and --commands are required");
    }
    return options;
}

unsigned char hex_nibble(char character) {
    if (character >= '0' && character <= '9') {
        return static_cast<unsigned char>(character - '0');
    }
    if (character >= 'a' && character <= 'f') {
        return static_cast<unsigned char>(character - 'a' + 10);
    }
    if (character >= 'A' && character <= 'F') {
        return static_cast<unsigned char>(character - 'A' + 10);
    }
    throw std::runtime_error("command contains a non-hexadecimal byte");
}

std::string decode_hex(std::string_view input, bool allow_empty_marker, std::size_t maximum_bytes) {
    if (allow_empty_marker && input == "-") {
        return {};
    }
    if (input.empty() || input.size() % 2U != 0U) {
        throw std::runtime_error("hexadecimal fields must contain complete bytes");
    }
    if (input.size() / 2U > maximum_bytes) {
        throw std::runtime_error("hexadecimal field exceeds the WAL format limit");
    }
    std::string output(input.size() / 2U, '\0');
    for (std::size_t index = 0; index < output.size(); ++index) {
        output[index] = static_cast<char>((hex_nibble(input[index * 2U]) << 4U) |
                                          hex_nibble(input[index * 2U + 1U]));
    }
    return output;
}

std::string encode_hex(std::string_view input) {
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

void write_all(int fd, std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        const ssize_t result = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (result > 0) {
            written += static_cast<std::size_t>(result);
        } else if (result < 0 && errno == EINTR) {
            continue;
        } else {
            const int error = result < 0 ? errno : EIO;
            throw std::system_error(error, std::system_category(), "write acknowledgement");
        }
    }
}

void acknowledge(int fd, const wal_kv::OperationId& operation_id, std::string_view operation,
                 std::string_view key) {
    const std::string key_hex = key.empty() ? "-" : encode_hex(key);
    const std::string line =
        operation_id.to_string() + " " + std::string(operation) + " " + key_hex + "\n";
    write_all(fd, line);
}

void execute_stream_command(wal_kv::Database& database, int acknowledgement_fd,
                            const std::string& line) {
    std::istringstream input(line);
    std::string operation;
    std::string key_field;
    std::string value_field;
    std::string extra;
    input >> operation;
    if (operation == "put") {
        if (!(input >> key_field >> value_field) || input >> extra) {
            throw std::runtime_error("put requires key_hex and value_hex (use '-' for empty)");
        }
        const std::string key = decode_hex(key_field, false, kMaxKeyBytes);
        const std::string value = decode_hex(value_field, true, kMaxValueBytes);
        const wal_kv::OperationId operation_id = database.put_with_id(key, value);
        acknowledge(acknowledgement_fd, operation_id, "PUT", key);
    } else if (operation == "delete") {
        if (!(input >> key_field) || input >> extra) {
            throw std::runtime_error("delete requires key_hex");
        }
        const std::string key = decode_hex(key_field, false, kMaxKeyBytes);
        const wal_kv::EraseResult result = database.erase_with_id(key);
        acknowledge(acknowledgement_fd, result.operation, "DELETE", key);
    } else if (operation == "batch") {
        std::vector<std::string> fields;
        std::string field;
        while (input >> field) {
            fields.push_back(std::move(field));
        }
        if (fields.empty() || fields.size() % 2U != 0U) {
            throw std::runtime_error(
                "batch requires key_hex value_hex pairs ('D' marks a delete)");
        }
        wal_kv::WriteBatch batch;
        for (std::size_t index = 0; index + 1U < fields.size(); index += 2U) {
            const std::string key = decode_hex(fields[index], false, kMaxKeyBytes);
            if (fields[index + 1U] == "D") {
                batch.erase(key);
            } else {
                batch.put(key, decode_hex(fields[index + 1U], true, kMaxValueBytes));
            }
        }
        const wal_kv::OperationId operation_id = database.write_batch(std::move(batch));
        acknowledge(acknowledgement_fd, operation_id, "BATCH", {});
    } else if (operation == "compact") {
        if (input >> extra) {
            throw std::runtime_error("compact does not accept arguments");
        }
        database.compact();
        const wal_kv::DatabaseIdentity identity = database.identity();
        acknowledge(acknowledgement_fd,
                    {identity.database, identity.generation, database.stats().last_sequence},
                    "COMPACT", {});
    } else {
        throw std::runtime_error("unknown command: " + operation);
    }
}

int run_stream(const StreamOptions& options) {
    validate_acknowledgement_fd(options.acknowledgement_fd);
    std::ifstream file;
    std::istream* input = &std::cin;
    if (options.command_source != "-") {
        file.open(options.command_source);
        if (!file) {
            throw std::runtime_error("cannot open command source: " + options.command_source);
        }
        input = &file;
    }
    auto database = wal_kv::Database::open(options.database_path, open_options_from_environment());

    std::string line;
    std::size_t line_number = 0;
    while (std::getline(*input, line)) {
        ++line_number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const std::size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        try {
            execute_stream_command(*database, options.acknowledgement_fd, line.substr(first));
        } catch (const std::exception& error) {
            throw std::runtime_error("command line " + std::to_string(line_number) + ": " +
                                     error.what());
        }
    }
    if (input->bad()) {
        throw std::runtime_error("failed while reading command source");
    }
    return 0;
}

int run_legacy(int argc, char** argv) {
    if (argc < 3) {
        throw std::runtime_error("legacy mode requires a database and command");
    }
    validate_acknowledgement_fd(STDOUT_FILENO);
    const std::string_view command(argv[2]);
    const wal_kv::OpenOptions options = open_options_from_environment();
    auto database = wal_kv::Database::open(std::filesystem::path(argv[1]), options);
    if (command == "put" && argc == 5) {
        const wal_kv::OperationId operation_id = database->put_with_id(argv[3], argv[4]);
        acknowledge(STDOUT_FILENO, operation_id, "PUT", argv[3]);
    } else if (command == "delete" && argc == 4) {
        const wal_kv::EraseResult result = database->erase_with_id(argv[3]);
        acknowledge(STDOUT_FILENO, result.operation, "DELETE", argv[3]);
    } else if (command == "batch" && argc >= 5 && (argc - 3) % 2 == 0) {
        wal_kv::WriteBatch batch;
        for (int index = 3; index + 1 < argc; index += 2) {
            const std::string key = decode_hex(argv[index], false, kMaxKeyBytes);
            const std::string_view value_field(argv[index + 1]);
            if (value_field == "D") {
                batch.erase(key);
            } else {
                batch.put(key, decode_hex(value_field, true, kMaxValueBytes));
            }
        }
        const wal_kv::OperationId operation_id = database->write_batch(std::move(batch));
        acknowledge(STDOUT_FILENO, operation_id, "BATCH", {});
    } else if (command == "compact" && argc == 3) {
        database->compact();
        const wal_kv::DatabaseIdentity identity = database->identity();
        acknowledge(STDOUT_FILENO,
                    {identity.database, identity.generation, database->stats().last_sequence},
                    "COMPACT", {});
    } else {
        throw std::runtime_error("invalid legacy command or argument count");
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: wal-kv-crash-worker --db <dir> --commands <file|-> "
                     "[--ack-fd N]\n"
                     "       wal-kv-crash-worker <dir> "
                     "put <key> <value>|delete <key>|batch <key> <value> ...|compact\n";
        return 2;
    }

    try {
        const bool stream_mode = std::string_view(argv[1]).rfind("--", 0) == 0;
        return stream_mode ? run_stream(parse_stream_options(argc, argv)) : run_legacy(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "wal-kv crash worker: " << error.what() << '\n';
        return 1;
    }
}
