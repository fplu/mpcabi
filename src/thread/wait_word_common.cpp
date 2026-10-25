// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/thread/wait_word.hpp>
#include <new>

namespace mpcabi::thread
{
    MPCABI_BEGIN_NAMESPACE

    void initializeSharedWaitWord(SharedWaitWord& word, const std::uint32_t initialValue) noexcept
    {
        new (&word.value) std::atomic<std::uint32_t>{initialValue};
        new (&word.generation) std::atomic<std::uint32_t>{0U};
        new (&word.sleepers) std::atomic<std::uint32_t>{0U};
        new (&word.reserved) std::atomic<std::uint32_t>{0U};
    }

    std::atomic<std::uint32_t>& SharedWaitWordRef::value() noexcept
    {
        return word_->value;
    }

    bool SharedWaitWordRef::broken() const noexcept
    {
        return broken_.load(std::memory_order_acquire);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::thread
