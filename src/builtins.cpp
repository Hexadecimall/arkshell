#include "builtins.h"
#include "chrome.h"
#include "compat.h"
#include "compat_builtins.h"
#include "completer.h"
#include "fish_compat.h"
#include "hooks.h"
#include "plugins.h"
#include "pwsh_compat.h"
#include "scrollback_session.h"
#include "complete.h"
#include "exec.h"
#include "expand.h"
#include "arkfeatures.h"
#include "value.h"
#include "history.h"
#include "input.h"
#include "lexer.h"
#include "parser.h"
#include "platform.h"
#include "win_compat.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <sys/stat.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

const char* arkDefaultConfig() {
    return R"CFG(
# ark.config -- sourced at startup (interactive sessions), like ~/.zshrc.
# Your aliases, exports, and functions here persist across sessions. Everything
# under the catalogue below is COMMENTED -- uncomment only what you want.
#   ark-config     edit the active config ($CONFIG; alias: ark-settings)
#   ark-reload     re-read it into the running shell (no restart)

# --- YOUR SETTINGS -----------------------------------------------------------
# alias ll='ls -la'
# alias gs='git status'
# export EDITOR=nvim        # your editor for `ark-config`

# =============================================================================
#  EVERYTHING ARK CAN DO  --  every knob below; uncomment to change a default
# =============================================================================

# --- FEATURES ON BY DEFAULT (set to 0 to turn OFF) ---------------------------
# export ARK_GHOST_TEXT=0          # fish-style autosuggestions (dim ghost text)
# export ARK_SYNTAX_HIGHLIGHT=0    # colored command line as you type
# export ARK_VALIDATE=0            # red unknown-command highlight as you type
# export ARK_CHROME=0              # pinned top + bottom status bars
# export ARK_AUTOCD=0              # type a directory name to cd into it
# export ARK_SPELLCHECK=0          # "did you mean X?" on an unknown command
# export ARK_BREW_SUGGEST=0        # brew reverse lookup for install hints (rg->ripgrep)
# export ARK_MANPAGE_COMPLETE=0    # Tab-complete flags from man pages / --help / PowerShell cmdlets
# export ARK_BANNER=0              # neofetch-style startup panel (logo + sysinfo)
# export ARK_INDEX=0               # background home-tree index (Tab finds anything)
# export ARK_FRESHLINE=0           # auto-add a newline when output lacks a final one
# export ARK_LS_COLOR=0            # colorized `ls` (dirs / symlinks / executables)
# export ARK_EXIT_CODE=0           # show a failed command's exit code (red X N)
# export ARK_CLEAR_ON_ENTER=0      # clear the screen when switching INTO ark
# export ARK_CLEAR_ON_EXIT=0       # clear the screen when switching OUT of ark

# --- FEATURES OFF BY DEFAULT (set to 1 to turn ON) ---------------------------
# export ARK_NU_MODE=1             # nushell-style: `ls` prints a bordered table
# export ARK_AUTOCORRECT=1         # auto-fix a typo'd command and run it (gti->git)
# export ARK_AUTOCORRECT_PREFER=binary  # tie-break autocorrect toward $PATH binaries
#                                  #   (default: your own functions/aliases win)
# export ARK_LIVE_AUTOCORRECT=1    # fix a typo AS YOU TYPE (space commits; one Backspace undoes)
# export ARK_AUTO_PATH=1           # run a program found only in the index, not $PATH
# export ARK_PRIVATE=1             # start in private mode (nothing saved to history)
# export ARK_OVERLAY=1             # EXPERIMENTAL: PTY compositor (fixed bars + scrollback)

# --- LOOK & FEEL -------------------------------------------------------------
# export ARK_CHROME_TOP=pinned     # top bar: pinned (default; fixed, NO scrollback) |
#                                  #   inline (scrolls, keeps scrollback) | off
# export ARK_PLAIN_CHROME=1        # keep the pinned bars but flat/plain (no rounded pills)
# export ARK_DEFAULT_TERMINAL=1    # look like stock bash: no chrome/banner, user@host:cwd$
# export ARK_FULL_CUSTOM=1         # ditch ALL Ark chrome/HUD/banner/prompt; let your config own everything
# export ARK_CUSTOM_CONFIG=""      # custom startup config file(s), colon-separated (e.g. ~/.zshrc)
# export ARK_BANNER_LOGO=ark       # bolt (default lightning) | ark (wordmark) | none
# export ARK_BANNER_ACCENT=purple  # blue/green/red/purple/pink/cyan/yellow/orange or hex 7aa2f7
# export ARK_BANNER_INFO=os,cpu,mem  # ssh,os,kernel,shell,host,cpu,mem,uptime (or 'all')
# export ARK_BANNER_SUBTITLE="heaven"  # a tagline under the logo
# export ARK_CTRLC=append          # Ctrl-C shows ^C after the line (default: its own line)
# export ARK_SCROLLBACK=1          # EXPERIMENTAL owned scrollback (opt-in): wheel up
#                                  #   to scroll back through output, pinned bars stay
# export ARK_SCROLLBACK_LINES=10000  # lines the owned scrollback retains
# export ARK_JOBS_KEY=7            # raw control byte (0-31) that opens the jobs panel,
#                                  #   for terminals that can't send a distinct Ctrl+Shift+J

# --- COMMAND-NOT-FOUND: OFFER TO INSTALL IT ----------------------------------
# On an unknown command (not a close typo) ark offers to install it -- press y
# (no Enter). unset = autodetect (brew/port on macOS; apt/dnf/pacman/zypper/apk on
# Linux; winget/scoop on Windows). "" = off. A path or name forces one.
# export ARK_PACKAGE_MANAGER=""
# export ARK_PACKAGE_MANAGER=/opt/homebrew/bin/brew
# export ARK_PACKAGE_MANAGER=pacman

# --- COMPLETION --------------------------------------------------------------
# Tab accepts the ghost suggestion if shown, else completes the word. The index
# (ARK_INDEX) lets Tab find any file/program by name; `ark-reindex` rebuilds it.
# export ARK_INDEX_ROOTS="$HOME:/opt"                # index roots (default: $HOME)
# export ARK_SEARCH_DIRS="$HOME/bin:$HOME/scripts"   # extra dirs completed by FULL path
# export ARK_TAB_MENU=1             # interactive inline Tab-completion menu (0 = classic static list)
# export ARK_TAB_LIST_THRESHOLD=15  # >N matches (when ARK_TAB_MENU=0): ask "Tab again to list"
# export ARK_COMPLETE_NATIVE=1      # ~/.config/ark/completions/*.ark + `complete`
# export ARK_COMPLETE_FISH=1        # native .fish completion parser (Homebrew/Ghostty/system/user)
# export ARK_COMPLETE_BASH=1        # lazy bash completion bridge (COMPREPLY)
# export ARK_COMPLETE_ZSH=1         # lazy zsh completion bridge (compadd)
# export ARK_COMPLETE_EXTERNAL_DIRS=1 # also read other shells'/apps' completion dirs automatically
# export ARK_COMPLETIONS_DIR="$HOME/.config/ark/completions" # primary completions folder (all formats)
# export ARK_COMPLETION_DIRS=""     # colon-separated extra completion folders to read from

# --- NATIVE MULTI-LANGUAGE SYNTAX & PLUGINS ----------------------------------
# Bash, Zsh, Fish, and PowerShell are built natively into ark (no external shell
# emulation required). Each language defaults to "auto" (detect & activate when
# seen), and can be locked always-on ("1" / "always") or disabled ("0" / "off").
# export ARK_SYNTAX_BASH=auto       # auto = detect Bash syntax; 1 = always Bash (0-indexed arrays, extglob)
# export ARK_SYNTAX_ZSH=auto        # auto = detect Zsh syntax; 1 = always Zsh (1-indexed arrays, Zsh expansions/globs)
# export ARK_SYNTAX_FISH=auto       # auto = detect Fish syntax; 1 = always Fish (`set`, `(cmd)`, `end`, `and`/`or`)
# export ARK_SYNTAX_PWSH=auto       # auto = detect PowerShell syntax; 1 = always PowerShell (cmdlets, `$env:`, pipelines)
# export ARK_PLUGINS=1              # auto-load conf.d/*, native-plugins/* (.dylib/.so/.dll), & plugins.list
# export ARK_RPC_PLUGINS=1          # external JSON-RPC 2.0 plugins in ~/.config/ark/rpc-plugins/
# export ARK_SDK_DIR="$HOME/.config/ark/sdk"  # where `ark-plugin sdk/new/build` materializes the C/C++ & Rust SDKs
# export ARK_PLUGIN_REGISTRY="https://raw.githubusercontent.com/Hexadecimall/arkshell/main/registry/plugins.json"
# export ARK_PLUGIN_REGISTRY_TTL=3600           # registry index cache lifetime in seconds (0 = always refresh)
# export ARK_PLUGIN_ALLOW_INSECURE_HTTP=0       # set 1 only if using a private plain-HTTP plugin server

# --- ADVANCED / PERFORMANCE --------------------------------------------------
# export ARK_DSR_MS=60             # cursor-position query timeout, ms (lower = snappier)

# --- POWER FEATURES (built-in commands, not toggles) -------------------------
# private [on|off]   pause writing history/disk this session
# uvar NAME VALUE    universal var: persists across ALL windows AND survives reboot
# history / history -c   shared live across windows; -c clears it
# ark-reload         re-source this file      ark-reindex   rebuild the index
# Metadata globbing:  *(.)=files *(/)=dirs *(@)=symlinks *(x)=exec
#   *(.L+1000)=>1000 bytes (Lk/Lm/Lg)   *(.mh-2)=modified <2h (m units h/d/w; -/+)
# Line editing:  right-arrow accepts ONE word of the suggestion; Tab/Ctrl-F take all.
# export ARK_EDIT_MODE=emacs        # emacs (default) | nvim (Neovim modal editing: Esc=Normal, v=Visual, vv/Ctrl-X Ctrl-E=open $EDITOR/nvim)

# --- KEYBINDINGS (Bash `bind`, Zsh `bindkey` + `zle -N`, Fish `bind`) --------
# Customize keybindings right in ark.config (supports built-in widgets, macros,
# shell commands via `bind -x`, and custom ZLE functions via `zle -N`):
# bind '"\e[A": history-search-backward'       # prefix history search on Up
# bind '"\e[B": history-search-forward'        # prefix history search on Down
# bind '"\C-p": previous-history'              # Ctrl-P older history
# bind -x '"\C-g": git status'                 # run shell command on Ctrl-G
# bindkey -s '^O' 'ls -la\n'                   # Zsh macro binding
#
# --- ALIASES / FUNCTIONS (examples) ------------------------------------------
# alias la='ls -A'
# alias ..='cd ..'
# mkcd() { mkdir -p "$1" && cd "$1"; }
# greet() { echo "hi, ${1:-world}"; }

# =============================================================================
#  REFERENCE  --  the ark language (always on; a cheat sheet, nothing to enable)
# =============================================================================
#  EXPANSION
#    $VAR  ${VAR}  ${VAR:-default}  ${VAR:+alt}  ${#VAR}
#    ${VAR#pfx} ${VAR##pfx}  strip prefix (## longest)  -> basename: ${p##*/}
#    ${VAR%sfx} ${VAR%%sfx}  strip suffix (%% longest)  -> dirname:  ${p%/*}
#    ${VAR/a/b}  ${VAR//a/b}  replace first / all       ${VAR:off:len}  substring
#    $(cmd)  `cmd`  cmd sub    $(( 2+3*4 ))  arithmetic (+ - * / % << >> & | ^ && ||)
#    {a,b,c} {1..9} {a..z}  brace exp    *  ?  [abc]  **/  globs    ~  home
#    "$x" '$x'  quoting        $? $$ $# $@ $* $0  special params
#  CONTROL FLOW
#    if COND; then ..; elif ..; else ..; fi     for x in LIST; do ..; done
#    while COND; do ..; done    case WORD in pat) .. ;; *) .. ;; esac
#    for (( i=0; i<n; i++ )); do ..; done        C-style arithmetic loop
#    break [N]  continue [N]  return [N]   cmd && cmd || cmd ; cmd   ! cmd  ( sub )
#  TESTS & ARITHMETIC
#    [[ EXPR ]]   ==/!= (glob)  =~ (regex)  < > (string)  &&  ||  !  ( )
#                 -e -f -d -r -w -x -s -L  -z/-n str  -eq -ne -lt -le -gt -ge  -nt -ot -ef
#    (( EXPR ))   arithmetic command (exit 0 iff nonzero); assignment + i++ take effect
#    let 'i = i + 1'   let i++     arithmetic as a normal command
#  FUNCTIONS   name() { ..; }    function name { ..; }    local VAR=val
#  REDIRECTION  > >> < 2>  |  &   << EOF   <<'EOF' (literal)   <<- EOF (strip tabs)
#  BUILTINS  cd pwd echo(-n -e) export unset set type read alias unalias let
#            pushd popd dirs source(.) return local break continue jobs fg bg exit
#            private uvar history  ark-config (ark-settings) ark-reload ark-reindex
#            ark-plugin ark-completions pwsh-eval bind bindkey zle
#  POWERSHELL $env:VAR  $env:VAR="val"  & cmd  Get-ChildItem/Get-Content/Test-Path/...
#            unknown Verb-Noun cmdlets & .ps1 files automatically bridge to pwsh
#  LINE EDITING  Ctrl-A/E  Ctrl-K/U kill  Ctrl-W word  Ctrl-Y yank  Alt-</>  Ctrl-R
#            Tab complete   ->/Ctrl-F accept suggestion   Up/Down history
)CFG";
}

