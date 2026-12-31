# Ark C / C++ Plugin SDK

Ark supports **two** first-class, zero-dependency ways to build plugins in C or C++ (and any language that exports C symbols or speaks JSON-RPC 2.0 over stdio):

| Mode | Headers | Auto-load directory | Pros |
|---|---|---|---|
| **Native In-Process (`.dylib` / `.so` / `.dll`)** | [`ark_plugin_abi.h`](ark_plugin_abi.h), [`ark_native_plugin.hpp`](ark_native_plugin.hpp) | `~/.config/ark/native-plugins/` | Nanosecond in-process calls, zero serialization overhead, direct C ABI v1 |
| **JSON-RPC 2.0 Executable** | [`ark_plugin.hpp`](ark_plugin.hpp) | `~/.config/ark/rpc-plugins/` | Crash-isolated process, single header, works everywhere including static Linux musl builds |

Both modes support custom commands, live streaming stdout/stderr, structured Nushell tables, env/cwd/eval shell mutations, hooks (`precmd`, `preexec`, `chpwd`, `zshexit`), Tab completions, live keybindings with line-editor buffer/cursor control, syntax highlight rules, ghost-text providers, and status-bar pills.

---

## 1. Native In-Process Shared Library (`.dylib` / `.so` / `.dll`)

Use [`ark_native_plugin.hpp`](ark_native_plugin.hpp) (C++20) or [`ark_plugin_abi.h`](ark_plugin_abi.h) (plain C):

```cpp
#include "ark_native_plugin.hpp"

ARK_DEFINE_NATIVE_PLUGIN("my-native", "0.8.0", "In-process C++ plugin", [](ark::native::Plugin& p) {
    p.command("my-native", "Run in-process", [](ark::native::Context& ctx) {
        ctx.stdoutPrint("hello from C++ in " + ctx.cwd() + "\n");
        return 0;
    });
    p.highlightRule("my-native", "bold-cyan");
    p.chromePill("cpp", []() { return std::string("⚡ C++"); });
});
```

### Build

```sh
# macOS
clang++ -std=c++20 -O2 -shared -fPIC -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o native_demo.dylib

# Linux (dynamic glibc build)
g++ -std=c++20 -O2 -shared -fPIC -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o native_demo.so

# Windows (MinGW / LLVM / Zig)
g++ -std=c++20 -O2 -shared -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o native_demo.dll
```

### Load & Inspect

```sh
ark-plugin load ./native_demo.dylib
cpp-native table
ark-plugin info native_demo.dylib
ark-plugin unload native_demo.dylib
```

Drop compiled libraries into `~/.config/ark/native-plugins/` to auto-load them on startup.

---

## 2. Crash-Isolated JSON-RPC 2.0 Executable (`ark_plugin.hpp`)

Single-header C++20 SDK ([`ark_plugin.hpp`](ark_plugin.hpp)) — works on macOS, Windows, dynamic Linux, and statically linked Linux musl binaries.

```sh
# macOS / Linux
clang++ -std=c++20 -O2 -Isdk/cpp sdk/cpp/examples/rpc_demo.cpp -o rpc_demo

# Windows
g++ -std=c++20 -O2 -Isdk/cpp sdk/cpp/examples/rpc_demo.cpp -o rpc_demo.exe

ark-plugin load ./rpc_demo
cpp-rpc stream
```

Drop compiled executables into `~/.config/ark/rpc-plugins/` to auto-load them on startup.
