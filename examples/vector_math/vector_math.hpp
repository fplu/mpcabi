// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The vector_math API, the same with the local and the remote implementation: files of 32-bit values to read, write
// and visit with callbacks. The functions throw std::invalid_argument and std::out_of_range in both modes; remote mode
// adds mpcabi::rpc::RpcError for a call that fails in transit.

#pragma once

#include <cstddef>
#include <cstdint>

namespace vector_math
{
    struct VectorFileOpaque;

    /// An open file. Remote mode keeps the server's id of the file in its bits.
    using VectorFile = VectorFileOpaque*;

    using OnRange = int (*)(const std::uint32_t* values, std::size_t count);
    using Predicate = int (*)(std::uint32_t value);

    struct VectorMetadata final
    {
        std::size_t width;
        std::size_t height;
        std::size_t length;
        std::uint32_t minValue;
        std::uint32_t maxValue;
        std::uint64_t checksum;
    };

    struct ClientConfig final
    {
        const char* endpoint;
        const char* heapName;
        OnRange onRange;
        Predicate predicate;
    };

    //! [lifetime]
    /// Remote mode opens the server's heap config.heapName, connects to the server of config.endpoint and registers
    /// config.onRange and config.predicate, the only callbacks that visit_ranges_until() and find_first() then take.
    void initialize(const ClientConfig& config);

    /// Required once you are done, before main() returns: remote mode closes its connection here, never in a static
    /// destructor. Neither initialize() nor shutdown() may run while another function of this API runs.
    void shutdown() noexcept;
    //! [lifetime]

    /// Stops the remote server; does nothing in local mode.
    void request_server_shutdown() noexcept;

    VectorFile open_vector(const char* path);
    void close_vector(VectorFile file) noexcept;
    std::size_t length(VectorFile file);
    std::uint32_t get_at(VectorFile file, std::size_t index);

    /// The returned range is owned by the vector API and must be released with free_range().
    const std::uint32_t* load_range(VectorFile file, std::size_t offset, std::size_t count);
    void free_range(const std::uint32_t* values) noexcept;

    std::uint64_t sum_buffer(const std::uint32_t* values, std::size_t count);
    void write_at(VectorFile file, std::size_t offset, const std::uint32_t* values, std::size_t count);
    std::size_t copy_range_to_buffer(VectorFile file, std::size_t offset, std::uint32_t* values, std::size_t count);

    /// Rethrows what `visitor` threw once the visit stopped.
    std::size_t visit_ranges_until(VectorFile file, std::size_t chunkSize, OnRange visitor);

    /// Rethrows what `predicate` threw once the search stopped.
    std::size_t find_first(VectorFile file, Predicate predicate);

    VectorMetadata get_metadata(VectorFile file);
    int compare_ranges(VectorFile left, std::size_t leftOffset, VectorFile right, std::size_t rightOffset,
                       std::size_t count);
} // namespace vector_math
