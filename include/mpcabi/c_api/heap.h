/* Copyright (c) fplu
 * SPDX-License-Identifier: MIT */

/** \file
 *  Shared heaps whose memory has the same address in every process that maps them. */

#pragma once

#include <mpcabi/c_api/export.h>
#include <mpcabi/c_api/status.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /** A heap mapped into this process; callers hold only pointers to it. A segment the owner added after this
     *  process opened the heap is mapped on the first touch from user-mode code. A system call given such memory
     *  fails until mpcabi_heap_refresh() mapped it, unless the userfaultfd backend runs in its privileged mode, and
     *  signal handlers must not touch heap memory this process may not have mapped yet.
     *  \par Lifetime
     *  mpcabi_heap_create() makes this process the heap's owner, the only process that adds segments;
     *  mpcabi_heap_open() maps a heap that another process owns. Pointers into the heap stay valid in this process
     *  until mpcabi_heap_close().
     *  \par Thread safety
     *  Several threads may use one handle at once, except that no call on a handle may overlap mpcabi_heap_close()
     *  or follow it.
     *  \par Trust
     *  Every process that maps the heap can write all of it: mpcabi validates its own metadata, never the payloads
     *  (SECURITY.md, Trust model).
     *  \snippet c_api.c heap */
    typedef struct mpcabi_heap_handle mpcabi_heap_handle;

    /** Options of mpcabi_heap_create() and mpcabi_heap_open(). Fill them with
     *  `mpcabi_heap_options_init(&options, sizeof options)`, then change fields. The library reads struct_size bytes:
     *  a struct_size below the size of this structure in mpcabi 0.1.0 (40 bytes on 64-bit systems) or above 4096 is
     *  mpcabi_status_invalid_argument, and so is a non-zero byte past the size this library knows, which holds an
     *  option of a newer mpcabi. */
    typedef struct mpcabi_heap_options
    {
        /** Size of this structure as the caller compiled it; mpcabi_heap_options_init() sets it. */
        size_t struct_size;

        /** Create: base address of the heap window, a multiple of mpcabi_heap_base_alignment(); 0 lets the
         *  operating system choose. Open: 0 takes the owner's base; another value must equal it. Default 0. */
        uintptr_t fixed_base_address;

        /** Windows, create only: SDDL security descriptor of every object of the heap, which must grant GR, GW and
         *  GX to every account that opens the heap, the creator's included. Copied. Default NULL: the default DACL of
         *  the creating process. */
        const char* windows_security_descriptor;

        /** Windows: 1 puts every object of the heap in the Global namespace instead of Local; creating needs
         *  SeCreateGlobalPrivilege, and openers pass the same value. 0 or 1, default 0. */
        uint32_t windows_global_namespace;

        /** POSIX, create only: permission bits of every object of the heap, applied exactly (the umask does not
         *  narrow them). At most 07777, default 0600. */
        uint32_t posix_mode;

        /** Windows, open only: longest wait in milliseconds for an owner that is still creating the heap. Default
         *  5000. */
        uint32_t open_timeout_ms;

        /** Must be 0. */
        uint32_t reserved;
    } mpcabi_heap_options;

    /** Fills `*options` with the defaults, 0 in the bytes this library does not know, and `options_size` in
     *  struct_size.
     *  \param options structure of `options_size` bytes; unchanged on failure.
     *  \param options_size size of `*options` as the caller compiled it: from the size of mpcabi_heap_options in
     *         mpcabi 0.1.0 to 4096.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (`options` is NULL or `options_size` out of
     *  range). */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_options_init(mpcabi_heap_options* options,
                                                                  size_t options_size) MPCABI_NOEXCEPT;

    /** \name Create, open and close
     *  @{ */

    /** Creates heap `name` and makes this process its owner: it reserves the heap window at
     *  `options->fixed_base_address`, or where the operating system chooses, and creates the heap's control block
     *  and first segment in it. Every argument is checked before anything is reserved.
     *  \param name 1 to mpcabi_heap_max_name_length() characters from `[A-Za-z0-9._-]`; copied.
     *  \param reserved_bytes size of the window: a multiple of mpcabi_heap_page_size(), at least `segment_bytes` and
     *         at most `max_segments * segment_bytes`.
     *  \param segment_bytes size of every segment: a multiple of mpcabi_heap_page_size() from
     *         mpcabi_heap_min_segment_bytes() to mpcabi_heap_max_segment_bytes().
     *  \param max_segments most segments the heap may have: 1 to mpcabi_heap_max_segment_count().
     *  \param options NULL for the defaults; read during the call only.
     *  \param out_heap receives the handle; NULL on failure.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (a NULL `name` or `out_heap`, a size or an option
     *  out of range, a base that is misaligned or whose window passes the end of the address space),
     *  mpcabi_status_invalid_name, mpcabi_status_exhausted (mpcabi_heap_max_open_heaps() heaps are open in this
     *  process, or no space is left for the heap's objects) or mpcabi_status_os_error (the name is in use, the base
     *  address is taken, the fault backend is unavailable or another system call failed; the message names the
     *  object). A name stays in use on Windows while any process has the heap open, and on Linux after an owner
     *  crashed, until `/dev/shm/<name>.heap.*` are removed. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_create(const char* name, size_t reserved_bytes,
                                                            size_t segment_bytes, size_t max_segments,
                                                            const mpcabi_heap_options* options,
                                                            mpcabi_heap_handle** out_heap) MPCABI_NOEXCEPT;

    /** Opens heap `name`, which another process created, at the base address its owner published, and maps every
     *  segment the heap has.
     *  \param name as for mpcabi_heap_create(); copied.
     *  \param options NULL for the defaults; read during the call only. Openers use fixed_base_address,
     *         windows_global_namespace and open_timeout_ms.
     *  \param out_heap receives the handle; NULL on failure.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (a NULL `name` or `out_heap`, an option out of
     *  range), mpcabi_status_invalid_name, mpcabi_status_timeout (Windows: the owner is still creating the heap after
     *  open_timeout_ms; Linux without /proc: the owner is still creating it), mpcabi_status_protocol_mismatch (the
     *  heap has another layout version, data model or limit, or another base than fixed_base_address, or the object
     *  under the name is not an mpcabi heap; the message names the field), mpcabi_status_abandoned (Windows: the
     *  owner died while creating the heap), mpcabi_status_runtime_error (the owner failed to create the heap),
     *  mpcabi_status_exhausted (mpcabi_heap_max_open_heaps() heaps are open in this process) or
     *  mpcabi_status_os_error (no heap has the name, access is denied, the base address is taken in this process or
     *  the fault backend is unavailable; the message names the object and the error number of the failed call).
     *  \par Blocking
     *  Windows: at most open_timeout_ms, for an owner that is still creating the heap. Linux makes a heap visible
     *  only once it is complete, so the call never waits there. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_open(const char* name, const mpcabi_heap_options* options,
                                                          mpcabi_heap_handle** out_heap) MPCABI_NOEXCEPT;

    /** Unmaps the heap from this process and frees the handle; pointers into the heap become invalid in this
     *  process. Closing the owner's handle ends the heap for every process that has not mapped it. On Linux the owner
     *  removes every name, so new opens fail and openers can no longer map a segment they have not mapped yet. On
     *  Windows each object lasts while any process holds it: a segment no opener has mapped is gone, and an open
     *  still succeeds while openers hold the control block and every segment. Openers keep the segments they have
     *  mapped, so call mpcabi_heap_refresh() in an opener before the owner closes to keep them all.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (`heap` is NULL). */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_close(mpcabi_heap_handle* heap) MPCABI_NOEXCEPT;

    /** @} */

    /** \name Allocation
     *  An allocation lies in one segment. When no segment has room, the owner adds one; an opener never does.
     *  Allocating maps every segment the owner added that this process has not mapped yet; freeing maps the
     *  pointer's segment.
     *  \par Blocking
     *  These functions wait without timeout while another thread or process holds the heap lock. When a process
     *  died holding it, the next caller checks the heap, which then continues or is retired for every process.
     *  @{ */

    /** Allocates `bytes` bytes, 1 to mpcabi_heap_max_allocation_bytes(), aligned to mpcabi_heap_alignment(), and
     *  stores the pointer in `*out_pointer`, NULL on failure.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (a NULL `heap` or `out_pointer`, `bytes` out of
     *  range), mpcabi_status_exhausted (no segment has room and none can be added), mpcabi_status_abandoned (the heap
     *  is retired), mpcabi_status_protocol_mismatch (heap metadata failed validation, which retires the heap) or
     *  mpcabi_status_os_error (a segment could not be mapped or created). */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_alloc(mpcabi_heap_handle* heap, size_t bytes,
                                                           void** out_pointer) MPCABI_NOEXCEPT;

    /** As mpcabi_heap_alloc() for `count * bytes` bytes, zero-filled; mpcabi_status_invalid_argument also when the
     *  product overflows. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_alloc_zeroed(mpcabi_heap_handle* heap, size_t count, size_t bytes,
                                                                  void** out_pointer) MPCABI_NOEXCEPT;

    /** mpcabi_heap_alloc() with C semantics: returns the pointer, or NULL with the status in
     *  mpcabi_last_error_code(). */
    MPCABI_API void* MPCABI_CALL mpcabi_heap_malloc(mpcabi_heap_handle* heap, size_t bytes) MPCABI_NOEXCEPT;

    /** mpcabi_heap_alloc_zeroed() with C semantics: returns the pointer, or NULL with the status in
     *  mpcabi_last_error_code(). */
    MPCABI_API void* MPCABI_CALL mpcabi_heap_calloc(mpcabi_heap_handle* heap, size_t count,
                                                    size_t bytes) MPCABI_NOEXCEPT;

    /** Frees `pointer`, which an allocation function returned through any handle on this heap, in any process; NULL
     *  is ignored.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (a NULL `heap`, a pointer outside the heap's
     *  committed segments, a pointer without a block header before it or a block that is free already; nothing
     *  changes), and mpcabi_status_abandoned, mpcabi_status_protocol_mismatch and mpcabi_status_os_error as for
     *  mpcabi_heap_alloc().
     *  \pre A non-NULL `pointer` inside the heap's committed segments is a live allocation of this heap: the checks
     *  above catch only some other pointers. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_free(mpcabi_heap_handle* heap, void* pointer) MPCABI_NOEXCEPT;

    /** @} */

    /** Maps every segment the owner has added that this process has not mapped yet. Call it before passing heap
     *  memory from another process to the operating system (read, write, send, WriteFile): only the userfaultfd
     *  backend in its privileged mode maps a segment inside a system call.
     *  \return mpcabi_status_ok, or mpcabi_status_invalid_argument (`heap` is NULL), mpcabi_status_os_error (a
     *  segment could not be mapped) or mpcabi_status_protocol_mismatch (heap metadata failed validation). */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_refresh(mpcabi_heap_handle* heap) MPCABI_NOEXCEPT;

    /** \name Queries
     *  Each stores a value in its `out_` parameter and returns mpcabi_status_ok, or mpcabi_status_invalid_argument
     *  for a NULL `heap` or `out_` parameter. They never block.
     *  @{ */

    /** 1 when `pointer` lies in a committed segment of the heap, mapped in this process or not; 0 otherwise. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_contains(const mpcabi_heap_handle* heap, const void* pointer,
                                                              int* out_contains) MPCABI_NOEXCEPT;

    /** 1 in the process that created the heap, 0 in an opener. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_is_owner(const mpcabi_heap_handle* heap,
                                                              int* out_is_owner) MPCABI_NOEXCEPT;

    /** Base address of the heap window, the same in every process. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_base_address(const mpcabi_heap_handle* heap,
                                                                  uintptr_t* out_address) MPCABI_NOEXCEPT;

    /** Size of the heap window: the reserved_bytes the heap was created with. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_reserved_bytes(const mpcabi_heap_handle* heap,
                                                                    size_t* out_bytes) MPCABI_NOEXCEPT;

    /** Size of every segment: the segment_bytes the heap was created with. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_segment_bytes(const mpcabi_heap_handle* heap,
                                                                   size_t* out_bytes) MPCABI_NOEXCEPT;

    /** Segments the heap has now, mapped in this process or not. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_segment_count(const mpcabi_heap_handle* heap,
                                                                   size_t* out_count) MPCABI_NOEXCEPT;

    /** Most segments the heap can have: the whole segments its window holds, at most max_segments. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_segment_capacity(const mpcabi_heap_handle* heap,
                                                                      size_t* out_count) MPCABI_NOEXCEPT;

    /** Largest allocation: what an empty segment holds, the segment size minus 688 bytes of headers. */
    MPCABI_API mpcabi_status MPCABI_CALL mpcabi_heap_max_allocation_bytes(const mpcabi_heap_handle* heap,
                                                                          size_t* out_bytes) MPCABI_NOEXCEPT;

    /** @} */

    /** \name Limits
     *  Limits of the library and of this host; they cannot fail.
     *  @{ */

    /** Longest heap name in characters: mpcabi_max_object_name_length(). */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_name_length(void) MPCABI_NOEXCEPT;

    /** Most segments of a heap: MPCABI_MAX_HEAP_SEGMENT_COUNT, as mpcabi was configured. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_segment_count(void) MPCABI_NOEXCEPT;

    /** Smallest segment size, 4096 bytes. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_min_segment_bytes(void) MPCABI_NOEXCEPT;

    /** Largest segment size: the largest multiple of mpcabi_heap_page_size() below 4 GiB. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_segment_bytes(void) MPCABI_NOEXCEPT;

    /** Page size of this host; heap sizes are multiples of it. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_page_size(void) MPCABI_NOEXCEPT;

    /** Alignment of a heap's base address: the allocation granularity on Windows (64 KiB), the page size on Linux. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_base_alignment(void) MPCABI_NOEXCEPT;

    /** Alignment of every allocation, 16 bytes. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_alignment(void) MPCABI_NOEXCEPT;

    /** Most heaps open in one process at a time: MPCABI_MAX_FAULT_MAPPED_HEAPS, as mpcabi was configured. */
    MPCABI_API size_t MPCABI_CALL mpcabi_heap_max_open_heaps(void) MPCABI_NOEXCEPT;

    /** Layout version of a heap's shared metadata; a heap of another version cannot be opened. */
    MPCABI_API uint32_t MPCABI_CALL mpcabi_heap_layout_version(void) MPCABI_NOEXCEPT;

    /** @} */

#ifdef __cplusplus
}
#endif
