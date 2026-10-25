/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/* A C program linked to the facade: adds two numbers on the server, then has it count to 3 through a callback. */

#include "facade.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Adds `value` to the total that `context` points to. */
static void add_value(void* context, int32_t value)
{
    int64_t* const total = context;
    *total += value;
}

int main(int argc, char** argv)
{
    facade_handle* handle = NULL;
    int64_t sum = 0;
    int64_t total = 0;
    int status = 0;

    if (argc != 2)
    {
        fprintf(stderr, "usage: mpcabi_c_facade_client <endpoint>\n");
        return EXIT_FAILURE;
    }
    status = facade_open(argv[1], &handle);
    if (status == 0)
    {
        status = facade_add(handle, 2, 3, &sum);
    }
    if (status == 0)
    {
        status = facade_count(handle, 3, add_value, &total);
    }
    if (status != 0)
    {
        fprintf(stderr, "the facade failed with status %d: %s\n", status, facade_error(handle));
    }
    else if ((sum != 5) || (total != 6))
    {
        fprintf(stderr, "expected 5 and 6, got %" PRId64 " and %" PRId64 "\n", sum, total);
        status = -1;
    }
    facade_close(handle);
    if (status != 0)
    {
        return EXIT_FAILURE;
    }
    printf("2 + 3 = %" PRId64 ", 1 + 2 + 3 = %" PRId64 "\n", sum, total);
    return EXIT_SUCCESS;
}