// ── Nushell-flavored `ls` (ARK_NU_MODE=1) ──────────────────────────────────
static std::string nuHumanSize(off_t bytes) {
    const char* units[] = {"B", "K", "M", "G", "T"};
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; u++; }
    char buf[32];
    if (u == 0) snprintf(buf, sizeof(buf), "%lld B", (long long)bytes);
    else snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
    return buf;
}

static std::string nuRelTime(time_t t, time_t now) {
    long d = (long)(now - t);
    if (d < 0) d = 0;
    char buf[32];
    if (d < 60) snprintf(buf, sizeof(buf), "%lds ago", d);
    else if (d < 3600) snprintf(buf, sizeof(buf), "%ldm ago", d / 60);
    else if (d < 86400) snprintf(buf, sizeof(buf), "%ldh ago", d / 3600);
    else snprintf(buf, sizeof(buf), "%ldd ago", d / 86400);
    return buf;
}

// Renders a nushell-style bordered table of a directory's entries. Columns:
// index, name, type, size, modified. The rounded box-drawing borders and
// column layout are nushell's signature look.
static int nuLs(const std::string& dir, time_t now) {
    DIR* d = opendir(dir.c_str());
    if (!d) { std::cerr << "ls: cannot open " << dir << "\n"; return 1; }
    struct Row { std::string idx, name, type, size, mod, color; };
    std::vector<Row> rows;
    struct dirent* e;
    std::vector<std::string> names;
    while ((e = readdir(d)) != nullptr) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        if (!n.empty() && n[0] == '.') continue; // hide dotfiles, like plain ls
        names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    int i = 0;
    for (const auto& n : names) {
        struct stat st;
        std::string full = dir + "/" + n;
        Row r;
        r.idx = std::to_string(i++);
        r.name = n;
        if (stat(full.c_str(), &st) == 0) {
            r.type = S_ISDIR(st.st_mode) ? "dir" : "file";
            r.size = S_ISDIR(st.st_mode) ? "" : nuHumanSize(st.st_size);
            r.mod = nuRelTime(st.st_mtime, now);
        }
        // Name color by type (lstat so a symlink is detected, not its target):
        // symlink cyan, dir blue, executable green, plain file uncolored.
        struct stat lst;
        if (lstat(full.c_str(), &lst) == 0) {
            if (S_ISLNK(lst.st_mode)) r.color = "\x1b[36m";
            else if (S_ISDIR(lst.st_mode)) r.color = "\x1b[34m";
            else if (lst.st_mode & S_IXUSR) r.color = "\x1b[32m";
        }
        rows.push_back(std::move(r));
    }
    // Column widths (header vs widest cell).
    const char* hdr[5] = {"#", "name", "type", "size", "modified"};
    size_t w[5] = {1, 4, 4, 4, 8};
    for (auto& r : rows) {
        std::string* c[5] = {&r.idx, &r.name, &r.type, &r.size, &r.mod};
        for (int k = 0; k < 5; k++) w[k] = std::max(w[k], c[k]->size());
    }
    auto pad = [](const std::string& s, size_t width) { return s + std::string(width - s.size(), ' '); };
    auto rule = [&](const char* l, const char* m, const char* r) {
        std::string out = l;
        for (int k = 0; k < 5; k++) { for (size_t j = 0; j < w[k] + 2; j++) out += "\xe2\x94\x80"; out += (k < 4 ? m : r); }
        return out;
    };
    const std::string V = "\xe2\x94\x82"; // │
    std::cout << rule("\xe2\x95\xad", "\xe2\x94\xac", "\xe2\x95\xae") << "\n"; // ╭┬╮
    std::cout << V;
    for (int k = 0; k < 5; k++) std::cout << " " << pad(hdr[k], w[k]) << " " << V;
    std::cout << "\n" << rule("\xe2\x94\x9c", "\xe2\x94\xbc", "\xe2\x94\xa4") << "\n"; // ├┼┤
    for (auto& r : rows) {
        std::string* c[5] = {&r.idx, &r.name, &r.type, &r.size, &r.mod};
        std::cout << V;
        for (int k = 0; k < 5; k++) {
            if (k == 1 && !r.color.empty()) // color the name text; pad in plain spaces
                std::cout << " " << r.color << r.name << "\x1b[0m"
                          << std::string(w[k] - r.name.size(), ' ') << " " << V;
            else
                std::cout << " " << pad(*c[k], w[k]) << " " << V;
        }
        std::cout << "\n";
    }
    std::cout << rule("\xe2\x95\xb0", "\xe2\x94\xb4", "\xe2\x95\xaf") << "\n"; // ╰┴╯
    return 0;
}

// `ls`: in nushell mode (ARK_NU_MODE=1) render a bordered table; otherwise
// exec the real /bin/ls so default behavior is unchanged.
static int b_ls(const std::vector<std::string>& argv, ShellState& state) {
    const char* nu = getenv("ARK_NU_MODE");
    if (nu && std::string(nu) == "1") {
        // The nu table only renders a SINGLE directory with no options. The old
        // code took argv[1] as the directory unconditionally, so `ls -la` tried
        // to open a directory literally named "-la" ("ls: cannot open -la"). If
        // the user passed ANY flag or more than one path, the table can't show
        // it -- fall through to the real ls so `ls -la`, `ls -l`, `ls a b` all
        // behave exactly as expected.
        int paths = 0;
        bool hasFlag = false;
        std::string dir;
        for (size_t i = 1; i < argv.size(); i++) {
            if (!argv[i].empty() && argv[i][0] == '-') hasFlag = true; // -la, -l, "-"
            else { if (++paths == 1) dir = argv[i]; }
        }
        if (!hasFlag && paths <= 1) {
            if (dir.empty()) dir = state.cwd;
            if (dir.empty()) dir = ".";
            return nuLs(dir, time(nullptr));
        }
        // else: fall through to the real /bin/ls passthrough below
    }
    // Passthrough to the real ls, COLORIZED by default (dirs/symlinks/exec/etc.,
    // like `ls --color` or most distros' default alias). ARK_LS_COLOR=0 disables.
    // BSD/macOS ls colorizes when CLICOLOR is set (and stdout is a tty); GNU ls
    // takes --color=auto -- so pick the right mechanism per platform. Any explicit
    // color flag the user passes comes AFTER and wins.
    bool lsColor = !(getenv("ARK_LS_COLOR") && std::string(getenv("ARK_LS_COLOR")) == "0");

    // Build the real-ls argv once so BOTH the owned-scrollback capture path and
    // the direct-spawn fallback use identical arguments.
    std::vector<std::string> lsArgv;
    lsArgv.push_back("ls");
#if defined(__APPLE__)
    if (lsColor) setenv("CLICOLOR", "1", 1);   // BSD ls reads this from the env
#else
    if (lsColor) lsArgv.push_back("--color=auto");
#endif
    for (size_t i = 1; i < argv.size(); i++) lsArgv.push_back(argv[i]);

    // Route the real ls through the sanctioned helper so its output lands in the
    // scrollback RING (wheel-scrollable) exactly like every other external
    // command. Before this, `ls` -- an ark builtin that just execs /bin/ls --
    // wrote straight to the tty, bypassing the ring, so it couldn't be scrolled
    // back (the "can't scroll ls" bug). ls is line-oriented, so interactive=false.
    return runProgramForBuiltin(lsArgv, state, /*interactive=*/false);
}

static int b_clear(const std::vector<std::string>&, ShellState&) {
    // Clear the screen AND ark's owned-scrollback ring. Drop DECSTBM first so
    // \x1b[2J clears the entire viewport cleanly, wipe scrollback (\x1b[3J),
    // and home to (1,1). Signal ForceReseed so doReassertChromeAfterCommand()
    // unconditionally repaints the pinned bars and parks the cursor at the TOP
    // of the scroll region (row 2 with top bar, row 1 without) without relying
    // on DECSC/DECRC or DSR (which can place the prompt at the bottom on
    // Windows ConPTY / Sodium after `cls` / `clear`).
    scrollback::clearRing();
    if (isatty(STDOUT_FILENO)) {
        std::cout << "\x1b[r\x1b[2J\x1b[3J\x1b[1;1H" << std::flush;
        fflush(stdout);
        chromeRequestForceReseed();
    } else {
        std::cout << "\x1b[H\x1b[2J\x1b[3J" << std::flush;
    }
    return 0;
}

static int b_cd(const std::vector<std::string>& argv, ShellState& state) {
    bool quiet = false;
    size_t argIdx = 1;
    while (argIdx < argv.size() && argv[argIdx].size() >= 2 && argv[argIdx][0] == '-') {
        if (argv[argIdx] == "--") { argIdx++; break; }
        bool allFlags = true;
        for (size_t k = 1; k < argv[argIdx].size(); k++) {
            char f = argv[argIdx][k];
            if (f == 'q') quiet = true;
            else if (f == 's' || f == 'L' || f == 'P') {}
            else { allFlags = false; break; }
        }
        if (!allFlags) break;
        argIdx++;
    }
    std::string target = argIdx < argv.size() ? argv[argIdx] : (getenv("HOME") ? getenv("HOME") : "/");
    // `cd -` returns to the previous directory (OLDPWD) and echoes it, like
    // bash/zsh. OLDPWD is tracked in the shell's own vars (and mirrored to the
    // environment so child processes see it).
    bool printResult = false;
    if (target == "-") {
        auto it = state.vars.find("OLDPWD");
        if (it == state.vars.end() || it->second.empty()) {
            std::cerr << "cd: OLDPWD not set\n";
            return 1;
        }
        target = it->second;
        printResult = !quiet;
    }
    std::string prevCwd = state.cwd;
    if (::chdir(target.c_str()) != 0) {
        std::cerr << "cd: " << target << ": No such file or directory\n";
        return 1;
    }
    char buf[PATH_MAX];
    if (::getcwd(buf, sizeof(buf))) state.cwd = buf;
    if (state.cwd != prevCwd && !prevCwd.empty()) {
        state.fishDirPrev.push_back(prevCwd);
        state.fishDirNext.clear();
    }
    state.vars["OLDPWD"] = prevCwd;
    state.vars["PWD"] = state.cwd;
    ::setenv("OLDPWD", prevCwd.c_str(), 1);
    ::setenv("PWD", state.cwd.c_str(), 1);
    if (printResult) std::cout << state.cwd << "\n";
    if (!quiet && state.cwd != prevCwd) arkhooks::runChpwd(state.cwd, prevCwd, state);
    return 0;
}

static int b_exit(const std::vector<std::string>& argv, ShellState& state) {
    int code = state.lastStatus;
    if (argv.size() > 1) {
        char* end = nullptr;
        long v = std::strtol(argv[1].c_str(), &end, 10);
        if (end == argv[1].c_str() || *end != '\0') {
            std::cerr << "exit: " << argv[1] << ": numeric argument required\n";
            arkhooks::runExit(state);
#ifdef _WIN32
            if (state.subshellDepth > 0) throw SubshellExit{255};
#endif
            std::exit(255);
        }
        code = (int)(v & 0xff);
    }
    arkhooks::runExit(state);
#ifdef _WIN32
    if (state.subshellDepth > 0) throw SubshellExit{code};
#endif
    std::exit(code);
}

