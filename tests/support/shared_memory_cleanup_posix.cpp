#include "shared_memory_cleanup.hpp"

#include <dirent.h>
#include <string>
#include <sys/mman.h>
#include <vector>

namespace mpcabi::test
{

    std::size_t countSharedMemoryObjectsWithPrefix(const std::string_view prefix) noexcept
    {
        std::size_t count = 0U;
        DIR* const directory = ::opendir("/dev/shm");
        if (directory == nullptr)
        {
            return 0U;
        }
        for (;;)
        {
            dirent* const entry = ::readdir(directory);
            if (entry == nullptr)
            {
                break;
            }
            const std::string name{entry->d_name};
            if (name.rfind(prefix, 0U) == 0U)
            {
                ++count;
            }
        }
        static_cast<void>(::closedir(directory));
        return count;
    }

    void unlinkSharedMemoryObjectsWithPrefix(const std::string_view prefix) noexcept
    {
        DIR* const directory = ::opendir("/dev/shm");
        if (directory == nullptr)
        {
            return;
        }
        std::vector<std::string> names{};
        for (;;)
        {
            dirent* const entry = ::readdir(directory);
            if (entry == nullptr)
            {
                break;
            }
            const std::string name{entry->d_name};
            if (name.rfind(prefix, 0U) == 0U)
            {
                names.push_back("/" + name);
            }
        }
        static_cast<void>(::closedir(directory));
        for (std::size_t index = 0U; index < names.size(); ++index)
        {
            static_cast<void>(::shm_unlink(names[index].c_str()));
        }
    }

} // namespace mpcabi::test
