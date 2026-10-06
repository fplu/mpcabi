#pragma once

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace mpcabi::test
{

    /// Stores the result of a completed child process.
    struct ProcessResult final
    {
        /// Process exit code, or a platform-specific synthesized code for signal termination.
        int exitCode;

        /// True when the process exited before the supplied timeout.
        bool exited;
    };

    /// Owns one spawned child process for integration tests.
    class ChildProcess final
    {
      public:
        /// Starts a child process with the supplied executable and arguments.
        ChildProcess(std::string_view executable, const std::vector<std::string>& arguments);

        /// Starts a child process with an inline string-view argument list.
        ChildProcess(std::string_view executable, std::initializer_list<std::string_view> arguments);

        /// Terminates a still-running child process.
        ~ChildProcess() noexcept;

        ChildProcess(const ChildProcess&) = delete;
        ChildProcess& operator=(const ChildProcess&) = delete;

        /// Moves a child process handle.
        ChildProcess(ChildProcess&& other) noexcept;

        /// Move-assigns a child process handle.
        ChildProcess& operator=(ChildProcess&& other) noexcept;

        /// Waits for process completion until the timeout expires.
        ProcessResult waitForExit(std::chrono::milliseconds timeout) noexcept;

        /// Requests process termination.
        void terminate() noexcept;

      private:
        /// Releases native state without terminating.
        void release() noexcept;

        /// Native process handle stored as an integer to keep the test helper declaration platform-neutral.
        std::uintptr_t nativeHandle_;

        /// True when the process has already been reaped or released.
        bool completed_;
    };

} // namespace mpcabi::test