// `exec cmd [args...]` -- REPLACE the ark process with `cmd` (no fork), the
// standard shell primitive. The classic use here is `exec ark` to hot-reload a
// freshly-installed ark in place as the login shell. execvp searches PATH and,
// on success, never returns; on failure the command wasn't run, so we report it
// and stay (127) rather than killing an interactive shell out from under the
// user. Bare `exec` (no command) is a no-op -- the redirect-only form isn't
// supported.
static int b_exec(const std::vector<std::string>& argv, ShellState& state) {
    (void)state;
    if (argv.size() < 2) return 0;
#ifdef _WIN32
    std::vector<std::string> execArgv(argv.begin() + 1, argv.end());
    int exitCode = 0;
    int err = platform::spawnWait(execArgv, {}, exitCode);
    if (err != 0) {
        std::cerr << "exec: " << argv[1] << ": " << std::strerror(err) << "\n";
        return 127;
    }
    std::exit(exitCode);
#else
    std::vector<char*> cargv;
    for (size_t i = 1; i < argv.size(); i++) cargv.push_back(const_cast<char*>(argv[i].c_str()));
    cargv.push_back(nullptr);
    execvp(cargv[0], cargv.data());   // ARK_RAW_SPAWN_OK: `exec` REPLACES the process by definition -- there is nothing to capture, and delegating to runProgramForBuiltin (which forks) would defeat the whole point.
    std::cerr << "exec: " << argv[1] << ": " << std::strerror(errno) << "\n";
    return 127;
#endif
}

// `set` -- only the positional-parameter forms are supported:
//   set -- a b c   (replace $1.. with a b c; `set --` clears them)
//   set a b c      (same, no leading --)
// Option flags (set -e, -x, ...) are accepted and ignored; bare `set` is a no-op.
static int b_set(const std::vector<std::string>& argv, ShellState& state) {
    // Zsh `set -A arr val1 val2...` (and `set +A arr val1...`)
    if (arkcompat::zshEnabled() && argv.size() >= 3 && (argv[1] == "-A" || argv[1] == "+A")) {
        std::string arrName = argv[2];
        std::vector<std::string> elems(argv.begin() + 3, argv.end());
        state.arrays[arrName] = std::move(elems);
        syncTiedArrayToScalar(arrName, state);
        if (!state.arrays[arrName].empty()) state.vars[arrName] = state.arrays[arrName].firstVal();
        else state.vars.erase(arrName);
        return 0;
    }
    // When Fish compat is enabled, handle unambiguous Fish-style `set` flags
    // (`set -gx VAR val`, `set -q VAR`, `set -a arr val`, `set -e VAR`, etc.).
    int fishRc = arkfish::tryFishSet(argv, state);
    if (fishRc >= 0) return fishRc;

    size_t i = 1;
    bool sawDashDash = false;
    auto applyOptName = [&](const std::string& opt, bool enable) -> bool {
        if (opt == "pipefail") state.pipefail = enable;
        else if (opt == "errexit") state.errexit = enable;
        else if (opt == "nounset") state.nounset = enable;
        else if (opt == "xtrace") state.xtrace = enable;
        else if (opt == "noglob") state.optNoglob = enable;
        else if (opt == "noclobber") state.optNoclobber = enable;
        else if (opt == "allexport") state.optAllexport = enable;
        else if (opt == "braceexpand") state.optBraceexpand = enable;
        else if (opt == "errtrace") state.optErrtrace = enable;
        else if (opt == "functrace") state.optFunctrace = enable;
        else if (opt == "monitor") state.optMonitor = enable;
        else if (opt == "hashall") state.optHashall = enable;
        else if (opt == "emacs") { state.optEmacs = enable; if (enable) { state.optVi = false; state.shellOpts["keymap_vi"] = false; state.shellOpts["keymap_emacs"] = true; } }
        else if (opt == "vi" || opt == "nvim") { state.optVi = enable; if (enable) { state.optEmacs = false; state.shellOpts["keymap_vi"] = true; state.shellOpts["keymap_emacs"] = false; } else { state.shellOpts["keymap_vi"] = false; } }
        else if (opt == "posix") state.optPosix = enable;
        else if (opt == "history") state.optHistory = enable;
        else if (opt == "ignoreeof" || opt == "interactive-comments" || opt == "keyword" ||
                 opt == "noexec" || opt == "notify" || opt == "onecmd" || opt == "physical" ||
                 opt == "privileged" || opt == "verbose" || opt == "histexpand") {
            state.shellOpts[opt] = enable;
        } else {
            return false;
        }
        return true;
    };
    auto printOpts = [&](bool plusForm) {
        std::vector<std::pair<std::string, bool>> opts = {
            {"allexport", state.optAllexport}, {"braceexpand", state.optBraceexpand},
            {"emacs", state.optEmacs}, {"errexit", state.errexit},
            {"errtrace", state.optErrtrace}, {"functrace", state.optFunctrace},
            {"hashall", state.optHashall}, {"history", state.optHistory},
            {"monitor", state.optMonitor || state.inInteractive},
            {"noclobber", state.optNoclobber}, {"noglob", state.optNoglob},
            {"nounset", state.nounset}, {"nvim", state.optVi}, {"pipefail", state.pipefail},
            {"posix", state.optPosix}, {"vi", state.optVi}, {"xtrace", state.xtrace},
        };
        for (const auto& [k, v] : opts) {
            if (plusForm) std::cout << "set " << (v ? "-o " : "+o ") << k << "\n";
            else std::cout << k << "\t" << (v ? "on" : "off") << "\n";
        }
    };
    if (argv.size() == 1) {
        std::vector<std::string> keys;
        for (const auto& kv : state.vars) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) std::cout << k << "=" << state.vars.at(k) << "\n";
        return 0;
    }
    while (i < argv.size()) {
        if (argv[i] == "--") { sawDashDash = true; i++; break; }
        if (argv[i] == "-") { i++; break; }
        if (argv[i] == "-o" || argv[i] == "+o") {
            bool enable = (argv[i] == "-o");
            i++;
            if (i < argv.size()) {
                if (!applyOptName(argv[i], enable)) {
                    std::cerr << "set: " << argv[i] << ": invalid option name\n";
                    return 1;
                }
                i++;
            } else {
                printOpts(!enable);
            }
            continue;
        }
        if (argv[i].size() >= 2 && (argv[i][0] == '-' || argv[i][0] == '+')) {
            bool enable = (argv[i][0] == '-');
            for (size_t k = 1; k < argv[i].size(); k++) {
                char c = argv[i][k];
                if (c == 'e') state.errexit = enable;
                else if (c == 'u') state.nounset = enable;
                else if (c == 'x') state.xtrace = enable;
                else if (c == 'f') state.optNoglob = enable;
                else if (c == 'C') state.optNoclobber = enable;
                else if (c == 'a') state.optAllexport = enable;
                else if (c == 'B') state.optBraceexpand = enable;
                else if (c == 'E') state.optErrtrace = enable;
                else if (c == 'T') state.optFunctrace = enable;
                else if (c == 'm') state.optMonitor = enable;
                else if (c == 'h') state.optHashall = enable;
                else if (c == 'o' && k + 1 == argv[i].size() && i + 1 < argv.size()) {
                    const std::string& opt = argv[++i];
                    if (!applyOptName(opt, enable)) {
                        std::cerr << "set: " << opt << ": invalid option name\n";
                        return 1;
                    }
                    break;
                }
            }
            i++;
            continue;
        }
        break;
    }
    if (sawDashDash || i < argv.size()) {
        std::vector<std::string> params(argv.begin() + i, argv.end());
        if (state.argStack.empty()) state.argStack.push_back(params);
        else state.argStack.back() = params;
    }
    return 0;
}

static bool changeDir(const std::string& target, ShellState& state) {
    std::string prev = state.cwd;
    if (::chdir(target.c_str()) != 0) {
        std::cerr << "cd: " << target << ": No such file or directory\n";
        return false;
    }
    char buf[PATH_MAX];
    if (::getcwd(buf, sizeof(buf))) state.cwd = buf;
    if (state.cwd != prev && !prev.empty()) {
        state.fishDirPrev.push_back(prev);
        state.fishDirNext.clear();
    }
    state.vars["OLDPWD"] = prev;
    state.vars["PWD"] = state.cwd;
    ::setenv("OLDPWD", prev.c_str(), 1);
    ::setenv("PWD", state.cwd.c_str(), 1);
    if (state.cwd != prev) arkhooks::runChpwd(state.cwd, prev, state);
    return true;
}

// Prints the directory stack (current dir first, then the stack top-down),
// space-separated -- like `dirs` in bash/zsh.
static void printDirStack(const ShellState& state) {
    std::cout << state.cwd;
    for (auto it = state.dirStack.rbegin(); it != state.dirStack.rend(); ++it) std::cout << " " << *it;
    std::cout << "\n";
}

static int b_pushd(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) {
        // No arg: swap the current dir with the top of the stack.
        if (state.dirStack.empty()) { std::cerr << "pushd: no other directory\n"; return 1; }
        std::string top = state.dirStack.back();
        std::string here = state.cwd;
        if (!changeDir(top, state)) return 1;
        if (!state.dirStack.empty()) state.dirStack.back() = here;
        else state.dirStack.push_back(here);
        printDirStack(state);
        return 0;
    }
    std::string here = state.cwd;
    if (!changeDir(argv[1], state)) return 1;
    state.dirStack.push_back(here);
    printDirStack(state);
    return 0;
}

static int b_popd(const std::vector<std::string>&, ShellState& state) {
    if (state.dirStack.empty()) { std::cerr << "popd: directory stack empty\n"; return 1; }
    std::string target = state.dirStack.back();
    state.dirStack.pop_back();
    if (!changeDir(target, state)) return 1;
    printDirStack(state);
    return 0;
}

static int b_dirs(const std::vector<std::string>&, ShellState& state) {
    printDirStack(state);
    return 0;
}

// Opens ~/.config/ark/ark.config in the user's editor ($VISUAL / $EDITOR,
// else nano/vi). Creates the file (with a commented template) if it doesn't
// exist yet, so the editor always opens something. Runs the editor as a
// normal foreground child.
// `source FILE` / `. FILE`: run FILE's commands in the CURRENT shell (so its
// assignments, aliases, functions, and cd's affect this session), unlike
// executing it as a subprocess. The parsed AST is retained in a session-
// lifetime static so any functions it defines keep working after source
// returns.
// `return [n]`: stop the current function (or sourced script) and set its
// status to n (default: last status). Sets a flag that runList and the loop
// executors honor, unwinding back to callFunction which consumes it.
static int b_break(const std::vector<std::string>& argv, ShellState& state) {
    if (state.loopDepth == 0) { std::cerr << "break: only meaningful in a `for' or `while' loop\n"; return 1; }
    state.loopCtl = ShellState::LoopCtl::Break;
    state.loopCtlLevels = argv.size() > 1 ? std::max(1, std::atoi(argv[1].c_str())) : 1;
    return 0;
}

static int b_continue(const std::vector<std::string>& argv, ShellState& state) {
    if (state.loopDepth == 0) { std::cerr << "continue: only meaningful in a `for' or `while' loop\n"; return 1; }
    state.loopCtl = ShellState::LoopCtl::Continue;
    state.loopCtlLevels = argv.size() > 1 ? std::max(1, std::atoi(argv[1].c_str())) : 1;
    return 0;
}

static int b_return(const std::vector<std::string>& argv, ShellState& state) {
    state.returnStatus = argv.size() > 1 ? std::atoi(argv[1].c_str()) : state.lastStatus;
    state.returnFlag = true;
    return state.returnStatus;
}

// `local NAME[=value] ...`: declares function-scoped variables. Each name's
// prior state is saved in the current function's local scope and restored
// when the function returns (see callFunction). Outside a function it behaves
// like a plain assignment (with a warning), matching common shells.
static int b_local(const std::vector<std::string>& argv, ShellState& state) {
    bool inFunction = !state.localScopes.empty();
    if (!inFunction) {
        std::cerr << "local: can only be used in a function\n";
        return 1;
    }
    // Delegate to declare when flags (`local -a`, `local -A`, `local -i`, `local -r`, `-l`, `-u`, `-n`),
    // `+=` appends, or array literals (`local a=(1 2)`) are used!
    for (size_t i = 1; i < argv.size(); i++) {
        if ((!argv[i].empty() && (argv[i][0] == '-' || argv[i][0] == '+')) ||
            argv[i].find('\x1c') != std::string::npos ||
            argv[i].find("+=") != std::string::npos) {
            return arkbuiltins::b_declare(argv, state);
        }
    }
    int rc = 0;
    for (size_t i = 1; i < argv.size(); i++) {
        auto eq = argv[i].find('=');
        std::string name = eq == std::string::npos ? argv[i] : argv[i].substr(0, eq);
        if (name.empty()) continue;
        if (state.readonlyVars.count(name) && eq != std::string::npos) {
            std::cerr << "local: " << name << ": readonly variable\n";
            rc = 1;
            continue;
        }
        arkbuiltins::saveLocalVar(name, state);
        if (eq == std::string::npos) {
            // Bash `local x` (without `=`) creates a local variable in the unset state
            // (`[[ -v x ]]` is false, `${x-unset}` is "unset") until assigned!
            state.vars.erase(name);
            state.arrays.erase(name);
            state.assocArrays.erase(name);
            ::unsetenv(name.c_str());
            state.unsetLocalVars.insert(name);
        } else {
            std::string val = argv[i].substr(eq + 1);
            state.unsetLocalVars.erase(name);
            state.arrays.erase(name);
            state.assocArrays.erase(name);
            state.vars[name] = val;
            if (state.exportedVars.count(name) || state.optAllexport) {
                state.exportedVars.insert(name);
                ::setenv(name.c_str(), val.c_str(), 1);
            }
            syncTiedScalarToArray(name, state);
        }
    }
    return rc;
}

