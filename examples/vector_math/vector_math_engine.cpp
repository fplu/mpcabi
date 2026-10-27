// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include "vector_math_engine.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

namespace vector_math
{
    struct VectorFileOpaque final
    {
        std::size_t width = 0U;
        std::size_t height = 0U;
        std::vector<std::uint32_t> values{};
    };
} // namespace vector_math

namespace vector_math::engine
{
    namespace
    {
        enum class AllocationMode
        {
            Local,
            SharedHeap
        };

        AllocationMode gAllocationMode = AllocationMode::Local;
        mpcabi::heap::ServerHeap* gServerHeap = nullptr;

        void check_file(const VectorFile file)
        {
            if (file == nullptr)
            {
                throw std::invalid_argument{"vector file handle is null"};
            }
        }

        void check_range(const VectorFile file, const std::size_t offset, const std::size_t count)
        {
            check_file(file);
            if ((offset > file->values.size()) || (count > (file->values.size() - offset)))
            {
                throw std::out_of_range{"vector range is out of bounds"};
            }
        }

        std::uint32_t alpha_value(const std::size_t row, const std::size_t column) noexcept
        {
            return static_cast<std::uint32_t>((row * 100U) + column);
        }

        std::uint32_t beta_value(const std::size_t index) noexcept
        {
            return static_cast<std::uint32_t>(10U + (index * 3U));
        }

        VectorFile make_alpha()
        {
            auto* const file = new VectorFileOpaque{};
            file->width = 4U;
            file->height = 4U;
            file->values.reserve(file->width * file->height);
            for (std::size_t row = 0U; row < file->height; ++row)
            {
                for (std::size_t column = 0U; column < file->width; ++column)
                {
                    file->values.push_back(alpha_value(row, column));
                }
            }
            return file;
        }

        VectorFile make_beta()
        {
            auto* const file = new VectorFileOpaque{};
            file->width = 4U;
            file->height = 4U;
            file->values.reserve(file->width * file->height);
            for (std::size_t index = 0U; index < (file->width * file->height); ++index)
            {
                file->values.push_back(beta_value(index));
            }
            return file;
        }

        //! [allocate-range]
        std::uint32_t* allocate_range(const std::size_t count)
        {
            if (count == 0U)
            {
                return nullptr;
            }
            if (gAllocationMode == AllocationMode::SharedHeap)
            {
                if (gServerHeap == nullptr)
                {
                    throw std::runtime_error{"shared heap is not initialized"};
                }
                // malloc returns null instead of throwing when the heap has no room.
                void* const memory = gServerHeap->malloc(sizeof(std::uint32_t) * count);
                if (memory == nullptr)
                {
                    throw std::bad_alloc{};
                }
                return static_cast<std::uint32_t*>(memory);
            }
            return new std::uint32_t[count];
        }
        //! [allocate-range]

        void release_range(const std::uint32_t* const values) noexcept
        {
            if (values == nullptr)
            {
                return;
            }
            if (gAllocationMode == AllocationMode::SharedHeap)
            {
                if (gServerHeap != nullptr)
                {
                    // free takes a non-const pointer, as std::free does.
                    gServerHeap->free(const_cast<std::uint32_t*>(values));
                }
                return;
            }
            delete[] values;
        }

        std::uint64_t checksum(const std::vector<std::uint32_t>& values) noexcept
        {
            std::uint64_t total = 0U;
            for (const std::uint32_t value : values)
            {
                total += value;
            }
            return total;
        }

        class RangeGuard final
        {
          public:
            explicit RangeGuard(const std::uint32_t* const values) noexcept : values_{values} {}

            ~RangeGuard() noexcept
            {
                release_range(values_);
            }

            RangeGuard(const RangeGuard&) = delete;
            RangeGuard& operator=(const RangeGuard&) = delete;

          private:
            const std::uint32_t* values_;
        };
    } // namespace

    void initialize_local()
    {
        gAllocationMode = AllocationMode::Local;
        gServerHeap = nullptr;
    }

    void initialize_server(mpcabi::heap::ServerHeap& heap)
    {
        gAllocationMode = AllocationMode::SharedHeap;
        gServerHeap = &heap;
    }

    void shutdown() noexcept
    {
        gAllocationMode = AllocationMode::Local;
        gServerHeap = nullptr;
    }

