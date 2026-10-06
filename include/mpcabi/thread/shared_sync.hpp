// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Platform-neutral declarations for process-shared synchronization primitives.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mpcabi/thread/local_mutex.hpp>
#include <new>
#include <stdexcept>

namespace mpcabi::thread
{

    /// Maximum byte count for a process-shared synchronization object name.
    constexpr std::size_t MaxSharedSyncNameBytes = 128U;

    /// Reserved native storage bytes for the platform shared mutex object.
    constexpr std::size_t SharedPriorityMutexNativeBytes = 128U;

    /// Reserved native storage bytes for the platform shared condition variable object.
    constexpr std::size_t SharedConditionVariableNativeBytes = 128U;

    /// Error raised while constructing a process-shared synchronization primitive.
    class SharedSyncError final : public std::runtime_error
    {
      public:
        /// Creates an error with a short diagnostic message.
        explicit SharedSyncError(const char* message) : std::runtime_error{message} {}
    };

    /// Describes the priority-inversion mitigation used by a shared mutex.
    enum class SharedPriorityProtocol
    {
        /// POSIX priority inheritance or the closest OS-supported scheduler boosting behavior.
        PriorityInheritance
    };

#if defined(_MSC_VER)
    // The native storage members below intentionally raise the alignment of these
    // shared-memory wire objects. MSVC C4324 reports the resulting ABI padding;
    // that padding is required, so suppress only this warning at the declarations.
#    pragma warning(push)
#    pragma warning(disable : 4324)
#endif

    /// Stores a process-shared priority-aware mutex object in shared memory.
    struct SharedPriorityMutexWord final
    {
        /// Initialization marker owned by the shared-sync initialization helpers.
        std::atomic<std::uint32_t> initialized;

        /// Kernel object name used on platforms where process-shared mutexes are named.
        std::array<char, MaxSharedSyncNameBytes> name;

        /// Native in-place storage used on platforms where the mutex object lives in shared memory.
        alignas(::max_align_t) std::array<std::byte, SharedPriorityMutexNativeBytes> nativeStorage;
    };

    /// Stores a process-shared condition variable object in shared memory.
    struct SharedConditionVariableWord final
    {
        /// Initialization marker owned by the shared-sync initialization helpers.
        std::atomic<std::uint32_t> initialized;

        /// Kernel semaphore name used on platforms where process-shared condition variables are emulated.
        std::array<char, MaxSharedSyncNameBytes> semaphoreName;

        /// Number of waiters that have entered the wait protocol.
        std::atomic<std::uint32_t> waiters;

        /// Monotonic sequence changed by every notification.
        std::atomic<std::uint32_t> sequence;

        /// Native in-place storage used on platforms where the condition variable object lives in shared memory.
        alignas(::max_align_t) std::array<std::byte, SharedConditionVariableNativeBytes> nativeStorage;
    };

#if defined(_MSC_VER)
#    pragma warning(pop)
#endif

    /// Stores a process-shared manual-reset event object in shared memory.
    struct SharedEventWord final
    {
        /// Mutex protecting the signaled state.
        SharedPriorityMutexWord mutex;

        /// Condition variable used by waiters.
        SharedConditionVariableWord condition;

        /// Non-zero when the event is signaled.
        std::uint32_t signaled;
    };

    /// Prepares shared mutex storage before the platform-specific mutex initializer runs.
    void prepareSharedPriorityMutexWordStorage(SharedPriorityMutexWord& word) noexcept;

    /// Prepares shared condition-variable storage before the platform-specific condition initializer runs.
    void prepareSharedConditionVariableWordStorage(SharedConditionVariableWord& word) noexcept;

    /// Prepares shared event storage before the platform-specific event initializer runs.
    void prepareSharedEventWordStorage(SharedEventWord& word) noexcept;

    /// Initializes a process-shared priority-aware mutex stored in shared memory.
    void initializeSharedPriorityMutex(SharedPriorityMutexWord& word, const char* name);

    /// Initializes a process-shared condition variable stored in shared memory.
    void initializeSharedConditionVariable(SharedConditionVariableWord& word, const char* name);

