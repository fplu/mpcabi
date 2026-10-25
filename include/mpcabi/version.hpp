// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Version of the mpcabi headers, and version() of the library they link with.

#pragma once

#define MPCABI_VERSION_MAJOR 0
#define MPCABI_VERSION_MINOR 1
#define MPCABI_VERSION_PATCH 0
#define MPCABI_VERSION_STRING "0.1.0"
/// Version of these headers as one unsigned number, `(major << 16) | (minor << 8) | patch`. A program that loads mpcabi
/// at run time compares it with mpcabi_version().
#define MPCABI_VERSION_NUMBER 0x000100U

#ifdef __cplusplus

#include <cstdint>
#include <mpcabi/config.hpp>

namespace mpcabi
{
    MPCABI_BEGIN_NAMESPACE

    /// Wire protocol version of the RPC transport: a client and a server connect only when theirs match. Version 5
    /// carries the configurable name and table sizes.
    static constexpr std::uint32_t ProtocolVersion = 5U;

    /// Version of the library, as version() reports it.
    struct VersionInfo final
    {
        std::uint32_t major;
        std::uint32_t minor;
        std::uint32_t patch;

        /// "major.minor.patch"; static storage.
        const char* string;

        /// ProtocolVersion of the library.
        std::uint32_t protocol;
    };

    /// Returns the MPCABI_VERSION_* macros and ProtocolVersion that the library was built with. A program that loads
    /// mpcabi at run time compares them with the macros it was compiled with.
    [[nodiscard]] MPCABI_API VersionInfo version() noexcept;

    MPCABI_END_NAMESPACE
} // namespace mpcabi

#endif