    VectorFile open_vector(const char* const path)
    {
        if (path == nullptr)
        {
            throw std::invalid_argument{"vector path is null"};
        }
        if (std::strcmp(path, "beta.vec2d") == 0)
        {
            return make_beta();
        }
        return make_alpha();
    }

    void close_vector(const VectorFile file) noexcept
    {
        delete file;
    }

    std::size_t length(const VectorFile file)
    {
        check_file(file);
        return file->values.size();
    }

    std::uint32_t get_at(const VectorFile file, const std::size_t index)
    {
        check_range(file, index, 1U);
        return file->values[index];
    }

    const std::uint32_t* load_range(const VectorFile file, const std::size_t offset, const std::size_t count)
    {
        check_range(file, offset, count);
        std::uint32_t* const result = allocate_range(count);
        for (std::size_t index = 0U; index < count; ++index)
        {
            result[index] = file->values[offset + index];
        }
        return result;
    }

    void free_range(const std::uint32_t* const values) noexcept
    {
        release_range(values);
    }

    std::uint64_t sum_buffer(const std::uint32_t* const values, const std::size_t count)
    {
        if ((values == nullptr) && (count != 0U))
        {
            throw std::invalid_argument{"buffer is null"};
        }
        std::uint64_t total = 0U;
        for (std::size_t index = 0U; index < count; ++index)
        {
            total += values[index];
        }
        return total;
    }

    void write_at(const VectorFile file, const std::size_t offset, const std::uint32_t* const values,
                  const std::size_t count)
    {
        check_range(file, offset, count);
        if ((values == nullptr) && (count != 0U))
        {
            throw std::invalid_argument{"buffer is null"};
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            file->values[offset + index] = values[index];
        }
    }

    std::size_t copy_range_to_buffer(const VectorFile file, const std::size_t offset, std::uint32_t* const values,
                                     const std::size_t count)
    {
        check_range(file, offset, count);
        if ((values == nullptr) && (count != 0U))
        {
            throw std::invalid_argument{"buffer is null"};
        }
        for (std::size_t index = 0U; index < count; ++index)
        {
            values[index] = file->values[offset + index];
        }
        return count;
    }

    std::size_t visit_ranges_until(const VectorFile file, const std::size_t chunkSize, const OnRange visitor)
    {
        check_file(file);
        if ((chunkSize == 0U) || (visitor == nullptr))
        {
            throw std::invalid_argument{"invalid range visitor"};
        }
        std::size_t visited = 0U;
        while (visited < file->values.size())
        {
            const std::size_t count = std::min(chunkSize, file->values.size() - visited);
            const std::uint32_t* const range = vector_math::engine::load_range(file, visited, count);
            const RangeGuard rangeGuard{range};
            const int keepGoing = visitor(range, count);
            visited += count;
            if (keepGoing == 0)
            {
                break;
            }
        }
        return visited;
    }

    std::size_t find_first(const VectorFile file, const Predicate predicate)
    {
        check_file(file);
        if (predicate == nullptr)
        {
            throw std::invalid_argument{"predicate is null"};
        }
        for (std::size_t index = 0U; index < file->values.size(); ++index)
        {
            if (predicate(file->values[index]) != 0)
            {
                return index;
            }
        }
        return std::numeric_limits<std::size_t>::max();
    }

    VectorMetadata get_metadata(const VectorFile file)
    {
        check_file(file);
        VectorMetadata metadata{};
        metadata.width = file->width;
        metadata.height = file->height;
        metadata.length = file->values.size();
        if (!file->values.empty())
        {
            const auto minmax = std::minmax_element(file->values.begin(), file->values.end());
            metadata.minValue = *minmax.first;
            metadata.maxValue = *minmax.second;
        }
        metadata.checksum = checksum(file->values);
        return metadata;
    }

    int compare_ranges(const VectorFile left, const std::size_t leftOffset, const VectorFile right,
                       const std::size_t rightOffset, const std::size_t count)
    {
        check_range(left, leftOffset, count);
        check_range(right, rightOffset, count);
        for (std::size_t index = 0U; index < count; ++index)
        {
            const std::uint32_t leftValue = left->values[leftOffset + index];
            const std::uint32_t rightValue = right->values[rightOffset + index];
            if (leftValue < rightValue)
            {
                return -1;
            }
            if (leftValue > rightValue)
            {
                return 1;
            }
        }
        return 0;
    }
} // namespace vector_math::engine