    /// Initializes a process-shared manual-reset event stored in shared memory.
    void initializeSharedEvent(SharedEventWord& word, const char* name, bool initiallySignaled);

    /// Non-owning process-local reference to a process-shared priority-aware mutex.
    class SharedPriorityMutexRef final
    {
      public:
        /// Opens a process-local reference to an initialized shared mutex word.
        explicit SharedPriorityMutexRef(SharedPriorityMutexWord& word);

        /// Releases any process-local kernel handle.
        ~SharedPriorityMutexRef() noexcept;

        SharedPriorityMutexRef(const SharedPriorityMutexRef&) = delete;
        SharedPriorityMutexRef& operator=(const SharedPriorityMutexRef&) = delete;

        /// Locks the shared mutex; failures indicate broken invariants and terminate.
        void lock() noexcept;

        /// Unlocks the shared mutex; failures indicate broken invariants and terminate.
        void unlock() noexcept;

        /// Returns the configured priority protocol.
        SharedPriorityProtocol protocol() const noexcept;

        /// Returns the platform-native mutex handle used by condition-variable waits.
        void* nativeHandle() noexcept;

      private:
        /// Shared mutex word.
        SharedPriorityMutexWord* word_;

        /// Process-local native handle, if the platform requires one.
        [[maybe_unused]] void* handle_;
    };

    /// Guard type used with SharedPriorityMutexRef.
    using SharedPriorityMutexGuard = LockGuard<SharedPriorityMutexRef>;

    /// Non-owning process-local reference to a process-shared condition variable.
    class SharedConditionVariableRef final
    {
      public:
        /// Opens a process-local reference to an initialized condition variable word.
        explicit SharedConditionVariableRef(SharedConditionVariableWord& word);

        /// Releases any process-local kernel handle.
        ~SharedConditionVariableRef() noexcept;

        SharedConditionVariableRef(const SharedConditionVariableRef&) = delete;
        SharedConditionVariableRef& operator=(const SharedConditionVariableRef&) = delete;

        /// Waits until notified. The mutex must be locked on entry and is locked on return.
        void wait(SharedPriorityMutexRef& mutex) noexcept;

        /// Waits for at most the requested monotonic duration. Returns true when notified, false on timeout.
        bool waitFor(SharedPriorityMutexRef& mutex, std::uint32_t timeoutMilliseconds) noexcept;

        /// Waits until the monotonic deadline. Returns true when notified, false on timeout.
        bool waitUntil(SharedPriorityMutexRef& mutex, std::chrono::steady_clock::time_point deadline) noexcept;

        /// Wakes one waiter.
        void notifyOne() noexcept;

        /// Wakes all current waiters.
        void notifyAll() noexcept;

      private:
        /// Shared condition-variable word.
        SharedConditionVariableWord* word_;

        /// Process-local native handle, if the platform requires one.
        [[maybe_unused]] void* handle_;
    };

    /// Non-owning process-local reference to a process-shared manual-reset event.
    class SharedEventRef final
    {
      public:
        /// Opens a process-local reference to an initialized shared event word.
        explicit SharedEventRef(SharedEventWord& word);

        /// Signals the event and releases all current and future waiters.
        void set() noexcept;

        /// Clears the event.
        void reset() noexcept;

        /// Waits until the event is signaled.
        void wait() noexcept;

        /// Waits for at most the requested monotonic duration. Returns true when signaled, false on timeout.
        /// Notifications that do not make the event signaled do not end the wait early.
        bool waitFor(std::uint32_t timeoutMilliseconds) noexcept;

        /// Waits until the monotonic deadline. Returns true when signaled, false on timeout.
        /// Notifications that do not make the event signaled do not end the wait early.
        bool waitUntil(std::chrono::steady_clock::time_point deadline) noexcept;

      private:
        /// Shared event word.
        SharedEventWord* word_;
    };

    using SharedMutexWord = SharedPriorityMutexWord;
    using SharedMutexRef = SharedPriorityMutexRef;
    using SharedMutexGuard = LockGuard<SharedPriorityMutexRef>;

    /// Initializes a process-shared mutex stored in shared memory.
    void initializeSharedMutex(SharedMutexWord& word, const char* name);

} // namespace mpcabi::thread
