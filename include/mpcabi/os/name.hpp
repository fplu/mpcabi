// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Names, namespaces and permissions of named OS objects (shared memory and the kernel objects derived from it).

#pragma once

#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>

namespace mpcabi::os
{
    MPCABI_BEGIN_NAMESPACE

    /// Most bytes of a user-supplied object name, terminator included (MPCABI_MAX_OBJECT_NAME_BYTES).
    constexpr std::size_t MaxObjectNameBytes = MPCABI_MAX_OBJECT_NAME_BYTES;

    /// Longest suffix mpcabi appends to a user-supplied name to name one of its own objects:
    /// ".<16 hex digits>.<kind letter><serial of up to 10 digits>".
    constexpr std::size_t MaxDerivedNameSuffixLength = 29U;

    /// Most bytes of a shared-memory object name, terminator included: a user-supplied name plus a derived suffix.
    constexpr std::size_t MaxSharedObjectNameBytes = MaxObjectNameBytes + MaxDerivedNameSuffixLength;

    // Both hold up to the largest MPCABI_MAX_OBJECT_NAME_BYTES (200). glibc's shm_open needs the name after '/' plus
    // its terminator below NAME_MAX (255). The longest Windows kernel object name, the Broadcast wait-word event
    // "Global\<name>.wb<role>.<generation>", must have at most MAX_PATH - 1 (259) characters.
    static_assert(MaxSharedObjectNameBytes < 255U, "shared object names exceed Linux NAME_MAX");
    static_assert((sizeof("Global\\") - 1U) + (MaxSharedObjectNameBytes - 1U) +
                          (sizeof(".wb4294967295.4294967295") - 1U) <=
                      259U,
                  "kernel object names derived from shared object names exceed Windows MAX_PATH");

    /// Returns true when `value` is one of [A-Za-z0-9._-].
    inline bool isPortableObjectNameCharacter(const char value) noexcept
    {
        return ((value >= 'a') && (value <= 'z')) || ((value >= 'A') && (value <= 'Z')) ||
               ((value >= '0') && (value <= '9')) || (value == '.') || (value == '_') || (value == '-');
    }

    /// Returns true when `name` has 1 to `maxBytes` - 1 characters from [A-Za-z0-9._-].
    inline bool isPortableObjectName(const char* const name, const std::size_t maxBytes) noexcept
    {
        if ((name == nullptr) || (name[0U] == '\0'))
        {
            return false;
        }
        std::size_t index = 0U;
        while (name[index] != '\0')
        {
            if ((index + 1U) >= maxBytes)
            {
                return false;
            }
            if (!isPortableObjectNameCharacter(name[index]))
            {
                return false;
            }
            ++index;
        }
        return true;
    }

    /// Returns true when `name`, a user-supplied name such as an endpoint or a heap name, has 1 to
    /// MaxObjectNameBytes - 1 characters from [A-Za-z0-9._-].
    inline bool isValidObjectName(const char* const name) noexcept
    {
        return isPortableObjectName(name, MaxObjectNameBytes);
    }

    /// Returns true when `name` can name a shared-memory object and the kernel objects derived from it: 1 to
    /// MaxSharedObjectNameBytes - 1 characters from [A-Za-z0-9._-]. Names that mpcabi builds from a valid
    /// user-supplied name and a suffix of at most MaxDerivedNameSuffixLength characters always pass.
    inline bool isValidSharedObjectName(const char* const name) noexcept
    {
        return isPortableObjectName(name, MaxSharedObjectNameBytes);
    }

    /// Windows kernel object namespace of a named object. POSIX has a single namespace and ignores it.
    enum class ObjectNamespace : std::uint8_t
    {
        /// `Local\`: visible to the processes of the creator's session, console or Remote Desktop.
        Local,

        /// `Global\`: visible to every session. Creating a global section needs SeCreateGlobalPrivilege.
        Global
    };

    /// Namespace and permissions applied to named objects that mpcabi creates or opens. Each field applies to one
    /// platform and is ignored on the other.
    struct ObjectAccess final
    {
        /// Windows namespace prefix of the object and of every kernel object derived from it.
        ObjectNamespace objectNamespace = ObjectNamespace::Local;

        /// Windows: SDDL security descriptor for created objects. Null keeps the default DACL of the creating process.
        /// Processes that open an existing object ask only for the rights they use (map read and write on sections,
        /// SYNCHRONIZE on mutexes, SYNCHRONIZE and EVENT_MODIFY_STATE on wait word events, READ_CONTROL on the anchor
        /// of a Broadcast wait word), so a descriptor that grants GR|GW|GX to every account that opens the objects is
        /// enough. That includes the creator's account when it opens one of its objects again by name (another
        /// SharedMutexRef on the same mutex, SharedMemory::openExisting) or a Broadcast generation event that a peer
        /// created. For example, "D:P(A;;GA;;;SY)(A;;GRGWGX;;;IU)" fits a creator running as LocalSystem whose peers
        /// are interactive users; a creator running as another account adds an entry for it, such as (A;;GA;;;LS)
        /// for LocalService.
        const char* windowsSecurityDescriptor = nullptr;

        /// POSIX: permission bits of created shared-memory objects, applied exactly (the umask does not narrow them).
        std::uint32_t posixMode = 0600U;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os
