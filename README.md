<div align="center">

# ⚡ ark

**A from-scratch cross-platform interactive shell — blending Bash, Zsh, Fish, PowerShell, and Nushell in one C++20 binary.**

No bash or zsh underneath. ark has its *own* lexer, parser, expander, globber, job control, completion engine, and line editor — plus fish-style autosuggestions, live syntax highlighting, a responsive pinned status bar, multi-shell compatibility (Bash, Zsh, Fish, PowerShell), native JSON-RPC plugins, and the ability to run itself over SSH on a box that's never heard of it.

[![CI](https://github.com/Hexadecimall/arkshell/actions/workflows/ci.yml/badge.svg)](https://github.com/Hexadecimall/arkshell/actions/workflows/ci.yml)
[![release](https://img.shields.io/github/v/tag/Hexadecimall/arkshell?label=release&sort=semver)](https://github.com/Hexadecimall/arkshell/releases)
[![license](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C)](https://en.cppreference.com/w/cpp/20)
[![platform](https://img.shields.io/badge/platform-macOS%20%7C%20Linux%20%7C%20Windows-lightgrey)](#install)
[![stars](https://img.shields.io/github/stars/Hexadecimall/arkshell?style=social)](https://github.com/Hexadecimall/arkshell/stargazers)

<br>

<!-- Demo GIF: record with `vhs demo/ark.tape` (see demo/), commit the output to
     demo/ark.gif, then this image goes live. Until then it 404s gracefully. -->
<img src="demo/ark.gif" alt="ark in action — autosuggestions, syntax highlighting, and a nushell-style table" width="720">

<br>

⭐ **If ark makes you smile, star it** — it's how a from-scratch shell earns the notability to reach `brew install arkshell` from Homebrew core.

</div>

## Install

**macOS / Linux — Homebrew:**

```sh
brew install hexadecimall/arkshell/arkshell
```

**Any Unix — one-line installer** (builds from source, no Homebrew needed):

```sh
curl -fsSL https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.sh | sh
```

**Windows (native `ark.exe`, ConPTY + PowerShell & Git Bash support):**

Download `ark.exe` from the [Releases](https://github.com/Hexadecimall/arkshell/releases) page (or build via `make windows`), place it on your `PATH` (for example `%USERPROFILE%\.local\bin\ark.exe`), and point a Windows Terminal profile at it.

<sub>Prebuilt binaries for macOS, Linux (`x86_64` / `aarch64`), and Windows (`x86_64`) are on the [Releases](https://github.com/Hexadecimall/arkshell/releases) page. From source: see [Building](#building). Arch/AUR: `yay -S arkshell` (coming soon).</sub>

## 60-second tour

```sh
ark                              # drop into ark (or set it as your login shell, below)

# it's a real shell — pipelines, redirection, arithmetic, the works
echo $((2**10))                  # 1024   (** ternary comma hex/octal all work)
ls /nope 2>&1 | head -1          # fd-redirection: stderr down the pipe
for f in *.md; do echo "$f"; done | wc -l

# the stuff bash makes you install plugins for — built in:
#  · dim ghost-text autosuggestions from your history + the current dir (→ to accept)
#  · live syntax highlighting; unknown commands flash red before you hit Enter
#  · Tab completes flags straight from a command's man page + fish/bash/zsh completions

# all 4 languages auto-detect natively by default (`ARK_SYNTAX_*=auto`), or lock one on with =1
ark -c 'z=(one two); echo ${(U)z[1]}'                                  # ONE (auto Zsh)
ark -c 'set x hi; echo $x (echo fish)'                                 # hi fish (auto Fish)
ark -c '1..4 | Where-Object { $_ -gt 2 } | ForEach-Object { $_ * 10 }' # 30 / 40 (auto PowerShell)
ARK_SYNTAX_ZSH=1 ark -c 'a=(one two); echo ${a[1]}'                    # one (locked 1-indexed Zsh)

ARK_NU_MODE=1 ark -c 'ls'        # nushell-style bordered table
uvar EDITOR nvim                 # a variable that persists across windows AND reboots
assh you@server                  # your shell + editing on a box with nothing installed
```

Everything above is one native binary. No runtime, no plugin manager, no framework.

## Why ark?

Most "modern shells" are a config layer on top of zsh. **ark isn't.** It's a real shell written from zero in C++20 — which means it can do things a plugin can't:

- **`assh user@host` — your shell, on any box, with nothing installed there.** ark ships the matching prebuilt binary over SSH, runs it as your interactive shell, and deletes it on exit. No install, no config left behind on the remote. Your fish-style editing, your prompt, everywhere.
- **Responsive pinned status bar with clean TUI handoff** — cwd + git branch + jobs up top, `user@host` + session time + live CPU/memory/GPU down bottom, flush-aligned across all window widths with automatic full-screen handoff for editors, pagers, and TUIs. Or disable all chrome with `ARK_CHROME=0` / `ARK_FULL_CUSTOM=1`.
- **Use your existing configs and plugins across shells** — Bash, Zsh (including Oh My Zsh, ZLE, `setopt`, `zstyle`), Fish, and PowerShell syntax/cmdlets can be enabled individually or together, alongside native in-process C/C++ plugins (`.dylib`/`.so`/`.dll`) and JSON-RPC 2.0 plugins in Rust, C++, Go, Zig, or Python.
- **One native binary across macOS, Linux, and Windows.** `make && make install`. No runtime, no framework.

## Features

- **Full POSIX / Bash / Zsh / Fish / PowerShell language** — pipelines, `&&`/`||`/`;`, subshells, `if`/`for`/`while`/`until`/`case`/`select`, functions, `local`, `break`/`continue`/`return`, here-docs (`<<`, `<<-`, `<<'EOF'`), here-strings (`<<<`), process substitution (`<(...)` / `>(...)`), sparse & associative arrays, redirections, and background jobs with real job control (Ctrl-Z/`fg`/`bg`).
- **Rich expansion** — `${VAR:-def}` `${VAR#pfx}` `${VAR%sfx}` `${VAR/a/b}` `${VAR:off:len}`, Zsh expansion flags & modifiers, `$(cmd)`, arithmetic `$(( ))` / `(( ))`, brace expansion `{a,b}`/`{1..9}`, recursive `**` globs, tilde, and `$env:VAR` (PowerShell).
- **Native multi-language syntax with `auto` for every language** — Bash, Zsh, Fish, and PowerShell are implemented natively inside ark (no external shell emulation required). Each language defaults to `auto` (`ARK_SYNTAX_BASH`, `ARK_SYNTAX_ZSH`, `ARK_SYNTAX_FISH`, `ARK_SYNTAX_PWSH`), auto-detecting its syntax on demand, or can be locked always-on (`1`/`always`) or turned off (`0`/`off`, also via `--syntax-<lang>=...`).
- **Native PowerShell & Windows path support** — 40+ native in-process cmdlets (`Get-ChildItem`, `Get-Content`, `Set-Content`, `Test-Path`, `Select-String`, `Where-Object`, `ForEach-Object`, `Sort-Object`, `Measure-Object`, `ConvertFrom-Json`, `ConvertTo-Json`, `New-Guid`, etc.), `$env:VAR` / `$var = val`, `&` call operator, `.ps1` execution, native Windows paths (`C:\Users\name` keeps its backslashes intact), and instant PowerShell expression/pipeline evaluation with automatic `pwsh`/`powershell` fallback for .NET APIs.
- **Full-custom mode (`ARK_FULL_CUSTOM=1`) & `$CONFIG`** — ditches all Ark HUD, chrome, banner, and prompt so your own config (`ARK_CUSTOM_CONFIG=~/.zshrc`, Oh My Zsh, custom prompts, etc.) owns the entire shell experience; `$CONFIG` always points to the active config file, and `ark-config` (alias `ark-settings`) opens whichever config you currently have loaded.
- **fish-style autosuggestions** — dim ghost text from history + files, context-aware (a match from the current directory wins). Accept with →/Ctrl-F/Tab.
- **Real-time syntax highlighting** — commands, flags, strings, variables colored as you type; unknown commands flagged before you hit Enter.
- **Multi-engine Tab completion** — native `.ark` completions, Fish `.fish` completions, lazy Bash (`COMPREPLY`) and Zsh (`compadd`) completion bridges, a background home-tree index, cross-platform man-page / `--help` / PowerShell-cmdlet flag completion (macOS, Linux, and Windows), and custom completion folders (`ARK_COMPLETIONS_DIR`, `ARK_COMPLETION_DIRS`, `ark-completions`).
- **Custom keybindings & bracketed multi-line paste** — rebind keys using Bash Readline (`bind`, `bind -x`, `bind -f ~/.inputrc`), Zsh (`bindkey`, `bindkey -s`, `zle -N`), or Fish (`bind <key> <action>`); multi-line clipboard pastes and trailing-`\` continuations work cleanly in the line editor.
- **Native C/C++ & Rust JSON-RPC plugin system** — load `.ark`, `.zsh`, `.bash`, `.fish`, `.ps1`, native in-process shared libraries (`.dylib`/`.so`/`.dll` via [sdk/cpp/ark_plugin_abi.h](sdk/cpp/ark_plugin_abi.h) & [sdk/cpp/ark_native_plugin.hpp](sdk/cpp/ark_native_plugin.hpp)), or crash-isolated JSON-RPC 2.0 executables ([sdk/rust/ark-plugin-sdk](sdk/rust/ark-plugin-sdk) for Rust, [sdk/cpp/ark_plugin.hpp](sdk/cpp/ark_plugin.hpp) for C++) with custom commands, streaming output, structured Nu-style tables, hooks, Tab completions, keybinds, highlight rules, ghost-text providers, and status-bar pills (`ark-plugin`, `ARK_PLUGINS`, `ARK_RPC_PLUGINS`).
- **Metadata globbing** — `*.log(.mh-1)` (modified in the last hour), `*(/)` (dirs), `*(.L+1000)` (files over 1000 bytes), `*(x)` (executable), and more.
- **Universal variables & live shared history** — `uvar NAME VALUE` persists across every window *and* survives reboot; history syncs live across tabs/panes (`private` pauses it).
- **Spelling correction & install hints** — `gti` → "did you mean `git`?"; an unknown-but-real tool offers to install it via your package manager (`brew`/`apt`/`dnf`/`pacman`/`winget`/`scoop`…), one keypress.
- **nushell mode** — `ls` and JSON output as bordered, colorized tables (`ARK_NU_MODE=1`).

## Multi-shell syntax & custom config examples

```sh
# All 4 native languages default to `auto` — lock one always-on (`1`) or turn it off (`0`):
export ARK_SYNTAX_BASH=auto       # auto-detect Bash syntax (1 = always 0-indexed arrays, extglob)
export ARK_SYNTAX_ZSH=auto        # auto-detect Zsh syntax (1 = always 1-indexed arrays, Zsh expansions)
export ARK_SYNTAX_FISH=auto       # auto-detect Fish syntax (1 = always `set`, `(cmd)`, `end`, `and`/`or`)
export ARK_SYNTAX_PWSH=auto       # auto-detect PowerShell syntax (1 = always PowerShell syntax)

# Or run from the command line without editing ark.config:
ark --syntax-pwsh=1
ark --syntax-zsh=1
ark --full-custom=1 --custom-config=~/.zshrc
```

## Plugin SDKs (Rust & C++)

Ark ships zero-dependency SDKs so you can extend commands, Tab completions, live keybindings, syntax highlighting, hooks, ghost text, streaming output, structured tables, and status-bar pills:

- **Rust crate (`sdk/rust/ark-plugin-sdk`)**: JSON-RPC 2.0 SDK with zero external dependencies — add any crates from crates.io in your plugin (`serde`, `git2`, `tokio`, `ratatui`, etc.). See [sdk/rust/ark-plugin-sdk/README.md](sdk/rust/ark-plugin-sdk/README.md) and [demo_plugin.rs](sdk/rust/ark-plugin-sdk/examples/demo_plugin.rs).
- **C / C++ Native In-Process SDK (`sdk/cpp/ark_plugin_abi.h`, `sdk/cpp/ark_native_plugin.hpp`)**: load `.dylib` / `.so` / `.dll` libraries directly in-process via a stable C ABI. Auto-loaded from `~/.config/ark/native-plugins/`.
- **C++ JSON-RPC 2.0 SDK (`sdk/cpp/ark_plugin.hpp`)**: single-header crash-isolated C++20 SDK that works everywhere including static musl Linux builds. Auto-loaded from `~/.config/ark/rpc-plugins/`. See [sdk/cpp/README.md](sdk/cpp/README.md).

## ark vs. the field

| | ark | bash | zsh | fish | pwsh |
|---|:--:|:--:|:--:|:--:|:--:|
| From-scratch native binary | ✅ | ✅ | ✅ | ✅ | ✕ |
| macOS + Linux + native Windows | ✅ | MSYS/WSL | MSYS/WSL | MSYS/WSL | ✅ |
| Bash + Zsh + Fish + PowerShell compat | ✅ | Bash | Zsh | Fish | PowerShell |
| Autosuggestions out of the box | ✅ | ✕ | plugin | ✅ | plugin |
| Syntax highlighting out of the box | ✅ | ✕ | plugin | ✅ | ✅ |
| Pinned status bar (built in) | ✅ | ✕ | ✕ | ✕ | ✕ |
| Run your shell over SSH, zero remote install | ✅ | ✕ | ✕ | ✕ | ✕ |

## Use ark as your login shell

```sh
echo "$(brew --prefix)/bin/ark" | sudo tee -a /etc/shells
chsh -s "$(brew --prefix)/bin/ark"
```

## Configuration

On first run ark writes `~/.config/ark/ark.config` — a fully commented catalogue of every setting, ready to uncomment. `$CONFIG` always holds the active config path; edit whichever config is loaded with `ark-config` (alias `ark-settings`), reload live with `ark-reload`, and inspect active language/plugin modes with `ark-plugin status`. Every feature is an `ARK_*` toggle documented there. Want it to look like a stock shell? `export ARK_DEFAULT_TERMINAL=1`. Want to hand complete control over to an existing `~/.zshrc` or custom config? `export ARK_FULL_CUSTOM=1` and `export ARK_CUSTOM_CONFIG="$HOME/.zshrc"`.

When a new ark release adds settings, they're **appended** to your existing config — your own aliases and functions are never rewritten, even when a shipped example shares their name. A backup is written first, and deleting a suggestion you don't want makes it stay gone. Anything you actively set that ark no longer understands is reported at startup, with a nearest-match hint if it looks like a typo.

## Building

Requires a C++20 compiler (`clang++` or `g++`); cross-compilation auto-detects `llvm c++`, MinGW-w64, or `zig c++`.

```sh
make                # -> ./ark (native host binary)
make check          # integration tests + settings/spawn guards + C++ unit tests
make install        # -> /usr/local/bin/ark + assh  (PREFIX overridable)

# Cross-compile targets (auto-detects llvm c++, MinGW-w64, or zig c++)
make linux          # -> ./ark-linux-x86_64
make linux-arm64    # -> ./ark-linux-aarch64
make windows        # -> ./ark.exe
```

## License

MIT — see [LICENSE](LICENSE).
