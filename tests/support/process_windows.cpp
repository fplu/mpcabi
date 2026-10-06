#include "process.hpp"

#include <cstdlib>
#include <string_view>
#include <stdexcept>
#include <windows.h>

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
        /// Quotes one Windows command-line argument.
        std::string quoteArgument(const std::string_view argument)
        {
            std::string quoted{"\""};
            for (const char character : argument)
            {
                if ((character == '\\') || (character == '"'))
                {
                    quoted.push_back('\\');
                }
                quoted.push_back(character);
            }
            quoted.push_back('"');
            return quoted;
        }

        /// Builds a mutable Windows command line.
        std::string buildCommandLine(const std::string_view executable, const std::vector<std::string>& arguments)
        {
            std::string commandLine = quoteArgument(executable);
            for (const std::string_view argument : arguments)
            {
                commandLine.push_back(' ');
                commandLine += quoteArgument(argument);
            }
            return commandLine;
        }

        /// Converts milliseconds to a Windows wait timeout.
        DWORD toWaitMilliseconds(const std::chrono::milliseconds timeout) noexcept
        {
            if (timeout.count() <= 0)
            {
                return 0U;
            }
            if (timeout.count() > static_cast<std::chrono::milliseconds::rep>(INFINITE - 1U))
            {
                return INFINITE - 1U;
            }
            return static_cast<DWORD>(timeout.count());
        }
    } // namespace

    ChildProcess::ChildProcess(const std::string_view executable, const std::vector<std::string>& arguments)
        : nativeHandle_{0U}, completed_{false}
    {
        const std::string executablePath{executable};
        std::string commandLine = buildCommandLine(executablePath, arguments);
        STARTUPINFOA startupInfo{};
        startupInfo.cb = sizeof(startupInfo);
        PROCESS_INFORMATION processInfo{};
        const BOOL created = ::CreateProcessA(executablePath.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0U,
                                              nullptr, nullptr, &startupInfo, &processInfo);
        if (created == FALSE)
        {
            throw std::runtime_error{"CreateProcessA failed"};
        }
        static_cast<void>(::CloseHandle(processInfo.hThread));
        nativeHandle_ = reinterpret_cast<std::uintptr_t>(processInfo.hProcess);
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
        const DWORD waitResult =
            ::WaitForSingleObject(reinterpret_cast<HANDLE>(nativeHandle_), toWaitMilliseconds(timeout));
        if (waitResult == WAIT_TIMEOUT)
        {
            return ProcessResult{EXIT_FAILURE, false};
        }
        if (waitResult != WAIT_OBJECT_0)
        {
            completed_ = true;
            release();
            return ProcessResult{EXIT_FAILURE, true};
        }
        DWORD exitCode = 0U;
        if (::GetExitCodeProcess(reinterpret_cast<HANDLE>(nativeHandle_), &exitCode) == FALSE)
        {
            exitCode = static_cast<DWORD>(EXIT_FAILURE);
        }
        release();
        return ProcessResult{static_cast<int>(exitCode), true};
    }

    void ChildProcess::terminate() noexcept
    {
        if ((!completed_) && (nativeHandle_ != 0U))
        {
            static_cast<void>(
                ::TerminateProcess(reinterpret_cast<HANDLE>(nativeHandle_), static_cast<UINT>(EXIT_FAILURE)));
            static_cast<void>(waitForExit(std::chrono::milliseconds{1000}));
        }
    }

    void ChildProcess::release() noexcept
    {
        if (nativeHandle_ != 0U)
        {
            static_cast<void>(::CloseHandle(reinterpret_cast<HANDLE>(nativeHandle_)));
            nativeHandle_ = 0U;
        }
        completed_ = true;
    }

} // namespace mpcabi::test
