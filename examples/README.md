# Examples

mpcabi's build builds every example; each README says how to run it.

- [minimal](minimal): a server with two functions and a client that calls them, the code of getting started's first step.
- [tutorial](tutorial): the minimal pair plus a copied array, a buffer that the server fills, a block and a vector in a
  shared heap and a callback, the code of the rest of getting started.
- [vector_math](vector_math): a C-style library that runs in the process or in a server process, with handles as ids
  and statuses.
- [heap_proxy](heap_proxy): three processes around a shared heap, with a proxy that calls its client back.
- [c_facade](c_facade): a C API over mpcabi in a shared library, called from C, from a plugin loader and from Python.
- [common](common): `StopSignals`, which stops the servers of vector_math and heap_proxy on Ctrl+C and SIGTERM.
