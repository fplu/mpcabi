// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

/// \file
/// \brief Convenience umbrella for the public C++ mpcabi API.
///
/// Most users should include <mpcabi/rpc.hpp>. Include <mpcabi/heap.hpp>
/// only when sharing raw pointers through a fixed-address heap. This header
/// includes the supported C++ layers and version macros.

#include <mpcabi/heap.hpp>
#include <mpcabi/os.hpp>
#include <mpcabi/rpc.hpp>
#include <mpcabi/thread.hpp>
#include <mpcabi/version.hpp>
