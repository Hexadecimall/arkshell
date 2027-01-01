# Contributing to ark

Thanks for wanting to help — ark is a from-scratch cross-platform shell with a
wide surface area, so contributions of every size are welcome.

## Getting set up

```sh
git clone https://github.com/Hexadecimall/arkshell.git
cd arkshell
make                 # -> ./ark   (needs a C++20 compiler: clang++ or g++)
make check           # integration tests + settings/spawn guards + C++ unit tests
make linux           # -> ./ark-linux-x86_64 (cross-compile via llvm c++ or zig c++)
make linux-arm64     # -> ./ark-linux-aarch64
make windows         # -> ./ark.exe (cross-compile via llvm c++, MinGW-w64, or zig c++)
```

Test the plugin SDKs as well when touching `src/plugins.*` or `sdk/`:

```sh
# Rust JSON-RPC 2.0 SDK
cargo test --manifest-path sdk/rust/ark-plugin-sdk/Cargo.toml

# C++ Native In-Process & JSON-RPC examples (macOS example; swap .dylib -> .so / .dll)
clang++ -std=c++20 -O2 -shared -fPIC -Isdk/cpp sdk/cpp/examples/native_demo.cpp -o /tmp/native_demo.dylib
clang++ -std=c++20 -O2 -Isdk/cpp sdk/cpp/examples/rpc_demo.cpp -o /tmp/rpc_demo
```

Run the shell without the status-bar chrome while developing:

```sh
ARK_CHROME_TOP=off ./ark -c 'echo $((2**10))'
```

## Before you open a PR

- **Add a test.** Bug fix → a failing test that your change makes pass. New
  behavior → a unit test in the relevant `tests/*_test.cpp` and/or an
  integration case in `tests/cases/`.
- **Settings guard.** Any new `ARK_*` environment variable read in `src/` must
  also be registered in `arkcfg::knownSettings()` (`src/config_sync.cpp`) and
  documented in `arkDefaultConfig()` (`src/builtins.cpp`). `make check` enforces
  this automatically via `tests/settings_coverage.sh`.
- **Builtin spawn guard.** Builtins in `src/builtins.cpp` must invoke external
  programs through `runProgramForBuiltin()` rather than raw `fork`/`exec` calls
  (`tests/builtin_spawn_guard.sh`).
- `make check` (`make test && make unittest`) must be green. CI builds and tests
  on macOS, Linux, and Windows (including the Rust and C++ plugin SDKs).
- Match the surrounding style (dense, well-commented C++20 with a *why* on
  non-obvious platform or terminal behavior).
- Keep changes focused — one logical change per PR is easiest to review.

## Good first issues

- Native Bash, Zsh, Fish, or PowerShell syntax edge cases (repro snippets are gold).
- Additional PowerShell native cmdlets or Fish/Zsh builtin flags.
- Completion, highlighting, and Windows ConPTY / terminal-emulator edge cases.
- Example plugins using `sdk/rust/ark-plugin-sdk` or `sdk/cpp/` — or submitting a community plugin to `registry/plugins.json` (run `ark-plugin publish <path>` to generate a ready-to-PR entry; see [registry/README.md](registry/README.md)).

## Reporting bugs

Open an issue with the exact input and what you expected vs. got, e.g.:

```sh
ARK_CHROME_TOP=off ark -c '<your command>'
# got:      ...
# expected: ...   (what bash/zsh/fish/pwsh do)
```

That format makes almost any shell bug reproducible in seconds. Thanks!
