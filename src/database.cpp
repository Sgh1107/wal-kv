#include "wal_kv/database.hpp"

#include "database_engine_v2.hpp"
#include "wal_kv/error.hpp"

#include <exception>
#include <new>
#include <system_error>
#include <utility>

namespace wal_kv {
namespace {

template <typename Function>
auto translate_library_exceptions(Function&& function) -> decltype(function()) {
    try {
        return function();
    } catch (const StorageError&) {
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::system_error& error) {
        throw StorageError(ErrorKind::kRuntime, error.code(),
                           "wal-kv runtime operation failed: " + std::string(error.what()));
    } catch (const std::exception& error) {
        throw StorageError(ErrorKind::kRuntime, {},
                           "wal-kv runtime operation failed: " + std::string(error.what()));
    } catch (...) {
        throw StorageError(ErrorKind::kRuntime, {},
                           "wal-kv runtime operation failed with a non-standard exception");
    }
}

}  // namespace

class Database::Impl final {
public:
    Impl(const std::filesystem::path& path, OpenOptions options)
        : engine_(path, std::move(options)) {}

    detail::v2::DatabaseEngine engine_;
};

std::unique_ptr<Database> Database::open(const std::filesystem::path& path,
                                         const OpenOptions& options) {
    return translate_library_exceptions([&] {
        auto impl = std::make_unique<Impl>(path, options);
        return std::unique_ptr<Database>(new Database(std::move(impl)));
    });
}

Database::Database(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Database::~Database() noexcept = default;

std::optional<std::string> Database::get(std::string_view key) const {
    return translate_library_exceptions([&] { return impl_->engine_.get(key); });
}

void Database::put(std::string_view key, std::string_view value) {
    static_cast<void>(put_with_id(key, value));
}

OperationId Database::put_with_id(std::string_view key, std::string_view value) {
    return translate_library_exceptions([&] { return impl_->engine_.put(key, value); });
}

OperationId Database::write_batch(WriteBatch batch) {
    return translate_library_exceptions([&] { return impl_->engine_.write_batch(batch); });
}

bool Database::erase(std::string_view key) {
    return erase_with_id(key).existed;
}

EraseResult Database::erase_with_id(std::string_view key) {
    return translate_library_exceptions([&] { return impl_->engine_.erase(key); });
}

void Database::compact() {
    translate_library_exceptions([&] { impl_->engine_.compact(); });
}

DatabaseIdentity Database::identity() const {
    return translate_library_exceptions([&] { return impl_->engine_.identity(); });
}

Stats Database::stats() const {
    return translate_library_exceptions([&] { return impl_->engine_.stats(); });
}

}  // namespace wal_kv
