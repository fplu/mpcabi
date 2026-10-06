#pragma once

#include "common.h"

#include <cstddef>
#include <mpcabi/rpc.hpp>

namespace mpcabi
{

    template <>
    struct IpcTypeTraits<ReadmeStackString>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter
        {
            static void writeArgument(CallWriter& writer, const ReadmeStackString& value)
            {
                const RemoteStackAddress<char> text = writer.push(value.data, value.size + 1U);
                writer.write(text);
                writer.write(value.size);
            }

            static ReadmeStackString readArgument(CallReader& reader)
            {
                const RemoteStackAddress<char> text = reader.read<RemoteStackAddress<char>>();
                const std::size_t size = reader.read<std::size_t>();
                return ReadmeStackString{reader.pointer(text), size};
            }
        };
    };

} // namespace mpcabi