static int b_source(const std::vector<std::string>& argv, ShellState& state) {
    size_t idx = 1;
    if (idx < argv.size() && argv[idx] == "--") idx++;
    std::string path;
    if (idx >= argv.size()) {
        // Fish `cmd | source` reads commands from stdin when no filename is given and stdin is not a TTY.
        if (arkcompat::fishEnabled() && !isatty(STDIN_FILENO)) {
            path = "-";
        } else {
            std::cerr << "source: filename argument required\n";
            return 2;
        }
    } else {
        path = argv[idx];
    }
    std::string src;
    if (path == "-") {
        char buf[4096];
        for (;;) {
            ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            src.append(buf, (size_t)n);
        }
    } else {
        // Per Bash `sourcepath` (default on): search $PATH if path has no '/' and doesn't exist locally.
        if (path.find('/') == std::string::npos && path.find('\\') == std::string::npos) {
            struct stat stCheck{};
            bool spOn = !(state.shellOpts.count("sourcepath") && !state.shellOpts.at("sourcepath"));
            if (spOn && stat(path.c_str(), &stCheck) != 0) {
                const char* pEnv = getenv("PATH");
                std::string pStr = pEnv ? pEnv : "";
                char sep = platform::pathListSep();
                size_t pos = 0;
                while (pos <= pStr.size()) {
                    size_t col = pStr.find(sep, pos);
                    std::string dir = (col == std::string::npos) ? pStr.substr(pos) : pStr.substr(pos, col - pos);
                    if (!dir.empty()) {
                        std::string cand = dir + "/" + path;
                        if (stat(cand.c_str(), &stCheck) == 0 && S_ISREG(stCheck.st_mode)) {
                            path = cand;
                            break;
                        }
                    }
                    if (col == std::string::npos) break;
                    pos = col + 1;
                }
            }
        }
        struct stat st{};
        if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            std::cerr << "source: " << path << ": is a directory\n";
            return 1;
        }
        std::ifstream f(path);
        if (!f.is_open()) { std::cerr << "source: " << path << ": No such file or directory\n"; return 1; }
        src.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }

    // Pass optional positional args `source [--] file a1 a2` and track BASH_SOURCE.
    bool pushedArgs = false;
    if (argv.size() > idx + 1) {
        state.argStack.emplace_back(argv.begin() + idx + 1, argv.end());
        pushedArgs = true;
    }
    std::string prevScript = state.scriptName;
    state.scriptName = path;
    state.sourceStack.push_back(path);
    state.funcNameStack.push_back("source");
    state.lineStack.push_back(state.currentLine);
    int rc = 0;

    auto endsWith = [&](const std::string& sfx) {
        return path.size() >= sfx.size() && path.compare(path.size() - sfx.size(), sfx.size(), sfx) == 0;
    };
    bool isFishFile = endsWith(".fish") || (path == "-" && (state.fishMode || arkfish::looksLikeFishSyntax(src)));
    bool isPsFile   = endsWith(".ps1") || endsWith(".psm1");
    bool isZshFile  = endsWith(".zsh") || endsWith(".zsh-theme") || endsWith(".zshrc") ||
                      endsWith(".zshenv") || endsWith(".zprofile") || endsWith(".zlogin");
    if (isPsFile && arkcompat::pwshEnabled()) {
        std::string q = "'";
        for (char c : path) q += (c == '\'') ? "''" : std::string(1, c);
        q += "'";
        std::string snip = endsWith(".psm1") ? ("Import-Module " + q) : (". " + q);
        rc = arkplugins::runForeignBridge("pwsh", snip, path, {}, state);
    } else if (isFishFile && arkcompat::fishEnabled()) {
        rc = arkfish::execFishSource(src, path, state);
    } else {
        bool prevZshIdx = state.zshIndexMode;
        if (isZshFile && arkcompat::zshEnabled()) state.zshIndexMode = true;
        rc = execSourceInState(src, state, /*retainAst=*/true);
        state.zshIndexMode = prevZshIdx;
    }
    if (state.returnFlag) { rc = state.returnStatus; state.returnFlag = false; }
    if (!state.sourceStack.empty()) state.sourceStack.pop_back();
    if (!state.funcNameStack.empty()) state.funcNameStack.pop_back();
    if (!state.lineStack.empty()) state.lineStack.pop_back();
    state.scriptName = prevScript;
    if (pushedArgs && !state.argStack.empty()) state.argStack.pop_back();
    if (state.traps.count("RETURN")) {
        int prevSt = state.lastStatus;
        state.lastStatus = rc;
        arkhooks::runTrap("RETURN", state);
        state.lastStatus = prevSt;
    }
    return rc;
}

static int b_ark_reindex(const std::vector<std::string>&, ShellState&) {
    rebuildFileIndex();
    rebuildCommandCache();
    arkcomplete::clearCache();
    std::cout << "ark: reindexing filesystem + commands + completions in the background...\n";
    return 0;
}

static int b_ark_config(const std::vector<std::string>&, ShellState& state) {
    auto customCfgs = arkcompat::customConfigPaths();
    std::vector<std::string> targets;
    if (!customCfgs.empty()) {
        targets = customCfgs;
    } else {
        const char* home = getenv("HOME");
        std::string dir = std::string(home ? home : "") + "/.config/ark";
        std::string cfg = dir + "/ark.config";
        ::mkdir((std::string(home ? home : "") + "/.config").c_str(), 0755);
        ::mkdir(dir.c_str(), 0755);
        struct stat st{};
        if (stat(cfg.c_str(), &st) != 0) {
            std::ofstream f(cfg);
            f << arkDefaultConfig();
        }
        targets.push_back(cfg);
    }
    std::string primaryCfg = targets[0];

    auto runnable = [](const std::string& e) -> bool {
        return !e.empty() && !platform::resolveExecutable(e).empty();
    };
    std::string editor;
    for (const char* cand : {(const char*)getenv("VISUAL"), (const char*)getenv("EDITOR"),
                             "nvim", "nano", "vim", "vi", "micro", "emacs"
#ifdef _WIN32
                             , "code", "notepad"
#endif
                             }) {
        if (cand && runnable(cand)) { editor = cand; break; }
    }
    if (editor.empty()) {
        // No editor at all -- don't fail silently; tell the user where the file
        // is and how to pick an editor, so the config is still editable by hand.
        std::cerr << "ark-config: no editor found (tried $VISUAL, $EDITOR, nano, vim, vi).\n"
                  << "  Set one:   export EDITOR=<your-editor>   (add it to " << primaryCfg << ")\n"
                  << "  Or edit directly:   " << primaryCfg << "\n";
        return 1;
    }

    // The editor is a full-screen interactive TUI: route it through the sanctioned
    // helper with interactive=true, which drops ark's pinned band (so the editor
    // owns the whole screen, not the 2..N-1 strip) and silences ark's SGR mouse
    // reporting (so it can't collide with the editor's -- the "<b;x;yM garbage in
    // a TUI" class). The next prompt reasserts chrome. Not captured: an editor
    // wants the real tty, not a PTY -- capture is for line output, not TUIs.
    std::vector<std::string> cmd{editor};
    for (const auto& t : targets) cmd.push_back(t);
    return runProgramForBuiltin(cmd, state, /*interactive=*/true);
}

// `ark-reload`: re-source ~/.config/ark/ark.config into the LIVE session, so an
// edit (a new alias/export/function, a flipped toggle) takes effect without
// quitting and reopening the shell -- the config counterpart to bash's
// `source ~/.bashrc`. Like source, it re-applies the file: it sets what the
// file sets but does not undo settings the file no longer mentions, and it
// re-runs any side-effecting commands in it, so a self-idempotent config
// reloads cleanly (prefer `alias`/`export`/function defs over `PATH="...:$PATH"`
// prepends that stack on each reload). Function bodies defined in the config are
// referenced by raw Node* from state.functions and must outlive this call, so
// the parsed AST is kept in a session-lifetime static (same contract as
// b_source and main.cpp's startup astRoots).
static int b_ark_reload(const std::vector<std::string>&, ShellState& state) {
    const char* home = getenv("HOME");
    std::string cfg = std::string(home ? home : "") + "/.config/ark/ark.config";
    auto reloadOne = [&](const std::string& path, bool required) -> int {
        struct stat st{};
        if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
            if (required) std::cerr << "ark-reload: no config at " << path << "\n";
            return required ? 1 : 0;
        }
        std::ifstream f(path);
        if (!f.is_open()) {
            if (required) std::cerr << "ark-reload: cannot open " << path << "\n";
            return required ? 1 : 0;
        }
        std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (src.empty()) { std::cout << "ark: reloaded " << path << " (empty)\n"; return 0; }
        auto endsWith = [&](const std::string& sfx) {
            return path.size() >= sfx.size() && path.compare(path.size() - sfx.size(), sfx.size(), sfx) == 0;
        };
        std::string prevScript = state.scriptName;
        bool prevZshIdx = state.zshIndexMode;
        state.scriptName = path;
        int rc = 0;
        if (endsWith(".fish") && arkcompat::fishEnabled()) {
            rc = arkfish::execFishSource(src, path, state);
        } else {
            bool isZsh = endsWith(".zsh") || endsWith(".zshrc") || endsWith(".zsh-theme") ||
                         endsWith(".zshenv") || endsWith(".zprofile") || endsWith(".zlogin");
            if (isZsh && arkcompat::zshEnabled()) state.zshIndexMode = true;
            rc = execSourceInState(src, state, /*retainAst=*/true);
        }
        if (state.returnFlag) { rc = state.returnStatus; state.returnFlag = false; }
        state.zshIndexMode = prevZshIdx;
        state.scriptName = prevScript;
        std::cout << "ark: reloaded " << path << "\n";
        return rc;
    };
    auto preCustom = arkcompat::customConfigPaths();
    int rc = 0;
    if (preCustom.empty()) {
        rc = reloadOne(cfg, true);
        for (const auto& cf : arkcompat::customConfigPaths()) {
            int crc = reloadOne(cf, true);
            if (crc != 0) rc = crc;
        }
    } else {
        for (const auto& cf : preCustom) {
            int crc = reloadOne(cf, true);
            if (crc != 0) rc = crc;
        }
    }
    if (arkcompat::fullCustomEnabled()) {
        for (const char* hardOff : {"ARK_CHROME", "ARK_BANNER", "ARK_EXIT_CODE", "ARK_SCROLLBACK", "ARK_OVERLAY"})
            ::setenv(hardOff, "0", 1);
    }
    std::string activeCfg = arkcompat::activeConfigPath();
    state.vars["CONFIG"] = activeCfg;
    state.exportedVars.insert("CONFIG");
    ::setenv("CONFIG", activeCfg.c_str(), 1);
    return rc;
}

static int b_pwd(const std::vector<std::string>&, ShellState& state) {
    std::cout << state.cwd << "\n";
    return 0;
}

// Interprets the standard backslash escapes echo -e supports.
// Interpret `echo -e` backslash escapes. `sawC` is set (and processing stops)
// when a `\c` is hit -- it suppresses the rest of the output and the newline.
static std::string echoEscapes(const std::string& s, bool& sawC) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char e = s[++i];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case '\\': out += '\\'; break;
                case 'a': out += '\a'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'v': out += '\v'; break;
                case 'e': out += '\033'; break;
                case 'c': sawC = true; return out;           // stop; suppress newline
                case 'x': {                                  // \xHH (1-2 hex digits)
                    int val = 0, cnt = 0;
                    while (cnt < 2 && i + 1 < s.size() && std::isxdigit((unsigned char)s[i + 1])) {
                        char c = s[++i];
                        val = val * 16 + (c <= '9' ? c - '0' : std::tolower((unsigned char)c) - 'a' + 10);
                        cnt++;
                    }
                    if (cnt == 0) out += "\\x"; else out += (char)val;
                    break;
                }
                case '0': {                                  // \0NNN (up to 3 octal digits)
                    int val = 0, cnt = 0;
                    while (cnt < 3 && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7') {
                        val = val * 8 + (s[++i] - '0'); cnt++;
                    }
                    out += (char)val;
                    break;
                }
                default: out += '\\'; out += e; break;
            }
        } else {
            out += s[i];
        }
    }
    return out;
}

