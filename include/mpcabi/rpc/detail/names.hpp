// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// Names of the transport's shared objects: endpoint validation, the server nonce and the name builders. Both peers
/// derive every name from the endpoint, the nonce and a serial; no name is stored in shared memory.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>
#include <mpcabi/os/name.hpp>
#include <mpcabi/rpc/detail/shared_layout.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Hex digits of a nonce in a name.
    constexpr std::size_t NonceHexDigits = 16U;

    /// Longest suffix a builder appends to an endpoint: ".<nonce>.<kind letter><serial of up to 10 digits>".
    constexpr std::size_t MaxNameSuffixLength = 1U + NonceHexDigits + 1U + 1U + 10U;
    static_assert(MaxNameSuffixLength <= mpcabi::os::MaxDerivedNameSuffixLength,
                  "every derived name of a valid endpoint must be a valid shared object name");

    /// A shared object name built by the transport: at most os::MaxSharedObjectNameBytes - 1 characters, terminated.
    /// It never allocates.
    class ObjectName final
    {
      public:
        ObjectName() noexcept;

        /// Appends `text`. Returns false, leaving the name unchanged, when it would not fit.
        bool append(const char* text) noexcept;

        MPCABI_API const char* c_str() const noexcept;

        /// Characters before the terminator.
        MPCABI_API std::size_t size() const noexcept;

      private:
        std::array<char, mpcabi::os::MaxSharedObjectNameBytes> text_;
        std::size_t length_;
    };

    /// Throws RpcError InvalidName unless `endpoint` has 1 to MPCABI_MAX_OBJECT_NAME_BYTES - 1 characters from
    /// [A-Za-z0-9._-] (os::isValidObjectName).
    MPCABI_API void validateEndpoint(const char* endpoint);

    /// Draws a server instance nonce, never 0 and never `previous`, so a server that takes a listener over names its
    /// objects differently from the earlier incarnation. It mixes two std::random_device draws, the monotonic clock,
    /// the process id, an address and a per-process call count, so it stays unique without a random device.
    MPCABI_API std::uint64_t makeNonce(std::uint64_t previous) noexcept;

    /// `nonce` as 16 lowercase hex digits and a terminator.
    MPCABI_API std::array<char, NonceHexDigits + 1U> nonceHex(std::uint64_t nonce) noexcept;

    // Name builders. Each validates the endpoint and the result and throws RpcError InvalidName instead of cutting a
    // name.

    /// "<endpoint>.l": the listener section, which clients find by the endpoint alone.
    MPCABI_API ObjectName listenerObjectName(const char* endpoint);

    /// "<endpoint>.<nonce>.l": the key of the listener's wait words. The nonce keeps a takeover's Windows events apart
    /// from the handles that peers of an earlier incarnation still hold.
    MPCABI_API ObjectName listenerWordName(const char* endpoint, std::uint64_t nonce);

    /// "<endpoint>.<nonce>.k<connectionId>": the control block of a connection.
    MPCABI_API ObjectName controlBlockName(const char* endpoint, std::uint64_t nonce, std::uint32_t connectionId);

    /// "<endpoint>.<nonce>.c<serial>" for a call link, "<endpoint>.<nonce>.b<serial>" for a callback link.
    MPCABI_API ObjectName linkName(const char* endpoint, std::uint64_t nonce, LinkKind kind, std::uint32_t linkSerial);

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
