// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// What CallWriter and CallReader ask of the connection they write or read for: how callback pointers travel.

#pragma once

#include <array>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/limits.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Object representation of a function pointer of this process.
    using FunctionBytes = std::array<unsigned char, MaxFunctionPointerBytes>;

    /// A callback argument as it travels: the type id of the callback's wire name (callbackTypeId()) and the object id
    /// of the client's registration. {0, 0} is null.
    struct CallbackArgument final
    {
        std::uint64_t typeId;
        std::uint64_t objectId;
    };

    /// The side of a connection that a CallWriter or CallReader works for: the client's core or a server connection.
    class CallContext
    {
      public:
        /// The argument that stands for `function`, a callback pointer this side may send. Throws CallbackError when
        /// it stands for none.
        virtual CallbackArgument exportCallback(const FunctionBytes& function) const = 0;

        /// The callback pointer of this process that `argument`, not null, stands for, of the callback type of
        /// `typeKey` (TypeKey). Throws CallbackError when it stands for none of that type.
        virtual FunctionBytes importCallback(const CallbackArgument& argument, const void* typeKey) const = 0;

        /// The peer's callback pointer that `function` stands for, in `resolved`; false when it stands for none.
        virtual bool resolveCallback(const FunctionBytes& function, FunctionBytes& resolved) const noexcept = 0;

      protected:
        ~CallContext() = default;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