static int b_echo(const std::vector<std::string>& argv, ShellState&) {
    // Parse leading flags: -n (no trailing newline), -e (interpret escapes),
    // -E (don't), -s (Fish: no spaces between arguments). Multiple/combined (-ne, -ns) allowed.
    size_t start = 1;
    bool newline = true, escapes = false, noSpace = false;
    while (start < argv.size() && argv[start].size() >= 2 && argv[start][0] == '-') {
        const std::string& f = argv[start];
        bool allFlagChars = true;
        for (size_t k = 1; k < f.size(); k++) {
            bool ok = (f[k] == 'n' || f[k] == 'e' || f[k] == 'E' || (arkcompat::fishEnabled() && f[k] == 's'));
            if (!ok) { allFlagChars = false; break; }
        }
        if (!allFlagChars) break;
        for (size_t k = 1; k < f.size(); k++) {
            if (f[k] == 'n') newline = false;
            else if (f[k] == 'e') escapes = true;
            else if (f[k] == 'E') escapes = false;
            else if (f[k] == 's') noSpace = true;
        }
        start++;
    }
    bool sawC = false;
    for (size_t i = start; i < argv.size() && !sawC; i++) {
        std::cout << (escapes ? echoEscapes(argv[i], sawC) : argv[i]);
        if (!sawC && !noSpace && i + 1 < argv.size()) std::cout << " ";
    }
    if (newline && !sawC) std::cout << "\n";
    return 0;
}

static int b_export(const std::vector<std::string>& argv, ShellState& state) {
    bool unexport = false, listOnly = (argv.size() == 1);
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-n") unexport = true;
        else if (argv[i] == "-p") listOnly = true;
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (listOnly && i >= argv.size()) {
        for (const auto& [k, v] : state.vars) {
            if (state.exportedVars.count(k) || getenv(k.c_str()))
                std::cout << "export " << k << "=\"" << v << "\"\n";
        }
        return 0;
    }
    for (; i < argv.size(); i++) {
        auto eq = argv[i].find('=');
        if (unexport) {
            std::string name = (eq == std::string::npos) ? argv[i] : argv[i].substr(0, eq);
            state.exportedVars.erase(name);
            ::unsetenv(name.c_str());
            continue;
        }
        if (eq != std::string::npos) {
            std::string name = argv[i].substr(0, eq);
            std::string val = argv[i].substr(eq + 1);
            if (state.readonlyVars.count(name)) { std::cerr << "export: " << name << ": readonly variable\n"; return 1; }
            state.vars[name] = val;
            state.exportedVars.insert(name);
            ::setenv(name.c_str(), val.c_str(), 1);
            syncTiedScalarToArray(name, state);
        } else {
            const std::string& name = argv[i];
            state.exportedVars.insert(name);
            auto vit = state.vars.find(name);
            if (vit != state.vars.end()) ::setenv(name.c_str(), vit->second.c_str(), 1);
        }
    }
    return 0;
}

static int b_unset(const std::vector<std::string>& argv, ShellState& state) {
    bool onlyFunc = false, onlyVar = false, unsetNameref = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-f") onlyFunc = true;
        else if (argv[i] == "-v") onlyVar = true;
        else if (argv[i] == "-n") unsetNameref = true;
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    int rc = 0;
    for (; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (onlyFunc) {
            state.functions.erase(a);
            state.funcDefNodes.erase(a);
            state.funcSources.erase(a);
            state.autoloadFuncs.erase(a);
            continue;
        }
        if (unsetNameref) {
            state.namerefs.erase(a);
            continue;
        }
        // Array/assoc element unset: `unset 'arr[idx]'`
        size_t lb = a.find('[');
        if (lb != std::string::npos && a.back() == ']') {
            std::string aname = resolveNameref(a.substr(0, lb), state);
            std::string key = a.substr(lb + 1, a.size() - lb - 2);
            if (state.readonlyVars.count(aname)) {
                std::cerr << "unset: " << aname << ": cannot unset readonly variable\n";
                rc = 1;
                continue;
            }
            if (state.assocArrays.count(aname)) {
                state.assocArrays[aname].erase(key);
            } else if (state.arrays.count(aname)) {
                long long idx = evalArithExpr(key, state);
                auto& arr = state.arrays[aname];
                if (state.zshIndexMode) {
                    if (idx > 0) idx--;
                    else if (idx < 0) idx = arr.maxKey() + 1 + idx;
                    else idx = -1;
                } else if (idx < 0) {
                    idx = arr.resolveBashIndex(idx);
                }
                if (idx >= 0) {
                    arr.eraseKey(idx);
                    if (idx == 0) {
                        if (arr.has(0)) state.vars[aname] = arr.get(0);
                        else state.vars.erase(aname);
                    }
                    syncTiedArrayToScalar(aname, state);
                }
            }
            continue;
        }
        std::string target = resolveNameref(a, state);
        if (state.readonlyVars.count(target)) {
            std::cerr << "unset: " << target << ": cannot unset readonly variable\n";
            rc = 1;
            continue;
        }
        // Bash dynamic-scoping `unset` on a local variable (`ble/util/unlocal`):
        // If `target` is declared local in an enclosing call frame and `localvar_unset`
        // is NOT enabled, unsetting removes the local shadowing and restores the outer
        // variable immediately (marking `unlocaled=true` so return won't clobber later
        // writes to the outer variable!).
        bool localvarUnset = state.shellOpts.count("localvarunset") && state.shellOpts.at("localvarunset");
        if (!localvarUnset && !state.localScopes.empty()) {
            bool unlocaled = false;
            for (auto sit = state.localScopes.rbegin(); sit != state.localScopes.rend(); ++sit) {
                auto lit = sit->find(target);
                if (lit != sit->end() && !lit->second.unlocaled) {
                    const auto& saved = lit->second;
                    if (saved.existed) state.vars[target] = saved.value;
                    else state.vars.erase(target);
                    if (saved.hadEnv) ::setenv(target.c_str(), saved.envValue.c_str(), 1);
                    else ::unsetenv(target.c_str());
                    if (saved.hadArray) state.arrays[target] = saved.arrayVal;
                    else state.arrays.erase(target);
                    if (saved.hadAssoc) state.assocArrays[target] = saved.assocVal;
                    else state.assocArrays.erase(target);
                    if (saved.wasExported) state.exportedVars.insert(target);
                    else state.exportedVars.erase(target);
                    if (saved.wasInteger) state.integerVars.insert(target);
                    else state.integerVars.erase(target);
                    if (saved.wasLower) state.lowerVars.insert(target);
                    else state.lowerVars.erase(target);
                    if (saved.wasUpper) state.upperVars.insert(target);
                    else state.upperVars.erase(target);
                    if (saved.wasUnsetLocal) state.unsetLocalVars.insert(target);
                    else state.unsetLocalVars.erase(target);
                    if (saved.hadNameref) state.namerefs[target] = saved.namerefVal;
                    else state.namerefs.erase(target);
                    lit->second.unlocaled = true;
                    unlocaled = true;
                    break;
                }
            }
            if (unlocaled) continue;
        }
        state.vars.erase(target);
        state.arrays.erase(target);
        state.assocArrays.erase(target);
        state.namerefs.erase(target);
        state.exportedVars.erase(target);
        state.integerVars.erase(target);
        state.lowerVars.erase(target);
        state.upperVars.erase(target);
        state.unsetLocalVars.erase(target);
        state.uniqueArrays.erase(target);
        ::unsetenv(target.c_str());
        if (!onlyVar) {
            state.functions.erase(target);
            state.funcDefNodes.erase(target);
            state.funcSources.erase(target);
        }
    }
    return rc;
}

static int b_alias(const std::vector<std::string>& argv, ShellState& state) {
    bool isGlobal = false, isSuffix = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-g") isGlobal = true;
        else if (argv[i] == "-s") isSuffix = true;
        else if (argv[i] == "-L" || argv[i] == "-r") {}
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    auto& table = isGlobal ? state.globalAliases : (isSuffix ? state.suffixAliases : state.aliases);
    std::string flagStr = isGlobal ? "-g " : (isSuffix ? "-s " : "");
    if (i >= argv.size()) {
        for (const auto& [name, value] : table) {
            std::cout << "alias " << flagStr << name << "='" << value << "'\n";
        }
        return 0;
    }
    int rc = 0;
    for (; i < argv.size(); i++) {
        auto eq = argv[i].find('=');
        if (eq == std::string::npos) {
            auto it = table.find(argv[i]);
            if (it != table.end()) std::cout << "alias " << flagStr << it->first << "='" << it->second << "'\n";
            else { std::cerr << "alias: " << argv[i] << ": not found\n"; rc = 1; }
        } else {
            table[argv[i].substr(0, eq)] = argv[i].substr(eq + 1);
        }
    }
    return rc;
}

static int b_unalias(const std::vector<std::string>& argv, ShellState& state) {
    bool isGlobal = false, isSuffix = false, isAll = false, isMatch = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-g") isGlobal = true;
        else if (argv[i] == "-s") isSuffix = true;
        else if (argv[i] == "-a") isAll = true;
        else if (argv[i] == "-m") isMatch = true;
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    auto& table = isGlobal ? state.globalAliases : (isSuffix ? state.suffixAliases : state.aliases);
    if (isAll) { table.clear(); return 0; }
    int rc = 0;
    for (; i < argv.size(); i++) {
        if (isMatch) {
            std::vector<std::string> doomed;
            for (const auto& kv : table) if (zshGlobMatch(argv[i], kv.first)) doomed.push_back(kv.first);
            for (const auto& k : doomed) table.erase(k);
            if (doomed.empty()) rc = 1;
        } else {
            if (table.erase(argv[i]) == 0) { std::cerr << "unalias: " << argv[i] << ": not found\n"; rc = 1; }
        }
    }
    return rc;
}

// Look up an executable by name on $PATH; returns the full path or "".
static std::string searchPath(const std::string& name) {
    return platform::resolveExecutable(name);
}

