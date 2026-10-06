// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Advanced support API used by mpcabi.

#pragma once

#include <mpcabi/os/event.hpp>

namespace mpcabi::thread
{

    /// Thread-layer alias for a manual-reset event.
    using ManualResetEvent = mpcabi::os::ManualResetEvent;

} // namespace mpcabi::thread
