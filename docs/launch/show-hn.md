# Show HN post

## Title (pick one — keep it plain, HN dislikes hype)

- `Show HN: Ark – a from-scratch C++20 shell with native Bash, Zsh, Fish, and PowerShell syntax`
- `Show HN: Ark – a cross-platform C++20 shell that ships itself over SSH with zero remote install`
- `Show HN: Ark – one from-scratch C++20 shell blending Bash, Zsh, Fish, PowerShell, and Nushell`

## URL

https://github.com/Hexadecimall/arkshell

## Body (first comment — post this right after submitting)

I've been building ark (v0.8.0), a cross-platform interactive shell written from
scratch in C++20 for macOS, Linux, and native Windows 11. It's not a config
layer or plugin bundle on top of zsh — it has its own lexer, parser, expander,
metadata globber, job control, completion engine, and line editor. Writing the
whole stack let me build a few things a wrapper can't:

- **`assh user@host`** copies the matching prebuilt ark binary to a remote over
  SSH, runs it in ephemeral private mode (`ARK_REMOTE=1`, writes nothing to
  disk), and deletes it on exit or disconnect — so your autosuggestions,
  highlighting, and line editing work on any box with zero remote install.
- **Four native shell languages (`auto` by default).** Bash, Zsh (including
  1-indexed arrays, parameter flags, ZLE, `setopt`, Oh My Zsh), Fish (`set`,
  `(cmd)`, `end`, `string`, `abbr`), and PowerShell (40+ native in-process
  cmdlets, `$env:`, pipelines, Windows `C:\...` path preservation, plus `pwsh`
  fallback for .NET APIs) all run directly inside ark.
- **Built-in interactive features — plus Full-Custom Mode.** Context-aware
  autosuggestions, live syntax highlighting with instant unknown-command
  validation, cross-platform man-page / `--help` / cmdlet flag completion,
  Nushell-style tables, `uvar` universal variables, and a responsive pinned HUD
  with automatic TUI handoff. Or flip `ARK_FULL_CUSTOM=1` and hand 100% of the
  chrome and prompt over to your own `~/.zshrc` or custom config.
- **Rust & C/C++ plugin SDKs.** Load nanosecond in-process C/C++ shared
  libraries (`.dylib`/`.so`/`.dll`) over a stable C ABI or crash-isolated
  JSON-RPC 2.0 plugins written in Rust (`ark-plugin-sdk`, zero deps) or C++ —
  extending commands, streaming output, tables, completions, live keybindings,
  syntax highlight rules, hooks, and status-bar pills.

Everything builds into a single native binary with zero external runtime
dependencies and runs through unit + integration + SDK tests in CI on macOS,
Linux, and Windows. Covering four shell languages means there will always be
obscure edge cases — repro snippets are super welcome!

Happy to go deep on any of the internals: the multi-syntax parser/expander, the
Windows ConPTY port, the C ABI / JSON-RPC plugin host, or the resize-safe HUD
and TUI handoff.
