// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The wire API of the remote vector_math: the functions that server.cpp binds and vector_math_remote.cpp calls, what
// they return, and how their arguments travel.

#pragma once

#include "vector_math.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mpcabi/rpc.hpp>

namespace vector_math::wire
{
    //! [status]
    /// What each wire function returns: the server turns the engine's exceptions into statuses, and the client throws
    /// the same types again.
    enum class Status : std::int32_t
    {
        Ok = 0,
        OutOfRange = 1,      ///< std::out_of_range
        InvalidArgument = 2, ///< std::invalid_argument, also for a file that the caller's connection did not open
        Failed = 3,          ///< another exception
        CallFailed = 4       ///< the call failed, as lastErrorCode() says (CallbackPolicy below)
    };
    //! [status]

    /// The server's id of an open file: never 0, never reused while the server runs.
    using FileId = std::uint64_t;

    //! [buffers]
    /// A C string that travels in the call; the server gets it there, its terminator checked.
    struct Text final
    {
        const char* data;
    };

    /// `count` values that travel in the call.
    template <typename T>
    struct In final
    {
        const T* data;
        std::size_t count;
    };

    /// `count` values that travel in the call and back: once the call returned, mpcabi copies them, as the server left
    /// them, to `data`.
    template <typename T>
    struct Out final
    {
        T* data;
        std::size_t count;
    };
    //! [buffers]

    using OpenVector = Status (*)(Text path, Out<FileId> file) noexcept;
    using CloseVector = Status (*)(FileId file) noexcept;
    using Length = Status (*)(FileId file, Out<std::size_t> length) noexcept;
    using GetAt = Status (*)(FileId file, std::size_t index, Out<std::uint32_t> value) noexcept;
    using LoadRange = Status (*)(FileId file, std::size_t offset, std::size_t count,
                                 Out<const std::uint32_t*> range) noexcept;
    using SumBuffer = Status (*)(In<std::uint32_t> values, Out<std::uint64_t> sum) noexcept;
    using WriteAt = Status (*)(FileId file, std::size_t offset, In<std::uint32_t> values) noexcept;
    using CopyRangeToBuffer = Status (*)(FileId file, std::size_t offset, Out<std::uint32_t> values) noexcept;
    using VisitRangesUntil = Status (*)(FileId file, std::size_t chunkSize, OnRange visitor,
                                        Out<std::size_t> visited) noexcept;
    using FindFirst = Status (*)(FileId file, Predicate predicate, Out<std::size_t> index) noexcept;
    using GetMetadata = Status (*)(FileId file, Out<VectorMetadata> metadata) noexcept;
    using CompareRanges = Status (*)(FileId left, std::size_t leftOffset, FileId right, std::size_t rightOffset,
                                     std::size_t count, Out<int> order) noexcept;
    using Stop = Status (*)() noexcept;
} // namespace vector_math::wire

namespace mpcabi::rpc
{
    //! [policy]
    // A failed call through a wire function pointer returns CallFailed instead of throwing.
    template <typename... TParameters>
    struct CallbackPolicy<vector_math::wire::Status (*)(TParameters...) noexcept>
    {
        static vector_math::wire::Status onFailure(LastErrorCode /*code*/, const char* /*message*/) noexcept
        {
            return vector_math::wire::Status::CallFailed;
        }
    };
    //! [policy]

    template <>
    struct IpcTypeTraits<vector_math::wire::Text>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const vector_math::wire::Text& text)
            {
                if (text.data == nullptr)
                {
                    throw StackError{LastErrorCode::InvalidArgument, "the text is null"};
                }
                writer.write(writer.pushArray(text.data, std::strlen(text.data) + 1U));
            }

            static vector_math::wire::Text readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<char>>();
                if (address.count() == 0U)
                {
                    throw StackError{LastErrorCode::InvalidArgument, "the text is empty"};
                }
                const char* const data = reader.pointer(address);
                if (data[address.count() - 1U] != '\0')
                {
                    throw StackError{LastErrorCode::InvalidArgument, "the text has no terminator"};
                }
                return vector_math::wire::Text{data};
            }
        };
    };

    template <typename T>
    struct IpcTypeTraits<vector_math::wire::In<T>>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const vector_math::wire::In<T>& values)
            {
                writer.write(writer.pushArray(values.data, values.count));
            }

            static vector_math::wire::In<T> readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<T>>();
                return vector_math::wire::In<T>{reader.pointer(address), address.count()};
            }
        };
    };

    //! [out-traits]
    template <typename T>
    struct IpcTypeTraits<vector_math::wire::Out<T>>
    {
        static constexpr TransferKind Kind = TransferKind::Custom;

        struct Adapter final
        {
            static void writeArgument(CallWriter& writer, const vector_math::wire::Out<T>& values)
            {
                const RemoteStackAddress<T> address = writer.pushArray(values.data, values.count);
                writer.copyBackOnReturn(values.data, address);
                writer.write(address);
            }

            // pointer() checks that the values lie in the data of the call.
            static vector_math::wire::Out<T> readArgument(CallReader& reader)
            {
                const auto address = reader.read<RemoteStackAddress<T>>();
                return vector_math::wire::Out<T>{reader.pointer(address), address.count()};
            }
        };
    };
    //! [out-traits]
} // namespace mpcabi::rpc
