# How to handle errors

A call can fail in mpcabi rather than in the function: the server dies, the call times out or a limit runs out.

## Catch the exception or read the last error

A failed call through an ordinary function pointer throws `rpc::RpcError` or a subclass, such as `TransportError` when
the connection ended or the call timed out, and `code()` says why
([exception hierarchy](../reference/errors.md#exception-hierarchy)).

A call through a `noexcept` pointer never throws. It records the failure as the thread's last error, which
`mpcabi::lastErrorCode()` and `lastErrorMessage()` read, and returns the first of:

- the result of its stand-in, a function of type `T` that `client.get<T>(name, standIn)` or
  `client.getManual<T>(name, encoder, standIn)` took, for an `int` or `long` status or `errno`;
- the `rpc::FailureValue<E>` of its result type `E`, an enum, a class or a pointer to one, which a call without a
  stand-in also writes through each non-null `E*` parameter;
- a value-initialized result, such as 0.

A `CallbackPolicy` of the pointer type can replace the last two.
[Getting started](../getting-started.md#handle-a-failure-of-the-mpcabi-layer) shows them, and
[errors](../reference/errors.md#report-failures-through-the-c-prototype) says which to choose. The heap and the C API
follow the same [contract](../reference/errors.md#error-contract).

## Give a call a timeout

A call has no time limit by default ([sharp bit 4](../sharp-bits.md#4-a-call-waits-without-a-timeout)).
`client.get<T>(name, timeout)` gives the calls through its pointer one, from 1 ms to 1 h, and
`get<T>(name, timeout, standIn)` adds a stand-in. A call that waits longer fails with `Timeout` and closes the whole
`Client`, while the server function runs on: connect again ([threading](../concepts/threading.md#timeouts)).

## Connect again after `Closed`

A call fails with `Closed` when the server process dies, the server stops or this process closes the `Client`. A death
shows at once on Windows and within `ConnectOptions::livenessPeriod` (1 s by default) on Linux
([FAQ](../faq.md#what-happens-when-the-server-dies)); a server that hangs shows only through a
[timeout](#give-a-call-a-timeout). Connect again, and get new pointers from the new `Client`
([troubleshooting](../troubleshooting.md#closed)).

## Handle the unknown outcome of a failed call

<!-- test: DocSharpBits.CallThatFailedDuringItsRunMayHaveRun -->
<!-- test: TransportMultiprocess.BlockedCallFailsWhenTheServerIsKilledAndNotReaped -->

A `TransportError` during a call leaves its outcome unknown, so a repeat can run the function twice
([tests/docs/sharp_bits.cpp](../../tests/docs/sharp_bits.cpp)):

<!-- snippet: tests/docs/sharp_bits.cpp#unknown-trap -->
```cpp
try
{
    client.get<long long (*)(long long)>("deposit")(100);
}
catch (const rpc::TransportError&)
{
    // The first deposit may have happened: this one can count it twice.
    client = rpc::connect(endpoint);
    client.get<long long (*)(long long)>("deposit")(100);
}
```

After a message that says `its outcome is unknown`, from a timeout or a close during the call, the server function may
have run in full, in part or not at all: it goes on after the client gave up, and a server that died may have died
anywhere in it. Other messages say that it did not run, such as
`the connection closed before the call of deposit was sent` and
`the call of deposit was refused: the server is stopping`. Make a repeat harmless:

<!-- snippet: tests/docs/sharp_bits.cpp#unknown-fix -->
```cpp
// The client numbers each request and repeats a failed one with its number; the server applies a number once.
std::mutex gMutex;
std::set<std::uint64_t> gApplied;
long long gBalance = 0;

long long deposit(const std::uint64_t request, const long long amount)
{
    const std::lock_guard<std::mutex> lock{gMutex};
    if (gApplied.insert(request).second)
    {
        gBalance += amount;
    }
    return gBalance;
}
```

<!-- snippet: tests/docs/sharp_bits.cpp#unknown-client -->
```cpp
// A repeat of request 7, as after a TransportError, returns the balance without adding 100 again.
const auto deposit = client.get<long long (*)(std::uint64_t, long long)>("deposit");
const long long first = deposit(7U, 100);
const long long repeated = deposit(7U, 100);
```

## Return statuses from server functions

An exception that a server function throws reaches the client as `RemoteError` (`Remote`), with its text only
([sharp bit 5](../sharp-bits.md#5-exception-types-do-not-cross-processes)).

## Act on the code

Branch on `code()` or `lastErrorCode()`, not on the message, which may change:
[what to do per code](../reference/errors.md#what-to-do-per-code) gives the action for each code, and
[troubleshooting](../troubleshooting.md) for each message.
