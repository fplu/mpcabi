// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "vector_math.hpp"

#include "vector_math_rpc_traits.hpp"

#include <cstring>
#include <limits>
#include <memory>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <stdexcept>
#include <string>

namespace vector_math
{
    namespace
    {
        using Rpc = mpcabi::Rpc;

        using CloseVector = void (*)(VectorFile);
        using Length = std::size_t (*)(VectorFile);
        using GetAt = std::uint32_t (*)(VectorFile, std::size_t);
        using LoadRange = const std::uint32_t* (*)(VectorFile, std::size_t, std::size_t);
        using FreeRange = void (*)(const std::uint32_t*);
        using VisitRangesUntil = std::size_t (*)(VectorFile, std::size_t, OnRange);
        using FindFirst = std::size_t (*)(VectorFile, Predicate);
        using GetMetadata = VectorMetadata (*)(VectorFile);
        using CompareRanges = int (*)(VectorFile, std::size_t, VectorFile, std::size_t, std::size_t);
        using RequestServerShutdown = void (*)(void);

        std::unique_ptr<Rpc::Remote> gRemote{};
        std::unique_ptr<mpcabi::heap::ClientHeap> gHeap{};
        CloseVector gCloseVector = nullptr;
        Length gLength = nullptr;
        GetAt gGetAt = nullptr;
        LoadRange gLoadRange = nullptr;
        FreeRange gFreeRange = nullptr;
        VisitRangesUntil gVisitRangesUntil = nullptr;
        FindFirst gFindFirst = nullptr;
        GetMetadata gGetMetadata = nullptr;
        CompareRanges gCompareRanges = nullptr;
        RequestServerShutdown gRequestServerShutdown = nullptr;
        OnRange gOnRange = nullptr;
        Predicate gPredicate = nullptr;
        mpcabi::RemoteCallbackGuard<OnRange> gOnRangeGuard{};
        mpcabi::RemoteCallbackGuard<Predicate> gPredicateGuard{};


        bool try_uint32_byte_count(const std::size_t count, std::size_t& byteCount) noexcept
        {
            if (count > (std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t)))
            {
                return false;
            }
            byteCount = sizeof(std::uint32_t) * count;
            return true;
        }

        std::size_t uint32_byte_count(const std::size_t count)
        {
            std::size_t byteCount = 0U;
            if (!try_uint32_byte_count(count, byteCount))
            {
                throw std::overflow_error{"uint32 buffer byte count overflows"};
            }
            return byteCount;
        }

        Rpc::Remote& remote()
        {
            if (gRemote == nullptr)
            {
                throw std::runtime_error{"vector remote API is not initialized"};
            }
            return *gRemote;
        }

        template <typename TFunction>
        TFunction require_bound(TFunction function, const char* const name)
        {
            if (function == nullptr)
            {
                throw std::runtime_error{std::string{"vector remote function is not bound: "} + name};
            }
            return function;
        }

        void require_registered_callback(const OnRange visitor)
        {
            if (visitor == nullptr)
            {
                throw std::invalid_argument{"range visitor is null"};
            }
            if (visitor != gOnRange)
            {
                throw std::invalid_argument{"range visitor was not registered during initialize"};
            }
        }

        void require_registered_callback(const Predicate predicate)
        {
            if (predicate == nullptr)
            {
                throw std::invalid_argument{"predicate is null"};
            }
            if (predicate != gPredicate)
            {
                throw std::invalid_argument{"predicate was not registered during initialize"};
            }
        }

        void clear() noexcept
        {
            gOnRangeGuard.reset();
            gPredicateGuard.reset();
            gOnRange = nullptr;
            gPredicate = nullptr;
            gCloseVector = nullptr;
            gLength = nullptr;
            gGetAt = nullptr;
            gLoadRange = nullptr;
            gFreeRange = nullptr;
            gVisitRangesUntil = nullptr;
            gFindFirst = nullptr;
            gGetMetadata = nullptr;
            gCompareRanges = nullptr;
            gRequestServerShutdown = nullptr;
            gRemote.reset();
            gHeap.reset();
        }

        void bind_functions()
        {
            gCloseVector = remote().get<CloseVector>("close_vector");
            gLength = remote().get<Length>("length");
            gGetAt = remote().get<GetAt>("get_at");
            gLoadRange = remote().get<LoadRange>("load_range");
            gFreeRange = remote().get<FreeRange>("free_range");
            gVisitRangesUntil = remote().get<VisitRangesUntil>("visit_ranges_until");
            gFindFirst = remote().get<FindFirst>("find_first");
            gGetMetadata = remote().get<GetMetadata>("get_metadata");
            gCompareRanges = remote().get<CompareRanges>("compare_ranges");
            gRequestServerShutdown = remote().get<RequestServerShutdown>("shutdown");
        }

