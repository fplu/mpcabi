// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/version.hpp>

namespace mpcabi
{
    MPCABI_BEGIN_NAMESPACE

    VersionInfo version() noexcept
    {
        return VersionInfo{MPCABI_VERSION_MAJOR, MPCABI_VERSION_MINOR, MPCABI_VERSION_PATCH, MPCABI_VERSION_STRING,
                           ProtocolVersion};
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi
