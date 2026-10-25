// Copyright (c) fplu
// SPDX-License-Identifier: MIT

#include <mpcabi/rpc/detail/test_hooks.hpp>

namespace mpcabi::rpc::detail
{
    MPCABI_BEGIN_NAMESPACE

    // Constant-initialized and trivially destructible: usable until the process ends.
    std::atomic<TestHooks::ControlBlockCreated> TestHooks::controlBlockCreated{nullptr};
    std::atomic<TestHooks::BeforeAcceptPublished> TestHooks::beforeAcceptPublished{nullptr};
    std::atomic<TestHooks::LinkCreated> TestHooks::linkCreated{nullptr};
    std::atomic<TestHooks::BeforeResponderStart> TestHooks::beforeResponderStart{nullptr};
    std::atomic<TestHooks::AfterListenerCreated> TestHooks::afterListenerCreated{nullptr};
    std::atomic<TestHooks::BeforeListenerTakeover> TestHooks::beforeListenerTakeover{nullptr};
    std::atomic<TestHooks::BeforeCallLinkOpened> TestHooks::beforeCallLinkOpened{nullptr};
    std::atomic<TestHooks::MessageWritten> TestHooks::messageWritten{nullptr};

    MPCABI_END_NAMESPACE
} // namespace mpcabi::rpc::detail
