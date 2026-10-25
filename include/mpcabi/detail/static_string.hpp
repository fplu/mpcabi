// Copyright (c) fplu
// SPDX-License-Identifier: MIT

/// \file
/// A fixed-capacity string that never allocates.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mpcabi/config.hpp>

namespace mpcabi::detail
{
    MPCABI_BEGIN_NAMESPACE

    /// Fixed-capacity null-terminated string with no dynamic allocation.
    ///
    /// Appends that do not fit are cut and set truncated(). Diagnostics may accept that; object-name builders check
    /// truncated() and fail instead of using a cut name.
    template <std::size_t Capacity>
    class StaticString final
    {
      public:
        /// Creates an empty string.
        StaticString() noexcept : storage_{}, size_{0U}, truncated_{false}
        {
            storage_[0U] = '\0';
        }

        /// Creates a string from a null-terminated C string, truncating if needed.
        explicit StaticString(const char* const text) noexcept : StaticString{}
        {
            append(text);
        }

        /// Clears the string content and the truncation flag.
        void clear() noexcept
        {
            size_ = 0U;
            truncated_ = false;
            storage_[0U] = '\0';
        }

        /// Appends `text`; null appends nothing.
        void append(const char* const text) noexcept
        {
            if (text == nullptr)
            {
                return;
            }
            std::size_t index = 0U;
            while ((text[index] != '\0') && ((size_ + 1U) < Capacity))
            {
                storage_[size_] = text[index];
                ++size_;
                ++index;
            }
            if (text[index] != '\0')
            {
                truncated_ = true;
            }
            storage_[size_] = '\0';
        }

        /// Appends one character when capacity remains.
        void appendChar(const char value) noexcept
        {
            if ((size_ + 1U) < Capacity)
            {
                storage_[size_] = value;
                ++size_;
                storage_[size_] = '\0';
            }
            else
            {
                truncated_ = true;
            }
        }

        /// Appends an unsigned integer in base 10.
        void appendUnsigned(std::uint64_t value) noexcept
        {
            std::array<char, 32U> digits{};
            std::size_t count = 0U;
            do
            {
                digits[count] = static_cast<char>('0' + (value % 10U));
                value /= 10U;
                ++count;
            } while ((value != 0U) && (count < digits.size()));

            while (count > 0U)
            {
                --count;
                appendChar(digits[count]);
            }
        }

        /// Reports whether `token` occurs in the string; false for a null or empty token.
        bool contains(const char* const token) const noexcept
        {
            if ((token == nullptr) || (token[0U] == '\0'))
            {
                return false;
            }
            for (std::size_t start = 0U; start < size_; ++start)
            {
                std::size_t index = 0U;
                while (((start + index) < size_) && (token[index] != '\0') && (storage_[start + index] == token[index]))
                {
                    ++index;
                }
                if (token[index] == '\0')
                {
                    return true;
                }
            }
            return false;
        }

        const char* c_str() const noexcept
        {
            return storage_.data();
        }

        /// Returns mutable storage for OS APIs that write names.
        char* data() noexcept
        {
            return storage_.data();
        }

        const char* data() const noexcept
        {
            return storage_.data();
        }

        /// Characters, without the terminator.
        std::size_t size() const noexcept
        {
            return size_;
        }

        /// Characters it holds, with the terminator.
        constexpr std::size_t capacity() const noexcept
        {
            return Capacity;
        }

        /// True when an append since construction or the last clear() did not fit.
        bool truncated() const noexcept
        {
            return truncated_;
        }

      private:
        /// Inline null-terminated storage.
        std::array<char, Capacity> storage_;

        std::size_t size_;

        bool truncated_;
    };

    MPCABI_END_NAMESPACE
} // namespace mpcabi::detail
