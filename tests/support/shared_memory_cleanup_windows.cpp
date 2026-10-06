#include "shared_memory_cleanup.hpp"

namespace mpcabi::test
{

    std::size_t countSharedMemoryObjectsWithPrefix(const std::string_view prefix) noexcept
    {
        static_cast<void>(prefix);
        return 0U;
    }

    void unlinkSharedMemoryObjectsWithPrefix(const std::string_view prefix) noexcept
    {
        static_cast<void>(prefix);
    }

} // namespace mpcabi::test
