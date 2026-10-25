// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <mpcabi/detail/last_error.hpp>
#include <mpcabi/rpc/detail/errors.hpp>
#include <mpcabi/rpc/detail/names.hpp>
#include <mpcabi/rpc/detail/process_state.hpp>
#include <mpcabi/rpc/error.hpp>
#include <random>
#include <string>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    namespace
    {
        /// Calls of makeNonce() in this process; its address also varies between processes (ASLR).
        std::atomic<std::uint64_t> gNonceCalls{0U};

        /// splitmix64 finalizer: every input bit affects every output bit.
        std::uint64_t mix(std::uint64_t value) noexcept
        {
            value += 0x9E3779B97F4A7C15ULL;
            value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
            value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
            return value ^ (value >> 31U);
        }

        /// Two draws of std::random_device, or 0 when it has no source.
        std::uint64_t randomBits() noexcept
        {
            try
            {
                std::random_device device;
                const std::uint64_t high = device();
                const std::uint64_t low = device();
                return (high << 32U) ^ low;
            }
            catch (...)
            {
                return 0U;
            }
        }

        /// Decimal digits of `value` and a terminator.
        std::array<char, 11U> decimal(std::uint32_t value) noexcept
        {
            std::array<char, 11U> reversed{};
            std::size_t count = 0U;
            do
            {
                reversed[count] = static_cast<char>('0' + static_cast<char>(value % 10U));
                ++count;
                value /= 10U;
            } while (value != 0U);
            std::array<char, 11U> text{};
            for (std::size_t index = 0U; index < count; ++index)
            {
                text[index] = reversed[count - 1U - index];
            }
            return text;
        }

        /// Throws RpcError InvalidName unless `appended` and the name is a valid shared object name.
        void checkBuiltName(const ObjectName& name, const bool appended, const char* const endpoint)
        {
            if ((!appended) || (!mpcabi::os::isValidSharedObjectName(name.c_str())))
            {
                fail<RpcError>(mpcabi::detail::LastErrorCode::InvalidName,
                               std::string{"object name derived from endpoint "} + endpoint +
                                   " does not fit MPCABI_MAX_OBJECT_NAME_BYTES plus the derived suffix");
            }
        }

        /// "<endpoint>.<nonce>.<kind><serial>", the serial left out when `withSerial` is false.
        ObjectName nonceName(const char* const endpoint, const std::uint64_t nonce, const char* const kind,
                             const bool withSerial, const std::uint32_t serial)
        {
            validateEndpoint(endpoint);
            ObjectName name{};
            bool appended = name.append(endpoint) && name.append(".") && name.append(nonceHex(nonce).data()) &&
                            name.append(".") && name.append(kind);
            if (withSerial)
            {
                appended = appended && name.append(decimal(serial).data());
            }
            checkBuiltName(name, appended, endpoint);
            return name;
        }
    } // namespace

    ObjectName::ObjectName() noexcept : text_{}, length_{0U} {}

    bool ObjectName::append(const char* const text) noexcept
    {
        std::size_t added = 0U;
        while (text[added] != '\0')
        {
            if ((length_ + added + 1U) >= text_.size())
            {
                text_[length_] = '\0';
                return false;
            }
            text_[length_ + added] = text[added];
            ++added;
        }
        length_ += added;
        text_[length_] = '\0';
        return true;
    }

    const char* ObjectName::c_str() const noexcept
    {
        return text_.data();
    }

    std::size_t ObjectName::size() const noexcept
    {
        return length_;
    }

    void validateEndpoint(const char* const endpoint)
    {
        if (!mpcabi::os::isValidObjectName(endpoint))
        {
            fail<RpcError>(mpcabi::detail::LastErrorCode::InvalidName,
                           "endpoint name is invalid: it needs 1 to " +
                               std::to_string(mpcabi::os::MaxObjectNameBytes - 1U) +
                               " characters from [A-Za-z0-9._-] (MPCABI_MAX_OBJECT_NAME_BYTES)");
        }
    }

    std::uint64_t makeNonce(const std::uint64_t previous) noexcept
    {
        const std::uint64_t call = gNonceCalls.fetch_add(1U, std::memory_order_relaxed);
        const auto clock = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&gNonceCalls));
        std::uint64_t nonce = mix(randomBits());
        nonce ^= mix(clock ^ (call << 48U));
        nonce ^= mix(processIdentity().processId ^ (address << 16U));
        while ((nonce == 0U) || (nonce == previous))
        {
            nonce = mix(nonce + 1U);
        }
        return nonce;
    }

    std::array<char, NonceHexDigits + 1U> nonceHex(const std::uint64_t nonce) noexcept
    {
        constexpr char digits[] = "0123456789abcdef";
        std::array<char, NonceHexDigits + 1U> text{};
        for (std::size_t index = 0U; index < NonceHexDigits; ++index)
        {
            const auto shift = static_cast<unsigned int>((NonceHexDigits - 1U - index) * 4U);
            text[index] = digits[(nonce >> shift) & 0xFU];
        }
        text[NonceHexDigits] = '\0';
        return text;
    }

    ObjectName listenerObjectName(const char* const endpoint)
    {
        validateEndpoint(endpoint);
        ObjectName name{};
        const bool appended = name.append(endpoint) && name.append(".l");
        checkBuiltName(name, appended, endpoint);
        return name;
    }

    ObjectName listenerWordName(const char* const endpoint, const std::uint64_t nonce)
    {
        return nonceName(endpoint, nonce, "l", false, 0U);
    }

    ObjectName controlBlockName(const char* const endpoint, const std::uint64_t nonce, const std::uint32_t connectionId)
    {
        return nonceName(endpoint, nonce, "k", true, connectionId);
    }

    ObjectName linkName(const char* const endpoint, const std::uint64_t nonce, const LinkKind kind,
                        const std::uint32_t linkSerial)
    {
        return nonceName(endpoint, nonce, (kind == LinkKind::Call) ? "c" : "b", true, linkSerial);
    }

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
