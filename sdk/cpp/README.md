# Ark C / C++ Plugin SDK

Ark supports **two** first-class ways to write plugins in C or C++ (and any language that speaks C ABI or JSON-RPC):

## 1. Native In-Process Shared Library (`.dylib` / `.so` / `.dll`)

Direct nanosecond in-process calls via the stable C ABI ([`ark_plugin_abi.h`](ark_plugin_abi.h)) and modern C++20 wrapper ([`ark_native_plugin.hpp`](ark_native_plugin.hpp)).

```sh
# macOS
clang++ -std=c++20 -O2 -shared -fPIC -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o native_demo.dylib

# Linux (dynamic glibc build)
g++ -std=c++20 -O2 -shared -fPIC -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o native_demo.so

# Windows (MinGW / LLVM / Zig)
g++ -std=c++20 -O2 -shared -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o native_demo.dll
```

Load live or auto-load from `~/.config/ark/native-plugins/`:

```sh
ark-plugin load ./native_demo.dylib
cpp-native table
ark-plugin info native_demo.dylib
ark-plugin unload native_demo.dylib
```

## 2. Crash-Isolated JSON-RPC 2.0 Executable (`ark_plugin.hpp`)

Single-header zero-dependency C++20 SDK ([`ark_plugin.hpp`](ark_plugin.hpp)) — works on every platform including statically linked Linux musl binaries.

```sh
clang++ -std=c++20 -O2 -Isdk/cpp sdk/cpp/examples/rpc_demo.cpp -o rpc_demo
ark-plugin load ./rpc_demo
cpp-rpc stream
```

Auto-load by placing the compiled executable in `~/.config/ark/rpc-plugins/`.
