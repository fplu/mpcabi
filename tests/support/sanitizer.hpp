// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// MPCABI_TEST_SANITIZER_BUILD marks a build with AddressSanitizer, UndefinedBehaviorSanitizer or ThreadSanitizer:
// tests then allow more time and skip what a sanitizer runtime distorts, such as allocation counts.
// MPCABI_TEST_THREAD_SANITIZER_BUILD marks ThreadSanitizer alone, whose runtime defines operator new and delete
// without weak linkage, so that a test executable cannot replace them.

#pragma once

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer) || __has_feature(thread_sanitizer)
#define MPCABI_TEST_SANITIZER_BUILD 1
#endif
#if __has_feature(thread_sanitizer)
#define MPCABI_TEST_THREAD_SANITIZER_BUILD 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__) || defined(__SANITIZE_THREAD__)
#define MPCABI_TEST_SANITIZER_BUILD 1
#endif
#if defined(__SANITIZE_THREAD__)
#define MPCABI_TEST_THREAD_SANITIZER_BUILD 1
#endif
