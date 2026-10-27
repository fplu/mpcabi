# How to add mpcabi to a CMake project

Your project needs CMake 3.25 or later.

## Use `find_package`

Install mpcabi with `cmake --install`, add the prefix to `CMAKE_PREFIX_PATH`, and find the package
([tests/config/consumer](../../tests/config/consumer/CMakeLists.txt)):

<!-- snippet: tests/config/consumer/CMakeLists.txt#find-package -->
```cmake
find_package(mpcabi 0.1 CONFIG REQUIRED)
target_link_libraries(mpcabi_config_consumer PRIVATE mpcabi::rpc)
```

Version `0.1` accepts any 0.1.x release ([compatibility](../reference/compatibility.md)). `mpcabi::rpc`, `mpcabi::heap`,
`mpcabi::os` and `mpcabi::thread`, also the names of the components, name the four
[layers](../concepts/architecture.md#layers) of mpcabi: link the one that your code uses. Each links the whole library
([targets](../reference/cmake.md#targets)), which keeps the state that a process needs once. A project in C alone links
`mpcabi::heap`. On Linux, mpcabi must then be shared, since a static mpcabi needs the C++ standard library at link time;
on Windows, it may be static or shared.

## Use `add_subdirectory`

Put the sources in your tree, such as in `third_party/mpcabi`, and add them:

<!-- illustrative -->
```cmake
add_subdirectory(third_party/mpcabi)
target_link_libraries(app PRIVATE mpcabi::rpc)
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

On Linux, mpcabi builds the userfaultfd backend, or the signal backend with `-DMPCABI_LINUX_FAULT_BACKEND=signal`.
Keep userfaultfd unless a seccomp filter, such as a container's, refuses it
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
pkg_check_modules(mpcabi REQUIRED IMPORTED_TARGET mpcabi>=0.1)
```

then link `PkgConfig::mpcabi`. A link line written by hand takes `pkg-config --cflags --libs mpcabi`. With a Debug and a
Release install in one prefix, `mpcabi.pc` describes the one installed last.
