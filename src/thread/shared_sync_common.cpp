// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Implements platform-independent shared synchronization members.

#include <mpcabi/thread/shared_sync.hpp>
#include <mpcabi/thread/detail/shared_sync_initialization.hpp>

namespace mpcabi::thread
{

    /// \brief Implements prepareSharedPriorityMutexWordStorage.
    void prepareSharedPriorityMutexWordStorage(SharedPriorityMutexWord& word) noexcept
    {
        detail::prepareSharedPriorityMutexWordStorage(word);
    }

    /// \brief Implements prepareSharedConditionVariableWordStorage.
    void prepareSharedConditionVariableWordStorage(SharedConditionVariableWord& word) noexcept
    {
        detail::prepareSharedConditionVariableWordStorage(word);
    }

    /// \brief Implements prepareSharedEventWordStorage.
    void prepareSharedEventWordStorage(SharedEventWord& word) noexcept
    {
        prepareSharedPriorityMutexWordStorage(word.mutex);
        prepareSharedConditionVariableWordStorage(word.condition);
    }

    /// \brief Implements SharedEventRef::SharedEventRef.
    SharedEventRef::SharedEventRef(SharedEventWord& word) : word_{&word} {}

    /// \brief Implements SharedEventRef::set.
    void SharedEventRef::set() noexcept
    {
        SharedPriorityMutexRef mutex{word_->mutex};
        SharedConditionVariableRef condition{word_->condition};
        SharedPriorityMutexGuard guard{mutex};
        word_->signaled = 1U;
        condition.notifyAll();
    }

    /// \brief Implements SharedEventRef::reset.
    void SharedEventRef::reset() noexcept
    {
        SharedPriorityMutexRef mutex{word_->mutex};
        SharedPriorityMutexGuard guard{mutex};
        word_->signaled = 0U;
    }

    /// \brief Implements SharedEventRef::wait.
    void SharedEventRef::wait() noexcept
    {
        SharedPriorityMutexRef mutex{word_->mutex};
        SharedConditionVariableRef condition{word_->condition};
        SharedPriorityMutexGuard guard{mutex};
        while (word_->signaled == 0U)
        {
            condition.wait(mutex);
        }
    }

    /// \brief Implements SharedEventRef::waitFor.
    bool SharedEventRef::waitFor(const std::uint32_t timeoutMilliseconds) noexcept
    {
        return waitUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMilliseconds});
    }

    /// \brief Implements SharedEventRef::waitUntil.
    bool SharedEventRef::waitUntil(const std::chrono::steady_clock::time_point deadline) noexcept
    {
        SharedPriorityMutexRef mutex{word_->mutex};
        SharedConditionVariableRef condition{word_->condition};
        SharedPriorityMutexGuard guard{mutex};
        while (word_->signaled == 0U)
        {
            if (!condition.waitUntil(mutex, deadline))
            {
                return word_->signaled != 0U;
            }
        }
        return true;
    }

    /// \brief Implements initializeSharedMutex.
    void initializeSharedMutex(SharedMutexWord& word, const char* const name)
    {
        initializeSharedPriorityMutex(word, name);
    }

} // namespace mpcabi::thread
