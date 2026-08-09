#pragma once

#include <cstddef>
#include <cstdint>

namespace wal_kv::detail {

class Crc32c {
public:
    Crc32c() noexcept = default;

    void update(const void* data, std::size_t size) noexcept;
    [[nodiscard]] std::uint32_t finish() const noexcept;

private:
    std::uint32_t state_ = 0xffffffffU;
};

[[nodiscard]] std::uint32_t crc32c(const void* data, std::size_t size) noexcept;

}  // namespace wal_kv::detail
