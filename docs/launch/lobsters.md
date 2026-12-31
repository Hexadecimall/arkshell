# Lobste.rs post

Lobsters is invite-only and low-tolerance for self-promo, but a genuinely
technical from-scratch project fits. You must have an account (invite required).

## Submit as

- URL: https://github.com/Hexadecimall/arkshell
- Tags: `unix`, `c++`, `release` (mark it as authored if it's your own work — Lobsters requires the "I am the author" checkbox)

## Suggested comment (Lobsters wants substance, not a pitch)

A from-scratch cross-platform interactive shell in C++20 (v0.8.0) — own lexer,
parser, expander, metadata globber, job control, completion engine, and raw-mode
line editor across macOS, Linux, and native Windows 11 (ConPTY).

Some of the more interesting pieces to build:
- Native multi-language parsing & builtins for Bash, Zsh, Fish, and PowerShell
  (all auto-detected by default, lockable per-language) without shelling out to
  wrappers.
- Both an in-process C ABI v1 shared-library loader (`.dylib`/`.so`/`.dll`) and
  a JSON-RPC 2.0 plugin host (with zero-dependency Rust and C++20 SDKs) capable
  of live streaming, structured tables, Tab completions, and editor keybindings.
- `assh`: ships the matching prebuilt binary (including static musl Linux
  builds) to a remote over SSH, runs in private `ARK_REMOTE=1` mode, and cleans
  up via trap on exit/disconnect.

Happy to talk about the expander, pipeline/job-control wiring, Windows ConPTY
abstraction, or plugin ABI design. Always looking for subtle scripting edge
cases.
