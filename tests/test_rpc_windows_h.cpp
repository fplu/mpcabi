// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// <mpcabi/rpc.hpp> compiles after <windows.h> without NOMINMAX, whose min and max macros would break a call such as
// std::numeric_limits<T>::max().

#undef NOMINMAX
#include <windows.h>
// After <windows.h>, so that its macros are defined.
#include <mpcabi/rpc.hpp>
