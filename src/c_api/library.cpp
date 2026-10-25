// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/c_api/library.h>
#include <mpcabi/os/name.hpp>
#include <mpcabi/rpc/limits.hpp>

extern "C" MPCABI_API uint32_t MPCABI_CALL mpcabi_version(void) noexcept
{
    return MPCABI_VERSION_NUMBER;
}

extern "C" MPCABI_API const char* MPCABI_CALL mpcabi_version_string(void) noexcept
{
    return MPCABI_VERSION_STRING;
}

extern "C" MPCABI_API uint32_t MPCABI_CALL mpcabi_protocol_version(void) noexcept
{
    return mpcabi::ProtocolVersion;
}

extern "C" MPCABI_API size_t MPCABI_CALL mpcabi_max_object_name_length(void) noexcept
{
    return mpcabi::os::MaxObjectNameBytes - 1U;
}
