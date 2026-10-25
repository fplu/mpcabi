// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The stacks that carry the arguments and results of a call, and a CallWriter that fills one.

#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <mpcabi/rpc/detail/stack.hpp>
#include <mpcabi/rpc/error.hpp>
#include <mpcabi/rpc/limits.hpp>
#include <mpcabi/rpc/traits.hpp>
#include <type_traits>

namespace
{
    namespace rpc = mpcabi::rpc;
    using mpcabi::rpc::detail::SharedStack;
    using mpcabi::rpc::detail::StackBlock;
    using mpcabi::rpc::detail::StackOffset;
} // namespace

// Nested/reentrant RPC keeps several SharedStack objects alive at once. The wire payload must therefore
// remain out-of-line so platforms with ~1 MiB default thread stacks (notably Windows) do not overflow.
// This is a compile-time layout contract, so keep it as a static assertion rather than a runtime test;
// MSVC correctly diagnoses a runtime assertion over sizeof(...) as constant-conditional code (C4127).
static_assert(sizeof(SharedStack) < 256U,
              "SharedStack must keep its payload out-of-line to protect nested RPC from native stack overflow");

TEST(Stack, WritesAndReadsObjects)
{
    SharedStack stack{128U};
    const StackBlock first = stack.pushObject<int>(42);
    const int value = stack.readObjectAt<int>(first.offset());
    EXPECT_EQ(value, 42);
}

TEST(Stack, DetectsOverflow)
{
    SharedStack stack{8U};
    EXPECT_THROW(static_cast<void>(stack.pushArray<int>(nullptr, 4U)), rpc::StackError);
}

TEST(Stack, RejectsOversizedCapacity)
{
    EXPECT_THROW(SharedStack stack{rpc::MaxStackBytes + 1U}, rpc::StackError);
}

TEST(Stack, RejectsOutOfRangeRead)
{
    SharedStack stack{64U};
    EXPECT_THROW(static_cast<void>(stack.readObjectAt<int>(StackOffset{61U})), rpc::StackError);
}

TEST(Stack, RejectsInvalidUsedByteCount)
{
    SharedStack stack{64U};
    EXPECT_THROW(stack.setUsed(65U), rpc::StackError);
}

TEST(Stack, PushesTypedRemoteAddresses)
{
    SharedStack stack{128U};
    rpc::CallWriter writer{stack, nullptr};
    const int input[3] = {4, 5, 6};
    const rpc::RemoteStackAddress<int> address = writer.pushArray(input, 3U);
    int* const output = writer.pointer(address);
    EXPECT_EQ(address.count(), 3U);
    EXPECT_EQ(output[0], 4);
    EXPECT_EQ(output[1], 5);
    EXPECT_EQ(output[2], 6);
}

TEST(Stack, RejectsMisalignedMutableTypedPointer)
{
    SharedStack stack{64U};
    stack.setUsed(16U);
    EXPECT_THROW(static_cast<void>(stack.unsafePointer<std::uint32_t>(StackOffset{1U}, 1U)), rpc::StackError);
}

TEST(Stack, RejectsMisalignedConstTypedPointer)
{
    SharedStack stack{64U};
    stack.setUsed(16U);
    const SharedStack& constStack = stack;
    EXPECT_THROW(static_cast<void>(constStack.unsafePointer<std::uint32_t>(StackOffset{1U}, 1U)), rpc::StackError);
}

TEST(Stack, RestoresCheckpoint)
{
    SharedStack stack{128U};
    const SharedStack::Checkpoint checkpoint = stack.checkpoint();
    static_cast<void>(stack.pushObject<int>(42));
    stack.restore(checkpoint);
    static_cast<void>(stack.pushUninitializedArray<int>(32U));
}

namespace
{
    struct ConstMemberTrivial final
    {
        int value;
        const int tag;
    };

    struct alignas(32) OverAlignedValue final
    {
        long long values[4];
    };

    struct NoDefaultTrivial final
    {
        int value;

        NoDefaultTrivial() = delete;
        explicit constexpr NoDefaultTrivial(const int input) noexcept : value{input} {}
    };
} // namespace

static_assert(std::is_trivially_copyable<ConstMemberTrivial>::value, "ConstMemberTrivial must stay trivially copyable");
static_assert(!std::is_copy_assignable<ConstMemberTrivial>::value, "ConstMemberTrivial must stay non-copy-assignable");
static_assert(std::is_trivially_copyable<NoDefaultTrivial>::value, "NoDefaultTrivial must stay trivially copyable");
static_assert(!std::is_default_constructible<NoDefaultTrivial>::value,
              "NoDefaultTrivial must stay non-default-constructible");

TEST(Stack, AllowsZeroLengthNullArraysAtCapacityBoundary)
{
    SharedStack stack{16U};
    const StackBlock block = stack.pushArray<int>(nullptr, 0U);
    EXPECT_EQ(block.size(), 0U);
    EXPECT_EQ(block.offset().value(), 16U);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(stack.unsafePointer<int>(StackOffset{16U}, 0U)),
              reinterpret_cast<std::uintptr_t>(stack.data() + 16U));

    const SharedStack& constStack = stack;
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(constStack.unsafePointer<int>(StackOffset{16U}, 0U)),
              reinterpret_cast<std::uintptr_t>(constStack.data() + 16U));
}

TEST(Stack, RejectsNonEmptyNullPublicArrays)
{
    SharedStack stack{64U};
    EXPECT_THROW(static_cast<void>(stack.pushArray<int>(nullptr, 1U)), rpc::StackError);
}

