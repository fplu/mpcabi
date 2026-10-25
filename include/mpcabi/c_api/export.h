/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/** \file
 *  Export and calling-convention macros of the mpcabi C API. */

#pragma once

#include <mpcabi/export.h>

/** Calling convention of every C API function: `__cdecl` on 32-bit Windows, so callers built with /Gz or /Gr still
 *  call correctly; empty elsewhere, where the platform has one convention. */
#ifndef MPCABI_CALL
#if defined(_WIN32) && !defined(_WIN64)
#define MPCABI_CALL __cdecl
#else
#define MPCABI_CALL
#endif
#endif

/** `noexcept` in C++, empty in C: no C API function throws. */
#ifndef MPCABI_NOEXCEPT
#ifdef __cplusplus
#define MPCABI_NOEXCEPT noexcept
#else
#define MPCABI_NOEXCEPT
#endif
#endif
