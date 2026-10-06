#include "process_setup.hpp"

#include <csignal>

namespace readme_example
{

    void configureProcess() noexcept
    {
        static_cast<void>(::signal(SIGPIPE, SIG_IGN));
    }

} // namespace readme_example
