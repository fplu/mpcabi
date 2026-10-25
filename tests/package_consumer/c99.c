// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Compiled as C99: a C caller links the package and reads a failure through the status and the last error.

#include <mpcabi/c_api.h>
#include <stddef.h>

int mpcabi_consumer_c_check(void);

int mpcabi_consumer_c_check(void)
{
    mpcabi_heap_handle* heap = NULL;
    mpcabi_last_error_clear();
    if (mpcabi_heap_create(NULL, 0, 0, 0, NULL, &heap) != mpcabi_status_invalid_argument || heap != NULL)
    {
        return 1;
    }
    return mpcabi_last_error_code() == mpcabi_status_invalid_argument ? 0 : 2;
}

#ifdef MPCABI_CONSUMER_C_MAIN
int main(void)
{
    return mpcabi_consumer_c_check();
}
#endif
