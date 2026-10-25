// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// Windows kernel object names and security attributes shared by the os and thread libraries.

#pragma once

#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/error.hpp>
#include <mpcabi/os/name.hpp>
#include <string>
#include <windows.h>
// aclapi.h and sddl.h need the declarations of windows.h.
#include <aclapi.h>
#include <sddl.h>

namespace mpcabi::os::native
{
    MPCABI_BEGIN_NAMESPACE

    /// Longest kernel object name accepted, in characters. Windows limits object names to MAX_PATH.
    constexpr std::size_t MaxKernelObjectNameLength = MAX_PATH - 1U;

    inline const char* namespacePrefix(const ObjectNamespace objectNamespace) noexcept
    {
        return (objectNamespace == ObjectNamespace::Global) ? "Global\\" : "Local\\";
    }

    /// Name of the section of the shared object `name`, for example "Local\\endpoint".
    inline std::string sectionObjectName(const ObjectNamespace objectNamespace, const char* const name)
    {
        if (!isValidSharedObjectName(name))
        {
            throw Error{"invalid object name"};
        }
        return std::string{namespacePrefix(objectNamespace)} + name;
    }

    /// Name of the kernel object `kind` number `role` that belongs to the shared object `name`, for example
    /// "Local\\endpoint.ww3". Every process derives it from the same inputs; it is never stored in shared memory.
    /// A name that does not fit fails; it is never cut.
    inline std::string derivedObjectName(const ObjectNamespace objectNamespace, const char* const name,
                                         const char* const kind, const std::uint32_t role)
    {
        std::string result = sectionObjectName(objectNamespace, name);
        result += '.';
        result += kind;
        result += std::to_string(role);
        if (result.size() > MaxKernelObjectNameLength)
        {
            throw Error{"derived kernel object name is too long"};
        }
        return result;
    }

    /// SECURITY_ATTRIBUTES built from an optional SDDL string.
    class SecurityAttributes final
    {
      public:
        /// Null `sddl` keeps the default security of the creating process.
        explicit SecurityAttributes(const char* const sddl) : attributes_{}, descriptor_{nullptr}
        {
            if (sddl == nullptr)
            {
                return;
            }
            PSECURITY_DESCRIPTOR descriptor = nullptr;
            if (::ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &descriptor, nullptr) ==
                FALSE)
            {
                throwSystemError("ConvertStringSecurityDescriptorToSecurityDescriptorA");
            }
            descriptor_ = descriptor;
            attributes_.nLength = sizeof(attributes_);
            attributes_.lpSecurityDescriptor = descriptor;
            attributes_.bInheritHandle = FALSE;
        }

        ~SecurityAttributes() noexcept
        {
            if (descriptor_ != nullptr)
            {
                static_cast<void>(::LocalFree(descriptor_));
            }
        }

        SecurityAttributes(const SecurityAttributes&) = delete;
        SecurityAttributes& operator=(const SecurityAttributes&) = delete;

        /// Copies the DACL of `object`, which must be open with READ_CONTROL, so that objects created with these
        /// attributes grant the same accounts the same rights. Their owner and group stay the creating process's.
        static SecurityAttributes copyDacl(HANDLE const object)
        {
            PSECURITY_DESCRIPTOR descriptor = nullptr;
            const DWORD status = ::GetSecurityInfo(object, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                                   nullptr, nullptr, nullptr, &descriptor);
            if (status != ERROR_SUCCESS)
            {
                ::SetLastError(status);
                throwSystemError("GetSecurityInfo");
            }
            return SecurityAttributes{Adopt{}, descriptor};
        }

        /// Attributes to pass to Create* functions, or null for the default security.
        SECURITY_ATTRIBUTES* get() noexcept
        {
            return (descriptor_ == nullptr) ? nullptr : &attributes_;
        }

      private:
        struct Adopt final
        {
        };

        /// Takes ownership of `descriptor`, allocated with LocalAlloc.
        SecurityAttributes(Adopt, PSECURITY_DESCRIPTOR const descriptor) noexcept
            : attributes_{}, descriptor_{descriptor}
        {
            attributes_.nLength = sizeof(attributes_);
            attributes_.lpSecurityDescriptor = descriptor;
            attributes_.bInheritHandle = FALSE;
        }

        SECURITY_ATTRIBUTES attributes_;
        PSECURITY_DESCRIPTOR descriptor_;
    };

    // Rights asked for when opening an object that may exist. Create* functions without Ex ask for *_ALL_ACCESS on an
    // existing object, which a DACL that grants peers only what they use refuses.

    /// Sections: map read/write views. MapViewOfFile, MapViewOfFile3 and the VirtualQuery size check need no more.
    constexpr DWORD SectionAccess = FILE_MAP_READ | FILE_MAP_WRITE;

    /// Mutexes: WaitForSingleObject, WaitForMultipleObjects and ReleaseMutex need only SYNCHRONIZE.
    constexpr DWORD MutexAccess = SYNCHRONIZE;

    /// Events: wait on them and set them.
    constexpr DWORD EventAccess = SYNCHRONIZE | EVENT_MODIFY_STATE;

    MPCABI_END_NAMESPACE
} // namespace mpcabi::os::native
