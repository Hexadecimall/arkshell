# ark audit — parity tracker & engineering status (`v0.8.0`)

Originally cross-validated via a static read of every subsystem, differential
testing against `/bin/bash` and `/bin/zsh`, and an ASAN/UBSAN sweep. Items
marked `✅` are implemented and covered by `make check` (53+ integration cases,
14 C++ unit test suites, plus Windows/Linux cross-platform smoke checks).

---

## TIER 0 — Silent wrong behavior (RESOLVED ✅)

- ✅ **0.1** `set -e` / `-u` / `-o pipefail` / `-x` (`errexit`, `nounset`, `pipefail`, `xtrace`, plus `-f`/`-n`/`--posix`/`-o`).
- ✅ **0.2** `$IFS` word-splitting honored across unquoted expansions and `read`.
- ✅ **0.3** `read` flags (`-r`, `-p`, `-s`, `-n`, `-t`, `-a`, `-d`).
- ✅ **0.4** `VAR=x cmd` env-prefix works inside pipelines and builtins.
- ✅ **0.5** Permission-denied returns exit code `126` (distinct from `127` command-not-found).
- ✅ **0.6** Unbalanced quotes/substitutions report syntax errors cleanly (and prompt for continuation interactively).
- ✅ **0.7** `read < missingfile` fails immediately with exit code `1` instead of hanging.
- ✅ **0.8** Missing input-redirect file prints a clear file error with exit code `1` (no bogus spellcheck/127).

## TIER 1 — Core scripting syntax (RESOLVED ✅)

- ✅ **1.1** Indexed & associative arrays (`a=(1 2 3)`, `${a[@]}`, `${a[i]}`, `${#a[@]}`, `+=(...)`, `declare -a/-A`, Bash 0-indexed & Zsh 1-indexed modes).
- ✅ **1.2** `[[ ... ]]` conditional with glob `==`/`!=`, regex `=~` (`BASH_REMATCH` / `MATCH`), `<`/`>`, file tests, and boolean grouping.
- ✅ **1.3** `{ ...; }` in-shell command grouping.
- ✅ **1.4** `$'...'` ANSI-C quoting (`\n`, `\t`, `\xNN`, `\uNNNN`, octal escapes).
- ✅ **1.5** `<<<` here-strings and `<<`/`<<-`/`<<'EOF'` here-docs.
- ✅ **1.6** `for (( i=0; i<n; i++ ))` C-style arithmetic loops.
- ✅ **1.7** `until` loops.
- ✅ **1.8** `(( expr ))` arithmetic command and `let`.
- ✅ **1.9** Process substitution `<(cmd)` and `>(cmd)`.
- ✅ **1.10** `case` patterns supporting `*`, `?`, `[...]`, extglob, and `;&` / `;;&` fallthrough.
- ✅ **1.11** Subshell-body functions `func() ( ... )` and Zsh anonymous functions `() { ...; } args`.
- ✅ **1.12** Anchored `${x/#pat/r}` / `${x/%pat/r}`, `select`, extglob `@(...)`/`!(...)`/`+(...)`/`*(...)`/`?(...)`.

## TIER 2 — Builtins & special variables (RESOLVED ✅)

- ✅ **2.1** Builtin `printf` including `%q` and `-v var`.
- ✅ **2.2** `eval`.
- ✅ **2.3** `shift`.
- ✅ **2.4** `:` colon no-op builtin.
- ✅ **2.5** `trap` (`EXIT`, `INT`, `ERR`, `DEBUG`, `RETURN`, signals).
- ✅ **2.6** `getopts` (`$OPTIND`, `$OPTARG`).
- ✅ **2.7** `exec` (process replacement and persistent fd redirections).
- ✅ **2.8** Special vars: `$RANDOM`, `$SECONDS`, `$FUNCNAME`, `$LINENO`, `$-`, `$_`, `$SHLVL`, `$SHELL`, `$CONFIG`.
- ✅ **2.9** `${!var}` indirect expansion, `~user` tilde, `${x:?msg}` error form, Zsh expansion flags `${(U)x}`, modifiers `:t/:h/:r/:e`.
- ✅ **2.10** `$PIPESTATUS` / `$pipestatus`.
- ✅ **2.11** `let`, `declare`/`typeset`/`local`, `readonly`, `shopt`, `setopt`, `unsetopt`, `zstyle`, `autoload`, `emulate`.
- ✅ **2.12** `type -a/-p/-t`, `export -p`, `cd -` echoes target, `pushd`/`popd`/`dirs`.
- ✅ **2.13** Real builtins: `command`, `builtin`, `wait`, `kill`, `umask`, `hash`, `times`, `true`, `false`, `:`, `mapfile`/`readarray`, `disown`, `coproc`.

## TIER 3 — Interactive parity & beyond (RESOLVED ✅ + ONGOING)

- ✅ **3.1** Programmable per-command completion: native `.ark` + `complete`/`compgen`, Fish `.fish` parser, lazy Bash (`COMPREPLY`) & Zsh (`compadd`) bridges, cross-platform man/`--help`/PowerShell-cmdlet scraper, home-tree indexer, custom dirs (`ark-completions`).
- ✅ **3.2** Bracketed paste (`?2004h`) + unbracketed multi-line paste execution.
- ✅ **3.3** Full `PS1` / Zsh `PROMPT` / `RPROMPT` expansion + git dirty/branch status + **Full-Custom Mode** (`ARK_FULL_CUSTOM=1`, Oh My Zsh support).
- ✅ **3.4** UTF-8 / `wcwidth` display-width handling & resize-preserving screen redraw (macOS, Linux, Windows 11).
- ✅ **3.5** Prefix history search (`history-search-backward/forward`) & customizable keybindings (`bind`, `bind -x`, `bindkey`, `zle -N`, Fish `bind`).
- ✅ **3.6** History dedup, `HISTIGNORE`/`HISTCONTROL`, live cross-window sharing, `private` mode.
- ✅ **3.7** History expansion (`!!`, `!$`, `!prefix`, `^old^new`).
- ✅ **3.8** `Ctrl-L` clear-screen, `Ctrl-R` incremental search, `Ctrl+Shift+J` interactive Jobs Panel.
- ✅ **3.9** Native multi-language auto-syntax (Bash, Zsh, Fish, PowerShell), native Windows 11 ConPTY port, and Rust + C/C++ (in-process ABI + JSON-RPC 2.0) plugin SDKs.
- 🟡 **Ongoing polish**: Full modal vi-mode keymap (`set -o vi` / `bindkey -v` full text-objects), multi-line recalled block editing, and deeper Oh My Zsh / ble.sh / PowerShell .NET edge cases as reported.
