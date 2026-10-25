// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Errors of the operating-system layer.

#pragma once

#include <cstdint>
#include <mpcabi/config.hpp>
#include <stdexcept>
#include <string_view>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// What went wrong, independent of the platform's error numbers.
    enum class ErrorKind : std::uint8_t
    {
        /// Anything not listed below.
        Other,

        /// The named object does not exist (ENOENT, ERROR_FILE_NOT_FOUND).
        NotFound,

        /// Another object holds the name (EEXIST, ERROR_ALREADY_EXISTS).
        AlreadyExists,

        /// The object's permissions refuse this process (EACCES, EPERM, ERROR_ACCESS_DENIED).
        AccessDenied,

        /// The name is empty, too long or uses characters outside [A-Za-z0-9._-].
        InvalidName,

        /// A size, an address or another argument is out of range.
        InvalidArgument,

        /// An existing object is smaller than the caller requires.
        SizeMismatch,

        /// Memory, address space, descriptors or shared-memory space ran out.
        Exhausted,

        /// The requested address range is taken or cannot hold the mapping.
        AddressUnavailable,

        /// The kernel or the platform lacks a facility the call needs.
        Unsupported
    };

    // C4275: the C++ API needs the compiler and runtime library mpcabi was built with, so the base class is the same in
    // every module.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4275)
#endif
    /// Failure of an operating-system call, or of an argument check in the os layer.
    class MPCABI_API Error final : public std::runtime_error
    {
      public:
        /// Kind Other, native code 0.
        explicit Error(std::string_view message);

        Error(std::string_view message, ErrorKind kind, int nativeCode = 0);

        ErrorKind kind() const noexcept;

        /// errno (POSIX) or GetLastError() (Windows) of the failed call; 0 when no operating-system call failed.
        int nativeCode() const noexcept;

      private:
        ErrorKind kind_;
        int nativeCode_;
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    /// Throws Error for the calling thread's errno (POSIX) or GetLastError() (Windows), with the kind that error number
    /// stands for: "<operation> failed: <strerror text> (errno <n>)" (POSIX) or "<operation> failed with error <n>"
    /// (Windows).
    [[noreturn]] MPCABI_API void throwSystemError(const char* operation);

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
