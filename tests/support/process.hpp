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

    /// What a child process writes to its output file.
    enum class CapturedStreams : std::uint8_t
    {
        Output,
        OutputAndErrors
    };

    /// Owns one spawned child process for integration tests.
    class ChildProcess final
    {
      public:
        /// Starts a child process with the supplied executable and arguments.
        ChildProcess(std::string_view executable, const std::vector<std::string>& arguments);

        /// Starts a child process whose standard output, and its standard error with OutputAndErrors, go to the file
        /// `outputPath`, created or truncated.
        ChildProcess(std::string_view executable, const std::vector<std::string>& arguments,
                     const std::string& outputPath, CapturedStreams streams = CapturedStreams::Output);

        /// Starts a child process with an inline string-view argument list.
        ChildProcess(std::string_view executable, std::initializer_list<std::string_view> arguments);

        /// Terminates a still-running child process.
        ~ChildProcess() noexcept;

        ChildProcess(const ChildProcess&) = delete;
        ChildProcess& operator=(const ChildProcess&) = delete;

        ChildProcess(ChildProcess&& other) noexcept;

        ChildProcess& operator=(ChildProcess&& other) noexcept;

        /// Waits for process completion until the timeout expires.
        ProcessResult waitForExit(std::chrono::milliseconds timeout) noexcept;

        /// Requests process termination.
        void terminate() noexcept;

        /// Kills the process at once (SIGKILL, TerminateProcess) without waiting for it or reaping it, so a dead
        /// child stays a zombie until waitForExit().
        void kill() noexcept;

#if !defined(_WIN32)
        /// Sends the signal `number` to the process unless it was reaped, without waiting.
        void sendSignal(int number) noexcept;
#endif

      private:
        /// Releases native state without terminating.
        void release() noexcept;

        /// Native process handle stored as an integer to keep the test helper declaration platform-neutral.
        std::uintptr_t nativeHandle_;

        /// True when the process has already been reaped or released.
        bool completed_;
    };

} // namespace mpcabi::test