static int b_type(const std::vector<std::string>& argv, ShellState& state) {
    bool optT = false, optA = false, optP = false, optCapP = false, optF = false, optQ = false;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        for (size_t k = 1; k < argv[i].size(); k++) {
            char c = argv[i][k];
            if (c == 't') optT = true;
            else if (c == 'a') optA = true;
            else if (c == 'p') optP = true;
            else if (c == 'P') optCapP = true;
            else if (c == 'f') optF = true;
            else if (c == 'q') optQ = true;
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (i >= argv.size()) return 1;
    static const std::unordered_set<std::string> kKeywords = {
        "if","then","else","elif","fi","case","esac","for","select","while","until",
        "do","done","in","function","time","coproc","{","}","[[","]]","!"
    };
    int rc = 0;
    for (; i < argv.size(); i++) {
        const std::string& name = argv[i];
        bool found = false;
        if (!optP && !optCapP) {
            if (state.aliases.count(name)) {
                found = true;
                if (!optQ) {
                    if (optT) std::cout << "alias\n";
                    else std::cout << name << " is aliased to `" << state.aliases.at(name) << "'\n";
                }
                if (!optA) continue;
            }
            if (kKeywords.count(name)) {
                found = true;
                if (!optQ) {
                    if (optT) std::cout << "keyword\n";
                    else std::cout << name << " is a shell keyword\n";
                }
                if (!optA) continue;
            }
            if (!optF && (state.functions.count(name) || state.autoloadFuncs.count(name))) {
                found = true;
                if (!optQ) {
                    if (optT) std::cout << "function\n";
                    else {
                        std::cout << name << " is a function\n";
                        if (auto sit = state.funcSources.find(name); sit != state.funcSources.end() && !sit->second.empty())
                            std::cout << name << " () \n" << sit->second << "\n";
                    }
                }
                if (!optA) continue;
            }
            if (builtinRegistry().find(name) != builtinRegistry().end() && !state.disabledBuiltins.count(name)) {
                found = true;
                if (!optQ) {
                    if (optT) std::cout << "builtin\n";
                    else std::cout << name << " is a shell builtin\n";
                }
                if (!optA) continue;
            }
        } else if (optP && !optCapP) {
            // `type -p` returns nothing if it's an alias/keyword/function/builtin
            if (state.aliases.count(name) || kKeywords.count(name) ||
                (!optF && (state.functions.count(name) || state.autoloadFuncs.count(name))) ||
                (builtinRegistry().count(name) && !state.disabledBuiltins.count(name))) {
                continue;
            }
        }
        std::string full = searchPath(name);
        if (!full.empty()) {
            found = true;
            if (!optQ) {
                if (optT) std::cout << "file\n";
                else if (optP || optCapP) std::cout << full << "\n";
                else std::cout << name << " is " << full << "\n";
            }
        }
        if (!found) {
            if (!optT && !optP && !optCapP && !optQ) std::cerr << "ark: type: " << name << ": not found\n";
            rc = 1;
        }
    }
    return rc;
}

static int b_read(const std::vector<std::string>& argv, ShellState& state) {
    char delim = '\n';
    long maxChars = -1;
    bool rawBackslash = state.fishMode, exactChars = false;
    bool silent = false, zshQuery = false;
    bool fishLocal = false, fishUniv = false, fishLineMode = false, fishListMode = false;
    bool hasTimeout = false;
    double timeoutSec = -1.0;
    std::string promptStr, arrName;
    int readFd = STDIN_FILENO;
    std::vector<std::string> names;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "--") { for (size_t k = i + 1; k < argv.size(); k++) names.push_back(argv[k]); break; }
        if (arkcompat::fishEnabled() && a.rfind("--", 0) == 0) {
            if (a == "--local") { fishLocal = true; continue; }
            if (a == "--global") { continue; }
            if (a == "--universal") { fishUniv = true; continue; }
            if (a == "--line") { fishLineMode = true; continue; }
            if (a == "--null") { delim = '\0'; continue; }
            if (a == "--list" || a == "--array") { fishListMode = true; continue; }
            if (a == "--shell") { continue; }
            if (a == "--prompt-str" && i + 1 < argv.size()) { promptStr = argv[++i]; continue; }
            if (a.rfind("--prompt-str=", 0) == 0) { promptStr = a.substr(13); continue; }
            if (a == "--delimiter" && i + 1 < argv.size()) { std::string d = argv[++i]; delim = d.empty() ? '\0' : d[0]; continue; }
            if (a.rfind("--delimiter=", 0) == 0) { std::string d = a.substr(12); delim = d.empty() ? '\0' : d[0]; continue; }
        }
        if (a.size() >= 2 && a[0] == '-') {
            bool consumed = true;
            for (size_t k = 1; k < a.size(); k++) {
                char f = a[k];
                auto takeOptArg = [&]() -> std::string {
                    if (k + 1 < a.size()) { std::string rest = a.substr(k + 1); k = a.size(); return rest; }
                    if (i + 1 < argv.size()) return argv[++i];
                    return "";
                };
                if (f == 'r') rawBackslash = true;
                else if (f == 's') silent = true;
                else if (f == 'q') { zshQuery = true; maxChars = 1; }
                else if (f == 'k') {
                    if (k + 1 < a.size() && std::isdigit((unsigned char)a[k + 1])) maxChars = std::strtol(takeOptArg().c_str(), nullptr, 10);
                    else if (i + 1 < argv.size() && !argv[i + 1].empty() && std::isdigit((unsigned char)argv[i + 1][0])) maxChars = std::strtol(argv[++i].c_str(), nullptr, 10);
                    else maxChars = 1;
                }
                else if (f == 'p') promptStr = takeOptArg();
                else if (f == 'P' && arkcompat::fishEnabled()) promptStr = takeOptArg();
                else if (f == 'l' && arkcompat::fishEnabled()) fishLocal = true;
                else if (f == 'g' && arkcompat::fishEnabled()) {}
                else if (f == 'U' && arkcompat::fishEnabled()) fishUniv = true;
                else if (f == 'L' && arkcompat::fishEnabled()) fishLineMode = true;
                else if (f == 'z' && arkcompat::fishEnabled()) delim = '\0';
                else if (f == 'S' && arkcompat::fishEnabled()) {}
                else if (f == 'd') { std::string d = takeOptArg(); delim = d.empty() ? '\0' : d[0]; }
                else if (f == 'n') maxChars = std::strtol(takeOptArg().c_str(), nullptr, 10);
                else if (f == 'N') { exactChars = true; maxChars = std::strtol(takeOptArg().c_str(), nullptr, 10); }
                else if (f == 'a' || f == 'A') {
                    if (state.fishMode && k + 1 == a.size()) fishListMode = true;
                    else arrName = takeOptArg();
                }
                else if (f == 'u') readFd = std::atoi(takeOptArg().c_str());
                else if (f == 't') { hasTimeout = true; timeoutSec = std::strtod(takeOptArg().c_str(), nullptr); }
                else if (f == 'e' || f == 'i') { if (f == 'i') (void)takeOptArg(); }
                else { consumed = false; break; }
            }
            if (consumed) continue;
        }
        // Zsh `read 'var?prompt'` inline prompt syntax
        if (arkcompat::zshEnabled()) {
            if (size_t qm = a.find('?'); qm != std::string::npos && qm > 0) {
                promptStr = a.substr(qm + 1);
                names.push_back(a.substr(0, qm));
                continue;
            }
        }
        names.push_back(a);
    }
    if (fishListMode && arrName.empty() && !names.empty()) {
        arrName = names[0];
        names.clear();
    }
    if (fishLocal && !state.localScopes.empty()) {
        for (const auto& nm : names) arkbuiltins::saveLocalVar(nm, state);
        if (!arrName.empty()) arkbuiltins::saveLocalVar(arrName, state);
    }
    if (fishLineMode && !names.empty() && names.size() == 1) {
        // Fish `read -L var` preserves leading/trailing whitespace on the line
    }
    if (hasTimeout && timeoutSec == 0.0) {
        // Bash `read -t 0`: return 0 iff input is available on readFd without reading.
        if (readFd == STDIN_FILENO && arkinput::hasBuffered()) return 0;
        struct pollfd pfd{readFd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 0);
        return (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) ? 0 : 1;
    }
    if (!promptStr.empty() && isatty(readFd)) std::cerr << promptStr << std::flush;

    struct EchoGuard {
#ifdef _WIN32
        void* savedRaw = nullptr;
        EchoGuard(int f, bool off) {
            if (off && f == STDIN_FILENO && platform::isTerminalFd(f)) {
                savedRaw = platform::enterRawMode();
            }
        }
        ~EchoGuard() { platform::leaveRawMode(savedRaw); }
#else
        int fd = -1;
        struct termios orig{};
        bool active = false;
        EchoGuard(int f, bool off) : fd(f) {
            if (off && isatty(f) && tcgetattr(f, &orig) == 0) {
                struct termios noEcho = orig;
                noEcho.c_lflag &= ~(tcflag_t)ECHO;
                if (tcsetattr(f, TCSANOW, &noEcho) == 0) active = true;
            }
        }
        ~EchoGuard() { if (active) tcsetattr(fd, TCSANOW, &orig); }
#endif
    } echoGuard(readFd, silent);

    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(hasTimeout ? (long long)(timeoutSec * 1000.0) : 0);
    std::string line;
    bool hitEof = false, timedOut = false;
    bool escaping = false;
    for (;;) {
        if (maxChars >= 0 && (long)line.size() >= maxChars) break;
        char c;
        ssize_t n;
        if (readFd == STDIN_FILENO && arkinput::hasBuffered()) {
            n = (ssize_t)arkinput::readByte(c, /*retryEINTR=*/true);
        } else {
            if (hasTimeout && timeoutSec > 0.0) {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - std::chrono::steady_clock::now()).count();
                if (rem <= 0) { timedOut = true; break; }
                struct pollfd pfd{readFd, POLLIN, 0};
                int pr = ::poll(&pfd, 1, (int)rem);
                if (pr == 0) { timedOut = true; break; }
                if (pr < 0) { if (errno == EINTR) continue; hitEof = true; break; }
            }
            n = ::read(readFd, &c, 1);
        }
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { hitEof = true; break; }
        if (!exactChars && !rawBackslash) {
            if (escaping) {
                escaping = false;
                if (c == '\n') continue; // line continuation
                line += c;
                continue;
            }
            if (c == '\\') { escaping = true; continue; }
        }
        if (!exactChars && c == delim) break;
        line += c;
    }
#ifdef _WIN32
    if (!exactChars && delim == '\n' && !line.empty() && line.back() == '\r')
        line.pop_back();
#endif

    int finalRc = timedOut ? 142 : (hitEof ? 1 : 0);

    std::string ifs = fishLineMode ? "" : " \t\n";
    if (!fishLineMode) {
        if (auto it = state.vars.find("IFS"); it != state.vars.end()) ifs = it->second;
    }
    (void)fishUniv;
    auto isIfs = [&](char c) { return ifs.find(c) != std::string::npos; };
    auto isIfsWs = [&](char c) { return (c == ' ' || c == '\t' || c == '\n') && isIfs(c); };

    if (!arrName.empty()) {
        if (state.readonlyVars.count(arrName)) {
            std::cerr << "read: " << arrName << ": readonly variable\n";
            return 1;
        }
        std::vector<std::string> fields;
        size_t pos = 0, n = line.size();
        while (pos < n) {
            while (pos < n && isIfsWs(line[pos])) pos++;
            if (pos >= n) break;
            size_t s = pos;
            while (pos < n && !isIfs(line[pos])) pos++;
            fields.push_back(line.substr(s, pos - s));
            while (pos < n && isIfsWs(line[pos])) pos++;
            if (pos < n && isIfs(line[pos]) && !isIfsWs(line[pos])) {
                pos++;
                while (pos < n && isIfsWs(line[pos])) pos++;
            }
        }
        state.arrays[arrName] = std::move(fields);
        if (!state.arrays[arrName].empty()) state.vars[arrName] = state.arrays[arrName].firstVal();
        else state.vars.erase(arrName);
        return finalRc;
    }
    if (zshQuery) {
        std::string ans = line;
        if (!names.empty() && !state.readonlyVars.count(names[0])) state.vars[names[0]] = ans;
        else if (names.empty() && !state.readonlyVars.count("REPLY")) state.vars["REPLY"] = ans;
        return (!ans.empty() && (ans[0] == 'y' || ans[0] == 'Y')) ? 0 : 1;
    }
    if (names.empty()) {
        if (state.readonlyVars.count("REPLY")) { std::cerr << "read: REPLY: readonly variable\n"; return 1; }
        state.vars["REPLY"] = line;
        return finalRc;
    }
    auto assignReadTarget = [&](const std::string& target, const std::string& val) -> bool {
        size_t lb = target.find('[');
        if (lb != std::string::npos && target.back() == ']') {
            std::string aname = target.substr(0, lb);
            std::string key = target.substr(lb + 1, target.size() - lb - 2);
            if (state.readonlyVars.count(aname)) {
                std::cerr << "read: " << aname << ": readonly variable\n";
                return false;
            }
            if (state.assocArrays.count(aname)) {
                state.assocArrays[aname][key] = val;
                return true;
            }
            long long idx = evalArithExpr(key, state);
            auto& arr = state.arrays[aname];
            if (state.zshIndexMode && idx > 0) idx--;
            if (idx < 0) idx = arr.resolveBashIndex(idx);
            if (idx >= 0) {
                arr.set(idx, val);
                if (idx == 0) state.vars[aname] = val;
            }
            return true;
        }
        if (state.readonlyVars.count(target)) {
            std::cerr << "read: " << target << ": readonly variable\n";
            return false;
        }
        state.vars[target] = val;
        return true;
    };
    size_t pos = 0, n = line.size();
    for (size_t i = 0; i < names.size(); i++) {
        while (pos < n && isIfsWs(line[pos])) pos++;
        if (i + 1 == names.size()) {
            std::string rest = line.substr(pos);
            while (!rest.empty() && isIfsWs(rest.back())) rest.pop_back();
            if (!assignReadTarget(names[i], rest)) return 1;
        } else {
            size_t s = pos;
            while (pos < n && !isIfs(line[pos])) pos++;
            if (!assignReadTarget(names[i], line.substr(s, pos - s))) return 1;
            while (pos < n && isIfsWs(line[pos])) pos++;
            if (pos < n && isIfs(line[pos]) && !isIfsWs(line[pos])) pos++;
        }
    }
    return finalRc;
}

