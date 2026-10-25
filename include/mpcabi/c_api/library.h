/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/** \file
 *  Version and limits of the mpcabi library. */

#pragma once

#include <mpcabi/c_api/export.h>
#include <mpcabi/version.hpp>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /** \name Library version and limits
     *  They cannot fail.
     *  @{ */

    /** Version of the library: the MPCABI_VERSION_NUMBER of the headers it was built with.
     *  \snippet c_api.c version-check */
    MPCABI_API uint32_t MPCABI_CALL mpcabi_version(void) MPCABI_NOEXCEPT;

    /** "major.minor.patch" of the library: the MPCABI_VERSION_STRING of the headers it was built with; static
     *  storage. */
    MPCABI_API const char* MPCABI_CALL mpcabi_version_string(void) MPCABI_NOEXCEPT;

    /** Wire protocol version of the RPC transport: a client and a server connect only when theirs match. */
    MPCABI_API uint32_t MPCABI_CALL mpcabi_protocol_version(void) MPCABI_NOEXCEPT;

    /** Longest endpoint or heap name in characters: MPCABI_MAX_OBJECT_NAME_BYTES - 1, as mpcabi was configured. */
    MPCABI_API size_t MPCABI_CALL mpcabi_max_object_name_length(void) MPCABI_NOEXCEPT;

    /** @} */

#ifdef __cplusplus
}
#endif
