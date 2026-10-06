// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include <mpcabi/heap/fault_mapping.hpp>

namespace mpcabi::heap
{

    struct FaultMappingGuardAccess final
    {
        static void* token(const FaultMappingGuard& guard) noexcept
        {
            return guard.token_;
        }

        static void assignToken(FaultMappingGuard& guard, void* token) noexcept
        {
            guard.token_ = token;
        }

        static void* takeToken(FaultMappingGuard& guard) noexcept
        {
            void* const token = guard.token_;
            guard.token_ = nullptr;
            return token;
        }
    };

    inline void moveFaultMappingGuardToken(FaultMappingGuard& destination, FaultMappingGuard& source) noexcept
    {
        FaultMappingGuardAccess::assignToken(destination, FaultMappingGuardAccess::takeToken(source));
    }

    inline bool faultMappingGuardInstalled(const FaultMappingGuard& guard) noexcept
    {
        return FaultMappingGuardAccess::token(guard) != nullptr;
    }

} // namespace mpcabi::heap
