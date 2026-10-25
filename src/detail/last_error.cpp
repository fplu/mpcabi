// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/detail/last_error.hpp>
#include <type_traits>

namespace mpcabi::detail
{
    MPCABI_BEGIN_NAMESPACE

    // Threads exiting through thread_local destructors may still record an error, so the storage registers no
    // destructor of its own.
    static_assert(std::is_trivially_destructible<LastErrorState>::value,
                  "the last error must stay usable while thread_local destructors run");

    LastErrorState& lastErrorState() noexcept
    {
        static thread_local LastErrorState state{LastErrorCode::None, StaticString<256U>{}};
        return state;
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::detail
