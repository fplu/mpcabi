// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The C examples of the documentation, compiled as C99 with the project warnings and run.

#include <mpcabi/c_api.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <process.h>
#define currentProcessId() ((long)_getpid())
#else
#include <unistd.h>
#define currentProcessId() ((long)getpid())
#endif

/* Creates heap `name`, allocates a string in it and frees it: 0 on success. */
static int useHeap(const char* name)
{
    //! [heap]
    mpcabi_heap_handle* heap = NULL;
    // 256 KiB in segments of 64 KiB, default options.
    if (mpcabi_heap_create(name, 262144U, 65536U, 4U, NULL, &heap) != mpcabi_status_ok)
    {
        fprintf(stderr, "%s\n", mpcabi_last_error_message());
        return 1;
    }
    // malloc returns NULL and leaves the status in the last error.
    char* const text = mpcabi_heap_malloc(heap, sizeof "hello");
    if (text == NULL)
    {
        fprintf(stderr, "%s\n", mpcabi_last_error_message());
        (void)mpcabi_heap_close(heap);
        return 1;
    }
    memcpy(text, "hello", sizeof "hello");
    const mpcabi_status freed = mpcabi_heap_free(heap, text);
    (void)mpcabi_heap_close(heap);
    //! [heap]
    return (freed == mpcabi_status_ok) ? 0 : 1;
}

int main(void)
{
    //! [version-check]
    // A patch release keeps the API and the ABI; a minor release may change both.
    if ((mpcabi_version() >> 8) != (MPCABI_VERSION_NUMBER >> 8))
    {
        fprintf(stderr, "mpcabi library %s does not match headers %s\n", mpcabi_version_string(),
                MPCABI_VERSION_STRING);
        return 1;
    }
    //! [version-check]
    char name[64];
    (void)snprintf(name, sizeof name, "mpcabi_doc_c_heap_%ld", currentProcessId());
    return useHeap(name);
}