static int b_jobs(const std::vector<std::string>& argv, ShellState& state) {
    if (!state.jobs) return 0;
    state.jobs->drainSignalQueue();
    bool showPids = false, pidsOnly = false, onlyRun = false, onlyStop = false;
    for (size_t i = 1; i < argv.size(); i++) {
        if (!argv[i].empty() && argv[i][0] == '-') {
            for (size_t k = 1; k < argv[i].size(); k++) {
                if (argv[i][k] == 'l') showPids = true;
                else if (argv[i][k] == 'p') pidsOnly = true;
                else if (argv[i][k] == 'r') onlyRun = true;
                else if (argv[i][k] == 's') onlyStop = true;
            }
        }
    }
    for (Job* j : state.jobs->all()) {
        if (onlyRun && j->state != Job::State::Running) continue;
        if (onlyStop && j->state != Job::State::Stopped) continue;
        if (pidsOnly) { std::cout << j->pgid << "\n"; continue; }
        const char* stateName = j->state == Job::State::Running ? "Running"
                               : j->state == Job::State::Stopped ? "Stopped" : "Done";
        if (showPids) std::cout << "[" << j->id << "] " << j->pgid << " " << stateName << "  " << j->cmdline << "\n";
        else std::cout << "[" << j->id << "] " << stateName << "  " << j->cmdline << "\n";
    }
    return 0;
}

static Job* resolveJobSpec(const std::vector<std::string>& argv, ShellState& state) {
    if (!state.jobs) return nullptr;
    if (argv.size() < 2 || argv[1] == "%%" || argv[1] == "%+") {
        auto all = state.jobs->all();
        for (auto it = all.rbegin(); it != all.rend(); ++it)
            if ((*it)->state == Job::State::Stopped) return *it;
        for (auto it = all.rbegin(); it != all.rend(); ++it)
            if ((*it)->state == Job::State::Running) return *it;
        return nullptr;
    }
    const char* spec = argv[1].c_str();
    if (*spec == '%') spec++;
    return state.jobs->find(std::atoi(spec));
}

static int b_fg(const std::vector<std::string>& argv, ShellState& state) {
    if (!state.jobs) return 1;
    Job* j = resolveJobSpec(argv, state);
    if (!j) { std::cerr << "fg: no such job\n"; return 1; }
    // A suspended session-mux job lives on its own PTY -- resume it through the
    // mux relay, not the real-tty tcsetpgrp path below.
    if (scrollback::isSuspendedJob(j->id)) return scrollback::resume(*state.jobs, j->id);
    BlockSigchld guard; // same reap-race guard as exec.cpp's foreground waits
    pid_t shellPgid = getpgrp();
    tcsetpgrp(STDIN_FILENO, j->pgid);
    j->state = Job::State::Running;
    kill(-j->pgid, SIGCONT);

    int rc = 0;
    bool stopped = false;
    for (pid_t pid : j->pids) {
        int st = 0;
        // WUNTRACED: a resumed job can get Ctrl-Z'd again -- without this,
        // waitpid() just blocks forever waiting for a real exit that isn't
        // coming, hanging ark instead of returning control to the prompt.
        waitpidRetry(pid, &st, WUNTRACED);
        if (WIFSTOPPED(st)) { stopped = true; rc = 128 + WSTOPSIG(st); break; }
        rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    }
    tcsetpgrp(STDIN_FILENO, shellPgid);

    if (stopped) {
        // Re-stopped, not exited -- it's still a real job, don't drop it
        // from the table (that would make `fg`/`jobs` unable to find it
        // again even though the process is still alive).
        j->state = Job::State::Stopped;
        std::cerr << "\n[" << j->id << "]+  Stopped                 " << j->cmdline << "\n";
    } else {
        state.jobs->remove(j->id);
    }
    return rc;
}

static int b_bg(const std::vector<std::string>& argv, ShellState& state) {
    if (!state.jobs) return 1;
    Job* j = resolveJobSpec(argv, state);
    if (!j) { std::cerr << "bg: no such job\n"; return 1; }
    kill(-j->pgid, SIGCONT);
    j->state = Job::State::Running;
    return 0;
}

// ── Private Mode (Feature) ──────────────────────────────────────────────────
// `private` / `private on` -> stop writing history to disk; `private off` ->
// resume; bare `private` toggles. Reports the new state.
static int b_private(const std::vector<std::string>& argv, ShellState&) {
    bool now;
    if (argv.size() >= 2) {
        std::string a = argv[1];
        now = (a == "on" || a == "1" || a == "true");
        if (!(now || a == "off" || a == "0" || a == "false")) {
            std::cerr << "private: usage: private [on|off]\n";
            return 1;
        }
    } else {
        now = !arkPrivateMode(); // bare toggle
    }
    arkSetPrivateMode(now);
    std::cout << "private mode " << (now ? "ON — commands are not saved to history"
                                         : "OFF — commands are saved again") << "\n";
    return 0;
}

// ── Universal Variables (Feature) ───────────────────────────────────────────
// `uvar` (list all) · `uvar NAME` (show one) · `uvar NAME VALUE` (set,
// persisted across windows + reboots) · `uvar -u NAME` (erase).
static int b_uvar(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() == 1) {
        auto all = uvar::all();
        std::vector<std::string> keys;
        for (auto& kv : all) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (auto& k : keys) std::cout << k << "=" << all[k] << "\n";
        return 0;
    }
    if (argv[1] == "-u") {
        if (argv.size() < 3) { std::cerr << "uvar: -u needs a name\n"; return 1; }
        uvar::unset(argv[2]);
        state.vars.erase(argv[2]);
        return 0;
    }
    if (argv.size() == 2) {
        auto all = uvar::all();
        auto it = all.find(argv[1]);
        if (it == all.end()) return 1;
        std::cout << it->second << "\n";
        return 0;
    }
    // uvar NAME VALUE [VALUE...] -> join extra args with spaces
    std::string value = argv[2];
    for (size_t i = 3; i < argv.size(); i++) value += " " + argv[i];
    uvar::set(argv[1], value);
    state.vars[argv[1]] = value;
    return 0;
}

// ── Command History (Feature: shared history + private mode) ─────────────────
// `history` (list, numbered) · `history -c` (clear memory + the shared file).
static int b_history(const std::vector<std::string>& argv, ShellState& state) {
    if (!state.history) return 1;
    if (argv.size() >= 2) {
        if (argv[1] == "-c") { state.history->clear(state.histPath); return 0; }
        if (argv[1] == "-s") {
            size_t startIdx = (argv.size() >= 3 && argv[2] == "--") ? 3 : 2;
            std::string entry;
            for (size_t i = startIdx; i < argv.size(); i++) { if (i > startIdx) entry += " "; entry += argv[i]; }
            if (!entry.empty()) state.history->append(state.histPath, entry, state.cwd);
            return 0;
        }
        if (argv[1] == "-p") {
            size_t startIdx = (argv.size() >= 3 && argv[2] == "--") ? 3 : 2;
            for (size_t i = startIdx; i < argv.size(); i++) std::cout << argv[i] << "\n";
            return 0;
        }
        if (argv[1] == "-r" || argv[1] == "-n") {
            std::string p = (argv.size() >= 3) ? argv[2] : state.histPath;
            state.history->load(p);
            return 0;
        }
        if (argv[1] == "-a" || argv[1] == "-w") return 0;
        if (argv[1] == "-d") return 0;
    }
    const auto& lines = state.history->lines();
    size_t start = 0;
    if (argv.size() >= 2 && std::isdigit((unsigned char)argv[1][0])) {
        long count = std::strtol(argv[1].c_str(), nullptr, 10);
        if (count >= 0 && (size_t)count < lines.size()) start = lines.size() - (size_t)count;
    }
    std::string timePrefix;
    std::string fmt;
    if (auto it = state.vars.find("HISTTIMEFORMAT"); it != state.vars.end()) fmt = it->second;
    else if (const char* e = getenv("HISTTIMEFORMAT")) fmt = e;
    if (!fmt.empty()) {
        if (fmt.find('%') != std::string::npos) {
            std::time_t now = std::time(nullptr);
            struct tm tmBuf{};
            localtime_r(&now, &tmBuf);
            char tbuf[256];
            size_t tn = std::strftime(tbuf, sizeof(tbuf), fmt.c_str(), &tmBuf);
            timePrefix.assign(tbuf, tn);
        } else {
            timePrefix = fmt;
        }
    }
    int width = 5, digits = 1, n = (int)lines.size();
    while (n >= 10) { n /= 10; digits++; }
    if (digits > width) width = digits;
    char numBuf[32];
    for (size_t i = start; i < lines.size(); i++) {
        std::snprintf(numBuf, sizeof(numBuf), "%*zu  ", width, i + 1);
        std::cout << numBuf << timePrefix << lines[i] << "\n";
    }
    return 0;
}

// ── test / [ ──────────────────────────────────────────────────────────────
// POSIX `test` and `[` as a builtin. Without this, every `[ ... ]` in a loop
// forks /bin/[ -- a 100k-iteration `while [ ... ]` becomes 100k forks and
// effectively hangs. Covers string, integer, and file tests plus ! and -a/-o.
static bool testFileOp(char op, const std::string& path, const ShellState& state) {
    struct stat st;
    switch (op) {
        case 'a': case 'e': return ::stat(path.c_str(), &st) == 0;
        case 'f': return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
        case 'd': return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        case 's': return ::stat(path.c_str(), &st) == 0 && st.st_size > 0;
        case 'r': return ::access(path.c_str(), R_OK) == 0;
        case 'w': return ::access(path.c_str(), W_OK) == 0;
#ifdef _WIN32
        case 'x': return ::stat(path.c_str(), &st) == 0 && (S_ISDIR(st.st_mode) || platform::isExecutablePath(path));
#else
        case 'x': return ::access(path.c_str(), X_OK) == 0;
#endif
        case 'L': case 'h': return ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
        case 'b': return ::stat(path.c_str(), &st) == 0 && S_ISBLK(st.st_mode);
        case 'c': return ::stat(path.c_str(), &st) == 0 && S_ISCHR(st.st_mode);
        case 'p': return ::stat(path.c_str(), &st) == 0 && S_ISFIFO(st.st_mode);
        case 'S': return ::stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
        case 'g': return ::stat(path.c_str(), &st) == 0 && (st.st_mode & S_ISGID);
        case 'u': return ::stat(path.c_str(), &st) == 0 && (st.st_mode & S_ISUID);
        case 'k': return ::stat(path.c_str(), &st) == 0 && (st.st_mode & S_ISVTX);
#ifdef _WIN32
        case 'O': return ::stat(path.c_str(), &st) == 0;
        case 'G': return ::stat(path.c_str(), &st) == 0;
#else
        case 'O': return ::stat(path.c_str(), &st) == 0 && (unsigned)st.st_uid == (unsigned)geteuid();
        case 'G': return ::stat(path.c_str(), &st) == 0 && (unsigned)st.st_gid == (unsigned)getegid();
#endif
        case 'N': return ::stat(path.c_str(), &st) == 0 && st.st_mtime > st.st_atime;
        case 'R': return state.namerefs.count(path) > 0;
        case 'v': {
            std::string rn = resolveNameref(path, state);
            if (state.vars.count(rn) > 0 || state.arrays.count(rn) > 0 || state.assocArrays.count(rn) > 0) return true;
            if (state.unsetLocalVars.count(rn)) return false;
            return getenv(rn.c_str()) != nullptr;
        }
        case 'o': {
            if (path == "emacs") return state.optEmacs;
            if (path == "vi" || path == "nvim") return state.optVi;
            if (path == "history") return state.optHistory;
            if (path == "noglob") return state.optNoglob;
            if (path == "noclobber") return state.optNoclobber;
            if (path == "pipefail") return state.pipefail;
            if (path == "errexit") return state.errexit;
            if (path == "nounset") return state.nounset;
            if (path == "xtrace") return state.xtrace;
            auto it = state.shellOpts.find(path);
            return it != state.shellOpts.end() && it->second;
        }
        case 't': {
            char* end = nullptr;
            long fd = std::strtol(path.c_str(), &end, 10);
            return end != path.c_str() && *end == '\0' && fd >= 0 && ::isatty((int)fd) != 0;
        }
        default: return false;
    }
}
static bool testAsInt(const std::string& s, long long& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    long long v = std::strtoll(s.c_str(), &end, 10);
    if (end != s.c_str() + s.size()) return false;
    out = v;
    return true;
}
static bool testBinary(const std::string& l, const std::string& op, const std::string& r) {
    if (op == "=" || op == "==") return l == r;
    if (op == "!=") return l != r;
    if (op == "<") return l < r;
    if (op == ">") return l > r;
    long long li, ri;
    if (testAsInt(l, li) && testAsInt(r, ri)) {
        if (op == "-eq") return li == ri;
        if (op == "-ne") return li != ri;
        if (op == "-lt") return li < ri;
        if (op == "-le") return li <= ri;
        if (op == "-gt") return li > ri;
        if (op == "-ge") return li >= ri;
    } else if (arkcompat::fishEnabled() &&
               (op == "-eq" || op == "-ne" || op == "-lt" || op == "-le" || op == "-gt" || op == "-ge")) {
        char* e1 = nullptr; char* e2 = nullptr;
        double ld = std::strtod(l.c_str(), &e1);
        double rd = std::strtod(r.c_str(), &e2);
        if (!l.empty() && !r.empty() && e1 == l.c_str() + l.size() && e2 == r.c_str() + r.size()) {
            if (op == "-eq") return ld == rd;
            if (op == "-ne") return ld != rd;
            if (op == "-lt") return ld < rd;
            if (op == "-le") return ld <= rd;
            if (op == "-gt") return ld > rd;
            if (op == "-ge") return ld >= rd;
        }
    }
    if (op == "-nt" || op == "-ot" || op == "-ef") {
        struct stat s1{}, s2{};
        bool e1 = (::stat(l.c_str(), &s1) == 0), e2 = (::stat(r.c_str(), &s2) == 0);
        if (op == "-nt") return e1 && (!e2 || s1.st_mtime > s2.st_mtime);
        if (op == "-ot") return e2 && (!e1 || s1.st_mtime < s2.st_mtime);
        return e1 && e2 && s1.st_dev == s2.st_dev && s1.st_ino == s2.st_ino;
    }
    return false;
}
static bool isTestBinaryOp(const std::string& op) {
    return op == "=" || op == "==" || op == "!=" || op == "<" || op == ">" ||
           op == "-eq" || op == "-ne" || op == "-lt" || op == "-le" ||
           op == "-gt" || op == "-ge" || op == "-nt" || op == "-ot" || op == "-ef";
}
static bool testEval(const std::vector<std::string>& a, const ShellState& state) {
    size_t n = a.size();
    if (n == 0) return false;
    if (n == 1) return !a[0].empty();
    if (n == 2) {
        if (a[0] == "!") return a[1].empty();
        if (a[0] == "-z") return a[1].empty();
        if (a[0] == "-n") return !a[1].empty();
        if (a[0].size() == 2 && a[0][0] == '-') return testFileOp(a[0][1], a[1], state);
        return false;
    }
    if (n == 3) {
        if (isTestBinaryOp(a[1])) return testBinary(a[0], a[1], a[2]);
        if (a[0] == "(" && a[2] == ")") return !a[1].empty();
        if (a[0] == "!") return !testEval({a[1], a[2]}, state);
    }
    // Strip outer balanced parentheses `( expr )`
    if (a[0] == "(" && a.back() == ")") {
        int depth = 0;
        bool wrapsAll = true;
        for (size_t i = 0; i < n; i++) {
            if (a[i] == "(") depth++;
            else if (a[i] == ")") depth--;
            if (depth == 0 && i + 1 < n) { wrapsAll = false; break; }
        }
        if (wrapsAll && depth == 0) return testEval({a.begin() + 1, a.end() - 1}, state);
    }
    // -o (lowest precedence) then -a at paren depth 0
    for (const char* conj : {"-o", "-a"}) {
        int depth = 0;
        for (size_t i = 0; i < n; i++) {
            if (a[i] == "(") { depth++; continue; }
            if (a[i] == ")") { if (depth > 0) depth--; continue; }
            if (depth == 0 && i > 0 && i + 1 < n && a[i] == conj) {
                bool lhs = testEval({a.begin(), a.begin() + i}, state);
                if (std::string(conj) == "-o") return lhs || testEval({a.begin() + i + 1, a.end()}, state);
                return lhs && testEval({a.begin() + i + 1, a.end()}, state);
            }
        }
    }
    if (a[0] == "!") return !testEval({a.begin() + 1, a.end()}, state);
    return false; // unsupported longer form
}
static int b_test(const std::vector<std::string>& argv, ShellState& state) {
    std::vector<std::string> a(argv.begin() + 1, argv.end());
    if (!argv.empty() && argv[0] == "[") { // `[` requires a closing `]`
        if (a.empty() || a.back() != "]") { std::cerr << "[: missing `]'\n"; return 2; }
        a.pop_back();
    }
    return testEval(a, state) ? 0 : 1;
}

