/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/* Loads the facade at run time as a plugin host does: loads the library, adds two numbers on the server, closes the
 * handle, unloads the library and exits. */

#include "facade.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
typedef HMODULE library_handle;
#else
#include <dlfcn.h>
typedef void* library_handle;
#endif

typedef int (*open_function)(const char* endpoint, facade_handle** out_handle);
typedef int (*add_function)(facade_handle* handle, int32_t left, int32_t right, int64_t* out_sum);
typedef const char* (*error_function)(const facade_handle* handle);
typedef void (*close_function)(facade_handle* handle);

/* Stores the address of the function `name` in the function pointer that `out` points to. ISO C cannot convert the
 * void* of dlsym() to a function pointer, so the bytes are copied. */
static int find(library_handle library, const char* name, void* out)
{
#if defined(_WIN32)
    FARPROC address = GetProcAddress(library, name);
#else
    void* address = dlsym(library, name);
#endif
    if (address == NULL)
    {
        fprintf(stderr, "the facade has no function %s\n", name);
        return 0;
    }
    memcpy(out, &address, sizeof address);
    return 1;
}

int main(int argc, char** argv)
{
    library_handle library = NULL;
    open_function open_facade = NULL;
    add_function add_numbers = NULL;
    error_function error_text = NULL;
    close_function close_facade = NULL;
    facade_handle* handle = NULL;
    int64_t sum = 0;
    int status = -1;

    if (argc != 3)
    {
        fprintf(stderr, "usage: mpcabi_c_facade_loader <full path of the facade library> <endpoint>\n");
        return EXIT_FAILURE;
    }
    //! [load]
#if defined(_WIN32)
    /* Its dependencies come from its own directory and the system ones, as with Python's ctypes. */
    library = LoadLibraryExA(argv[1], NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (library == NULL)
    {
        fprintf(stderr, "LoadLibraryExA failed with error %lu\n", GetLastError());
        return EXIT_FAILURE;
    }
#else
    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (library == NULL)
    {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return EXIT_FAILURE;
    }
#endif
    //! [load]
    if (find(library, "facade_open", &open_facade) && find(library, "facade_add", &add_numbers) &&
        find(library, "facade_error", &error_text) && find(library, "facade_close", &close_facade))
    {
        status = open_facade(argv[2], &handle);
        if (status == 0)
        {
            status = add_numbers(handle, 2, 3, &sum);
        }
        if (status != 0)
        {
            fprintf(stderr, "the facade failed with status %d: %s\n", status, error_text(handle));
        }
        else if (sum != 5)
        {
            fprintf(stderr, "expected 5, got %" PRId64 "\n", sum);
            status = -1;
        }
        /* The library may go once the connection's threads ended, which facade_close() waits for. */
        close_facade(handle);
    }
#if defined(_WIN32)
    if (FreeLibrary(library) == 0)
    {
        fprintf(stderr, "FreeLibrary failed with error %lu\n", GetLastError());
        status = -1;
    }
#else
    if (dlclose(library) != 0)
    {
        fprintf(stderr, "dlclose failed: %s\n", dlerror());
        status = -1;
    }
#endif
    if (status != 0)
    {
        return EXIT_FAILURE;
    }
    printf("2 + 3 = %" PRId64 "\n", sum);
    return EXIT_SUCCESS;
}
