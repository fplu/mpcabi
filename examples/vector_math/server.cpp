// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "vector_math_engine.hpp"
#include "vector_math_rpc_traits.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mpcabi/heap.hpp>
#include <mpcabi/rpc.hpp>
#include <thread>

namespace
{
    using Rpc = mpcabi::Rpc;

    constexpr std::size_t HeapReservedBytes = 1U << 20U;
    constexpr std::size_t HeapSegmentBytes = 64U << 10U;
    constexpr std::size_t HeapMaxSegments = 16U;

    std::atomic<bool> gStopRequested{false};

    using WireOpenVector = vector_math::VectorFile (*)(mpcabi::RemoteStackAddress<char>);
    using WireWriteAt = void (*)(vector_math::VectorFile, std::size_t, mpcabi::RemoteStackAddress<std::uint32_t>);
    using WireSumBuffer = std::uint64_t (*)(mpcabi::RemoteStackAddress<std::uint32_t>);
    using WireCopyRangeToBuffer = std::size_t (*)(vector_math::VectorFile, std::size_t,
                                                  mpcabi::RemoteStackAddress<std::uint32_t>);

    extern "C" vector_math::VectorFile open_vector_wire(const mpcabi::RemoteStackAddress<char> path)
    {
        return vector_math::engine::open_vector(mpcabi::currentStackPointer(path));
    }

    extern "C" void close_vector_wire(const vector_math::VectorFile file) noexcept
    {
        vector_math::engine::close_vector(file);
    }

    extern "C" std::size_t length_wire(const vector_math::VectorFile file)
    {
        return vector_math::engine::length(file);
    }

    extern "C" std::uint32_t get_at_wire(const vector_math::VectorFile file, const std::size_t index)
    {
        return vector_math::engine::get_at(file, index);
    }

    extern "C" const std::uint32_t* load_range_wire(const vector_math::VectorFile file, const std::size_t offset,
                                                     const std::size_t count)
    {
        return vector_math::engine::load_range(file, offset, count);
    }

    extern "C" void free_range_wire(const std::uint32_t* const values) noexcept
    {
        vector_math::engine::free_range(values);
    }

    extern "C" std::uint64_t sum_buffer_wire(const mpcabi::RemoteStackAddress<std::uint32_t> values)
    {
        return vector_math::engine::sum_buffer(mpcabi::currentStackPointer(values), values.count());
    }

    extern "C" void write_at_wire(const vector_math::VectorFile file, const std::size_t offset,
                                   const mpcabi::RemoteStackAddress<std::uint32_t> values)
    {
        vector_math::engine::write_at(file, offset, mpcabi::currentStackPointer(values), values.count());
    }

    extern "C" std::size_t copy_range_to_buffer_wire(const vector_math::VectorFile file, const std::size_t offset,
                                                      const mpcabi::RemoteStackAddress<std::uint32_t> values)
    {
        return vector_math::engine::copy_range_to_buffer(file, offset, mpcabi::currentStackPointer(values),
                                                         values.count());
    }

    extern "C" std::size_t visit_ranges_until_wire(const vector_math::VectorFile file, const std::size_t chunkSize,
                                                    const vector_math::OnRange visitor)
    {
        return vector_math::engine::visit_ranges_until(file, chunkSize, visitor);
    }

    extern "C" std::size_t find_first_wire(const vector_math::VectorFile file,
                                            const vector_math::Predicate predicate)
    {
        return vector_math::engine::find_first(file, predicate);
    }

    extern "C" vector_math::VectorMetadata get_metadata_wire(const vector_math::VectorFile file)
    {
        return vector_math::engine::get_metadata(file);
    }

    extern "C" int compare_ranges_wire(const vector_math::VectorFile left, const std::size_t leftOffset,
                                        const vector_math::VectorFile right, const std::size_t rightOffset,
                                        const std::size_t count)
    {
        return vector_math::engine::compare_ranges(left, leftOffset, right, rightOffset, count);
    }

    extern "C" void shutdown_wire() noexcept
    {
        gStopRequested.store(true, std::memory_order_release);
    }

    int wait_until_stopped(Rpc::Server& server)
    {
        while (!gStopRequested.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        server.requestStop();
        return EXIT_SUCCESS;
    }
} // namespace

int main(const int argc, char** const argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: mpcabi_vector_math_remote_server <endpoint> <heap-name>\n");
        return EXIT_FAILURE;
    }

    try
    {
        mpcabi::heap::ServerHeap heap{argv[2], HeapReservedBytes, HeapSegmentBytes, HeapMaxSegments};
        vector_math::engine::initialize_server(heap);

        Rpc::FunctionCollection functions{mpcabi::UseTypes<vector_math::VectorFile, const std::uint32_t*>{}};
        functions.bind<WireOpenVector>("open_vector", &open_vector_wire);
        functions.bind("close_vector", &close_vector_wire);
        functions.bind("length", &length_wire);
        functions.bind("get_at", &get_at_wire);
        functions.bind("load_range", &load_range_wire);
        functions.bind("free_range", &free_range_wire);
        functions.bind<WireSumBuffer>("sum_buffer", &sum_buffer_wire);
        functions.bind<WireWriteAt>("write_at", &write_at_wire);
        functions.bind<WireCopyRangeToBuffer>("copy_range_to_buffer", &copy_range_to_buffer_wire);
        functions.bind("visit_ranges_until", &visit_ranges_until_wire);
        functions.bind("find_first", &find_first_wire);
        functions.bind("get_metadata", &get_metadata_wire);
        functions.bind("compare_ranges", &compare_ranges_wire);
        functions.bind("shutdown", &shutdown_wire);

        mpcabi::CallbackStubs callbacks{mpcabi::CallbackStubSet<vector_math::OnRange, 4U>{"vector_math.OnRange"},
                                        mpcabi::CallbackStubSet<vector_math::Predicate, 4U>{
                                            "vector_math.Predicate"}};
        Rpc::Server server{argv[1], functions, callbacks};
        const int result = wait_until_stopped(server);
        vector_math::engine::shutdown();
        return result;
    }
    catch (const std::exception& exception)
    {
        std::fprintf(stderr, "vector math server failed: %s\n", exception.what());
        return EXIT_FAILURE;
    }
}
