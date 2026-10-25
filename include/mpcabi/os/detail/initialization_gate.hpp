// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Lets the openers of a shared object wait for its creator without polling. Used by mpcabi; not part of the API.

#pragma once

#include <chrono>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>

namespace mpcabi::os::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// The initialization gate of a shared object on Windows, where a section is visible from its creation on: a named
    /// mutex "<namespace>\<objectName>.ig0" that the creator holds from before the object exists until the object is
    /// complete or has failed. An opener that finds the object incomplete waits for the mutex; a creator that dies
    /// abandons it, which also ends the wait. On POSIX, where a new object can appear complete
    /// (atomicPublicationAvailable), the gate does nothing.
    class InitializationGate final
    {
      public:
        /// Creates and holds the gate of `objectName`, in access.objectNamespace and with
        /// access.windowsSecurityDescriptor. Throws Error: AlreadyExists when the gate exists, because another process
        /// is creating the object or, for a moment, waits for its creator; another kind when the mutex cannot be
        /// created.
        InitializationGate(const char* objectName, const ObjectAccess& access);

        /// Releases and closes the gate. Runs on the thread that created it: a Windows mutex belongs to a thread.
        ~InitializationGate() noexcept; // NOLINT(performance-trivially-destructible): Windows releases the mutex here

        InitializationGate(const InitializationGate&) = delete;
        InitializationGate& operator=(const InitializationGate&) = delete;

#if defined(_WIN32)
        /// Waits until no process holds the gate of `objectName`: true once its creator released it or died, or when
        /// no gate exists; false when `deadline` passed first. Throws Error when the gate cannot be opened or waited
        /// for.
        static bool waitForCreator(const char* objectName, ObjectNamespace objectNamespace,
                                   std::chrono::steady_clock::time_point deadline);

      private:
        void* handle_;
#endif
    };

#if !defined(_WIN32)
    inline InitializationGate::InitializationGate(const char* const objectName, const ObjectAccess& access)
    {
        static_cast<void>(objectName);
        static_cast<void>(access);
    }

    inline InitializationGate::~InitializationGate() noexcept = default;
#endif

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os::detail
