# How to add mpcabi to a CMake project

Your project needs CMake 3.25 or later.

## Use `find_package`

Install mpcabi with `cmake --install`, add the prefix to `CMAKE_PREFIX_PATH`, and find the package as
[examples/minimal](../../examples/minimal/CMakeLists.txt) does:

<!-- snippet: examples/minimal/CMakeLists.txt#find-package -->
```cmake
if(NOT TARGET mpcabi::rpc) # mpcabi's own build defines it
    find_package(mpcabi 0.1 CONFIG REQUIRED)
endif()
target_link_libraries(mpcabi_minimal_server PRIVATE mpcabi::rpc)
target_link_libraries(mpcabi_minimal_client PRIVATE mpcabi::rpc)
```

Version `0.1` accepts any 0.1.x release ([compatibility](../reference/compatibility.md)). `mpcabi::rpc`, `mpcabi::heap`,
`mpcabi::os` and `mpcabi::thread`, also the names of the components, each link the whole library
([targets](../reference/cmake.md#targets)). A project with C alone links `mpcabi::heap` of a shared mpcabi, or on
Windows of a static one too: on Linux, a static mpcabi needs a C++ link.

## Use `add_subdirectory`

Add the sources with `add_subdirectory()`, or with FetchContent and `SOURCE_DIR`, as the package consumer test does
([tests/package_consumer](../../tests/package_consumer/CMakeLists.txt)):

<!-- snippet: tests/package_consumer/CMakeLists.txt#subproject -->
```cmake
set(MPCABI_INSTALL ON)
include(FetchContent)
FetchContent_Declare(mpcabi SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../..")
FetchContent_MakeAvailable(mpcabi)
```

Below another project, mpcabi by default builds no tests or examples, defines no install rules or development targets,
and does not turn its warnings into errors ([cache options](../reference/cmake.md#cache-options)). Set `MPCABI_INSTALL`
to `ON` when your project exports a target that links mpcabi.

## Use `FetchContent`

<!-- illustrative -->
```cmake
include(FetchContent)
FetchContent_Declare(mpcabi GIT_REPOSITORY https://github.com/fplu/mpcabi.git GIT_TAG v0.1.0)
FetchContent_MakeAvailable(mpcabi)
target_link_libraries(app PRIVATE mpcabi::rpc)
```

The rules of `add_subdirectory()` apply.

## Set limits when configuring mpcabi

Give limits as cache variables when you configure mpcabi, such as `-DMPCABI_MAX_FUNCTION_COUNT=1024`, and the same
values to every module and peer ([limits](../reference/limits.md)).

## Choose the fault backend

On Linux, mpcabi builds the userfaultfd backend, or the signal backend with `-DMPCABI_LINUX_FAULT_BACKEND=signal`
([fault mapping](../concepts/fault-mapping.md#the-backends-and-choosing-one)). The package's
`mpcabi_LINUX_FAULT_BACKEND` names it, and targets that link mpcabi get `MPCABI_LINUX_FAULT_BACKEND_USERFAULTFD` or
`MPCABI_LINUX_FAULT_BACKEND_SIGNAL` defined to 1.

## Choose shared or static

mpcabi is static unless `BUILD_SHARED_LIBS` is on
([shared libraries](shared-libraries.md#build-with-build_shared_libs)).

## Match the MSVC runtime and Debug postfix

mpcabi links CMake's default runtime library, `/MD` or `/MDd`, unless `CMAKE_MSVC_RUNTIME_LIBRARY` names another when
you configure it. Build your project with the same one, or the linker fails with `LNK2038`
([troubleshooting](../troubleshooting.md#build)). Debug libraries end in `d`, such as `mpcabid.lib`, so a Debug and a
Release install share one prefix and `find_package` gives each configuration its own.

## Use pkg-config

On Linux, the install holds `mpcabi.pc` in the `pkgconfig` directory beside the library; add that directory to
`PKG_CONFIG_PATH`. From CMake:

<!-- snippet: tests/package_consumer/CMakeLists.txt#pkg-config -->
```cmake
find_package(PkgConfig REQUIRED)
pkg_check_modules(mpcabi REQUIRED IMPORTED_TARGET "mpcabi=${MPCABI_EXPECTED_VERSION}")
```

then link `PkgConfig::mpcabi`. A link line written by hand takes `pkg-config --cflags --libs mpcabi`. With a Debug and a
Release install in one prefix, `mpcabi.pc` describes the one installed last.
