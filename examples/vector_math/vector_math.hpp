// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// \brief Public API used identically by the local and remote vector-math examples.

#pragma once

#include <cstddef>
#include <cstdint>

namespace vector_math
{
    struct VectorFileOpaque;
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

    void initialize(const ClientConfig& config);

    /// Releases local/client state. In remote mode this does not stop the server process.
    void shutdown() noexcept;

    /// Example/test harness helper for stopping the remote demo server.
    /// It is a no-op in local mode and is not part of ordinary client teardown.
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

    std::size_t visit_ranges_until(VectorFile file, std::size_t chunkSize, OnRange visitor);
    std::size_t find_first(VectorFile file, Predicate predicate);
    VectorMetadata get_metadata(VectorFile file);
    int compare_ranges(VectorFile left, std::size_t leftOffset, VectorFile right, std::size_t rightOffset,
                       std::size_t count);
} // namespace vector_math
