// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Server-side callback stubs: per callback type and module, a compiled table, allocated once and never freed, whose
/// entry i the stub CallbackStub<T, i>::call reaches, the record of a CallbackStubSet that a Server binds to it, and
/// what a client sends to bind a stub and to release it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mpcabi/config.hpp>
#include <mpcabi/rpc/detail/api.hpp>
#include <mpcabi/rpc/detail/call_context.hpp>
#include <mpcabi/rpc/detail/function_traits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <string>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// The stubs of one callback type in one module.
    class StubTable;

    /// What the library reads of the private parts of the public callback types.
    struct CallbackAccess;

    /// A new table for the callback type of `typeKey` (TypeKey), never freed. Throws RpcError Exhausted when memory
    /// runs out.
    MPCABI_API StubTable& createStubTable(const void* typeKey);

    /// The table of callback type `T` in this module.
    template <typename T>
    StubTable& stubTable()
    {
        static StubTable& table = createStubTable(&TypeKey<T>::object);
        return table;
    }

    /// What a call through a bound stub uses, copied under the table's mutex: the connection it pins, which keeps the
    /// call context alive, and the registration.
    struct StubTarget final
    {
        std::shared_ptr<Connection> connection;
        CallContext* context;

        /// Kept by the table for the life of the process.
        const char* wireName;

        std::uint64_t objectId;

        /// Bit i: parameter i is a C string that travels with a copy (CopyCString<i>).
        std::uint64_t copyMask;
    };

    /// The target of stub `index` of `table`. Throws TransportError Closed when the stub is not bound to a
    /// registration of a live connection.
    MPCABI_API StubTarget lockStub(StubTable& table, std::size_t index);

    /// The internal function that registers a callback with a server; bind() refuses its prefix.
    constexpr const char* RegisterCallbackFunction = "__mpcabi_register_callback";

    /// The server's answer to a registration.
    enum class RegistrationStatus : std::uint32_t
    {
        Registered = 0U,

        /// The server binds no stubs of the wire name.
        UnknownType = 1U,

        /// The stubs of the wire name have another signature fingerprint.
        SignatureMismatch = 2U,

        /// Every stub of the wire name is bound.
        NoStub = 3U,

        /// The request does not hold a terminated name, or its object id is 0 or bound on the connection already.
        Malformed = 4U
    };

    struct RegistrationReply final
    {
        RegistrationStatus status;

        /// Registered: the stub's entry in its table.
        std::uint32_t slot;

        /// Registered, NoStub: the stubs of the wire name.
        std::uint32_t capacity;

        std::uint32_t reserved;

        /// SignatureMismatch: the fingerprint of the server's stubs.
        std::uint64_t fingerprint;

        /// Registered: the stub.
        FunctionBytes stub;
    };

    /// The internal function's signature: the wire name in the data region, the fingerprint of the callback type and
    /// the client's object id.
    using RegisterCallbackSignature = RegistrationReply (*)(RemoteStackAddress<char>, std::uint64_t, std::uint64_t);

    /// ReleaseEntry::kind of a callback that a client unregistered: `first` holds the type id of its wire name,
    /// `second` its stub's entry in the table and `third` its object id.
    constexpr std::uint32_t ReleaseCallbackKind = 1U;

    /// A CallbackStubSet as a Server binds it.
    struct StubSetRecord final
    {
        const void* typeKey;
        StubTable& (*table)();

        /// Writes the stubs 0 to count - 1 of the set.
        void (*writeStubs)(FunctionBytes* destination) noexcept;

        std::string name;
        std::uint64_t fingerprint;
        std::uint64_t copyMask;
        std::size_t count;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
