<div align="center">

# ⚡ ark

### One native C++20 shell. Four languages. Zero wrappers. Runs everywhere.

**A from-scratch cross-platform interactive shell blending Bash, Zsh, Fish, PowerShell, and Nushell into a single fast binary — with native C/C++ & Rust plugin SDKs, full-custom mode, and zero-install SSH shipping (`assh`).**

[![CI](https://github.com/Hexadecimall/arkshell/actions/workflows/ci.yml/badge.svg)](https://github.com/Hexadecimall/arkshell/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/tag/Hexadecimall/arkshell?label=version&sort=semver&color=7aa2f7)](https://github.com/Hexadecimall/arkshell/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](https://en.cppreference.com/w/cpp/20)
[![Platforms](https://img.shields.io/badge/platforms-macOS%20%7C%20Linux%20%7C%20Windows-2ea043.svg)](#install)
[![Plugin SDKs](https://img.shields.io/badge/plugins-Rust%20%7C%20C%2B%2B%20%7C%20Shell-f7768e.svg)](#plugin-platform--sdks)
[![Stars](https://img.shields.io/github/stars/Hexadecimall/arkshell?style=social)](https://github.com/Hexadecimall/arkshell/stargazers)

<br>

[Install](#install) · [60-Second Tour](#60-second-tour) · [Multi-Shell Engine](#4-native-shell-languages) · [Interactive Features](#interactive-superpowers) · [Full-Custom Mode](#chrome--full-custom-mode) · [Plugin SDKs](#plugin-platform--sdks) · [`assh`](#assh--your-shell-on-any-remote) · [Configuration](#configuration) · [Building](#building)

</div>

<!-- Record a live GIF with `vhs demo/ark.tape` (see demo/) and uncomment:
<p align="center">
  <img src="demo/ark.gif" alt="ark in action — autosuggestions, live syntax highlighting, multi-shell syntax, and Nushell tables" width="760">
</p>
-->

```text
╭─ 📁 ~/projects/arkshell   main * ─────────────────────────────────── ⚙ 0 ─╮
│  ⚡ ark 0.8.0                                                             │
│  OS: macOS / Linux / Windows 11  ·  Bash · Zsh · Fish · PowerShell · Nu   │
│                                                                           │
│  14:32 ❯ echo $((2**10)) $((0xff))                                        │
│  1024 255                                                                 │
│  14:32 ❯ z=(one two); echo ${(U)z[1]}                      # auto Zsh     │
│  ONE                                                                      │
│  14:32 ❯ set msg "hi"; echo $msg (echo fish)               # auto Fish    │
│  hi fish                                                                  │
│  14:32 ❯ 1..4 | Where-Object { $_ -gt 2 } | ForEach-Object { $_ * 10 }    │
│  30                                                        # auto Pwsh    │
│  40                                                                       │
│  14:32 ❯ ls --co  [Tab → scraped live from man / --help]                  │
╰─ 👤 dev@workstation  ⏱ 12m04s ────────── ⚡ 84%  cpu 7%  mem 9.2/32.0G ───╯
```

<div align="center">
⭐ <strong>If ark earns a spot on your machine, star the repo</strong> — it helps a from-scratch shell reach <code>brew install arkshell</code> in Homebrew core.
</div>

---

## Why ark?

Most "modern shells" are a slow prompt theme or plugin bundle layered on top of Zsh. **ark is not a wrapper.** It has its own lexer, parser, expander, metadata globber, job controller, VT screen/scrollback engine, completion engine, and line editor — written from scratch in modern C++20 with zero runtime dependencies.

- **One binary, four native shell languages.** Bash, Zsh, Fish, and PowerShell syntax all run **natively inside ark** with `auto` detection enabled by default — no external shell emulation, no spawning sub-shells just to parse a snippet, and each language can be locked always-on or turned off per session.
- **Built for macOS, Linux, *and* native Windows 11.** First-class ConPTY + Win32 console support, native Windows backslash paths (`C:\Users\name` stays intact), PowerShell cmdlet & pipeline execution, and seamless Git Bash / Windows Terminal profiles.
- **Everything you usually install 6 plugins for — built in.** Context-aware fish-style autosuggestions, live syntax highlighting with instant red unknown-command validation, cross-platform man-page / `--help` / cmdlet flag completion, live & post-command autocorrect, 1-keypress package installs, universal variables, and structured Nushell-style tables.
- **Use ark's responsive HUD — or ditch 100% of it.** Keep the flush-aligned pinned top & bottom telemetry bars (with clean full-screen handoff for `vim`/`htop`/nested shells), switch to stock POSIX look (`ARK_DEFAULT_TERMINAL=1`), or enable **Full-Custom Mode** (`ARK_FULL_CUSTOM=1`) so Oh My Zsh, `~/.zshrc`, or your own custom prompt owns the entire shell.
- **Extend ark in Rust, C++, or shell scripts.** Load nanosecond in-process C/C++ shared libraries (`.dylib`/`.so`/`.dll`) via a stable C ABI, crash-isolated JSON-RPC 2.0 plugins in Rust (`ark-plugin-sdk`) or C++ (`ark_plugin.hpp`), or existing `.ark`/`.zsh`/`.bash`/`.fish`/`.ps1` plugins.
- **`assh user@host` — your shell on any remote box, zero install.** Ships the matching prebuilt `ark` over SSH, runs an ephemeral interactive session (`ARK_REMOTE=1`, writes nothing to disk), and deletes itself on exit or disconnect.

---

## Install

### macOS / Linux — Homebrew

```sh
brew install hexadecimall/arkshell/arkshell
```

### macOS / Linux — One-line installer (prebuilt release binary + SHA-256 verification, or `--from-source`)

```sh
curl -fsSL https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.sh | sh
```

### Windows 11 — One-line PowerShell installer (or Scoop)

```powershell
irm https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.ps1 | iex
```

Downloads `ark-*-windows-x86_64.zip` from GitHub Releases, verifies its SHA-256 checksum, installs `ark.exe` into `%USERPROFILE%\.local\bin` + the SDK into `%USERPROFILE%\.config\ark\sdk`, adds it to your User `PATH`, and runs `ark --setup`. (A Scoop manifest is also included at [`packaging/scoop/ark.json`](packaging/scoop/ark.json) and a Homebrew formula at [`packaging/homebrew/ark.rb`](packaging/homebrew/ark.rb).)

Windows Terminal profile example:

```json
{
  "name": "Ark",
  "commandline": "%USERPROFILE%\\.local\\bin\\ark.exe",
  "startingDirectory": "%USERPROFILE%"
}
```

Want to boot directly into an existing Git Bash / `.bashrc` setup with Full-Custom Mode?

```json
{
  "name": "Ark (Git Bash)",
  "commandline": "%USERPROFILE%\\.local\\bin\\ark.exe --full-custom=1 --custom-config=%USERPROFILE%\\.bashrc"
}
```

### Set ark as your login shell (macOS / Linux)

```sh
echo "$(command -v ark)" | sudo tee -a /etc/shells
chsh -s "$(command -v ark)"
```

<sub>Prebuilt binaries + SDKs for macOS (`arm64`), Linux (`x86_64`, `aarch64`), and Windows (`x86_64`) are published on [Releases](https://github.com/Hexadecimall/arkshell/releases). Building from source? See [Building](#building).</sub>

---

## 60-Second Tour

```sh
ark                                # launch ark interactively

# Real POSIX/Bash scripting — pipelines, redirections, arithmetic, compound commands
echo $((2**10)) $((0xff))          # 1024 255  (**, ternary, comma, hex/octal)
ls /nope 2>&1 | head -1            # fd redirection down a pipe
for f in *.md; do echo "$f"; done | wc -l
diff <(printf 'a\nb\n') <(printf 'a\nc\n')   # process substitution

# All 4 languages auto-detect natively by default (ARK_SYNTAX_*=auto)
ark -c 'z=(one two); echo ${(U)z[1]}'                                  # ONE (auto Zsh)
ark -c 'set x hi; echo $x (echo fish)'                                 # hi fish (auto Fish)
ark -c '1..4 | Where-Object { $_ -gt 2 } | ForEach-Object { $_ * 10 }' # 30 / 40 (auto PowerShell)
ARK_SYNTAX_ZSH=1 ark -c 'a=(one two); echo ${a[1]}'                    # one (locked 1-indexed Zsh)

# Native Windows paths stay intact (no mangled backslashes)
ark -c 'echo C:\Users\demo\projects'                                   # C:\Users\demo\projects

# Structured tables, metadata globs, universal vars, and zero-install SSH
ARK_NU_MODE=1 ark -c 'ls'          # bordered Nushell-style directory table
ls *(.mh-1)                        # regular files modified in the last hour
uvar EDITOR nvim                   # persists across every window AND reboot
assh you@server                    # your shell + editing on any box, zero remote install
```

---

## 4 Native Shell Languages

Ark implements Bash, Zsh, Fish, and PowerShell syntax **directly in C++** — no external shell emulation required. Every language defaults to **`auto`** (detected automatically when used) and can be locked always-on (`1`/`always`) or disabled (`0`/`off`) via config or CLI flags (`--syntax-<lang>=auto|1|0`):

| Setting | Default | What it unlocks natively |
|---|:---:|---|
| `ARK_SYNTAX_BASH` | `auto` | Full POSIX + Bash scripting: 0-indexed & associative arrays (`declare -a/-A`), `[[ ... ]]` with `=~` regex, `(( ... ))`, C-style `for (( ))`, `until`, `select`, `case ;&`/`;;&`, here-docs (`<<`/`<<-`/`<<'EOF'`) & here-strings (`<<<`), process substitution (`<(...)`/`>(...)`), `$'...'` ANSI-C quoting, `set -euo pipefail`, `shopt`, `extglob`, `PROMPT_COMMAND`, `bind`/`bind -x`, `complete`/`compgen`, `printf -v`, `mapfile`/`readarray`, `getopts`, `trap`, `coproc`. |
| `ARK_SYNTAX_ZSH` | `auto` | 1-indexed arrays (when locked or inside `.zsh` files), Zsh parameter expansion flags & modifiers (`${(U)x}`, `${(L)x}`, `${(C)x}`, `${(j:,:)a}`, `${(s:,:)x}`, `${(o)a}`, `${(u)a}`, `${x:t}`, `${x:h}`, `${x:r}`, `${x:e}`), anonymous functions `() { ...; } args`, `setopt`/`unsetopt`, `zstyle`, `autoload`, `emulate`, `compdef`, `bindkey`/`bindkey -s`, `zle -N` widgets, `add-zsh-hook`, `PROMPT`/`RPROMPT` `%`-escapes, metadata glob qualifiers (`*(.)`, `*(/)`, `*(.L+1000)`, `*(.mh-1)`), and Oh My Zsh configs. |
| `ARK_SYNTAX_FISH` | `auto` | Native Fish blocks (`if`/`for`/`while`/`switch`/`begin` ... `end`), `set` (`-g`/`-l`/`-x`/`-U`/`-e`/`-q`/`-a`), `(cmd)` command substitution, `and`/`or`/`not` combinators, `string` subcommands, `math`, `status`, `contains`, `count`, `path`, `abbr`, `functions`, `fish_add_path`, `emit` & `--on-event`/`--on-variable` hooks, Fish `bind`, and native `.fish` completion parsing. |
| `ARK_SYNTAX_PWSH` | `auto` | 40+ native in-process cmdlets (`Get-ChildItem`, `Get-Content`, `Set-Content`, `Test-Path`, `Select-String`, `Where-Object`, `ForEach-Object`, `Sort-Object`, `Select-Object`, `Measure-Object`, `ConvertFrom-Json`, `ConvertTo-Json`, `Get-Date`, `New-Guid`, `Start-Sleep`, `Join-Path`, `Split-Path`, etc.), `$env:VAR`, `$var = expr`, `1..N` ranges, `"str".ToUpper()` method calls, `&` call operator, `.ps1` execution, native Windows `C:\...` path handling, plus automatic `pwsh`/`powershell` fallback for .NET-only APIs. |

```sh
# Mix freely in auto mode — or lock one language on for a session:
ark --syntax-zsh=1
ark --syntax-pwsh=1
ark --syntax-fish=1
ark --syntax-bash=1 --syntax-zsh=0 --syntax-fish=0 --syntax-pwsh=0
```

---

## Interactive Superpowers

- **Context-aware autosuggestions** — Fish-style dim ghost text sourced from shared history, live `man` / `--help` / PowerShell-cmdlet flag scrapers (background-warmed as you type a command), programmable subcommands, files, and plugin providers (matches from the current directory take priority). Press `→` to accept one word, or `Tab` / `Ctrl-F` to accept the full line.
- **Live syntax highlighting & command validation** — Commands, builtins, functions, aliases, flags, strings, globs, redirections, and variables are colored as you type. Unknown commands flash red immediately — before you hit Enter — on macOS, Linux, and Windows.
- **Multi-engine Tab completion** — Combines:
  - Native `.ark` completions & Bash `complete` / `compgen`
  - Native `.fish` completion parser (reads Homebrew, Ghostty, system, and user dirs automatically)
  - Lazy Bash (`COMPREPLY`) and Zsh (`compadd`) completion bridges
  - Cross-platform flag scraper from `man` pages, `--help` output, and PowerShell cmdlet help (**works on macOS, Linux, and Windows**)
  - Background home-tree filesystem index (`ARK_INDEX=1`, rebuild with `ark-reindex`) so Tab can find files/tools fast
  - Custom completion folders (`ARK_COMPLETIONS_DIR`, `ARK_COMPLETION_DIRS`, managed live with `ark-completions`)
- **Typo tolerance & 1-keypress install offers** —
  - Spellcheck ("did you mean `git`?"), optional post-command autocorrect (`ARK_AUTOCORRECT=1`), and optional **live autocorrect** (`ARK_LIVE_AUTOCORRECT=1`: fixes typos as you press Space; one Backspace undoes)
  - Unknown real tool? Ark checks your system package manager (`brew`, `port`, `apt`, `dnf`, `pacman`, `zypper`, `apk`, `winget`, `scoop` + Homebrew reverse lookup like `rg` → `ripgrep`) and offers to install it with a single `y` keypress.
- **Multi-line editing, bracketed paste & keybindings** —
  - Bracketed paste (`?2004h`) and unbracketed multi-line paste execute multi-line commands cleanly without truncating after line 1
  - Trailing `\` continuations and open quotes/blocks prompt cleanly and cancel instantly on `Ctrl-C`
  - Rebind any key using Bash Readline (`bind`, `bind -x`, `bind -f ~/.inputrc`), Zsh (`bindkey`, `bindkey -s`, `zle -N`), Fish (`bind`), or Rust/C++ plugins
  - Full Emacs line editing (`Ctrl-A/E`, `Ctrl-K/U/W/Y`, `Alt-B/F/D`, `Ctrl-R` fuzzy reverse-i-search, `Ctrl-L` clear, `Ctrl-X Ctrl-E` edit live command in `$VISUAL`/`$EDITOR`/`nvim`)
  - **Built-in Neovim modal line-editing** (`export ARK_EDIT_MODE=nvim`, `set -o nvim` / `set -o vi`, or `bindkey -v`) — Insert/Normal/Visual/V-Line/Replace modes with DECSCUSR cursor shapes, `[NORMAL]`/`[VISUAL]`/`[REPLACE]` indicator, full motions (`w/W/b/B/e/E/f/F/t/T/;/,/%/0/^/$`), text objects (`iw/aw/i"/a"/i'/a'/i(/a(/i[/a[/i{/a{`), operators (`d/c/y/r/p/P/~`), undo/redo (`u`/`Ctrl-R`), dot-repeat (`.`), `/` fuzzy history search, and `vv` to open the live command buffer in `nvim`
- **Real job control & interactive Jobs Panel** — `Ctrl-Z`, `jobs`, `fg`, `bg`, `disown`, `wait`, plus an interactive live Jobs Panel (`Ctrl+Shift+J` or `ARK_JOBS_KEY`) to inspect, resume, or terminate background jobs.
- **Universal variables & live shared history** — `uvar NAME VALUE` syncs live across every open ark window *and* survives reboots; command history merges live across terminals (`private on|off` or `ARK_PRIVATE=1` pauses all disk writes).
- **Nushell mode & metadata globbing** — `ARK_NU_MODE=1` renders `ls` and JSON output as rounded, colorized tables; metadata globs filter files inline without `find` (`*(.)`, `*(/)`, `*(@)`, `*(x)`, `*(.L+1000)`, `*(.mh-2)`).

---

## Chrome & Full-Custom Mode

Ark adapts to however you like your terminal to look:

| Mode | How to enable | What you get |
|---|---|---|
| **Pinned HUD (default)** | Default (`ARK_CHROME=1`) | Flush-aligned top bar (cwd, git branch/dirty status, job count) + bottom bar (`user@host`, session uptime, battery, live CPU/RAM/GPU telemetry), automatic resize preservation, clean full-screen TUI handoff (`vim`, `less`, `htop`, nested `ark`), and a neofetch-style startup banner (`ARK_BANNER_LOGO=bolt\|ark\|none`, customizable accent & info fields). |
| **Plain / Inline / Stock** | `ARK_PLAIN_CHROME=1` · `ARK_CHROME_TOP=inline\|off` · `ARK_DEFAULT_TERMINAL=1` | Strip rounded pills, keep native terminal scrollback, or drop straight into a classic `user@host:cwd$` prompt with zero banner or chrome. |
| **Full-Custom Mode** | `ARK_FULL_CUSTOM=1` + `ARK_CUSTOM_CONFIG=~/.zshrc` | **Ditches 100% of Ark's chrome, HUD, banner, and default prompt** so your own config (`~/.zshrc`, Oh My Zsh, Powerlevel/Kali-style prompts, custom Bash/Fish rc files) owns the entire prompt and startup experience — while keeping Ark's native engine, live highlighting/validation, completions, and plugins. |

```sh
# Boot straight into your existing Zsh / Oh My Zsh setup:
ark --full-custom=1 --custom-config=~/.zshrc

# Boot into a custom Kali-style or Git Bash config:
ark --full-custom=1 --custom-config=~/.config/ark/kali-shell.zsh
```

`$CONFIG` always points to the active config file (`ARK_CUSTOM_CONFIG` when set, otherwise `~/.config/ark/ark.config`), and **`ark-config`** (alias `ark-settings`) opens whichever config is currently loaded in `$EDITOR`.

---

## Plugin Platform & Integrated Rust / C++ Toolchain

Ark ships a **self-contained, embedded C/C++ and Rust plugin platform** right inside the binary — no separate SDK download or repo checkout required. Build anything from a 20-line utility to a multi-crate Rust workspace or full native C++20 extension directly from the Ark prompt:

```sh
# Scaffold a full Rust or C++ project wired to Ark's embedded SDK
ark-plugin new my-app --rust           # Rust JSON-RPC 2.0 crate (add any crates.io deps!)
ark-plugin new my-fast --rust-native   # Rust native in-process cdylib (.dylib/.so/.dll)
ark-plugin new my-cpp --cpp            # C++20 native in-process shared library
ark-plugin new my-rpc --cpp-rpc        # C++20 JSON-RPC 2.0 executable
ark-plugin new my-c --c                # Pure C11 native shared library

# Build, live hot-reload (even on Windows .dll!), and install for startup
ark-plugin build my-app --load         # compile + load live into this session
ark-plugin build my-app --install      # compile + install into native-plugins/ or rpc-plugins/
ark-plugin rebuild my-app              # recompile + hot-reload live without restarting Ark
ark-plugin load ./quick_plugin.cpp     # instant compile (mtime-cached) & load a single .cpp/.c file
ark-plugin sdk                         # print or sync (~/.config/ark/sdk) embedded SDK headers & crate
```

Every plugin (Rust RPC, Rust `cdylib`, C/C++ native, C/C++ RPC) can register **custom commands**, **piped stdin handling** (`cat data | my-plugin`), **streaming live output**, **structured Nushell tables**, **in-shell `eval_capture`**, **interactive full-screen TUI handoff** (`run_interactive`), **shell env / cwd / alias / universal-variable (`uvar`) mutations**, **command history inspection**, **persistent per-plugin data directories**, **shell hooks** (`precmd`, `preexec`, `postexec`, `chpwd`, `command_not_found`, `exit`, `ghost_provider`), **custom Tab completions**, **live keybindings with line-editor buffer/cursor control**, **live syntax highlight rules**, and **custom status-bar pills**.

| Plugin Kind | Format | Auto-Load Folder | Best For |
|---|---|---|---|
| **Native In-Process (Rust `cdylib` / C / C++)** | `.dylib` / `.so` / `.dll` (C ABI v1.5) | `~/.config/ark/native-plugins/` | Nanosecond latency, direct `eval_capture`, history, TUI handoff, custom bars/banner/menu renderers, shadow-copied live hot-reload |
| **JSON-RPC 2.0 (Rust / C++ / Go / Zig / Python)** | Standalone executable | `~/.config/ark/rpc-plugins/` | Giant multi-crate Rust apps (`tokio`, `serde`, `git2`, `ratatui`, `rusqlite`), crash-isolated, works on static musl |
| **Shell Plugins** | `.ark`, `.zsh`, `.bash`, `.fish`, `.ps1` (or Fisher/OMZ dirs) | `~/.config/ark/conf.d/` & `plugins.list` | Existing Zsh / Oh My Zsh / Bash / Fish / PowerShell plugins |

### Community Plugin Registry

Search, inspect, install, update, and publish community plugins directly from Ark — backed by a lightweight, decentralized JSON index ([`registry/plugins.json`](registry/plugins.json)) with built-in **pure-C++20 SHA-256 verification**, HTTPS enforcement, TTL caching, live Tab completion of plugin names, and automatic Rust/C++/C compilation against Ark's embedded SDK:

```sh
ark-plugin search                          # browse the official plugin registry
ark-plugin search rust --lang rust-native  # filter by query, --tag, --lang, --from, or --json
ark-plugin show quick-marks                # inspect metadata, source, platforms, and install status
ark-plugin install quick-marks             # install from registry (or owner/repo, HTTPS URL, or path)
ark-plugin install cpp-sysinfo             # uses verified prebuilt binaries when available, else builds live!
ark-plugin install cpp-sysinfo --from-source
ark-plugin outdated                        # check installed registry plugins for newer versions
ark-plugin update                          # upgrade all outdated plugins (or one by name)
ark-plugin uninstall quick-marks           # unload & remove files + manifest entries
ark-plugin registry list | sync            # view or refresh configured registries
ark-plugin registry add team https://...   # add custom/private HTTPS or file:// registries
ark-plugin publish ./my-plugin --binary macos-arm64=./my-plugin.dylib  # generate ready-to-PR entry + SHA-256
```

Manage local & loaded plugins live from the prompt:

```sh
ark-plugin status                          # show active syntax modes & plugin counts
ark-plugin list                            # list loaded script, native, and RPC plugins
ark-plugin load ./my_plugin                # load .dylib/.so/.dll, RPC bin, .cpp/.c, project dir, or script
ark-plugin info my_plugin                  # inspect version, ABI, commands, hooks, completions (or registry card)
ark-plugin rebuild my_plugin               # rebuild from source & hot-reload live
ark-plugin unload my_plugin                # cleanly unload & unregister commands/hooks/keybinds/pills
```

See [registry/README.md](registry/README.md) for the registry schema, prebuilt binary artifacts, private registries, and submitting your plugin via PR.

### Rust Plugin Example (`ark-plugin-sdk` — JSON-RPC 2.0 or Native `cdylib`)

Zero external dependencies in the SDK itself — add any crates from crates.io right in `Cargo.toml`:

```rust
use ark_plugin_sdk::json::JsonValue;
use ark_plugin_sdk::{CompleteResponse, Completion, Plugin, Response};

fn main() {
    Plugin::builder("hello-rust", "0.8.0")
        .description("Example Rust plugin for Ark")
        .command("hello-rust", |ctx| {
            if ctx.args().first().map(String::as_str) == Some("table") {
                let mut row = JsonValue::object();
                row.set("crate", JsonValue::from("ark-plugin-sdk"));
                row.set("data_dir", JsonValue::from(ctx.data_dir()));
                return Response::table(JsonValue::array(vec![row]));
            }
            ctx.stream.stdout("streaming live from Rust...\n");
            Response::text(format!("hello from {}! (stdin={}B)\n", ctx.cwd(), ctx.stdin().len()))
        })
        .completer("hello-rust", |_ctx| {
            CompleteResponse::items(vec![Completion::new("table", "Render a Nu-style table")])
                .suppress_files(true)
        })
        .chrome_pill("top", "rust-pill", "rust", "cyan")
        .run();
}
```

Or build a **native in-process Rust `cdylib`** (`.dylib` / `.so` / `.dll`) with `ark-plugin new my-fast --rust-native` using `ark_plugin_sdk::export_native_plugin!`. See [sdk/rust/ark-plugin-sdk/README.md](sdk/rust/ark-plugin-sdk/README.md) and [demo_plugin.rs](sdk/rust/ark-plugin-sdk/examples/demo_plugin.rs).

### Native In-Process C++20 Plugin Example (`ark_native_plugin.hpp`)

```cpp
#include "ark_native_plugin.hpp"

ARK_DEFINE_NATIVE_PLUGIN("hello-cpp", "0.8.0", "In-process C++20 Ark plugin", [](ark::native::Plugin& p) {
    p.command("hello-cpp", "Say hi in-process", [](ark::native::Context& ctx, const std::vector<std::string>&) {
        auto [rc, out] = ctx.evalCapture("echo from-ark");
        ctx.writeStdout("fast native C++ in " + ctx.cwd() + " (eval rc=" + std::to_string(rc) + "): " + out);
        return 0;
    });
    p.highlightRule("hello-cpp", "bold-cyan");
    p.chromePill("top", "cpp-pill", "C++", "cyan");
})
```

```sh
ark-plugin load ./hello_cpp.cpp      # auto-compiles with embedded SDK + loads live!
hello-cpp
```

Prefer crash isolation or static Linux musl compatibility? Use `ark-plugin new my-rpc --cpp-rpc` ([`sdk/cpp/ark_plugin.hpp`](sdk/cpp/ark_plugin.hpp)). Full reference in [sdk/cpp/README.md](sdk/cpp/README.md).

---

## `assh` — Your Shell on Any Remote

Ever SSH into a fresh server and immediately miss your autosuggestions, syntax highlighting, and line editing?

```sh
assh user@server
```

1. `assh` probes the remote's `$(uname -s)-$(uname -m)` (e.g. `Linux-x86_64` or `Linux-aarch64`).
2. It looks up the matching prebuilt binary in `~/.config/ark/remotes/<OS>-<ARCH>/ark` (override with `$ARK_REMOTES`).
3. It copies it to a unique ephemeral path in the remote's home, launches it over an interactive PTY with `ARK_REMOTE=1` (strict private mode: writes **no** config and **no** history on the remote), and installs an `EXIT HUP INT TERM` cleanup trap so the binary is deleted even if your connection drops.

Pre-populate your local remote cache in one command:

```sh
mkdir -p ~/.config/ark/remotes/Linux-x86_64 ~/.config/ark/remotes/Linux-aarch64
make linux && cp ark-linux-x86_64 ~/.config/ark/remotes/Linux-x86_64/ark
make linux-arm64 && cp ark-linux-aarch64 ~/.config/ark/remotes/Linux-aarch64/ark
```

---

## ark vs. the Field

| Capability | **ark** | bash | zsh | fish | pwsh | nushell |
|---|:--:|:--:|:--:|:--:|:--:|:--:|
| Single native binary, zero runtime | ✅ | ✅ | ✅ | ✅ | ✕ (.NET) | ✅ |
| macOS + Linux + native Windows 11 | ✅ | MSYS/WSL | MSYS/WSL | MSYS/WSL | ✅ | ✅ |
| Bash + Zsh + Fish + PowerShell syntax built in | ✅ (`auto`) | Bash | Zsh | Fish | PowerShell | Nu only |
| Autosuggestions & live highlighting out of the box | ✅ | ✕ | plugins | ✅ | partial | partial |
| Cross-platform man / `--help` / cmdlet flag completion | ✅ | ✕ | partial | man only | cmdlets | partial |
| Built-in pinned HUD + full-custom takeover mode | ✅ | ✕ | theme | theme | ✕ | ✕ |
| Structured table output (`ls` / JSON) | ✅ | ✕ | ✕ | ✕ | ✅ | ✅ |
| In-process C/C++ + Rust JSON-RPC plugin SDKs | ✅ | loadables | modules | scripts | .NET | RPC |
| Run *your* shell over SSH, zero remote install (`assh`) | ✅ | ✕ | ✕ | ✕ | ✕ | ✕ |

---

## Configuration

On first launch, ark writes `~/.config/ark/ark.config` — a fully commented catalogue of every setting, ready to uncomment.

- **`$CONFIG`** — always holds the currently active config file path.
- **`ark-config`** (alias `ark-settings`) — opens `$CONFIG` in `$EDITOR`.
- **`ark-reload`** — re-sources `$CONFIG` live without restarting your shell.
- **`ark-plugin status`** — prints active language syntax modes and loaded plugins.
- **Safe upgrades** — when a new ark release adds settings, they are *appended* to your existing config after creating a backup; your own aliases/functions are never overwritten, deleted suggestions stay gone, and typos/deprecated variables print a nearest-match hint at startup.
- **CLI overrides** — any `ARK_*` variable can be passed per-launch as `--<kebab-case>=<val>` (e.g. `ark --chrome=0`, `ark --syntax-pwsh=1`, `ark --full-custom=1 --custom-config=~/.zshrc`).

### Common `ARK_*` Toggles

| Variable | Default | Purpose |
|---|:---:|---|
| `ARK_SYNTAX_BASH` / `_ZSH` / `_FISH` / `_PWSH` | `auto` | Native language modes (`auto`, `1`/`always`, `0`/`off`) |
| `ARK_FULL_CUSTOM` / `ARK_CUSTOM_CONFIG` | `0` / `""` | Ditch all Ark chrome/HUD/prompt and boot from your own config file(s) |
| `ARK_CHROME` / `ARK_CHROME_TOP` / `ARK_PLAIN_CHROME` | `1` / `pinned` / `0` | Configure pinned HUD bars (`pinned`, `inline`, `off`, or flat/plain) |
| `ARK_DEFAULT_TERMINAL` | `0` | Classic stock terminal look (`user@host:cwd$`, no banner/chrome) |
| `ARK_GHOST_TEXT` / `ARK_SYNTAX_HIGHLIGHT` / `ARK_VALIDATE` | `1` / `1` / `1` | Fish-style autosuggestions, live syntax colors, and red unknown-command checks |
| `ARK_AUTOCORRECT` / `ARK_LIVE_AUTOCORRECT` / `ARK_SPELLCHECK` | `0` / `0` / `1` | Post-command typo fix, live as-you-type typo fix, and "did you mean?" hints |
| `ARK_MANPAGE_COMPLETE` / `ARK_INDEX` | `1` / `1` | Live man/`--help`/cmdlet flag scraping & background home-tree completion index |
| `ARK_COMPLETIONS_DIR` / `ARK_COMPLETION_DIRS` | `~/.config/ark/completions` | Custom completion directories (all formats: `.ark`, `.fish`, Bash, Zsh) |
| `ARK_PLUGINS` / `ARK_RPC_PLUGINS` | `1` / `1` | Auto-load `conf.d/*`, `native-plugins/*`, `rpc-plugins/*`, and `plugins.list` |
| `ARK_PLUGIN_REGISTRY` / `_TTL` | official / `3600` | Override default plugin registry URL(s) and local cache TTL in seconds (`ARK_PLUGIN_ALLOW_INSECURE_HTTP=1` for plain HTTP) |
| `ARK_NU_MODE` | `0` | Render `ls` and JSON output as bordered Nushell-style tables |
| `ARK_BANNER` / `ARK_BANNER_LOGO` / `ARK_BANNER_ACCENT` | `1` / `bolt` / theme | Customize or disable the neofetch-style startup panel |
| `ARK_PACKAGE_MANAGER` | autodetect | Override (`brew`, `apt`, `pacman`, `winget`, …) or `""` to disable install offers |
| `ARK_PRIVATE` | `0` | Disable all history/disk writes for the session (also `private on\|off`) |

---

## Building

Requires a C++20 compiler (`clang++` or `g++`). Cross-compilation automatically detects `llvm c++`, MinGW-w64, or `zig c++`.

```sh
# Native build, test suite, and install
make                  # -> ./ark (or ark.exe on Windows)
make check            # 53+ integration tests + settings/spawn guards + 14 C++ unit test suites
make install          # -> /usr/local/bin/ark (ad-hoc signed on macOS) + assh  (PREFIX overridable)

# Cross-compile from macOS / Linux
make linux            # -> ./ark-linux-x86_64   (static musl via llvm c++, or glibc via zig c++)
make linux-arm64      # -> ./ark-linux-aarch64
make windows          # -> ./ark.exe            (native Windows 11 x86_64)
make windows-sign WIN_SIGN_CERT=cert.pem WIN_SIGN_KEY=key.pem   # optional Authenticode signing

# Test the Rust & C++ plugin SDKs
cargo test --manifest-path sdk/rust/ark-plugin-sdk/Cargo.toml
```

---

## Architecture

| Directory / Module | Responsibility |
|---|---|
| `src/lexer.*`, `src/parser.*`, `src/ast.h`, `src/token.h` | Hand-written shell lexer & recursive-descent AST parser |
| `src/expand.*`, `src/exec.*`, `src/builtins.*`, `src/jobs.*` | Parameter/arithmetic/brace/glob expansion, pipelines, redirections, builtins, job control |
| `src/compat.*`, `src/compat_builtins.*`, `src/fish_compat.*`, `src/pwsh_compat.*` | Native Bash, Zsh, Fish, and PowerShell syntax & builtin engines |
| `src/edit.*`, `src/input.*`, `src/highlight.*`, `src/prompt_expand.*` | Raw-mode line editor, keybindings (`bind`/`bindkey`/`zle`), live highlighter, `PS1`/`PROMPT` |
| `src/complete.*`, `src/completer.*`, `src/arkfeatures.*`, `src/pkgmgr.*` | Multi-engine Tab completion, man/`--help` scraper, home indexer, `uvar`, spellcheck, pkg offers |
| `src/chrome.*`, `src/vtmodel.*`, `src/scrollback*`, `src/jobspanel.*`, `src/nucapture.*` | Pinned HUD bars, resize-safe scrollback/VT model, Jobs Panel, Nushell table renderer |
| `src/plugins.*`, `src/plugin_dev.*`, `src/plugin_registry.*`, `src/hooks.*`, `src/config_sync.*` | Script/native-ABI/JSON-RPC v2 plugin host, embedded SDK toolchain, SHA-256 verified plugin registry, shell hooks, config sync |
| `src/platform*.cpp`, `src/win_compat.h` | Cross-platform OS layer (macOS / Linux POSIX + Windows ConPTY / Win32 / DLL loader) |
| `sdk/rust/ark-plugin-sdk/`, `sdk/cpp/`, `registry/` | Zero-dependency Rust crate, C ABI v1.5 header, C++20 SDKs, official plugin registry & starter plugins |
| `tests/` | Integration cases (`tests/cases/*.ark`), C++ unit tests, PTY VT driver, source guards |

---

## Contributing & License

Contributions, bug reports, and multi-shell syntax edge-case repros are very welcome — see [CONTRIBUTING.md](CONTRIBUTING.md).

Licensed under the **MIT License** — see [LICENSE](LICENSE).
