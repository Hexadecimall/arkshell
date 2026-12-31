# Ark C / C++ Plugin SDK

Ark embeds these zero-dependency C/C++ headers directly inside the `ark` binary and auto-syncs them to `~/.config/ark/sdk/cpp` (`ark-plugin sdk`). Build plugins in **two** first-class modes:

| Mode | Headers | Auto-load directory | Pros |
|---|---|---|---|
| **Native In-Process (`.dylib` / `.so` / `.dll`)** | [`ark_plugin_abi.h`](ark_plugin_abi.h), [`ark_native_plugin.hpp`](ark_native_plugin.hpp) | `~/.config/ark/native-plugins/` | Nanosecond in-process calls, C ABI v1.2, direct `evalCapture`, history, `uvar`, piped `readStdin`, `runInteractive`, shadow-copied live hot-reload |
| **JSON-RPC 2.0 Executable** | [`ark_plugin.hpp`](ark_plugin.hpp) | `~/.config/ark/rpc-plugins/` | Crash-isolated process, single header, works everywhere including static Linux musl builds |

## Fastest Way to Start (Inside Ark)

```sh
# Scaffold a C++20 native library, C++20 JSON-RPC executable, or pure C11 library
ark-plugin new my-cpp --cpp            # C++20 native .dylib/.so/.dll
ark-plugin new my-rpc --cpp-rpc        # C++20 JSON-RPC 2.0 binary
ark-plugin new my-c --c                # Pure C11 native .dylib/.so/.dll

# Build, hot-reload live (even on Windows .dll!), and install
ark-plugin build my-cpp --load
ark-plugin build my-cpp --install
ark-plugin rebuild my-cpp

# Or compile & load a single .cpp/.c file directly in one command:
ark-plugin load ./my_plugin.cpp
```

Need compiler flags for CMake, Make, or Meson?

```sh
ark-plugin sdk cflags     # -> -std=c++20 -I~/.config/ark/sdk/cpp
ark-plugin sdk cpp-path   # -> ~/.config/ark/sdk/cpp
```

## Native In-Process C++20 Example (`ark_native_plugin.hpp`)

```cpp
#include "ark_native_plugin.hpp"

ARK_DEFINE_NATIVE_PLUGIN("my-native", "0.8.0", "In-process C++20 plugin", [](ark::native::Plugin& p) {
    p.command("my-native", "Run in-process", [](ark::native::Context& ctx, const std::vector<std::string>& args) {
        if (args.size() > 1 && args[1] == "eval") {
            auto [rc, out] = ctx.evalCapture("echo hello-from-ark");
            ctx.writeStdout("rc=" + std::to_string(rc) + " out=" + out);
            return 0;
        }
        ctx.writeStdout("hello from C++ in " + ctx.cwd() + "\n");
        return 0;
    });
    p.highlightRule("my-native", "bold-cyan");
    p.chromePill("top", "cpp", "C++", "cyan");
})
```

## Manual Build Commands

```sh
# macOS
clang++ $(ark-plugin sdk cflags) -O2 -shared -fPIC sdk/cpp/examples/native_demo.cpp -o native_demo.dylib

# Linux (dynamic glibc)
g++ $(ark-plugin sdk cflags) -O2 -shared -fPIC sdk/cpp/examples/native_demo.cpp -o native_demo.so

# Windows (MinGW / LLVM / Zig)
g++ $(ark-plugin sdk cflags) -O2 -shared sdk/cpp/examples/native_demo.cpp -o native_demo.dll
```
