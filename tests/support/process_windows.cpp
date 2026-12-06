#include "process.hpp"

#include <cstdlib>
#include <stdexcept>
#include <string_view>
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

        /// The process HANDLE that a ChildProcess keeps as an integer.
        HANDLE asHandle(const std::uintptr_t handle) noexcept
        {
            return reinterpret_cast<HANDLE>(handle); // NOLINT(performance-no-int-to-ptr): a HANDLE, never dereferenced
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
        const std::string executablePath{executable};
        std::string commandLine = buildCommandLine(executablePath, arguments);
        STARTUPINFOA startupInfo{};
        startupInfo.cb = sizeof(startupInfo);
        // The child inherits the output file, and for its stderr the same file or a duplicate of this process's
        // stderr; a stderr handle it did not inherit would name another object there.
        HANDLE output = INVALID_HANDLE_VALUE;
        HANDLE error = nullptr;
        if (!outputPath.empty())
        {
            SECURITY_ATTRIBUTES inherited{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
            output = ::CreateFileA(outputPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherited, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (output == INVALID_HANDLE_VALUE)
            {
                throw std::runtime_error{"CreateFileA failed for " + outputPath};
            }
            // INVALID_HANDLE_VALUE is also the pseudo-handle of this process, which must not be duplicated.
            const HANDLE ownError = ::GetStdHandle(STD_ERROR_HANDLE);
            if ((streams == CapturedStreams::Output) && (ownError != nullptr) && (ownError != INVALID_HANDLE_VALUE) &&
                (::DuplicateHandle(::GetCurrentProcess(), ownError, ::GetCurrentProcess(), &error, 0U, TRUE,
                                   DUPLICATE_SAME_ACCESS) == FALSE))
            {
                error = nullptr;
            }
            startupInfo.dwFlags = STARTF_USESTDHANDLES;
            startupInfo.hStdOutput = output;
            startupInfo.hStdError = (streams == CapturedStreams::OutputAndErrors) ? output : error;
        }
        PROCESS_INFORMATION processInfo{};
        const BOOL created =
            ::CreateProcessA(executablePath.c_str(), commandLine.data(), nullptr, nullptr,
                             outputPath.empty() ? FALSE : TRUE, 0U, nullptr, nullptr, &startupInfo, &processInfo);
        if (output != INVALID_HANDLE_VALUE)
        {
            static_cast<void>(::CloseHandle(output));
        }
        if (error != nullptr)
        {
            static_cast<void>(::CloseHandle(error));
        }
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
        const DWORD waitResult = ::WaitForSingleObject(asHandle(nativeHandle_), toWaitMilliseconds(timeout));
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
        if (::GetExitCodeProcess(asHandle(nativeHandle_), &exitCode) == FALSE)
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
            static_cast<void>(::TerminateProcess(asHandle(nativeHandle_), static_cast<UINT>(EXIT_FAILURE)));
            static_cast<void>(waitForExit(std::chrono::milliseconds{1000}));
        }
    }

    void ChildProcess::kill() noexcept
    {
        if ((!completed_) && (nativeHandle_ != 0U))
        {
            static_cast<void>(::TerminateProcess(asHandle(nativeHandle_), static_cast<UINT>(EXIT_FAILURE)));
        }
    }

    void ChildProcess::release() noexcept
    {
        if (nativeHandle_ != 0U)
        {
            static_cast<void>(::CloseHandle(asHandle(nativeHandle_)));
            nativeHandle_ = 0U;
        }
        completed_ = true;
    }

} // namespace mpcabi::test
