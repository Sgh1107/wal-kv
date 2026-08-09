#include "test_support.hpp"

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

struct CommandResult {
    int exit_code = -1;
    std::string output;
};

CommandResult run_command(const std::string& executable, std::vector<std::string> arguments) {
    int output_pipe[2]{};
    if (::pipe2(output_pipe, O_CLOEXEC) != 0) {
        throw std::system_error(errno, std::system_category(), "pipe2");
    }

    const pid_t child = ::fork();
    if (child < 0) {
        const int error = errno;
        ::close(output_pipe[0]);
        ::close(output_pipe[1]);
        throw std::system_error(error, std::system_category(), "fork");
    }
    if (child == 0) {
        if (::dup2(output_pipe[1], STDOUT_FILENO) < 0 ||
            ::dup2(output_pipe[1], STDERR_FILENO) < 0) {
            _exit(126);
        }
        ::close(output_pipe[0]);
        ::close(output_pipe[1]);
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 2U);
        argv.push_back(const_cast<char*>(executable.c_str()));
        for (auto& argument : arguments) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        ::execv(executable.c_str(), argv.data());
        _exit(127);
    }

    ::close(output_pipe[1]);
    CommandResult result;
    char buffer[4096];
    while (true) {
        const ssize_t count = ::read(output_pipe[0], buffer, sizeof(buffer));
        if (count > 0) {
            result.output.append(buffer, static_cast<std::size_t>(count));
            continue;
        }
        if (count == 0) {
            break;
        }
        if (errno != EINTR) {
            const int error = errno;
            ::close(output_pipe[0]);
            ::kill(child, SIGKILL);
            static_cast<void>(::waitpid(child, nullptr, 0));
            throw std::system_error(error, std::system_category(), "read child output");
        }
    }
    ::close(output_pipe[0]);

    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::system_category(), "waitpid");
        }
    }
    if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exit_code = 128 + WTERMSIG(status);
    }
    return result;
}

void contains(const CommandResult& result, std::string_view expected) {
    wal_kv::test::check(
        result.output.find(expected) != std::string::npos,
        "CLI output did not contain '" + std::string(expected) + "': " + result.output);
}

void check_text_commands(const std::string& executable) {
    wal_kv::test::TempDirectory temporary("cli-text");
    const std::string path = temporary.database().string();
    auto invoke = [&](std::vector<std::string> arguments) {
        arguments.insert(arguments.begin(), {"--db", path});
        return run_command(executable, std::move(arguments));
    };
    wal_kv::test::check(invoke({"put", "raw", "bytes"}).exit_code == 0, "text put failed");
    const auto get = invoke({"get", "raw"});
    wal_kv::test::check(get.exit_code == 0, "text get failed");
    wal_kv::test::check(get.output == "bytes\n", "text get was not raw value bytes");
    const auto erased = invoke({"delete", "raw"});
    wal_kv::test::check(erased.exit_code == 0, "text delete failed");
    contains(erased, "existed=true");
    wal_kv::test::check(invoke({"put", "alpha", "one"}).exit_code == 0, "second text put failed");
    const auto stats = invoke({"stats"});
    wal_kv::test::check(stats.exit_code == 0, "text stats failed");
    contains(stats, "fdatasync_count=");
    const auto verify = invoke({"verify"});
    wal_kv::test::check(verify.exit_code == 0, "text verify failed");
    contains(verify, "verify ok");
    const auto dump = invoke({"dump-wal"});
    wal_kv::test::check(dump.exit_code == 0, "text dump failed");
    contains(dump, "key=\"alpha\"");
    const auto identity = invoke({"identity"});
    wal_kv::test::check(identity.exit_code == 0, "text identity failed");
    contains(identity, "database_uuid=");
    const auto compact = invoke({"compact"});
    wal_kv::test::check(compact.exit_code == 0, "text compact failed");
    contains(compact, "ok generation=");
    const auto removed_json = run_command(executable, {"--db", path, "--json", "stats"});
    wal_kv::test::check(removed_json.exit_code == 2, "removed JSON option was accepted");
}

void check_batch_command(const std::string& executable) {
    wal_kv::test::TempDirectory temporary("cli-batch");
    const std::string path = temporary.database().string();
    auto invoke = [&](std::vector<std::string> arguments) {
        arguments.insert(arguments.begin(), {"--db", path});
        return run_command(executable, std::move(arguments));
    };
    const auto written = invoke({"put-batch", "alpha", "one", "beta", "two"});
    wal_kv::test::check(written.exit_code == 0, "text put-batch failed");
    contains(written, "ok operation=");
    const auto alpha = invoke({"get", "alpha"});
    wal_kv::test::check(alpha.exit_code == 0 && alpha.output == "one\n", "batch alpha get");
    const auto beta = invoke({"get", "beta"});
    wal_kv::test::check(beta.exit_code == 0 && beta.output == "two\n", "batch beta get");
    wal_kv::test::check(invoke({"put-batch", "only-key"}).exit_code == 2,
                        "odd put-batch arguments accepted");
    const auto stats = invoke({"stats"});
    wal_kv::test::check(stats.exit_code == 0, "batch stats failed");
    contains(stats, "wal_records=2");
    const auto limited = invoke({"--max-segment-bytes", "512", "stats"});
    wal_kv::test::check(limited.exit_code == 0, "--max-segment-bytes rejected");
}

}  // namespace

int main(int argc, char** argv) {
    return wal_kv::test::run([&] {
        wal_kv::test::check(argc == 2, "CLI executable argument is required");
        check_text_commands(argv[1]);
        check_batch_command(argv[1]);
    });
}
