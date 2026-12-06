#include "process.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace mpcabi::test
{
    namespace
    {

        /// Copies string-view process arguments into owned strings.
        std::vector<std::string> copyArguments(const std::initializer_list<std::string_view> arguments)
        {
            std::vector<std::string> result{};
            result.reserve(arguments.size());
            for (const std::string_view argument : arguments)
            {
                result.emplace_back(argument);
            }
            return result;
        }
        /// Converts an exit status returned by waitpid to a regular integer code.
        int statusToExitCode(const int status) noexcept
        {
            if (WIFEXITED(status))
            {
                return WEXITSTATUS(status);
            }
            if (WIFSIGNALED(status))
            {
                return 128 + WTERMSIG(status);
            }
            return EXIT_FAILURE;
        }
    } // namespace

    ChildProcess::ChildProcess(const std::string_view executable, const std::vector<std::string>& arguments)
        : ChildProcess{executable, arguments, std::string{}}
    {
    }

    ChildProcess::ChildProcess(const std::string_view executable, const std::vector<std::string>& arguments,
                               const std::string& outputPath, const CapturedStreams streams)
        : nativeHandle_{0U}, completed_{false}
    {
        std::vector<std::string> argumentStorage{};
        argumentStorage.reserve(arguments.size() + 1U);
        argumentStorage.emplace_back(executable);
        for (const std::string_view argument : arguments)
        {
            argumentStorage.emplace_back(argument);
        }

        std::vector<char*> argv{};
        argv.reserve(argumentStorage.size() + 1U);
        for (std::string& argument : argumentStorage)
        {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        // Between fork and execv the child makes system calls only, on data prepared here.
        const char* const output = outputPath.empty() ? nullptr : outputPath.c_str();
        const bool withErrors = streams == CapturedStreams::OutputAndErrors;

        const pid_t pid = ::fork();
        if (pid < 0)
        {
            throw std::runtime_error{"fork failed"};
        }
        if (pid == 0)
        {
            if (output != nullptr)
            {
                const int descriptor = ::open(output, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if ((descriptor < 0) || (::dup2(descriptor, STDOUT_FILENO) < 0) ||
                    (withErrors && (::dup2(descriptor, STDERR_FILENO) < 0)))
                {
                    ::_exit(127);
                }
            }
            static_cast<void>(::execv(argumentStorage.front().c_str(), argv.data()));
            ::_exit(127);
        }
        nativeHandle_ = static_cast<std::uintptr_t>(pid);
    }

    ChildProcess::ChildProcess(const std::string_view executable,
                               const std::initializer_list<std::string_view> arguments)
        : ChildProcess{executable, copyArguments(arguments)}
    {
    }

    ChildProcess::~ChildProcess() noexcept
    {
        terminate();
    }

    ChildProcess::ChildProcess(ChildProcess&& other) noexcept
        : nativeHandle_{other.nativeHandle_}, completed_{other.completed_}
    {
        other.nativeHandle_ = 0U;
        other.completed_ = true;
    }

    ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept
    {
        if (this != &other)
        {
            terminate();
            nativeHandle_ = other.nativeHandle_;
            completed_ = other.completed_;
            other.nativeHandle_ = 0U;
            other.completed_ = true;
        }
        return *this;
    }

    ProcessResult ChildProcess::waitForExit(const std::chrono::milliseconds timeout) noexcept
    {
        if (completed_ || (nativeHandle_ == 0U))
        {
            return ProcessResult{0, true};
        }

        const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + timeout;
        int status = 0;
        for (;;)
        {
            const pid_t result = ::waitpid(static_cast<pid_t>(nativeHandle_), &status, WNOHANG);
            if (result == static_cast<pid_t>(nativeHandle_))
            {
                completed_ = true;
                nativeHandle_ = 0U;
                return ProcessResult{statusToExitCode(status), true};
            }
            if (result < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                completed_ = true;
                nativeHandle_ = 0U;
                return ProcessResult{EXIT_FAILURE, true};
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return ProcessResult{EXIT_FAILURE, false};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    }

    void ChildProcess::terminate() noexcept
    {
        if ((!completed_) && (nativeHandle_ != 0U))
        {
            static_cast<void>(::kill(static_cast<pid_t>(nativeHandle_), SIGTERM));
            ProcessResult result = waitForExit(std::chrono::milliseconds{1000});
            if (!result.exited)
            {
                static_cast<void>(::kill(static_cast<pid_t>(nativeHandle_), SIGKILL));
                static_cast<void>(waitForExit(std::chrono::milliseconds{1000}));
            }
        }
    }

    void ChildProcess::kill() noexcept
    {
        if ((!completed_) && (nativeHandle_ != 0U))
        {
            static_cast<void>(::kill(static_cast<pid_t>(nativeHandle_), SIGKILL));
        }
    }

    void ChildProcess::sendSignal(const int number) noexcept
    {
        if ((!completed_) && (nativeHandle_ != 0U))
        {
            static_cast<void>(::kill(static_cast<pid_t>(nativeHandle_), number));
        }
    }

    void ChildProcess::release() noexcept
    {
        nativeHandle_ = 0U;
        completed_ = true;
    }

} // namespace mpcabi::test