        void register_callbacks(const ClientConfig& config)
        {
            if (config.onRange != nullptr)
            {
                gOnRange = config.onRange;
                gOnRangeGuard = remote().registerCallbackWithGuard(
                    "vector_math.OnRange",
                    config.onRange,
                    [](mpcabi::CallbackCall& call, const std::uint32_t* const values,
                       const std::size_t count) noexcept -> int
                    {
                        try
                        {
                            std::size_t byteCount = 0U;
                            if (!try_uint32_byte_count(count, byteCount))
                            {
                                return 0;
                            }
                            const OnRange onRange = gOnRange;
                            if (onRange == nullptr)
                            {
                                return 0;
                            }
                            const mpcabi::ByteView view = call.resolveBuffer(values, byteCount);
                            const auto* const resolved = reinterpret_cast<const std::uint32_t*>(view.data);
                            return onRange(resolved, count);
                        }
                        catch (...)
                        {
                            return 0;
                        }
                    });
            }
            if (config.predicate != nullptr)
            {
                gPredicate = config.predicate;
                gPredicateGuard = remote().registerCallbackWithGuard(
                    "vector_math.Predicate",
                    config.predicate,
                    [](mpcabi::CallbackCall& call, const std::uint32_t value) noexcept -> int
                    {
                        static_cast<void>(call);
                        try
                        {
                            const Predicate predicate = gPredicate;
                            if (predicate == nullptr)
                            {
                                return 0;
                            }
                            return predicate(value);
                        }
                        catch (...)
                        {
                            return 0;
                        }
                    });
            }
        }
    } // namespace

    void initialize(const ClientConfig& config)
    {
        if ((config.endpoint == nullptr) || (config.heapName == nullptr))
        {
            throw std::invalid_argument{"remote vector config is incomplete"};
        }
        clear();
        try
        {
            gHeap = std::make_unique<mpcabi::heap::ClientHeap>(config.heapName);
            gRemote = std::make_unique<Rpc::Remote>(Rpc::connect(config.endpoint, mpcabi::UseTypes<>{}));
            bind_functions();
            register_callbacks(config);
        }
        catch (...)
        {
            clear();
            throw;
        }
    }

    void shutdown() noexcept
    {
        clear();
    }

    void request_server_shutdown() noexcept
    {
        try
        {
            if (gRequestServerShutdown != nullptr)
            {
                gRequestServerShutdown();
            }
        }
        catch (...)
        {
        }
    }

    VectorFile open_vector(const char* const path)
    {
        if (path == nullptr)
        {
            throw std::invalid_argument{"vector path is null"};
        }
        mpcabi::ManualCall<VectorFile> call{remote().runtime(), "open_vector"};
        const mpcabi::RemoteStackAddress<char> remotePath = call.push(path, std::strlen(path) + 1U);
        return call.invoke(remotePath);
    }

    void close_vector(const VectorFile file) noexcept
    {
        try
        {
            if (gCloseVector != nullptr)
            {
                gCloseVector(file);
            }
        }
        catch (...)
        {
        }
    }

    std::size_t length(const VectorFile file)
    {
        return require_bound(gLength, "length")(file);
    }

    std::uint32_t get_at(const VectorFile file, const std::size_t index)
    {
        return require_bound(gGetAt, "get_at")(file, index);
    }

    const std::uint32_t* load_range(const VectorFile file, const std::size_t offset, const std::size_t count)
    {
        return require_bound(gLoadRange, "load_range")(file, offset, count);
    }

    void free_range(const std::uint32_t* const values) noexcept
    {
        try
        {
            if (gFreeRange != nullptr)
            {
                gFreeRange(values);
            }
        }
        catch (...)
        {
        }
    }

    std::uint64_t sum_buffer(const std::uint32_t* const values, const std::size_t count)
    {
        mpcabi::ManualCall<std::uint64_t> call{remote().runtime(), "sum_buffer"};
        const mpcabi::RemoteStackAddress<std::uint32_t> remoteValues = call.push(values, count);
        return call.invoke(remoteValues);
    }

    void write_at(const VectorFile file, const std::size_t offset, const std::uint32_t* const values,
                  const std::size_t count)
    {
        mpcabi::ManualCall<void> call{remote().runtime(), "write_at"};
        const mpcabi::RemoteStackAddress<std::uint32_t> remoteValues = call.push(values, count);
        call.invoke(file, offset, remoteValues);
    }

    std::size_t copy_range_to_buffer(const VectorFile file, const std::size_t offset, std::uint32_t* const values,
                                     const std::size_t count)
    {
        mpcabi::ManualCall<std::size_t> call{remote().runtime(), "copy_range_to_buffer"};
        const mpcabi::RemoteStackAddress<std::uint32_t> remoteValues = call.pushUninitialized<std::uint32_t>(count);
        const mpcabi::StackBlock block{remoteValues.offset(), uint32_byte_count(count)};
        call.writer().copyBackOnReturn(values, block, count);
        return call.invoke(file, offset, remoteValues);
    }

    std::size_t visit_ranges_until(const VectorFile file, const std::size_t chunkSize, const OnRange visitor)
    {
        const VisitRangesUntil function = require_bound(gVisitRangesUntil, "visit_ranges_until");
        require_registered_callback(visitor);
        return function(file, chunkSize, visitor);
    }

    std::size_t find_first(const VectorFile file, const Predicate predicate)
    {
        const FindFirst function = require_bound(gFindFirst, "find_first");
        require_registered_callback(predicate);
        return function(file, predicate);
    }

    VectorMetadata get_metadata(const VectorFile file)
    {
        return require_bound(gGetMetadata, "get_metadata")(file);
    }

    int compare_ranges(const VectorFile left, const std::size_t leftOffset, const VectorFile right,
                       const std::size_t rightOffset, const std::size_t count)
    {
        return require_bound(gCompareRanges, "compare_ranges")(left, leftOffset, right, rightOffset, count);
    }
} // namespace vector_math
