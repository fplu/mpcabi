// Copyright (c) fplu
// SPDX-License-Identifier: MIT

// The code of docs/guides/permissions.md. Peers of other accounts and a privileged Global namespace need a
// machine set up for them, so these tests check what one unprivileged account can see.

#include "../support/heap_fault_backend.hpp"
#include "../support/transport_harness.hpp"

#include <cstdio>
#include <gtest/gtest.h>
#include <mpcabi/heap.hpp>
#include <mpcabi/last_error.hpp>
#include <mpcabi/rpc.hpp>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace
{
    namespace rpc = mpcabi::rpc;

    int add(const int left, const int right)
    {
        return left + right;
    }

    rpc::FunctionCollection functions()
    {
        rpc::FunctionCollection collection;
        collection.bind("add", &add);
        return collection;
    }

    struct PeerOptions final
    {
        rpc::ServerOptions serverOptions;
        rpc::ConnectOptions connectOptions;
    };

    PeerOptions peerOptions()
    {
        rpc::ServerOptions serverOptions{};
        rpc::ConnectOptions connectOptions{};
        //! [sddl]
        // Read, write and execute for every account that logged on, the creator's included. The client's descriptor
        // covers the mutexes that it creates to show that it lives, which the server opens.
        serverOptions.access.windowsSecurityDescriptor = "D:P(A;;GRGWGX;;;AU)";
        connectOptions.access.windowsSecurityDescriptor = "D:P(A;;GRGWGX;;;AU)";
        //! [sddl]
        //! [posix-mode]
        // Read and write for the creator's account and group, whatever the umask.
        serverOptions.access.posixMode = 0660U;
        //! [posix-mode]
        return PeerOptions{serverOptions, connectOptions};
    }

#if !defined(_WIN32)
    unsigned int modeOf(const std::string& name)
    {
        struct stat status
        {
        };
        return (::stat(("/dev/shm/" + name).c_str(), &status) == 0) ? (status.st_mode & 07777U) : 0U;
    }
#else
    /// True when this process can create a section in the Global namespace, which needs SeCreateGlobalPrivilege
    /// outside session 0.
    bool createsGlobalSections(const std::string& probeName)
    {
        HANDLE const section = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0U, 4096U,
                                                    ("Global\\" + probeName).c_str());
        if (section == nullptr)
        {
            return false;
        }
        static_cast<void>(::CloseHandle(section));
        return true;
    }
#endif
} // namespace

TEST(DocPermissions, ServerAndClientObjectsTakeTheirAccess)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dpm_rights");
    const PeerOptions options = peerOptions();
    const rpc::Server server{endpoint.c_str(), functions(), options.serverOptions};
    rpc::Client client = rpc::connect(endpoint.c_str(), options.connectOptions);
    EXPECT_EQ(client.get<int (*)(int, int)>("add")(40, 2), 42);
#if !defined(_WIN32)
    // The listener keeps its name; the other objects lose theirs once the client opened them.
    EXPECT_EQ(modeOf(endpoint + ".l"), 0660U);
#else
    // The descriptor grants no full access, which an open with full access would need.
    EXPECT_TRUE(::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ("Local\\" + endpoint + ".l").c_str()) == nullptr);
#endif
}

TEST(DocPermissions, HeapObjectsTakeTheOwnersAccess)
{
    if (mpcabi::test::skipWithoutFaultBackend("DocPermissions.HeapObjectsTakeTheOwnersAccess"))
    {
        return;
    }
    const std::string heapName = mpcabi::test::uniqueEndpoint("dpm_heap");
    const rpc::ServerOptions serverOptions = peerOptions().serverOptions;
    //! [heap]
    // The owner applies all of it; an opener passes options with the same namespace.
    mpcabi::heap::HeapOptions heapOptions{};
    heapOptions.access = serverOptions.access;
    // reservedBytes 256 KiB, segmentBytes 64 KiB, maxSegments 4.
    const mpcabi::heap::ServerHeap heap{heapName.c_str(), 262144U, 65536U, 4U, heapOptions};
    //! [heap]
    // heap() returns the SharedHeap that ServerHeap wraps, which has valid().
    EXPECT_TRUE(heap.heap().valid());
#if !defined(_WIN32)
    EXPECT_EQ(modeOf(heapName + ".heap.control"), 0660U);
    EXPECT_EQ(modeOf(heapName + ".heap.segment.0"), 0660U);
#else
    EXPECT_TRUE(::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, ("Local\\" + heapName + ".heap.control").c_str()) ==
                nullptr);
#endif
}

#if defined(_WIN32)
TEST(DocPermissions, GlobalNamespaceNeedsTheCreatePrivilege)
{
    const std::string endpoint = mpcabi::test::uniqueEndpoint("dpm_global");
    //! [namespace]
    // For peers in other sessions; every process of the endpoint names the same namespace.
    rpc::ServerOptions serverOptions{};
    serverOptions.access.objectNamespace = mpcabi::os::ObjectNamespace::Global;
    rpc::ConnectOptions connectOptions{};
    connectOptions.access.objectNamespace = mpcabi::os::ObjectNamespace::Global;
    //! [namespace]
    if (!createsGlobalSections(endpoint + ".probe"))
    {
        std::printf("no SeCreateGlobalPrivilege: the Server must fail to create its listener\n");
        mpcabi::LastErrorCode code = mpcabi::LastErrorCode::None;
        std::string text;
        try
        {
            const rpc::Server server{endpoint.c_str(), functions(), serverOptions};
        }
        catch (const rpc::RpcError& error)
        {
            code = error.code();
            text = error.what();
        }
        EXPECT_TRUE(code == mpcabi::LastErrorCode::OsError);
        // At once, without waiting for another server to create the listener.
        EXPECT_TRUE(text == "cannot create endpoint object " + endpoint +
                                ".l: CreateFileMappingA failed with error 5: creating a Global\\ section needs "
                                "SeCreateGlobalPrivilege");
        return;
    }
    const rpc::Server server{endpoint.c_str(), functions(), serverOptions};
    rpc::Client client = rpc::connect(endpoint.c_str(), connectOptions);
    EXPECT_EQ(client.get<int (*)(int, int)>("add")(40, 2), 42);
}
#endif
