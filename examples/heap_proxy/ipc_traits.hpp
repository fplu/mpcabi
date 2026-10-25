// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#pragma once

#include "common.h"

#include <cstddef>
#include <cstring>
#include <limits>
#include <mpcabi/rpc.hpp>

namespace mpcabi::rpc
{
    //! [stack-string]
    // A HeapProxyStackString travels as its bytes and a terminator of its own; the receiver checks that the size it
    // reads matches the bytes that arrived.
    template <>
    struct IpcTypeTraits<HeapProxyStackString>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const HeapProxyStackString& value)
            {
                if ((value.data == nullptr) || (value.size == (std::numeric_limits<std::size_t>::max)()))
                {
                    throw StackError{LastErrorCode::InvalidArgument, "a stack string needs data and a size below "
                                                                     "SIZE_MAX"};
                }
                const RemoteStackAddress<char> text = writer.pushUninitialized<char>(value.size + 1U);
                char* const bytes = writer.pointer(text);
                std::memcpy(bytes, value.data, value.size);
                bytes[value.size] = '\0';
                writer.write(text);
                writer.write(value.size);
            }

            static HeapProxyStackString readArgument(CallReader& reader)
            {
                const auto text = reader.read<RemoteStackAddress<char>>();
                const auto size = reader.read<std::size_t>();
                if ((text.count() == 0U) || (size != text.count() - 1U))
                {
                    throw StackError{LastErrorCode::InvalidArgument, "the size of a stack string differs from its "
                                                                     "bytes"};
                }
                const char* const data = reader.pointer(text);
                if (data[size] != '\0')
                {
                    throw StackError{LastErrorCode::InvalidArgument, "a stack string has no terminator"};
                }
                return HeapProxyStackString{data, size};
            }
        };
    };
    //! [stack-string]
} // namespace mpcabi::rpc
