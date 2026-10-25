// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Must not compile: the target defines MPCABI_MAX_FUNCTION_COUNT with a value that differs from the configured one,
// and <mpcabi/config.hpp> rejects it with #error. Only the generated header is included before the check, so the
// test does not depend on the standard library being found.

#include <mpcabi/config.hpp>

int main()
{
    return 0;
}