TEST(Stack, ReadsTriviallyCopyableNonDefaultConstructibleValues)
{
    SharedStack stack{64U};
    const NoDefaultTrivial input{123};
    const StackBlock block = stack.pushObject(input);
    const NoDefaultTrivial output = stack.readObjectAt<NoDefaultTrivial>(block.offset());
    EXPECT_EQ(output.value, 123);
}

TEST(Stack, ReportsOnlyActiveSparseExtentsAsUsed)
{
    SharedStack stack{128U};
    EXPECT_EQ(stack.used(), 0U);

    static_cast<void>(stack.pushObject<int>(42));
    EXPECT_EQ(stack.topBytes(), sizeof(int));
    EXPECT_EQ(stack.bottomOffset(), 128U);
    EXPECT_EQ(stack.used(), sizeof(int));

    const char text[4] = {'a', 'b', 'c', '\0'};
    const StackBlock block = stack.pushArray(text, sizeof(text));
    EXPECT_TRUE(block.offset().value() >= stack.topBytes());
    EXPECT_EQ(stack.used(), stack.topBytes() + (stack.capacity() - stack.bottomOffset()));
    EXPECT_TRUE(stack.used() < stack.capacity());
}

TEST(Stack, PreservesHighExtentAfterExplicitExtentLoading)
{
    SharedStack stack{128U};
    const char text[4] = {'a', 'b', 'c', '\0'};
    const StackBlock block = stack.pushArray(text, sizeof(text));

    SharedStack loaded{128U};
    std::memcpy(loaded.data() + block.offset().value(), stack.data() + block.offset().value(), block.size());
    loaded.setExtents(stack.topBytes(), stack.bottomOffset());

    const char* const loadedText = loaded.unsafePointer<char>(block.offset(), sizeof(text));
    EXPECT_EQ(loadedText[0], 'a');
    EXPECT_EQ(loadedText[1], 'b');
    EXPECT_EQ(loadedText[2], 'c');
    EXPECT_EQ(loadedText[3], '\0');
}

TEST(Stack, SupportsOverAlignedObjectsUpToStackLimit)
{
    SharedStack stack{256U};
    const OverAlignedValue value{{1, 2, 3, 4}};
    const StackBlock object = stack.pushObject(value);
    const auto objectAddress =
        reinterpret_cast<std::uintptr_t>(stack.unsafePointer<OverAlignedValue>(object.offset(), 1U));
    EXPECT_EQ(objectAddress % alignof(OverAlignedValue), 0U);

    const OverAlignedValue values[2] = {{{5, 6, 7, 8}}, {{9, 10, 11, 12}}};
    const StackBlock array = stack.pushArray(values, 2U);
    const auto arrayAddress =
        reinterpret_cast<std::uintptr_t>(stack.unsafePointer<OverAlignedValue>(array.offset(), 2U));
    EXPECT_EQ(arrayAddress % alignof(OverAlignedValue), 0U);
}

TEST(Stack, PushRangeCopiesTriviallyCopyableNonAssignableValues)
{
    SharedStack stack{128U};
    rpc::CallWriter writer{stack, nullptr};
    const ConstMemberTrivial values[2] = {{1, 2}, {3, 4}};

    const rpc::RemoteStackAddress<ConstMemberTrivial> address = writer.pushRange(std::begin(values), std::end(values));

    const ConstMemberTrivial first = stack.readObjectAt<ConstMemberTrivial>(StackOffset{address.offset()});
    const StackOffset secondOffset{address.offset() + sizeof(ConstMemberTrivial)};
    const ConstMemberTrivial second = stack.readObjectAt<ConstMemberTrivial>(secondOffset);
    EXPECT_EQ(address.count(), 2U);
    EXPECT_EQ(first.value, 1);
    EXPECT_EQ(first.tag, 2);
    EXPECT_EQ(second.value, 3);
    EXPECT_EQ(second.tag, 4);
}

TEST(Stack, CallWriterAllocatesUninitializedRemoteAddress)
{
    SharedStack stack{128U};
    rpc::CallWriter writer{stack, nullptr};

    const rpc::RemoteStackAddress<int> address = writer.pushUninitialized<int>(2U);
    int* const values = writer.pointer(address);
    values[0] = 7;
    values[1] = 8;

    EXPECT_EQ(address.count(), 2U);
    EXPECT_EQ(stack.readObjectAt<int>(StackOffset{address.offset()}), 7);
    EXPECT_EQ(stack.readObjectAt<int>(StackOffset{address.offset() + sizeof(int)}), 8);
}

TEST(Stack, RejectsCopyBackByteCountOverflow)
{
    SharedStack stack{64U};
    rpc::CallWriter writer{stack, nullptr};
    int value = 0;
    const std::size_t overflowingCount = (std::numeric_limits<std::size_t>::max() / sizeof(int)) + 1U;

    EXPECT_THROW(writer.copyBackOnReturn(&value, rpc::RemoteStackAddress<int>{0U, overflowingCount}), rpc::StackError);
}

TEST(Stack, RejectsCopyBackCountThatExceedsBlockSize)
{
    SharedStack stack{64U};
    rpc::CallWriter writer{stack, nullptr};
    int values[1] = {0};
    const rpc::RemoteStackAddress<int> address = writer.pushArray(values, 1U);

    EXPECT_THROW(writer.copyBackOnReturn(values, rpc::RemoteStackAddress<int>{address.offset(), 2U}), rpc::StackError);
}

TEST(Stack, RejectsNonEmptyNullCopyBackDestination)
{
    SharedStack stack{64U};
    rpc::CallWriter writer{stack, nullptr};
    int values[1] = {0};
    const rpc::RemoteStackAddress<int> address = writer.pushArray(values, 1U);

    EXPECT_THROW(writer.copyBackOnReturn<int>(nullptr, address), rpc::StackError);
}
