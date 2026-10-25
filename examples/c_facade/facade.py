"""Calls the C facade from Python through ctypes, as a Python binding of a C library does.

Usage: uv run --no-project --python 3.12 python facade.py [--mpcabi MPCABI] [--no-close] FACADE ENDPOINT

FACADE is the path of the mpcabi_c_facade library, ENDPOINT the endpoint of its server (server.cpp). With --mpcabi,
the script also calls the C API of that shared mpcabi library. With --no-close, it exits without closing its handle.
"""

import argparse
import ctypes
import os
import sys


class Handle(ctypes.Structure):
    """The opaque facade_handle."""


HandlePointer = ctypes.POINTER(Handle)
OnValue = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_int32)


#! [load-facade]
def load_facade(path):
    """Loads the facade and declares the types of every function: without them, ctypes passes and returns C ints,
    which cut 64-bit pointers."""
    facade = ctypes.CDLL(path)
    facade.facade_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(HandlePointer)]
    facade.facade_open.restype = ctypes.c_int
    facade.facade_add.argtypes = [HandlePointer, ctypes.c_int32, ctypes.c_int32, ctypes.POINTER(ctypes.c_int64)]
    facade.facade_add.restype = ctypes.c_int
    facade.facade_count.argtypes = [HandlePointer, ctypes.c_int32, OnValue, ctypes.c_void_p]
    facade.facade_count.restype = ctypes.c_int
    facade.facade_error.argtypes = [HandlePointer]
    facade.facade_error.restype = ctypes.c_char_p
    facade.facade_close.argtypes = [HandlePointer]
    facade.facade_close.restype = None
    return facade
#! [load-facade]


def check_mpcabi(path):
    """Compares the two version queries of the shared mpcabi library and makes one of its heap functions fail."""
    mpcabi = ctypes.CDLL(path)
    mpcabi.mpcabi_version.argtypes = []
    mpcabi.mpcabi_version.restype = ctypes.c_uint32
    mpcabi.mpcabi_version_string.argtypes = []
    mpcabi.mpcabi_version_string.restype = ctypes.c_char_p
    mpcabi.mpcabi_heap_create.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_size_t,
                                          ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    mpcabi.mpcabi_heap_create.restype = ctypes.c_int
    mpcabi.mpcabi_last_error_code.argtypes = []
    mpcabi.mpcabi_last_error_code.restype = ctypes.c_int
    mpcabi.mpcabi_last_error_message.argtypes = []
    mpcabi.mpcabi_last_error_message.restype = ctypes.c_char_p

    number = mpcabi.mpcabi_version()
    version = mpcabi.mpcabi_version_string().decode()
    if version != f"{number >> 16}.{(number >> 8) & 0xFF}.{number & 0xFF}":
        sys.exit(f"mpcabi_version() is {number:#08x}, but mpcabi_version_string() is {version}")
    invalid_argument = 1
    heap = ctypes.c_void_p(1)
    status = mpcabi.mpcabi_heap_create(None, 0, 0, 0, None, ctypes.byref(heap))
    if status != invalid_argument or heap.value is not None or mpcabi.mpcabi_last_error_code() != status:
        sys.exit(f"mpcabi_heap_create(NULL, ...) returned {status} with the handle {heap.value}")
    print(f"mpcabi {version}, last error: {mpcabi.mpcabi_last_error_message().decode()}")


def main():
    parser = argparse.ArgumentParser(description="Calls the C facade through ctypes.")
    parser.add_argument("facade", help="path of the mpcabi_c_facade library")
    parser.add_argument("endpoint", help="endpoint of the facade's server")
    parser.add_argument("--mpcabi", help="path of the shared mpcabi library, whose C API the script calls too")
    parser.add_argument("--no-close", action="store_true", help="exit without closing the handle")
    args = parser.parse_args()

    if args.mpcabi:
        if sys.platform == "win32":
            # Python resolves the dependencies of a DLL from its directory, the system ones and these.
            os.add_dll_directory(os.path.dirname(os.path.abspath(args.mpcabi)))
        check_mpcabi(args.mpcabi)
    facade = load_facade(args.facade)

    handle = HandlePointer()

    def require(status, call):
        if status != 0:
            sys.exit(f"{call} failed with status {status}: {facade.facade_error(handle).decode()}")

    require(facade.facade_open(args.endpoint.encode(), ctypes.byref(handle)), "facade_open")
    total = ctypes.c_int64()
    require(facade.facade_add(handle, 2, 3, ctypes.byref(total)), "facade_add")
    values = []
    # C keeps the function pointer only during the call, but the object must live at least that long.
    on_value = OnValue(lambda context, value: values.append(value))
    require(facade.facade_count(handle, 3, on_value, None), "facade_count")
    if total.value != 5 or values != [1, 2, 3]:
        sys.exit(f"expected 5 and [1, 2, 3], got {total.value} and {values}")
    if not args.no_close:
        facade.facade_close(handle)
    print(f"2 + 3 = {total.value}, counted {values}")


if __name__ == "__main__":
    main()
