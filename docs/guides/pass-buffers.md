# How to pass a buffer and get results back

A pointer argument travels as an address ([sharp bit 1](../sharp-bits.md#1-pointers-and-c-strings-are-not-copied)), so
copy the bytes into the call. The code comes from [tests/docs/pass_buffers.cpp](../../tests/docs/pass_buffers.cpp).

## Pass an input buffer

Make the function with `Client::getManual()`; its encoder copies the values into the call with `pushArray()`
([C++ API](../reference/api.md#header-map)):

<!-- snippet: tests/docs/pass_buffers.cpp#average-client -->
```cpp
// average(values, count) copies the values into the call and passes the server their address.
const auto average = client.getManual<double (*)(const double*, std::size_t)>(
    "average", [](rpc::ManualCall<double>& call, const double* const values, const std::size_t count)
    { return call.invoke(call.pushArray(values, count)); });
```

The server function takes that address as a `RemoteStackAddress<T>`:

<!-- snippet: tests/docs/pass_buffers.cpp#average-server -->
```cpp
// The values that the client copied into the call; currentStackPointer() checks that they lie in its data.
double average(const rpc::RemoteStackAddress<double> values)
{
    const double* const data = rpc::currentStackPointer(values);
    double total = 0.0;
    for (std::size_t index = 0U; index < values.count(); ++index)
    {
        total += data[index];
    }
    return (values.count() == 0U) ? 0.0 : total / static_cast<double>(values.count());
}
```

The two signatures differ, and the call still matches: the fingerprint of a manual call comes from the result type of
`T` and the types passed to `invoke()`, here `double (*)(RemoteStackAddress<double>)`
([sharp bit 6](../sharp-bits.md#6-only-the-shape-of-a-signature-is-checked)). The parameters of `T` only shape the
function that you call. `getManual()` returns a `ManualFunction`, an object that runs your encoder, so it cannot stand
where a function pointer is expected.

mpcabi checks where the values lie, never what they hold ([trust model](../../SECURITY.md#trust-model)).

## Get results through copy-back

Register a copy-back for the pushed values: once the call succeeded, mpcabi copies them, as the server left them, to
your buffer.

<!-- snippet: tests/docs/pass_buffers.cpp#scale-client -->
```cpp
// scale(values, count, factor) copies the values into the call and, once the call returned, back to values.
const auto scale = client.getManual<void (*)(double*, std::size_t, double)>(
    "scale",
    [](rpc::ManualCall<void>& call, double* const values, const std::size_t count, const double factor)
    {
        const rpc::RemoteStackAddress<double> address = call.pushArray(values, count);
        call.writer().copyBackOnReturn(values, address);
        call.invoke(address, factor);
    });
```

<!-- snippet: tests/docs/pass_buffers.cpp#scale-server -->
```cpp
// Changes the values where the call carries them; the copy-back takes them to the client.
void scale(const rpc::RemoteStackAddress<double> values, const double factor)
{
    double* const data = rpc::currentStackPointer(values);
    for (std::size_t index = 0U; index < values.count(); ++index)
    {
        data[index] *= factor;
    }
}
```

For a buffer that only the server writes, `pushOutput()` reserves it in the call and registers its copy-back, as
`squares` does in [getting started](../getting-started.md#pass-a-buffer). A call takes at most 16
copy-backs ([fixed limits](../reference/limits.md#fixed-limits)).

## Pass a C string

<!-- snippet: tests/docs/pass_buffers.cpp#vowels-client -->
```cpp
const auto countVowels = client.getManual<std::size_t (*)(const char*)>(
    "count_vowels",
    [](rpc::ManualCall<std::size_t>& call, const char* const text) { return call.invoke(call.pushCString(text)); });
```

<!-- snippet: tests/docs/pass_buffers.cpp#vowels-server -->
```cpp
// currentCString() also checks that the string ends with its terminator inside the call's data.
std::size_t count_vowels(const rpc::RemoteStackAddress<char> text)
{
    std::size_t count = 0U;
    for (const char* letter = rpc::currentCString(text); *letter != '\0'; ++letter)
    {
        count += (std::strchr("aeiou", *letter) != nullptr) ? 1U : 0U;
    }
    return count;
}
```

`pushCString()` copies the string with its terminator.

## Call by name with `ManualCall`

<!-- snippet: tests/docs/pass_buffers.cpp#manual-call -->
```cpp
// One call, without a function object: push, then invoke.
rpc::ManualCall<double> call{client, "average"};
const double mean = call.invoke(call.pushArray(values, 3U));
```

A `ManualCall` serves the thread that made it. It keeps the name by pointer, which must outlive it, and its stack is
empty after each `invoke()`.

## Write a trait that checks what it reads

Wrap the buffer in a type whose `IpcTypeTraits` has `TransferKind::Custom`: the sender's adapter writes the bytes into
the call, the receiver's reads them and checks them, as in the heap proxy example
([ipc_traits.hpp](../../examples/heap_proxy/ipc_traits.hpp)):

<!-- snippet: examples/heap_proxy/ipc_traits.hpp#stack-string -->
```cpp
// A HeapProxyStackString travels as its bytes and a terminator of its own; the receiver checks that the size it
// reads matches the bytes that arrived.
template <>
struct IpcTypeTraits<HeapProxyStackString>
{
    static constexpr TransferKind Kind = TransferKind::Custom;

    struct Adapter final
    {
        static void writeArgument(CallWriter& writer, const HeapProxyStackString& value)
        {
            if ((value.data == nullptr) || (value.size == (std::numeric_limits<std::size_t>::max)()))
            {
                throw StackError{LastErrorCode::InvalidArgument, "a stack string needs data and a size below "
                                                                 "SIZE_MAX"};
            }
            const RemoteStackAddress<char> text = writer.pushUninitialized<char>(value.size + 1U);
            char* const bytes = writer.pointer(text);
            std::memcpy(bytes, value.data, value.size);
            bytes[value.size] = '\0';
            writer.write(text);
            writer.write(value.size);
        }

        static HeapProxyStackString readArgument(CallReader& reader)
        {
            const auto text = reader.read<RemoteStackAddress<char>>();
            const auto size = reader.read<std::size_t>();
            if ((text.count() == 0U) || (size != text.count() - 1U))
            {
                throw StackError{LastErrorCode::InvalidArgument, "the size of a stack string differs from its "
                                                                 "bytes"};
            }
            const char* const data = reader.pointer(text);
            if (data[size] != '\0')
            {
                throw StackError{LastErrorCode::InvalidArgument, "a stack string has no terminator"};
            }
            return HeapProxyStackString{data, size};
        }
    };
};
```

`CallReader::pointer()` checks that the data lies in the call and is aligned. Both peers use the same traits: the
signature check sees the type's transfer kind and size, not what its adapter writes.
The `Out<T>` trait of [wrap a library](wrap-a-c-api.md#pass-buffers) adds a copy-back this way.

## Raise the stack size

The arguments of a call, values and pushed data together, travel in a stack of `ServerOptions::stackBytes`, 64 KiB by
default ([limits](../reference/limits.md#runtime-defaults)), and so does its result. A push that does not fit throws
`StackError` (`Exhausted`) ([errors](../reference/errors.md#exception-hierarchy)). Raise the size when the server
starts:

<!-- snippet: tests/docs/pass_buffers.cpp#stack-bytes -->
```cpp
// Each argument stack and result stack of this server's calls holds 1 MiB instead of 64 KiB.
rpc::ServerOptions options{};
options.stackBytes = std::size_t{1} << 20U;
```

Clients take the server's value, which must not exceed their own `MPCABI_MAX_STACK_BYTES`, and
`Client::stats().stackBytes` reports it. Each link holds four stacks in shared memory
([limits](../reference/limits.md#memory-per-link)).

## Switch to the heap for large data

Put data that exceeds a stack, or that the server keeps after the call, in a [shared heap](shared-heap.md) and pass its
pointer.
