#include <gtest/gtest.h>
#include <mpcabi/rpc.hpp>

namespace
{
    using RegistryCallback = int (*)(int);
    using RegistryWideCallback = long (*)(long);
    using RegistryNoexceptCallback = int (*)(int) noexcept;

    struct MixedCallbackTrait final
    {
    };

    extern "C" int registryCallback0(const int value)
    {
        return value + 1;
    }

    extern "C" int registryCallback1(const int value)
    {
        return value + 2;
    }

    extern "C" long registryWideCallback0(const long value)
    {
        return value + 3L;
    }

    extern "C" int registryNoexceptCallback0(const int value) noexcept
    {
        return value + 4;
    }
} // namespace

namespace mpcabi
{
    template <>
    struct IpcTypeTraits<MixedCallbackTrait>
    {
        [[maybe_unused]] static constexpr TransferKind Kind = TransferKind::Value;

        static void init(TypeRegistry& registry)
        {
            registry.registerCallbackSlot<RegistryCallback>(&registryCallback0, "RegistryCallback");
            registry.registerCallbackSlot<RegistryWideCallback>(&registryWideCallback0, "RegistryWideCallback");
            registry.registerCallbackSlot<RegistryCallback>(&registryCallback1, "RegistryCallback");
        }
    };
} // namespace mpcabi

TEST(TypeRegistry, RegistersCallbackStubSets)
{
    mpcabi::CallbackStubs stubs{mpcabi::CallbackStubSet<RegistryCallback, 1U>{"RegistryCallback"}};
    const mpcabi::TypeRegistry& registry = stubs.registry();
    EXPECT_EQ(registry.callbackSlotCount<RegistryCallback>(), 1U);
    EXPECT_TRUE(registry.callbackSlot<RegistryCallback>(0U) != nullptr);
}

TEST(TypeRegistry, KeepsConsecutiveDifferentCallbackSlotTypesSeparate)
{
    mpcabi::TypeRegistry registry{};
    registry.initialize(mpcabi::UseTypes<MixedCallbackTrait>{});

    EXPECT_EQ(registry.callbackSlotCount<RegistryCallback>(), 2U);
    EXPECT_EQ(registry.callbackSlotCount<RegistryWideCallback>(), 1U);
    EXPECT_TRUE(registry.callbackSlot<RegistryCallback>(0U) == &registryCallback0);
    EXPECT_TRUE(registry.callbackSlot<RegistryCallback>(1U) == &registryCallback1);
    EXPECT_TRUE(registry.callbackSlot<RegistryWideCallback>(0U) == &registryWideCallback0);
}

TEST(TypeRegistry, KeepsNoexceptAndThrowingCallbackSignaturesSeparate)
{
    mpcabi::TypeRegistry registry{};
    registry.registerCallbackSlot<RegistryCallback>(&registryCallback0, "RegistryCallback");
    registry.registerCallbackSlot<RegistryNoexceptCallback>(&registryNoexceptCallback0, "RegistryNoexceptCallback");

    EXPECT_EQ(registry.callbackSlotCount<RegistryCallback>(), 1U);
    EXPECT_EQ(registry.callbackSlotCount<RegistryNoexceptCallback>(), 1U);
    EXPECT_TRUE(registry.callbackSlot<RegistryCallback>(0U) == &registryCallback0);
    EXPECT_TRUE(registry.callbackSlot<RegistryNoexceptCallback>(0U) == &registryNoexceptCallback0);
}

TEST(TypeRegistry, UsesExplicitCallbackNamesInsteadOfRegistrationOrder)
{
    mpcabi::TypeRegistry first{};
    first.registerCallbackType<RegistryCallback>("RegistryCallback");
    first.registerCallbackType<RegistryWideCallback>("RegistryWideCallback");

    mpcabi::TypeRegistry second{};
    second.registerCallbackType<RegistryWideCallback>("RegistryWideCallback");
    second.registerCallbackType<RegistryCallback>("RegistryCallback");

    EXPECT_TRUE(first.callbackTypeId<RegistryCallback>() == second.callbackTypeId<RegistryCallback>());
    EXPECT_TRUE(first.callbackTypeId<RegistryWideCallback>() == second.callbackTypeId<RegistryWideCallback>());
    EXPECT_TRUE(first.callbackTypeId<RegistryCallback>() != first.callbackTypeId<RegistryWideCallback>());
}

TEST(TypeRegistry, RejectsAmbiguousCallbackNames)
{
    mpcabi::TypeRegistry registry{};
    registry.registerCallbackType<RegistryCallback>("DuplicateName");

    EXPECT_THROW(registry.registerCallbackType<RegistryWideCallback>("DuplicateName"), mpcabi::CallbackError);
    EXPECT_THROW(registry.registerCallbackType<RegistryCallback>("OtherName"), mpcabi::CallbackError);
}