// ── Structured-data bridge: `from <fmt>` / `to <fmt>` (nushell-style) ────────
// Wire ark's structured engine (value.cpp) to real pipes. `from json` turns a
// legacy tool's JSON on stdin into a nu bordered table / record; `to json`
// turns stdin (JSON, or whitespace-tabular text) into pretty JSON. This is how
// `curl … | from json` renders as a table instead of a wall of plaintext.
static std::string readAllFd0() {
    std::string out;
    char buf[65536];
    constexpr size_t kMaxInput = 64u * 1024u * 1024u; // don't let `from json < /dev/zero` eat RAM
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        // ark's 1Hz idle ticker (SIGALRM, no SA_RESTART) interrupts this read within
        // a second. Bailing on EINTR made a bare `from json` at the prompt return
        // EMPTY instead of waiting for input -- it printed "invalid JSON" instantly
        // and the JSON you then typed got run as a command.
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        out.append(buf, (size_t)n);
        if (out.size() > kMaxInput) {
            std::cerr << "from/to: input too large (>64MB), truncating\n";
            break;
        }
    }
    return out;
}
static void emitRendered(const Value& v) {
    std::string r = renderText(v);
    std::cout << r;
    if (r.empty() || r.back() != '\n') std::cout << "\n";
}
static int b_from(const std::vector<std::string>& argv, ShellState&) {
    std::string fmt = argv.size() > 1 ? argv[1] : "";
    if (fmt.empty()) { std::cerr << "from: usage: from <json|text>\n"; return 2; }
    std::string input = readAllFd0();
    if (fmt == "json") {
        Value v;
        if (!fromJson(input, v)) { std::cerr << "from json: invalid JSON\n"; return 1; }
        emitRendered(v);
        return 0;
    }
    // Any other format: fall back to the whitespace-tabular parser (JSON is
    // auto-detected inside parseLegacyText anyway).
    emitRendered(parseLegacyText(input));
    return 0;
}
static int b_to(const std::vector<std::string>& argv, ShellState&) {
    std::string fmt = argv.size() > 1 ? argv[1] : "";
    if (fmt != "json") { std::cerr << "to: usage: to <json>\n"; return 2; }
    std::string input = readAllFd0();
    Value v;
    if (!fromJson(input, v)) v = parseLegacyText(input); // accept JSON or tabular in
    std::cout << toJson(v, /*pretty=*/true) << "\n";
    return 0;
}

const std::unordered_map<std::string, BuiltinFn>& builtinRegistry() {
    static const std::unordered_map<std::string, BuiltinFn> reg = {
        {"cd", b_cd}, {"exit", b_exit}, {"exec", b_exec}, {"pwd", b_pwd}, {"echo", b_echo}, {"set", b_set},
        {"export", b_export}, {"unset", b_unset}, {"type", b_type}, {"read", b_read},
        {"jobs", b_jobs}, {"fg", b_fg}, {"bg", b_bg},
        {"alias", b_alias}, {"unalias", b_unalias},
        {"pushd", b_pushd}, {"popd", b_popd}, {"dirs", b_dirs},
        {"ark-config", b_ark_config}, {"ark-settings", b_ark_config}, {"ark-reindex", b_ark_reindex}, {"ark-reload", b_ark_reload},
        {"source", b_source}, {".", b_source},
        {"return", b_return}, {"local", b_local},
        {"break", b_break}, {"continue", b_continue},
        {"ls", b_ls}, {"clear", b_clear}, {"cls", b_clear}, {"test", b_test}, {"[", b_test},
        {"private", b_private}, {"uvar", b_uvar}, {"history", b_history},
        {"from", b_from}, {"to", b_to},
        {"let", builtinLet}, {"pwsh-eval", arkpwsh::b_pwsh_eval}, {"ps-run", arkpwsh::b_pwsh_eval},
        // Core POSIX / Bash builtins
        {":", arkbuiltins::b_colon}, {"true", arkbuiltins::b_true}, {"false", arkbuiltins::b_false},
        {"eval", arkbuiltins::b_eval}, {"command", arkbuiltins::b_command}, {"builtin", arkbuiltins::b_builtin},
        {"shift", arkbuiltins::b_shift}, {"printf", arkbuiltins::b_printf}, {"trap", arkbuiltins::b_trap},
        {"declare", arkbuiltins::b_declare}, {"typeset", arkbuiltins::b_declare}, {"readonly", arkbuiltins::b_readonly},
        {"shopt", arkbuiltins::b_shopt}, {"umask", arkbuiltins::b_umask}, {"getopts", arkbuiltins::b_getopts},
        {"hash", arkbuiltins::b_hash}, {"wait", arkbuiltins::b_wait}, {"kill", arkbuiltins::b_kill},
        {"mapfile", arkbuiltins::b_mapfile}, {"readarray", arkbuiltins::b_mapfile}, {"time", arkbuiltins::b_time},
        {"fc", arkbuiltins::b_fc}, {"disown", arkbuiltins::b_disown},
        {"caller", arkbuiltins::b_caller}, {"ulimit", arkbuiltins::b_ulimit},
        {"times", arkbuiltins::b_times}, {"help", arkbuiltins::b_help},
        // Zsh compatibility builtins
        {"setopt", arkbuiltins::b_setopt}, {"unsetopt", arkbuiltins::b_unsetopt},
        {"emulate", arkbuiltins::b_emulate}, {"autoload", arkbuiltins::b_autoload},
        {"zstyle", arkbuiltins::b_zstyle}, {"add-zsh-hook", arkbuiltins::b_add_zsh_hook},
        {"print", arkbuiltins::b_print}, {"zmodload", arkbuiltins::b_zmodload},
        {"colors", arkbuiltins::b_colors}, {"compinit", arkbuiltins::b_compinit},
        {"bashcompinit", arkbuiltins::b_compinit},
        {"compaudit", arkbuiltins::b_compaudit}, {"zrecompile", arkbuiltins::b_zrecompile},
        {"is-at-least", arkbuiltins::b_is_at_least}, {"vcs_info", arkbuiltins::b_vcs_info},
        {"whence", arkbuiltins::b_whence}, {"where", arkbuiltins::b_where},
        {"which", arkbuiltins::b_which},
        {"unfunction", arkbuiltins::b_unfunction}, {"rehash", arkbuiltins::b_rehash},
        {"integer", arkbuiltins::b_integer}, {"disable", arkbuiltins::b_disable},
        {"enable", arkbuiltins::b_enable}, {"zparseopts", arkbuiltins::b_zparseopts},
        {"zstat", arkbuiltins::b_zstat}, {"vared", arkbuiltins::b_vared}, {"strftime", arkbuiltins::b_strftime},
        {"compdef", arkcomplete::b_compdef}, {"compadd", arkcomplete::b_compadd},
        {"_describe", arkcomplete::b_zsh_describe}, {"_values", arkcomplete::b_zsh_values},
        {"_arguments", arkcomplete::b_zsh_arguments}, {"compset", arkcomplete::b_compset},
        {"zle", arkedit::b_zle}, {"bindkey", arkedit::b_bindkey},
        // Fish compatibility builtins
        {"string", arkfish::b_string}, {"status", arkfish::b_status}, {"math", arkfish::b_math},
        {"contains", arkfish::b_contains}, {"count", arkfish::b_count}, {"emit", arkfish::b_emit},
        {"functions", arkfish::b_functions}, {"fish_add_path", arkfish::b_fish_add_path},
        {"abbr", arkfish::b_abbr}, {"commandline", arkedit::b_commandline},
        {"path", arkfish::b_path}, {"argparse", arkfish::b_argparse}, {"fish_opt", arkfish::b_fish_opt},
        {"random", arkfish::b_random}, {"set_color", arkfish::b_set_color}, {"block", arkfish::b_block},
        {"psub", arkfish::b_psub}, {"isatty", arkfish::b_isatty}, {"prevd", arkfish::b_prevd},
        {"nextd", arkfish::b_nextd}, {"dirh", arkfish::b_dirh}, {"prompt_pwd", arkfish::b_prompt_pwd},
        // Completions, Hooks, Line Editor, Chrome & Plugins
        {"complete", arkcomplete::b_complete}, {"compgen", arkcomplete::b_compgen},
        {"compopt", arkcomplete::b_compopt},
        {"ark-completions", arkcomplete::b_ark_completions},
        {"bind", arkedit::b_bind},
        {"ark-hook", arkhooks::b_ark_hook}, {"ark-chrome", arkchrome::b_ark_chrome},
        {"ark-plugin", arkplugins::b_ark_plugin}, {"ark-bridge", arkplugins::b_ark_bridge},
    };
    return reg;
}
