/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/* The C types of the functions of the heap_proxy example. The owner serves allocate_text, free_text and stop; the
 * proxy serves measure_texts and stop. */

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /** Text that travels in the call: `size` bytes, then a terminator. */
    typedef struct HeapProxyStackString
    {
        const char* data;
        size_t size;
    } HeapProxyStackString;

    /** What measure_texts returns instead of a length. */
    enum
    {
        HEAP_PROXY_BAD_TEXT = -1,       /**< shared_text lies outside the heap or has no terminator in its segment */
        HEAP_PROXY_OWNER_FAILED = -2,   /**< a call to the owner failed, for example because the owner is gone */
        HEAP_PROXY_HEAP_FULL = -3,      /**< the owner's heap has no room for the owner's text */
        HEAP_PROXY_CALLBACK_FAILED = -4 /**< the call of print_line failed */
    };

    typedef int (*HeapProxyPrintLine)(const char* text);

    /** Returns the bytes of stack_text and shared_text plus what print_line returned for a text of the owner, or a
     *  HEAP_PROXY_* value. */
    typedef int (*HeapProxyMeasureTexts)(HeapProxyStackString stack_text, const char* shared_text,
                                         HeapProxyPrintLine print_line);

    /** Returns a copy of `text` in the heap, or NULL when the heap has no room for it. */
    typedef char* (*HeapProxyAllocateText)(HeapProxyStackString text);

    /** Frees a text of allocate_text: 0, or -1 for a pointer outside the heap. */
    typedef int (*HeapProxyFreeText)(char* text);

    typedef int (*HeapProxyStop)(void);

#ifdef __cplusplus
}
#endif
