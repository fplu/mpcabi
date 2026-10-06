#pragma once

#include <cstddef>
#include <string_view>

namespace mpcabi::test
{

    /// Counts live test shared-memory objects with the supplied prefix when the host exposes them.
    std::size_t countSharedMemoryObjectsWithPrefix(std::string_view prefix) noexcept;

    /// Removes live test shared-memory objects with the supplied prefix when the host exposes them.
    void unlinkSharedMemoryObjectsWithPrefix(std::string_view prefix) noexcept;

} // namespace mpcabi::test
