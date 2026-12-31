# r/commandline (and r/unix) post

Reddit is allergic to marketing. Lead with the interesting technical thing, show
the GIF, be a person. Don't cross-post the identical text everywhere on the same
day — reword per sub.

## Title

`ark v0.8.0: a from-scratch C++20 shell (macOS/Linux/Windows) with native Bash/Zsh/Fish/PowerShell syntax, Rust/C++ plugins, and zero-install SSH`

## Body

I got tired of "modern shells" all being config layers over zsh, so I wrote one
from scratch in C++20 — its own lexer, parser, expander, globber, job control,
completion engine, and line editor, running natively on macOS, Linux, and
Windows 11.

Highlights in v0.8.0:
- **`assh user@host`** ships the matching prebuilt `ark` binary over SSH, runs
  it ephemerally (`ARK_REMOTE=1`, writes nothing to disk), and removes it on exit.
  Your autosuggestions, highlighting, and prompt work on any remote box with
  zero install.
- **Native Bash, Zsh, Fish, and PowerShell syntax** built in (`auto` by default,
  or lock any language on). Runs Zsh parameter flags, Fish `set`/`end`, and
  40+ in-process PowerShell cmdlets & pipelines right in the same shell — plus
  Windows `C:\...` paths stay intact.
- **Built-in interactive UX — or Full-Custom Mode**: fish-style autosuggestions,
  live syntax highlighting & red unknown-command validation, cross-platform
  man/`--help`/cmdlet flag completion, `uvar` universal variables, Nushell-style
  tables (`ARK_NU_MODE=1`), and a pinned HUD with clean TUI handoff. Or set
  `ARK_FULL_CUSTOM=1` and hand everything to your existing `~/.zshrc` / Oh My Zsh.
- **Rust & C/C++ plugin SDKs**: load in-process `.dylib`/`.so`/`.dll` libraries
  or crash-isolated JSON-RPC 2.0 plugins for commands, streaming, tables,
  completions, keybinds, highlighting, and status-bar pills.

[GIF]

Repo (MIT): https://github.com/Hexadecimall/arkshell
Install: `brew install hexadecimall/arkshell/arkshell`, `curl -fsSL .../install.sh | sh`, or grab `ark.exe` from Releases.

Would love feedback from people who live in the terminal — especially tricky
Bash/Zsh/Fish/PowerShell edge cases!

---

## r/unix angle (reword the title)

`I wrote a cross-platform interactive shell from scratch in C++20 (own parser, expander, job control, C ABI + JSON-RPC plugins) — feedback welcome`

Keep the body similar but lean more on the internals (parser/expander/job
control/ABI) and less on the eye-candy, since r/unix skews lower-level.
