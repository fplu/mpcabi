#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

    typedef struct ReadmeStackString
    {
        const char* data;
        size_t size;
    } ReadmeStackString;

    typedef int (*ReadmePrintLine)(const char* text);
    typedef int (*ReadmeFoo)(ReadmeStackString stack_text, const char* shared_text, ReadmePrintLine print_line);
    typedef char* (*ReadmeAllocateText)(ReadmeStackString text);
    typedef int (*ReadmeFreeText)(char* text);
    typedef int (*ReadmeAdd)(int left, int right);
    typedef int (*ReadmeShutdown)(void);

#ifdef __cplusplus
}
#endif
