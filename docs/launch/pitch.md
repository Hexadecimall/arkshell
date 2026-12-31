# Pitch, taglines & GitHub metadata

## GitHub repo description

Paste into the repo's "About" box (gear icon on the repo home page). Keep it
crisp and front-load the hook:

> From-scratch C++20 shell (macOS/Linux/Windows) with native Bash/Zsh/Fish/PowerShell syntax, Rust/C++ plugins & `assh`.

Shorter alt:

> One native C++20 shell: Bash, Zsh, Fish, PowerShell & Nushell built in, Rust/C++ plugin SDKs, and zero-install SSH (`assh`).

## GitHub topics (Add topics → drives search/discovery)

```
shell  cli  terminal  command-line  cpp  cpp20  bash  zsh  fish  powershell  nushell
posix  interactive-shell  ssh  plugins  rust  macos  linux  windows  developer-tools
```

Also: set the website field to the repo's Releases page, and pin the repo on
your profile.

## One-liners (X / Mastodon / Bluesky / link previews)

- "ark v0.8.0: a from-scratch C++20 shell for macOS, Linux & Windows — native Bash/Zsh/Fish/PowerShell syntax, in-process C++ & Rust plugins, and `assh` to run your shell over SSH with nothing installed remotely."
- "Most 'modern shells' are zsh with a hat on. ark isn't — own lexer, parser, expander, line editor, job control, and 4 native shell languages in one binary."
- "I wrote a whole shell so I could `assh you@server` and have my autosuggestions, highlighting, and prompt on a box that's never heard of it — then delete itself on exit."

## Elevator paragraph (for blog posts / newsletters / Discord)

ark is a from-scratch cross-platform interactive shell in C++20 — not a config
layer over zsh. It has its own lexer, parser, expander, metadata globber, job
controller, completion engine, and line editor, running natively on macOS,
Linux, and Windows 11. Bash, Zsh, Fish, and PowerShell syntax all run natively
with automatic detection; autosuggestions, live command validation, cross-platform
man/`--help` flag completion, pinned telemetry bars (or full-custom mode for
Oh My Zsh / `~/.zshrc`), Nushell-style tables, and Rust + C/C++ plugin SDKs are
built in. `assh user@host` ships the matching binary over SSH for an ephemeral
session with zero remote install. One binary, MIT-licensed, CI-tested on macOS,
Linux, and Windows.

## The honest framing (use everywhere — it converts better than hype)

v0.8.0 is battle-tested across macOS, Linux, and Windows 11 with a large test
suite, but full 100% bug-for-bug compatibility across four separate shell
ecosystems is a massive surface area. Saying what works great and welcoming
repro snippets for edge cases earns real trust.
