# Contributing to ark

Thanks for wanting to help — ark is a from-scratch shell and there's a lot of
surface area, so contributions of all sizes are welcome.

## Getting set up

```sh
git clone https://github.com/Hexadecimall/arkshell.git
cd arkshell
make            # -> ./ark   (needs a C++20 compiler: clang++ or g++)
make check      # integration tests + settings/spawn guards + C++ unit tests
make windows    # -> ./ark.exe (cross-compile via llvm c++, MinGW-w64, or zig c++)
make linux      # -> ./ark-linux-x86_64 (cross-compile via llvm c++ or zig c++)
make linux-arm64 # -> ./ark-linux-aarch64
```

Run the shell without the status-bar chrome while developing:

```sh
ARK_CHROME_TOP=off ./ark -c 'echo $((2**10))'
```

## Before you open a PR

- **Add a test.** Bug fix → a failing test that your change makes pass. New
  behavior → a unit test in the relevant `tests/*_test.cpp` and/or an
  integration case in `tests/cases/`.
- `make check` (`make test && make unittest`) must be green. CI runs on macOS, Linux, and Windows.
- Match the surrounding style (the codebase favors dense, well-commented C++
  with a *why* on the non-obvious bits).
- Keep changes focused — one logical change per PR is easier to review.

## Good first issues

- Native Bash, Zsh, Fish, or PowerShell syntax edge cases (report a snippet that misbehaves — repros are gold).
- Missing expansions/builtins.
- Completion and highlighting edge cases.

## Reporting bugs

Open an issue with the exact input and what you expected vs. got, e.g.:

```
ARK_CHROME_TOP=off ark -c '<your command>'
# got:      ...
# expected: ...   (what bash/zsh do)
```

That format makes almost any shell bug reproducible in seconds. Thanks!
