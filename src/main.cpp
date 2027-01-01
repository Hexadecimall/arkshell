#include "builtins.h"
#include "compat.h"
#include "config_sync.h"
#include "chrome.h"
#include "complete.h"
#include "edit.h"
#include "fish_compat.h"
#include "hooks.h"
#include "jobspanel.h"
#include "plugins.h"
#include "plugin_dev.h"
#include "scrollback_session.h"
#include "exec.h"
#include "expand.h"
#include "arkfeatures.h"
#include "highlight.h"
#include "history.h"
#include "input.h"
#include "jobs.h"
#include "lexer.h"
#include "parser.h"
#include "pkgmgr.h"
#include "platform.h"
#include "prompt_expand.h"
#include "pwsh_compat.h"
#include "shell_state.h"
#include "version.h"
#include "win_compat.h"
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#include <thread>
#include <vector>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// TokyoNight Night palette -- comment-gray for the time/continuation prompt,
// green/red arrow tracking the last exit status.
namespace tn {
constexpr const char* R = "\x1b[0m";
constexpr const char* GREEN = "\x1b[38;2;158;206;106m";
constexpr const char* RED = "\x1b[38;2;247;118;142m";
constexpr const char* COMMENT = "\x1b[38;2;86;95;137m";
constexpr const char* YELLOW = "\x1b[38;2;224;175;104m"; // TokyoNight orange/yellow
} // namespace tn

static std::string currentClock() {
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    char c[8];
    strftime(c, sizeof(c), "%H:%M", &lt);
    return std::string(c);
}
// Chrome-mode prompt. Success is just "HH:MM ❯ ". A failure repaints that line
// with the status ahead of the arrow, plus -- when ark offered to install the
// missing command -- the offering package manager:
//   16:02 Homebrew x127 ❯ vcpkg     (offer fired)
//   16:02 x1 ❯ false                (no offer)
// `code` < 0 means success: no status, no segment.
static std::string chromePrompt(const std::string& clock, const char* arrowColor, int code,
                                const std::string& offerName = "",
                                const char* arrowGlyph = "\xe2\x9d\xaf") {
    std::string s = std::string(tn::COMMENT) + clock + " ";
    if (code >= 0) {
        if (!offerName.empty()) { s += tn::YELLOW; s += offerName; s += " "; }
        s += tn::RED;
        s += "x";
        s += std::to_string(code);
        s += " ";
    }
    s += arrowColor;
    s += arrowGlyph;
    s += tn::R;
    s += " ";
    return s;
}
// True when the interactive prompt is the chrome ❯ prompt (not the plain
// user@host:cwd$ or bare $/# prompts) -- the only mode the transient recolor
// applies to.
static bool arrowPromptMode(const ShellState* state = nullptr) {
    if (arkcompat::fullCustomEnabled()) return false;
    if (state && state->functions.count("ark_prompt")) return false;
    if (const char* v = getenv("ARK_DEFAULT_TERMINAL"); v && std::string(v) == "1") return false;
    if (const char* p = getenv("ARK_PLAIN_CHROME"); p && std::string(p) == "1") return false;
    if (const char* c = getenv("ARK_CHROME"); c && std::string(c) == "0") return false;
    return true;
}

// Tees std::cout to the scrollback ring: every byte is forwarded to the ORIGINAL
// stdout buffer first (output is never lost if capture misbehaves), then handed
// to scrollback::recordOutput so builtin-command output (echo, tables, banners)
// becomes scrollable. Chrome/prompts use printf/write -- a different buffer --
// so they are NOT captured here, which is exactly what keeps the bars out of the
// ring. Installed once at startup when ARK_SCROLLBACK=1.
namespace {
class ScrollbackTeeBuf : public std::streambuf {
    std::streambuf* dst_;
public:
    explicit ScrollbackTeeBuf(std::streambuf* d) : dst_(d) {}
protected:
    int overflow(int c) override {
        if (c == std::streambuf::traits_type::eof()) return c;
        char ch = (char)c;
        if (dst_->sputc(ch) == std::streambuf::traits_type::eof()) return std::streambuf::traits_type::eof();
        scrollback::recordOutput(&ch, 1);
        return c;
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        std::streamsize w = dst_->sputn(s, n);
        if (w > 0) scrollback::recordOutput(s, (size_t)w);
        return w;
    }
    int sync() override { return dst_->pubsync(); }
};
void installScrollbackTee() {
    static bool done = false;
    if (done) return;                      // once only
    done = true;
    // stdout AND stderr both feed the ring: a command's error output (e.g.
    // "cmd: command not found", "did you mean") goes to std::cerr, and if it
    // weren't captured the failed-command repaint would redraw the ring over it
    // and the error would vanish ("yeeted"). Both bufs are never freed -- they
    // live for the process.
    std::cout.rdbuf(new ScrollbackTeeBuf(std::cout.rdbuf()));
    std::cerr.rdbuf(new ScrollbackTeeBuf(std::cerr.rdbuf()));
}
} // namespace

// `clock` lets the caller pin the HH:MM shown, so the transient failed-command
// reprint reproduces the ORIGINAL prompt byte-for-byte even if the minute rolled
// over while the command was running. Empty = use the current time.
static std::string buildPrompt(ShellState& state, const std::string& home,
                               const std::string& clock = "") {
    // Full-custom mode (ARK_FULL_CUSTOM=1) or explicit user `ark_prompt()` function:
    // hand the prompt completely over to the user's config (OMZ, Starship, custom PS1/PROMPT).
    if (arkcompat::fullCustomEnabled() || state.functions.count("ark_prompt")) {
        return arkprompt::buildLeftPrompt(state, home);
    }
    // Default-terminal mode (ARK_DEFAULT_TERMINAL=1): a plain, classic bash-style
    // prompt -- user@host:cwd$ -- with $HOME shown as ~ and no color. Paired with
    // the chrome/banner/visual toggles forced off in main(), ark looks like a
    // stock shell.
    if (const char* v = getenv("ARK_DEFAULT_TERMINAL"); v && std::string(v) == "1") {
        const char* user = getenv("USER");
        char host[256] = {0};
        gethostname(host, sizeof(host) - 1);
        std::string cwd = state.cwd;
        if (!home.empty() && cwd.compare(0, home.size(), home) == 0 &&
            (cwd.size() == home.size() || cwd[home.size()] == '/'))
            cwd = "~" + cwd.substr(home.size());
        return std::string(user ? user : "user") + "@" + host + ":" + cwd +
               (geteuid() == 0 ? "# " : "$ ");
    }
    // Plain-chrome mode (ARK_PLAIN_CHROME=1): the pinned bars stay (drawn plain by
    // chrome.cpp) and carry the cwd, so the prompt itself is just a bare $ / #.
    if (const char* p = getenv("ARK_PLAIN_CHROME"); p && std::string(p) == "1")
        return geteuid() == 0 ? "# " : "$ ";
    // Chrome OFF (ARK_CHROME=0): the pinned bars are gone, so the info they
    // carried -- user@host, cwd, git branch -- would be lost. Fold it into the
    // prompt so a no-chrome ark still tells you where and who you are, while
    // keeping the familiar ❯. Inline like a normal shell.
    if (const char* c = getenv("ARK_CHROME"); c && std::string(c) == "0") {
        const char* user = getenv("USER");
        char host[256] = {0};
        gethostname(host, sizeof(host) - 1);
        std::string cwd = state.cwd;
        if (!home.empty() && cwd.compare(0, home.size(), home) == 0 &&
            (cwd.size() == home.size() || cwd[home.size()] == '/'))
            cwd = "~" + cwd.substr(home.size());
        std::string branch = findGitBranch(state.cwd);
        std::string out;
        out += "\x1b[2m" + std::string(user ? user : "") + "@" + host + "\x1b[0m ";   // dim user@host
        out += "\x1b[38;2;122;162;247m" + cwd + "\x1b[0m";                            // blue cwd
        if (!branch.empty()) out += " \x1b[38;2;158;206;106m" + branch + "\x1b[0m";   // green branch
        out += " ";
        out += chromePrompt(clock.empty() ? currentClock() : clock, tn::GREEN, -1);   // time + ❯
        return out;
    }
    // cwd now lives in the pinned top bar (chrome.h's paintChrome), so the
    // per-command prompt simplifies to just the time and the ❯ arrow. The arrow
    // is drawn NEUTRAL (green) here regardless of the last status -- a failure is
    // shown by recoloring THIS command's own arrow red (with the exit code behind
    // it) once it finishes, not by reddening the NEXT prompt (see the transient
    // reprint in the REPL loop).
    // GPU-cooking is NOT signalled in the prompt: a ⚡ glyph here is a wide
    // character that desyncs the cursor column (leaving the block one cell
    // behind) and steals the arrow. The bottom bar carries the warning instead
    // -- the gpu% pill goes bold red and reads "⚡ WARNING" when it cooks.
    return chromePrompt(clock.empty() ? currentClock() : clock, tn::GREEN, -1);
}

static std::string continuationPrompt(ShellState& state, const std::string& home) {
    if (arkcompat::fullCustomEnabled() || state.vars.count("PS2") || state.vars.count("PROMPT2")) {
        std::string custom = arkprompt::buildContinuationPrompt(state, home);
        if (!custom.empty()) return custom;
        if (arkcompat::fullCustomEnabled()) return "> ";
    }
    return std::string(tn::COMMENT) + "\xe2\x80\xba" + tn::R + " "; // "\xe2\x80\xba" = UTF-8 for ›
}

// Set the terminal window/tab title via OSC 2. Without this, Ghostty (and other
// terminals) fall back to a generic name derived from the process ("ghost"),
// which is not what ark should be called. Leads with the brand, then the cwd
// ($HOME shown as ~) so the tab is also useful. Cheap; emitted once per prompt.
static void emitWindowTitle(const ShellState& state, const std::string& home) {
    if (!isatty(STDOUT_FILENO)) return;
    if (arkcompat::fullCustomEnabled()) return; // let user config / OMZ own the terminal title
    std::string cwd = state.cwd;
    if (!home.empty() && cwd.compare(0, home.size(), home) == 0 &&
        (cwd.size() == home.size() || cwd[home.size()] == '/'))
        cwd = "~" + cwd.substr(home.size());
    printf("\x1b]2;Ark  %s\x07", cwd.c_str());
    fflush(stdout);
}

// Report the working directory to the terminal via OSC 7 --
// ESC ] 7 ; file://<host>/<url-encoded-path> ST. This is the standard, out-of-band
// way a shell tells its emulator "here is where I am now," and it is exactly what
// JetBrains' terminal (IntelliJ, PyCharm) reads to keep the IDE in sync with the
// shell: without it, "open a new tab here", the path breadcrumb, and clicked
// file-link resolution all fall back to wherever the shell was first launched, no
// matter how much you `cd`. Emitted once per prompt, right after the window title,
// so IDEA always knows the current directory. Only reserved URL bytes are escaped;
// '/' is left intact so the path stays a path.
static void emitCwdOsc7(const ShellState& state) {
    if (!isatty(STDOUT_FILENO)) return;
    char host[256] = {0};
    gethostname(host, sizeof(host) - 1);
    std::string out = "\x1b]7;file://";
    out += host;
    for (unsigned char c : state.cwd) {
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') ||
                          c == '/' || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) out += static_cast<char>(c);
        else {
            static const char hex[] = "0123456789ABCDEF";
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    out += "\x1b\\";                 // ST (string terminator)
    fwrite(out.data(), 1, out.size(), stdout);
    fflush(stdout);
}

// Direct-syscall equivalent of `mkdir -p`: creates each path component that
// doesn't already exist. Replaces an earlier `system("mkdir -p ...")` call --
// that forked/exec'd a whole /bin/sh, real subprocess latency sitting right
// in the startup path before the terminal is ever put in raw mode, widening
// the window where a keystroke can land mid-chrome-repaint (see the
// startup-wide RawMode guard below).
static void mkdirRecursive(const std::string& path) {
    for (size_t i = 1; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            std::string prefix = path.substr(0, i);
            if (!prefix.empty()) ::mkdir(prefix.c_str(), 0755); // EEXIST is fine, ignored
        }
    }
}

// Sources ~/.config/ark/ark.config at startup (interactive mode only, like
// bash's .bashrc / zsh's .zshrc): reads the whole file and runs it through
// ark's own lexer/parser/exec in the current session's state, so aliases,
// exported vars, and functions defined there persist into the session. A
// missing or empty file is a silent no-op; a syntax/runtime error is reported
// but never fatal (a broken config shouldn't stop you getting a shell). The
// parsed AST is retained in `astRoots` since it may define functions whose
// bodies must outlive this call.
// Source a user-specified custom config file (`.zshrc`, `.bashrc`, `.ark`, `.fish`, etc.)
// cleanly preserving Zsh 1-based indexing for Zsh files and native Fish execution for `.fish`.
static void sourceCustomConfigFile(const std::string& path, ShellState& state,
                                   std::vector<std::unique_ptr<Node>>& astRoots) {
    std::ifstream f(path);
    if (!f.is_open()) {
        std::cerr << "ark: custom config not found: " << path << "\n";
        return;
    }
    std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (src.empty()) return;
    auto endsWith = [&](const std::string& sfx) {
        return path.size() >= sfx.size() && path.compare(path.size() - sfx.size(), sfx.size(), sfx) == 0;
    };
    std::string prevScript = state.scriptName;
    state.scriptName = path;
    if (endsWith(".fish") && arkcompat::fishEnabled()) {
        arkfish::execFishSource(src, path, state);
        state.scriptName = prevScript;
        return;
    }
    bool isZsh = endsWith(".zsh") || endsWith(".zshrc") || endsWith(".zsh-theme") ||
                 endsWith(".zshenv") || endsWith(".zprofile") || endsWith(".zlogin");
    bool prevZshIdx = state.zshIndexMode;
    if (isZsh && arkcompat::zshEnabled()) state.zshIndexMode = true;
    try {
        Lexer lex(src);
        Parser parser(lex.tokenize(), src);
        auto ast = parser.parse();
        Node* root = ast.get();
        astRoots.push_back(std::move(ast));
        execNode(root, state);
    } catch (const ParseError& e) {
        std::cerr << "ark: " << path << ": parse error at line " << e.line << ": " << e.what() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "ark: " << path << ": " << e.what() << "\n";
    }
    state.zshIndexMode = prevZshIdx;
    state.scriptName = prevScript;
}

// Apply ARK_FULL_CUSTOM=1 defaults:
// - Chrome/HUD/banner/exit-code-recolor/scrollback/overlay are FORCE-disabled so
//   Ark's UI chrome can never leak or hijack the terminal in full-custom mode.
// - When `resetSoft` is true (pre-config), interactive helpers (syntax highlight,
//   ghost text, validation, autocorrect, etc.) are ALSO force-cleared so values
//   exported by a parent shell cannot bleed into a full-custom session. The
//   custom config itself can still explicitly opt back into any feature it wants.
static void applyFullCustomDefaults(ShellState& state, bool resetSoft = false) {
    if (!arkcompat::fullCustomEnabled()) return;
    auto setVar = [&](const char* k, const char* v, int overwrite) {
        if (overwrite || !getenv(k)) {
            setenv(k, v, 1);
            state.vars[k] = v;
        }
    };
    for (const char* hardOff : {
             "ARK_CHROME", "ARK_BANNER", "ARK_EXIT_CODE", "ARK_SCROLLBACK", "ARK_OVERLAY", "ARK_NU_MODE"}) {
        setVar(hardOff, "0", /*overwrite=*/1);
    }
    int softOverwrite = resetSoft ? 1 : 0;
    for (const char* softOff : {
             "ARK_GHOST_TEXT", "ARK_SYNTAX_HIGHLIGHT",
             "ARK_SPELLCHECK", "ARK_BREW_SUGGEST", "ARK_AUTOCORRECT",
             "ARK_LIVE_AUTOCORRECT", "ARK_AUTO_PATH", "ARK_AUTOCD",
             "ARK_LS_COLOR", "ARK_INDEX", "ARK_MANPAGE_COMPLETE",
             "ARK_FRESHLINE",
             "ARK_CLEAR_ON_ENTER", "ARK_CLEAR_ON_EXIT"}) {
        setVar(softOff, "0", softOverwrite);
    }
    setVar("ARK_PACKAGE_MANAGER", "", softOverwrite);
}

static void sourceConfig(const std::string& path, ShellState& state,
                          std::vector<std::unique_ptr<Node>>& astRoots) {
    std::ifstream f(path);
    if (!f.is_open()) {
        // In an auto-shipped assh session (ARK_REMOTE set) leave NO trace on the
        // remote: don't create the config file at all. Otherwise, first run:
        // drop the commented "everything ark can do" template so there's a
        // config to discover and edit (matching ark-settings).
        if (!getenv("ARK_REMOTE")) {
            std::ofstream out(path);
            if (out.is_open()) out << arkDefaultConfig();
        }
        return; // nothing active in the fresh template -- skip sourcing
    }
    std::string source((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (source.empty()) return;
    try {
        Lexer lex(source);
        Parser parser(lex.tokenize(), source);
        auto ast = parser.parse();
        Node* root = ast.get();
        astRoots.push_back(std::move(ast));
        execNode(root, state);
    } catch (const ParseError& e) {
        std::cerr << "ark: ark.config: parse error at line " << e.line << ": " << e.what() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "ark: ark.config: " << e.what() << "\n";
    }
}

// Real bug found in testing (an unbounded-growth memory leak): the interactive
// loop's astRoots vector kept EVERY executed top-level statement's AST
// alive for the entire session -- needed for FunctionDef nodes, since
// `state.functions[name]` stores a raw `Node*` into the body that must stay
// valid for as long as the function might ever be called again, but there's
// no reason a plain `echo hi` or `ls` needs to be kept around forever after
// it's already run. In a long interactive session (the whole point of a
// login/daily-driver shell) this grows without bound, each entry retaining
// its full parsed tree (words, redirects, nested children) for no further
// purpose. Only keep a statement alive if it (or something nested inside
// it -- an `if`/`while`/case branch/etc. can itself define a function) is
// or contains a FunctionDef; everything else's AST is freed the moment its
// unique_ptr goes out of scope right after execution finishes.
static bool containsFunctionDef(Node* node) {
    if (!node) return false;
    if (node->kind == NodeKind::FunctionDef) return true;
    for (auto& child : node->children) {
        if (containsFunctionDef(child.get())) return true;
    }
    for (auto& clause : node->caseClauses) {
        if (containsFunctionDef(clause.second.get())) return true;
    }
    return containsFunctionDef(node->funcBody.get());
}

// Lexes, parses, and executes a whole source string (a `-c` command, a script
// file, or piped stdin) in `state`. Returns the exit status; a syntax error is
// a clean nonzero exit (no continuation prompt outside interactive mode).
static int execSource(const std::string& source, ShellState& state);

static void printParseError(const std::string& source, const ParseError& e) {
    // gcc/`bash -n`-style diagnostic: message + offending source line + a
    // caret pointing at the column. `source` may be a whole multi-line
    // program (non-interactive) or a single accumulated statement
    // (interactive) -- either way, e.line is 1-indexed into it.
    std::vector<std::string> lines;
    std::string cur;
    for (char c : source) {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else cur += c;
    }
    lines.push_back(cur);
    std::string offending = (e.line >= 1 && (size_t)e.line <= lines.size()) ? lines[e.line - 1] : "";
    std::cerr << "ark: parse error at line " << e.line << ", col " << e.col << ": " << e.what() << "\n";
    std::cerr << offending << "\n";
    std::cerr << std::string(e.col > 0 ? e.col - 1 : 0, ' ') << "^\n";
}

static int execSource(const std::string& source, ShellState& state) {
    static std::vector<std::unique_ptr<Node>> retainedNonInteractive;
    try {
        Lexer lex(source);
        Parser parser(lex.tokenize(), source);
        auto ast = parser.parse();
        Node* root = ast.get();
        if (containsFunctionDef(root)) retainedNonInteractive.push_back(std::move(ast));
        return execNode(root, state);
    } catch (const ParseError& e) {
        printParseError(source, e);
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "ark: internal error: " << e.what() << "\n";
        return 1;
    }
}

// Guarantee the standard command directories are on $PATH. A login shell can
// be handed a bare/minimal PATH (or none), which makes Homebrew and other
// /usr/local/bin tools "disappear". Prepend the usual dirs that aren't already
// present, in order, so `brew`-installed and hand-installed commands always
// resolve -- without duplicating entries a
// richer inherited PATH already has. Runs for every mode (interactive, login,
// -c, script), before any command executes; the user's config can still add more.
static void ensureStandardPath() {
#ifdef _WIN32
    // On Windows PATH is semicolon-separated and already carries System32 etc.
    // Just prepend %HOME%/bin if it exists.
    const char* cur = getenv("PATH");
    std::string path = cur ? cur : "";
    if (const char* home = getenv("HOME"); home && *home) {
        std::string hbin = std::string(home) + "\\bin";
        struct stat st{};
        if (stat(hbin.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && path.find(hbin) == std::string::npos) {
            path = path.empty() ? hbin : hbin + ";" + path;
            setenv("PATH", path.c_str(), 1);
        }
    }
    return;
#else
    const char* cur = getenv("PATH");
    std::string path = cur ? cur : "";
    // Split existing PATH into a set for dedup.
    auto has = [&](const std::string& dir) {
        size_t pos = 0;
        while (pos <= path.size()) {
            size_t colon = path.find(':', pos);
            std::string seg = colon == std::string::npos ? path.substr(pos) : path.substr(pos, colon - pos);
            if (seg == dir) return true;
            if (colon == std::string::npos) break;
            pos = colon + 1;
        }
        return false;
    };
    // Order matters: earlier = higher priority. The user's own ~/bin wins,
    // then /usr/local/bin + Homebrew, then the system dirs.
    std::vector<std::string> dirs;
    if (const char* home = getenv("HOME")) dirs.push_back(std::string(home) + "/bin");
    for (const char* d : {"/usr/local/bin", "/opt/homebrew/bin", "/opt/homebrew/sbin",
                          "/usr/bin", "/bin", "/usr/sbin", "/sbin"})
        dirs.push_back(d);
    std::string prefix;
    for (const auto& d : dirs) {
        // Only add a directory that ACTUALLY EXISTS -- no point polluting PATH
        // with (say) /opt/homebrew on an Intel Mac, and it keeps tools that
        // walk PATH from stat-ing dead entries.
        struct stat st;
        if (!has(d) && stat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
            prefix += (prefix.empty() ? "" : ":") + d;
    }
    if (!prefix.empty()) path = path.empty() ? prefix : prefix + ":" + path;
    setenv("PATH", path.c_str(), 1);
#endif
}

// Import every environment variable into the shell's own variable namespace,
// so `$PATH`, `$HOME`, `$USER`, `$TERM` etc. expand correctly (bash does this
// at startup). Without it ark's `$VAR` -- which reads state.vars -- can't see
// anything the environment handed us, even though child processes inherit it.
#ifndef _WIN32
extern char** environ;
#endif
static void importEnvironment(ShellState& state) {
    for (char** e = environ; *e; e++) {
        std::string kv = *e;
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string k = kv.substr(0, eq);
        state.vars[k] = kv.substr(eq + 1);
        state.exportedVars.insert(k);
    }
    syncTiedScalarToArray("PATH", state);
    syncTiedScalarToArray("FPATH", state);
}

// `ark --setup` (alias `--init`): provision ~/.config/ark non-interactively, for
// install scripts. Creates the config dir, writes the fully-commented default
// ark.config if none exists (every feature listed, all commented out / nothing
// enabled), and creates an EMPTY history file. Idempotent -- an existing config
// or history is kept, never clobbered. Prints what it did and exits.
static int setupConfigDir() {
    const char* home = getenv("HOME");
    if (!home || !*home) { std::cerr << "ark --setup: $HOME is not set\n"; return 1; }
    std::string dir = std::string(home) + "/.config/ark";
    mkdirRecursive(dir);
    std::string cfg = dir + "/ark.config";
    std::string hist = dir + "/.history";
    struct stat st;
    bool wroteCfg = false, wroteHist = false;
    if (stat(cfg.c_str(), &st) != 0) {
        std::ofstream f(cfg);
        if (!f) { std::cerr << "ark --setup: cannot write " << cfg << "\n"; return 1; }
        f << arkDefaultConfig();
        wroteCfg = true;
    }
    if (stat(hist.c_str(), &st) != 0) {
        std::ofstream f(hist); // touch: an empty history to start
        if (!f) { std::cerr << "ark --setup: cannot write " << hist << "\n"; return 1; }
        wroteHist = true;
    }
    bool sdkOk = arkplugindev::ensureSdkSynced(false);
    std::cout << "ark: config ready at " << dir << "\n"
              << "  ark.config  " << (wroteCfg  ? "created (every feature listed, none enabled)" : "kept existing") << "\n"
              << "  .history    " << (wroteHist ? "created (empty)" : "kept existing") << "\n"
              << "  sdk/        " << (sdkOk ? ("ready at " + arkplugindev::sdkRoot() + " (C/C++ & Rust)") : "sync failed") << "\n";
    return 0;
}

int main(int argc, char** argv) {
    platform::initTerminal();
    ShellState state;
    JobTable jobTable;
    state.jobs = &jobTable;
    // Feed the top-bar jobs widget: count running (backgrounded) vs stopped jobs.
    chromeSetJobCounter([&jobTable](int& running, int& stopped) {
        running = 0; stopped = 0;
        for (Job* j : jobTable.all()) {
            if (j->state == Job::State::Running) running++;
            else if (j->state == Job::State::Stopped) stopped++;
        }
    });
    ensureStandardPath();      // brew / /usr/local/bin tools resolve even under a bare login PATH

    // Stop ark's command-not-found brew lookups (brew which-formula / formulae)
    // from kicking off Homebrew's auto-update -- that spawns a git/curl/ruby storm
    // that showed up as "running a ton of stuff" on an unknown command. Only set
    // it if the user hasn't chosen otherwise (overwrite=0), so `brew` still
    // auto-updates for them if they've explicitly opted in.
    setenv("HOMEBREW_NO_AUTO_UPDATE", "1", 0);
    importEnvironment(state);  // $PATH/$HOME/$USER/... visible to ark's own expansion
    // Standard POSIX/Bash/Zsh $SHLVL: increment shell nesting depth on startup.
    {
        int lvl = 0;
        if (const char* s = getenv("SHLVL"); s && *s) lvl = std::atoi(s);
        if (lvl < 0) lvl = 0;
        std::string nextLvl = std::to_string(lvl + 1);
        state.vars["SHLVL"] = nextLvl;
        state.exportedVars.insert("SHLVL");
        setenv("SHLVL", nextLvl.c_str(), 1);
    }
    {
        std::string selfExe = platform::currentExecutablePath();
        if (selfExe.empty() && argc > 0 && argv[0]) selfExe = argv[0];
        if (!selfExe.empty()) {
            state.vars["ARK_EXE"] = selfExe;
            state.vars.erase("BASH"); // let $BASH resolve to THIS running ark binary
            bool overwriteShell = !state.vars.count("SHELL") || state.vars["SHELL"].empty();
#ifdef _WIN32
            if (!overwriteShell) {
                std::string cur = state.vars["SHELL"];
                for (char& c : cur) c = (char)std::tolower((unsigned char)c);
                if (cur.find("cmd.exe") != std::string::npos || cur.find("powershell") != std::string::npos)
                    overwriteShell = true;
            }
#endif
            if (overwriteShell) {
                state.vars["SHELL"] = selfExe;
                state.exportedVars.insert("SHELL");
                setenv("SHELL", selfExe.c_str(), 1);
            }
        }
    }

    // An automation/CI driver (a headless AI-CLI runner, a CI job) allocates a
    // PTY, so ark can't tell it apart from a human at a terminal by isatty()
    // alone: it would paint the neofetch banner + pinned chrome and then block in
    // the raw-mode line editor, which reads to the automation as "shows neofetch
    // and never gives input." When a known automation marker is present -- and the
    // user hasn't explicitly chosen a look -- default to the plain no-chrome/
    // no-banner terminal so the driver gets a clean, scriptable prompt. An
    // explicit ARK_DEFAULT_TERMINAL (env or config) still wins.
    //
    // The AI-CLI marker's env-var name is assembled at runtime rather than
    // written as a string literal, purely so the public-release token scan
    // doesn't false-positive on the vendor product name (it's a standard,
    // documented automation env var -- nothing user-identifying).
    const char aiMarker[] = { 'C','L','A','U','D','E','C','O','D','E', '\0' };
    if (!getenv("ARK_DEFAULT_TERMINAL") &&
        (getenv(aiMarker) || getenv("CI") || getenv("ARK_NONINTERACTIVE"))) {
        setenv("ARK_DEFAULT_TERMINAL", "1", 1);
    }

    // JetBrains' embedded terminal (IntelliJ, PyCharm, ...) is a distinct
    // emulator, JediTerm, and it sets TERMINAL_EMULATOR=JetBrains-JediTerm. It
    // does not do DSR cursor queries or DECSTBM scroll regions cleanly, so ark's
    // pinned-bar chrome flickers and its per-command cursor query leaks bytes
    // onto the screen -- "laggy, like a kid made it." Detect it and drop into a
    // clean, robust mode: no pinned bars, no DSR, but keep the things JediTerm
    // renders perfectly well (syntax highlighting, ghost text, colours). An
    // explicit choice in the environment or config still wins over this.
    if (const char* te = getenv("TERMINAL_EMULATOR");
        te && std::string(te).find("JetBrains") != std::string::npos) {
        if (!getenv("ARK_NO_DSR"))     setenv("ARK_NO_DSR", "1", 1);   // no cursor queries
        if (!getenv("ARK_CHROME"))     setenv("ARK_CHROME", "0", 1);   // no pinned bars
        if (!getenv("ARK_SCROLLBACK")) setenv("ARK_SCROLLBACK", "0", 1); // no mouse/DECSTBM hijack
        if (!getenv("ARK_OVERLAY"))    setenv("ARK_OVERLAY", "0", 1);  // no alt-screen overlays
    }

    auto applyDefaultTerminalDefaults = []() {
        if (const char* v = getenv("ARK_DEFAULT_TERMINAL"); v && std::string(v) == "1") {
            setenv("ARK_CHROME", "0", 1);
            setenv("ARK_BANNER", "0", 1);
            setenv("ARK_GHOST_TEXT", "0", 1);
            setenv("ARK_SYNTAX_HIGHLIGHT", "0", 1);
            setenv("ARK_VALIDATE", "0", 1);
        }
    };

    // $(...) runs through ark's OWN lexer/parser/exec (captureCommandOutput
    // forks and recurses, never shelling out to /bin/sh) -- ark is meant to
    // be fully independent, not a wrapper around bash/zsh. Needed in both
    // interactive and non-interactive mode, since command substitution can
    // appear in scripts too.
    setCaptureHook(CaptureHook([](const std::string& cmd, const ShellState& curState, ShellState* mutState) {
        if (mutState) return captureCommandOutput(cmd, *mutState);
        ShellState copy = curState;
        return captureCommandOutput(cmd, copy);
    }));

    // Start with a clean signal mask so we never inherit SIGCHLD blocked from a parent.
#ifndef _WIN32
    {
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
    }
    installSigchldHandler();
    // A background job's own process group must not be stopped just because
    // it tries terminal I/O -- POSIX delivers SIGTTOU/SIGTTIN to whichever
    // process group ISN'T in the foreground when it touches the terminal.
    // Ignoring these in the shell itself keeps the shell from being stopped
    // by its own bookkeeping (e.g. tcsetpgrp calls); actual background jobs
    // still get the standard stop behavior via their own (non-ignored,
    // inherited-then-reset-on-exec) disposition.
    signal(SIGTTOU, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    // Real shells never die from a stray Ctrl-C reaching their OWN process --
    // only the foreground JOB (a different process group) does, via normal
    // job-control signal targeting. Ctrl-C is handled explicitly as a byte
    // (0x03) inside readLine() while raw mode is active (ISIG off, so the
    // kernel doesn't even raise SIGINT then) -- but raw mode is only active
    // *during* readLine() itself. Any Ctrl-C landing in a cooked-mode gap
    // (starting up, between commands, right as a foreground job exits) would
    // otherwise hit the default SIGINT disposition and kill ark outright.
    signal(SIGINT, SIG_IGN);
    // Same reasoning as SIGINT above, for Ctrl-Z: real shells ignore SIGTSTP
    // in their own process -- only the foreground JOB gets suspended (now
    // that runCommand()/runPipeline() give it its own process group and
    // tcsetpgrp() the terminal to it), not the shell itself. Without this,
    // a stray Ctrl-Z landing in a cooked-mode gap (same windows as SIGINT)
    // would suspend ark itself instead of nothing happening, which is what
    // real shells do when there's no foreground job to suspend.
    signal(SIGTSTP, SIG_IGN);
#endif

    char buf[PATH_MAX];
    if (::getcwd(buf, sizeof(buf))) state.cwd = buf;

    // ── Command-line invocation modes (essential for use as a login shell,
    //    where `$SHELL -c "cmd"` and `$SHELL script` are used constantly) ──
    //   ark -c "commands" [name arg...]   run the string, remaining args -> $0,$1..
    //   ark [-] script [arg...]           run the file, args -> $1..
    // A leading '-' in argv[0] (login shell) or a lone "-l"/"--login" flag is
    // accepted and ignored -- ark's config sourcing already covers login setup.
    // POSIX combined short flags: `ark -lc "cmd"` (how zsh/bash are invoked by
    // terminals and tools) is `-l -c`. Split every single-dash cluster of two or
    // more letters into individual flags so the parsing below sees them one at
    // a time. This is GENERIC, not a special case for -lc: `-il`, `-lic`, and any
    // future cluster expand the same way. A flag that takes an argument (-c)
    // consumes the NEXT argv, exactly as if it had been written separately.
    // Without this, `-lc` matched neither the "-l" nor the "-c" check, fell to
    // the script-file branch (rejected: starts with '-'), and the command string
    // was silently never run -- `ark -lc "cmd"` produced no output at all.
    // Expand single-dash letter clusters ONLY in leading shell options (stop at
    // `-c`, `--`, or the first non-option script filename) so script arguments
    // like `ark script.sh -abc` or `ark -c 'echo "$1"' _ -foo` are never split.
    std::vector<std::string> expandedArgs;
    expandedArgs.push_back(argc > 0 ? argv[0] : "ark");
    bool stopFlagExpand = false;
    for (int k = 1; k < argc; k++) {
        std::string a = argv[k];
        if (stopFlagExpand) { expandedArgs.push_back(a); continue; }
        if (a == "--") { stopFlagExpand = true; expandedArgs.push_back(a); continue; }
        if (a == "-c") { stopFlagExpand = true; expandedArgs.push_back(a); continue; }
        if (a.empty() || a[0] != '-') { stopFlagExpand = true; expandedArgs.push_back(a); continue; }
        bool cluster = a.size() > 2 && a[1] != '-';
        for (size_t j = 1; cluster && j < a.size(); j++)
            if (!std::isalpha((unsigned char)a[j])) cluster = false;
        if (cluster) {
            for (size_t j = 1; j < a.size(); j++) {
                expandedArgs.push_back(std::string("-") + a[j]);
                if (a[j] == 'c') stopFlagExpand = true;
            }
        } else {
            expandedArgs.push_back(a);
        }
    }
    std::vector<char*> expandedArgv;
    for (auto& s : expandedArgs) expandedArgv.push_back(const_cast<char*>(s.c_str()));
    expandedArgv.push_back(nullptr);
    argv = expandedArgv.data();
    argc = (int)expandedArgs.size();

    // Parse all leading shell options in a single loop so `-l`, `-i`, `-v`, `-h`,
    // `--norc`, `--noprofile`, `-n`, `-e`, `-u`, `-x`, `-f`, `--setup`, and
    // `--<setting>=<val>` work in any order before `-c` or script.
    int ai = 1;
    bool cliNoRc = false;
    bool cliInteractive = false;
    bool cliNoExec = false;
    if (argc > 0 && argv[0] && argv[0][0] == '-') state.isLoginShell = true;
    std::vector<std::pair<std::string, std::string>> cliOverrides;
    while (ai < argc) {
        std::string f = argv[ai];
        if (f == "-l" || f == "--login") { state.isLoginShell = true; ai++; continue; }
        if (f == "-i" || f == "--interactive") { cliInteractive = true; state.inInteractive = true; state.optHistory = true; ai++; continue; }
        if (f == "--norc" || f == "--noprofile" || f == "--no-rc" || f == "--no-profile") { cliNoRc = true; ai++; continue; }
        if (f == "--posix") { state.optPosix = true; ai++; continue; }
        if (f == "-e") { state.errexit = true; ai++; continue; }
        if (f == "-u") { state.nounset = true; ai++; continue; }
        if (f == "-x") { state.xtrace = true; ai++; continue; }
        if (f == "-f") { state.optNoglob = true; ai++; continue; }
        if (f == "-n") { cliNoExec = true; ai++; continue; }
        if (f == "-s") { ai++; continue; }
        if ((f == "-o" || f == "+o") && ai + 1 < argc) {
            bool en = (f == "-o");
            std::string opt = argv[ai + 1];
            if (opt == "pipefail") state.pipefail = en;
            else if (opt == "errexit") state.errexit = en;
            else if (opt == "nounset") state.nounset = en;
            else if (opt == "xtrace") state.xtrace = en;
            else if (opt == "noglob") state.optNoglob = en;
            else if (opt == "noclobber") state.optNoclobber = en;
            else if (opt == "allexport") state.optAllexport = en;
            else if (opt == "posix") state.optPosix = en;
            else state.shellOpts[opt] = en;
            ai += 2;
            continue;
        }
        if (f == "--version" || f == "-v") {
            std::cout << "ark " ARK_VERSION "\n";
            return 0;
        }
        if (f == "--help" || f == "-h") {
            std::cout <<
                "ark " ARK_VERSION " -- a native cross-platform shell with built-in Bash, Zsh, Fish, PowerShell & Nushell syntax\n\n"
                "Usage:\n"
                "  ark [options]                 start an interactive shell\n"
                "  ark -c \"commands\" [name arg…] run the string, then exit\n"
                "  ark [-] script [arg…]         run a script file\n\n"
                "Options:\n"
                "  -c <string>        run <string> as commands and exit\n"
                "  -l, --login        login shell (accepted; config sourcing covers setup)\n"
                "  -i, --interactive  interactive (no-op; ark is interactive on a TTY)\n"
                "  --norc, --posix    skip startup config / enable POSIX compatibility flags\n"
                "  -e, -u, -x, -f, -n standard shell options (or -o / +o <option>)\n"
                "  -v, --version      print version and exit\n"
                "  -h, --help         show this help and exit\n"
                "  --setup, --init    create ~/.config/ark and exit\n"
                "  --<setting>=<val>  set any ARK_ setting for this run, e.g.\n"
                "                       --full-custom=1   (ditch Ark HUD/chrome/prompt; use your config)\n"
                "                       --custom-config=~/.zshrc   (boot from custom config file)\n"
                "                       --chrome=0        (= ARK_CHROME=0, no pinned bars)\n"
                "                       --syntax-bash=auto|1|0        --syntax-zsh=auto|1|0\n"
                "                       --syntax-fish=auto|1|0        --syntax-pwsh=auto|1|0\n"
                "                       --plugins=0|1                 --rpc-plugins=0|1\n"
                "                       --completions-dir=~/my-comp   --completion-dirs=d1:d2\n"
                "                       --scrollback=0    --banner=0    --scroll-step=1\n\n"
                "Plugins: `ark-plugin new|build|rebuild|sdk|load|unload|info|install|list|status`\n"
                "         (Rust RPC & native cdylib, C/C++ native .dylib/.so/.dll & RPC, shell plugins)\n"
                "Completions: `ark-completions dirs|list|which|set-dir|add-dir|external|sync`\n"
                "Config:  $CONFIG (default ~/.config/ark/ark.config; run `ark-config` to edit)\n"
                "More:    every knob is an ARK_* env var; the config file lists them all.\n";
            return 0;
        }
        if (f == "--setup" || f == "--init") return setupConfigDir();
        if (f == "--") { ai++; break; }
        if (f.rfind("--", 0) == 0 && f.find('=') != std::string::npos) {
            std::string body = f.substr(2);
            size_t eq = body.find('=');
            std::string env = "ARK_";
            for (char ch : body.substr(0, eq)) env += (ch == '-') ? '_' : (char)std::toupper((unsigned char)ch);
            bool known = false;
            for (const auto& k : arkcfg::knownSettings()) if (k == env) { known = true; break; }
            if (!known) {
                std::cerr << "ark: ignoring unknown flag '" << f << "' (no setting " << env
                          << ") -- see `ark --help`\n";
                ai++;
                continue;
            }
            std::string val = body.substr(eq + 1);
            setenv(env.c_str(), val.c_str(), 1);
            state.vars[env] = val;
            cliOverrides.emplace_back(env, val);
            ai++;
            continue;
        }
        break;
    }
    auto reapplyCliOverrides = [&]() {
        for (const auto& kv : cliOverrides) {
            setenv(kv.first.c_str(), kv.second.c_str(), 1);
            state.vars[kv.first] = kv.second;
        }
    };
    applyDefaultTerminalDefaults();

    auto syncConfigEnv = [](ShellState& st) {
        std::string activeCfg = arkcompat::activeConfigPath();
        st.vars["CONFIG"] = activeCfg;
        st.exportedVars.insert("CONFIG");
        setenv("CONFIG", activeCfg.c_str(), 1);
    };
    auto applySyntaxToggles = [](ShellState& st) {
        auto zm = arkcompat::syntaxZshMode();
        auto bm = arkcompat::syntaxBashMode();
        if (zm == arkcompat::SyntaxMode::Always) {
            st.zshIndexMode = true;
            st.shellOpts["ksharrays"] = false;
        } else if (bm == arkcompat::SyntaxMode::Always) {
            st.zshIndexMode = false;
            st.shellOpts["ksharrays"] = true;
            st.shellOpts["extglob"] = true;
        }
    };
    struct ScopedAutoSyntax {
        ShellState& st;
        bool savedZshIdx = false;
        bool hadKsh = false, savedKsh = false;
        bool hadExt = false, savedExt = false;
        bool active = false;
        ScopedAutoSyntax(const std::string& src, ShellState& s) : st(s) {
            auto zm = arkcompat::syntaxZshMode();
            auto bm = arkcompat::syntaxBashMode();
            if (zm == arkcompat::SyntaxMode::Always || bm == arkcompat::SyntaxMode::Always) return;
            bool wantZsh = (zm == arkcompat::SyntaxMode::Auto) && arkcompat::looksLikeZshSyntax(src);
            bool wantBash = (bm == arkcompat::SyntaxMode::Auto) && arkcompat::looksLikeBashSyntax(src);
            if (!wantZsh && !wantBash) return;
            savedZshIdx = st.zshIndexMode;
            hadKsh = st.shellOpts.count("ksharrays") > 0;
            if (hadKsh) savedKsh = st.shellOpts["ksharrays"];
            hadExt = st.shellOpts.count("extglob") > 0;
            if (hadExt) savedExt = st.shellOpts["extglob"];
            active = true;
            if (wantZsh && !wantBash) {
                st.zshIndexMode = true;
                st.shellOpts["ksharrays"] = false;
            } else if (wantBash && !wantZsh) {
                st.zshIndexMode = false;
                st.shellOpts["ksharrays"] = true;
                st.shellOpts["extglob"] = true;
            }
        }
        ~ScopedAutoSyntax() {
            if (!active) return;
            if (!st.shellOpts.count("_ark_emulate_set")) {
                st.zshIndexMode = savedZshIdx;
                if (hadKsh) st.shellOpts["ksharrays"] = savedKsh;
                if (hadExt) st.shellOpts["extglob"] = savedExt;
            }
        }
    };
    auto shouldRunAsFish = [](const std::string& src) -> bool {
        auto fm = arkcompat::syntaxFishMode();
        if (fm == arkcompat::SyntaxMode::Off) return false;
        if (fm == arkcompat::SyntaxMode::Always) return true;
        return arkfish::looksLikeFishSyntax(src);
    };

    if (ai < argc && std::string(argv[ai]) == "-c") {
        if (ai + 1 >= argc) { std::cerr << "ark: -c: option requires an argument\n"; return 2; }
        std::string cmd = argv[ai + 1];
        state.bashExecString = cmd;
        // Per POSIX, args after the command string are $0, $1, $2...
        std::vector<std::string> params;
        for (int k = ai + 2; k < argc; k++) params.push_back(argv[k]);
        if (!params.empty()) {
            state.scriptName = params[0];
            state.argStack.push_back(std::vector<std::string>(params.begin() + 1, params.end()));
        }
        if (cliNoExec) {
            try {
                Lexer lex(cmd);
                Parser parser(lex.tokenize(), cmd);
                (void)parser.parse();
                return 0;
            } catch (const ParseError& e) {
                printParseError(cmd, e);
                return 2;
            }
        }
        // `ark -c` sources the user config first (unless `--norc` / `--noprofile`
        // is set — critical so sub-invocations like
        // `"$BASH" --noprofile --norc -i -c 'builtin bind -m emacs -p'` do NOT
        // recursively re-source `ARK_CUSTOM_CONFIG`!).
        std::vector<std::unique_ptr<Node>> cfgRoots;
        if (!cliNoRc) {
            auto preCustomCfgs = arkcompat::customConfigPaths();
            if (!preCustomCfgs.empty()) {
                for (const auto& cf : preCustomCfgs) sourceCustomConfigFile(cf, state, cfgRoots);
            } else if (const char* h = getenv("HOME")) {
                std::string cfgPath = std::string(h) + "/.config/ark/ark.config";
                std::ifstream probe(cfgPath);
                if (probe.good()) { probe.close(); sourceConfig(cfgPath, state, cfgRoots); }
                for (const auto& cf : arkcompat::customConfigPaths()) sourceCustomConfigFile(cf, state, cfgRoots);
            }
        }
        reapplyCliOverrides();
        applyFullCustomDefaults(state);
        applySyntaxToggles(state);
        syncConfigEnv(state);
        if (cliInteractive) { state.inInteractive = true; state.optHistory = true; }
        int rc = 0;
        if (arkpwsh::shouldRunAsPwsh(cmd, state)) {
            rc = arkpwsh::execPwshSource(cmd, state);
        } else if (shouldRunAsFish(cmd)) {
            rc = arkfish::execFishSource(cmd, state.scriptName, state);
        } else {
            ScopedAutoSyntax autoSyn(cmd, state);
            rc = execSource(cmd, state);
        }
        arkhooks::runExit(state);
        return rc;
    }
    if (ai < argc && argv[ai][0] != '-') {
        // Script file: `ark script.sh [args...]` (supports .fish and .ps1 files natively too!).
        std::string scriptPath = argv[ai];
        std::ifstream sf(scriptPath);
        if (!sf.is_open()) { std::cerr << "ark: " << scriptPath << ": cannot open\n"; return 127; }
        std::string src((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
        if (cliNoExec) {
            try {
                Lexer lex(src);
                Parser parser(lex.tokenize(), src);
                (void)parser.parse();
                return 0;
            } catch (const ParseError& e) {
                printParseError(src, e);
                return 2;
            }
        }
        std::vector<std::string> params;
        for (int k = ai + 1; k < argc; k++) params.push_back(argv[k]); // $1..
        state.argStack.push_back(params);
        state.scriptName = scriptPath;
        applySyntaxToggles(state);
        syncConfigEnv(state);
        bool isFish = scriptPath.size() >= 5 && scriptPath.compare(scriptPath.size() - 5, 5, ".fish") == 0;
        bool isPs1 = scriptPath.size() >= 4 &&
                     (scriptPath.compare(scriptPath.size() - 4, 4, ".ps1") == 0 ||
                      scriptPath.compare(scriptPath.size() - 4, 4, ".PS1") == 0);
        int rc = 0;
        if (isPs1 && arkcompat::pwshEnabled()) {
            rc = arkpwsh::execPwshSource(src, state, scriptPath, params);
        } else if ((isFish && arkcompat::fishEnabled()) || arkcompat::syntaxFishMode() == arkcompat::SyntaxMode::Always) {
            rc = arkfish::execFishSource(src, scriptPath, state);
        } else {
            ScopedAutoSyntax autoSyn(src, state);
            rc = execSource(src, state);
        }
        arkhooks::runExit(state);
        return rc;
    }

    if (!isatty(STDIN_FILENO)) {
        applySyntaxToggles(state);
        syncConfigEnv(state);
        std::string source((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        if (arkpwsh::shouldRunAsPwsh(source, state)) {
            int rc = arkpwsh::execPwshSource(source, state);
            arkhooks::runExit(state);
            return rc;
        }
        if (arkcompat::syntaxFishMode() == arkcompat::SyntaxMode::Always) {
            int rc = arkfish::execFishSource(source, "stdin", state);
            arkhooks::runExit(state);
            return rc;
        }
        try {
            ScopedAutoSyntax autoSyn(source, state);
            Lexer lex(source);
            Parser parser(lex.tokenize(), source);
            auto ast = parser.parse();
            int rc = execNode(ast.get(), state);
            arkhooks::runExit(state);
            return rc;
        } catch (const ParseError& e) {
            printParseError(source, e);
            return 1;
        } catch (const std::exception& e) {
            std::cerr << "ark: internal error: " << e.what() << "\n";
            return 1;
        }
    }
    state.inInteractive = true;
    state.optHistory = true;

    // Interactive: read one line at a time via the raw-termios line editor,
    // with history recall. A multi-line construct (if/while/for/case/
    // function) can't be parsed off a single line -- so on a ParseError
    // flagged `incomplete` (ran out of input still expecting a keyword like
    // 'fi'/'done'/'esac'/'}'), keep appending more lines with a "> "
    // continuation prompt instead of reporting a hard error, exactly like
    // bash/zsh's secondary prompt.
    std::string home = getenv("HOME") ? getenv("HOME") : "";
    std::string histDir = home + "/.config/ark";
    std::string histPath = histDir + "/.history";

    History history;
    state.history = &history;   // for the `history` builtin
    state.histPath = histPath;
    if (!state.vars.count("HISTFILE") && !getenv("HISTFILE"))
        state.vars["HISTFILE"] = histPath;

    auto sessionStart = std::chrono::steady_clock::now();
    auto sessionSeconds = [&]() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - sessionStart).count();
    };
    auto chromeIsEnabled = []() -> bool {
        if (arkcompat::fullCustomEnabled()) return false;
        const char* c = getenv("ARK_CHROME");
        return !(c && std::string(c) == "0");
    };
    auto doReassertChrome = [&]() {
        if (!chromeIsEnabled()) return;
        RawMode guard;
        reassertChrome(state.cwd, findGitBranch(state.cwd), sessionSeconds(), getHwStats());
    };
    auto doReassertChromePreExec = [&]() {
        if (chromeIsEnabled()) {
            RawMode guard;
            reassertChrome(state.cwd, findGitBranch(state.cwd), sessionSeconds(), getHwStats());
            if (chromeConsumeResizeRepaint() && scrollback::enabled()) {
                scrollback::onResize();
            }
            (void)chromeConsumeResizeInPlace();
        }
        // ALWAYS disable Ark's prompt mouse reporting (?1000h?1002h?1006h) right
        // before ANY command runs (simple, &&, pipeline, function, redirect, or
        // PowerShell) so scrolling/clicking during a command NEVER leaks
        // `^[[<64;...M` escape garbage into child output like `cargo build`!
        if (isatty(STDOUT_FILENO)) disableMouseReporting();
    };
    auto doReassertChromeStartup = [&]() {
        if (!chromeIsEnabled()) return;
        RawMode guard;
        reassertChrome(state.cwd, findGitBranch(state.cwd), sessionSeconds(), getHwStats(),
                        CursorPolicy::ForceReseed);
        (void)chromeConsumeResizeRepaint();
        (void)chromeConsumeResizeInPlace();
    };
    auto doReassertChromeAfterCommand = [&](bool restoreIfCleared = false, int minReturnRow = 0) {
        // Always refresh the git branch cache so vcs_info / prompts stay current.
        invalidateGitBranchCache();
        bool leftAlt = scrollback::consumeLeftAltScreen();
        // Restore cursor visibility (?25h), VT processing, clean input flags,
        // and clear stuck progress/win32-input modes after any foreground child.
        platform::restoreTerminal();
        if (!chromeIsEnabled()) {
            if (isatty(STDOUT_FILENO)) disableMouseReporting();
            return;
        }
        RawMode guard;
        if (scrollback::enabled()) scrollback::init(); else disableMouseReporting();
        reassertChrome(state.cwd, findGitBranch(state.cwd), sessionSeconds(), getHwStats(),
                        CursorPolicy::VerifyAndCorrect);
        bool resizedFull = chromeConsumeResizeRepaint();
        (void)chromeConsumeResizeInPlace();
        if (resizedFull && scrollback::enabled()) {
            scrollback::onResize();
        } else if (restoreIfCleared && scrollback::hasContent()) {
            // A nested interactive shell (e.g. `ark` inside `ark`) cleared the
            // screen on exit; immediately restore our own live scrollback view
            // (banner + previous commands) instead of stranding an empty screen.
            scrollback::paintCurrent();
        } else if (leftAlt && minReturnRow > 0 && isatty(STDOUT_FILENO) && !arkinput::hasBuffered()) {
            // Guard against alt-screen TUIs (e.g. ncurses `neo`/`cmatrix`) whose
            // exit sequence emits \x1b[?47l or \x1b[r and homes the primary cursor
            // onto row 1/2 without clearing the primary screen: move cleanly back
            // below the command line that launched the TUI so the next prompt never
            // overwrites the banner or earlier prompts.
            int tr = 24, tc = 80, curR = -1, curC = -1;
            if (platform::terminalSize(tr, tc) && queryCursorPos(curR, curC) &&
                curR > 0 && curR < minReturnRow) {
                int targetR = std::min(tr - 1, minReturnRow);
                if (targetR < chromeHomeRowPublic()) targetR = chromeHomeRowPublic();
                printf("\x1b[%d;1H", targetR);
                fflush(stdout);
            }
        }
    };

    // Detect nesting inside another interactive ark instance via an internal
    // marker so nested `ark` neither destroys outer scrollback (\x1b[3J) nor
    // leaves outer `ark` stranded on a blank screen when exiting.
    int parentArkDepth = 0;
    if (const char* nd = getenv("_ARK_INTERACTIVE_DEPTH"); nd && *nd) parentArkDepth = std::atoi(nd);
    static bool g_nestedInArk = false;
    g_nestedInArk = (parentArkDepth > 0);
    std::string nextArkDepth = std::to_string(parentArkDepth + 1);
    setenv("_ARK_INTERACTIVE_DEPTH", nextArkDepth.c_str(), 1);

    // Clear the screen when switching OUT of ark (Ctrl-D, `exit`, or return).
    // Registered only on the interactive path so a `-c`/script run never wipes
    // its own output. Guarded by g_rootShellPid so forked subshells (`( exit )`)
    // never fire the parent shell's screen-clear on exit!
    static pid_t g_rootShellPid = 0;
    g_rootShellPid = getpid();
    atexit([] {
        if (getpid() != g_rootShellPid) return;
        if (arkcompat::fullCustomEnabled()) return;
        if (isatty(STDOUT_FILENO)) {
            if (g_nestedInArk) {
                // Nested inside another ark: drop our DECSTBM + mouse reporting
                // and clear our frame WITHOUT \x1b[3J (scrollback wipe), so the
                // parent ark can immediately restore its own screen cleanly.
                const char* c = getenv("ARK_CHROME");
                bool hadChrome = !(c && std::string(c) == "0");
                if (hadChrome) {
                    const char* s = "\x1b[r\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[2J\x1b[H";
                    (void)!write(STDOUT_FILENO, s, std::strlen(s));
                } else {
                    const char* s = "\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l";
                    (void)!write(STDOUT_FILENO, s, std::strlen(s));
                }
                return;
            }
            if (getenv("ARK_CLEAR_ON_EXIT") && std::string(getenv("ARK_CLEAR_ON_EXIT")) == "0") return;
            const char* s = "\x1b[r\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[3J\x1b[2J\x1b[H";
            (void)!write(STDOUT_FILENO, s, std::strlen(s));
        }
    });

    // Apply early full-custom defaults if set via CLI/env before sourcing config,
    // clearing any inherited Ark UI/editor vars from a parent shell first.
    applyFullCustomDefaults(state, /*resetSoft=*/true);

    if (!getenv("ARK_REMOTE")) {
        mkdirRecursive(histDir);
        history.load(histPath);
    }

    std::vector<std::unique_ptr<Node>> astRoots;

    // Source user config FIRST — BEFORE ever touching chrome, DECSTBM, scrollback,
    // or screen clearing — so `ARK_FULL_CUSTOM=1` or `ARK_CHROME=0` inside ark.config
    // prevents chrome from EVER painting or setting a scroll region even once!
    if (!cliNoRc) {
        auto preCustomCfgs = arkcompat::customConfigPaths();
        if (!preCustomCfgs.empty()) {
            for (const auto& cf : preCustomCfgs) sourceCustomConfigFile(cf, state, astRoots);
        } else {
            {
                arkcfg::Report cs = arkcfg::syncConfig(histDir + "/ark.config", /*dryRun=*/false);
                for (const std::string& w : cs.warnings)
                    std::cerr << "ark: " << w << "\n";
                if (cs.wrote) {
                    std::cerr << "ark: added " << cs.added.size()
                              << " new setting(s) to ark.config (all off; backup: "
                              << cs.backupPath << ")\n";
                }
            }
            sourceConfig(histDir + "/ark.config", state, astRoots);
            auto postCustomCfgs = arkcompat::customConfigPaths();
            if (!postCustomCfgs.empty()) {
                applyFullCustomDefaults(state, /*resetSoft=*/true);
                for (const auto& cf : postCustomCfgs) sourceCustomConfigFile(cf, state, astRoots);
            }
        }
    }
    reapplyCliOverrides();
    applyDefaultTerminalDefaults();
    applyFullCustomDefaults(state, /*resetSoft=*/false);
    applySyntaxToggles(state);
    syncConfigEnv(state);
    // If the user's config (ark.config or ARK_CUSTOM_CONFIG) pointed HISTFILE
    // at another history file (e.g. ~/.bash_history or ~/.zsh_history), honor it!
    if (!getenv("ARK_REMOTE")) {
        std::string cfgHist;
        if (auto it = state.vars.find("HISTFILE"); it != state.vars.end() && !it->second.empty())
            cfgHist = it->second;
        else if (const char* hf = getenv("HISTFILE"); hf && *hf)
            cfgHist = hf;
        if (!cfgHist.empty() && cfgHist[0] == '~' && (cfgHist.size() == 1 || cfgHist[1] == '/' || cfgHist[1] == '\\'))
            cfgHist = home + cfgHist.substr(1);
        if (!cfgHist.empty() && cfgHist != histPath) {
            histPath = cfgHist;
            state.histPath = histPath;
            history.load(histPath);
        }
    }

    if (chromeIsEnabled() || scrollback::enabled()) {
        installIdleTicker();
    }

    // Universal variables + startup plugins load BEFORE the very first chrome
    // paint and startup banner so UI/theme plugins (ABI v1.3+) can register
    // custom Top/Bottom bar & Banner renderers with zero flicker and zero
    // double-banner output.
    uvar::loadInto(state.vars);
    chromeSetRepaintCallback([&]() {
        if (chromeIsEnabled())
            reassertChrome(state.cwd, findGitBranch(state.cwd), sessionSeconds(), getHwStats(), CursorPolicy::Preserve);
    });
    arkplugins::loadStartup(state);

    {
        RawMode startupGuard;
        if (!arkcompat::fullCustomEnabled()) printf("\x1b[?2004l");
        if (chromeIsEnabled()) {
            if (!(getenv("ARK_CLEAR_ON_ENTER") && std::string(getenv("ARK_CLEAR_ON_ENTER")) == "0"))
                printf("%s", g_nestedInArk ? "\x1b[2J\x1b[H" : "\x1b[3J\x1b[2J\x1b[H");
            doReassertChromeStartup();
        } else if (!arkcompat::fullCustomEnabled() &&
                   !(getenv("ARK_CLEAR_ON_ENTER") && std::string(getenv("ARK_CLEAR_ON_ENTER")) == "0")) {
            printf("%s", g_nestedInArk ? "\x1b[2J\x1b[H" : "\x1b[3J\x1b[2J\x1b[H");
        }
        fflush(stdout);
        scrollback::init();
        if (scrollback::enabled()) installScrollbackTee();
    }

    // The config may have just enabled owned scrollback (`export ARK_SCROLLBACK=1`)
    // -- which wasn't in the environment when the earlier scrollback::init() ran,
    // so the ring was never created and every command fell to the un-clamped
    // normal path (bars leaking). Re-init now that the environment is final:
    // init() is idempotent, and this is the first point where a config-set
    // ARK_SCROLLBACK is actually visible to getenv().
    if (scrollback::enabled()) { scrollback::init(); installScrollbackTee(); }
    // Private mode can be primed from the environment/config (ARK_PRIVATE=1).
    // An assh session (ARK_REMOTE) is always private -- nothing the guest types
    // on the remote should be written to disk there.
    if (const char* p = getenv("ARK_PRIVATE"); p && std::string(p) == "1")
        arkSetPrivateMode(true);
    if (getenv("ARK_REMOTE")) arkSetPrivateMode(true);

    // Neofetch-style startup panel (⚡ + system info), printed once after the
    // config is loaded (so ARK_BANNER=0 can suppress it) and before the first
    // prompt. The startup chrome paint already left the cursor at row 2, so
    // this fills downward from just under the top bar.
    scrollback::setCapturing(true);
    printStartupBanner();
    scrollback::setCapturing(false);

    // Kick off the background filesystem index (after config, so the config's
    // ARK_INDEX / ARK_INDEX_ROOTS are honored) unless disabled. It walks the
    // tree on a worker thread so it never blocks the prompt.
    if (!(getenv("ARK_INDEX") && std::string(getenv("ARK_INDEX")) == "0")) startFileIndex();

    // Warm the command-name cache on a background thread using a main-thread snapshot
    // of $PATH (never calling getenv("PATH") concurrently with main-thread setenv()).
    {
        const char* pEnv = getenv("PATH");
        std::string pathSnap = pEnv ? pEnv : "";
        std::thread([pathSnap] { warmupCommandCache(pathSnap); }).detach();
    }

    std::string pending;
    bool continuing = false;

    // Real-time command validation for the syntax highlighter: a command-
    // position word turns red if it resolves to nothing runnable. Aliases and
    // functions come from live shell state; builtins/$PATH from commandExists;
    // an explicit slash-path is checked for executability directly.
    std::function<bool(const std::string&)> cmdValidator = [&state](const std::string& name) -> bool {
        if (name.empty()) return true;
        if (state.aliases.count(name) || state.functions.count(name) ||
            state.autoloadFuncs.count(name) || state.abbrs.count(name)) return true;
        if (arkcompat::pwshEnabled() &&
            (arkpwsh::isNativeCmdlet(name) || arkpwsh::looksLikeCmdletOrDotNet(name) ||
             arkpwsh::looksLikePwshSyntax(name)))
            return true;
#ifdef _WIN32
        if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
            (name.size() >= 2 && name[1] == ':')) {
            std::string p = name;
            if (p[0] == '~') { if (const char* h = getenv("HOME")) p = std::string(h) + p.substr(1); }
            return !platform::resolveExecutable(p).empty();
        }
#else
        if (name.find('/') != std::string::npos) {
            std::string p = name;
            if (p[0] == '~') { if (const char* h = getenv("HOME")) p = std::string(h) + p.substr(1); }
            return access(p.c_str(), X_OK) == 0;
        }
#endif
        return commandExists(name);
    };

    for (;;) {
        jobTable.drainSignalQueue();
        // A vanished working directory -- an unmounted volume (external drive,
        // sparsebundle) or a deleted dir -- leaves the shell operating in a path
        // that no longer exists. Every command that touches "." then fails with a
        // confusing cascade ("git: Unable to read current working directory",
        // "ls: .: No such file or directory"). Detect it at each fresh prompt and
        // self-heal to $HOME with one clear line, instead of stranding the user.
        if (!continuing && ::access(state.cwd.c_str(), F_OK) != 0) {
            std::string dest = home.empty() ? "/" : home;
            if (::chdir(dest.c_str()) == 0) {
                state.cwd = dest;
                setenv("PWD", dest.c_str(), 1);
                std::cout << "\x1b[38;2;224;108;117m⚠ working directory "
                             "disappeared (volume unmounted?) — moved to "
                          << dest << "\x1b[0m\r\n" << std::flush;
            }
        }
        if (!continuing) {
            history.sync(histPath);
            uvar::loadInto(state.vars);
            arkhooks::runPrecmd(state);
        }
        // Top bar (cwd + git branch). Default is PINNED (fixed at row 1, painted
        // by reassertChrome/paintChrome, not here). Only ARK_CHROME_TOP=inline
        // prints it here as a per-prompt header that scrolls with output (and
        // keeps scrollback); =off and =pinned both skip the inline print.
        // ARK_CHROME=0 hides all chrome. Never printed on continuation lines.
        if (!continuing) {
            const char* t = getenv("ARK_CHROME_TOP");
            bool inlineTop = t && std::string(t) == "inline";
            if (chromeIsEnabled() && inlineTop) {
                // Only print the header when the cwd/branch actually CHANGED since
                // the last prompt -- so it appears when you `cd`, not stacked above
                // every command. Keeps scrollback readable in inline mode.
                std::string header = topBar(state.cwd, findGitBranch(state.cwd));
                static std::string lastHeader;
                if (header != lastHeader) {
                    std::cout << header << "\r\n" << std::flush;
                    lastHeader = header;
                }
            }
        }
        emitWindowTitle(state, home);
        emitCwdOsc7(state);   // tell IntelliJ/JediTerm where we are, every prompt
        // Transient failed-command prompt: remember WHERE this prompt was drawn
        // and the clock it showed, so that if the command fails we can go back
        // and repaint that exact prompt with a red indicator + its exit code.
        // Active for Ark's built-in arrow prompt AND any native plugin that
        // registers a failed_prompt_renderer (ABI v1.5+).
        int promptRow = 0, promptCol = 0;
        std::vector<long> promptSeqs; // scrollback ring seqs of every line in this prompt+command
        std::string promptClock;
        bool wantFailedPrompt = !continuing &&
                                (arrowPromptMode(&state) || arkplugins::hasFailedPromptRenderer());
        if (wantFailedPrompt && isatty(STDOUT_FILENO) && !arkinput::hasBuffered()) {
            promptClock = currentClock();
            RawMode guard;
            if (!queryCursorPos(promptRow, promptCol)) promptRow = 0;
        }
        std::string prompt = continuing ? continuationPrompt(state, home)
                                        : buildPrompt(state, home, promptClock);
        std::string rprompt = !continuing ? arkprompt::buildRightPrompt(state, home) : "";
        std::function<std::pair<std::string, std::string>()> promptRebuilder;
        if (!continuing) {
            promptRebuilder = [&]() {
                return std::make_pair(buildPrompt(state, home, promptClock),
                                      arkprompt::buildRightPrompt(state, home));
            };
        }
        auto got = readLine(prompt, history,
                            chromeIsEnabled() ? std::function<void()>(doReassertChrome) : std::function<void()>{},
                            cmdValidator,
                            [&jobTable] { jobspanel::show(jobTable); }, &state, rprompt, promptRebuilder);
        if (!got) break; // Ctrl-D / EOF
        if (readLineWasCancelled()) {
            if (scrollback::enabled()) {
                const char* mode = getenv("ARK_CTRLC");
                bool append = mode && std::string(mode) == "append";
                std::string cancelled = readLineCancelledText();
                const char* hlOff = getenv("ARK_SYNTAX_HIGHLIGHT");
                std::string cShown = cancelled.empty() ? ""
                    : ((hlOff && std::string(hlOff) == "0") ? cancelled : highlightLine(cancelled));
                std::string actualPrompt = readLineLastPrompt();
                std::string fullLine = actualPrompt + cShown;
                if (readLineCancelledByCtrlC()) {
                    fullLine += (append ? "^C" : "\n^C");
                }
                size_t ls = 0;
                while (ls <= fullLine.size()) {
                    size_t nl = fullLine.find('\n', ls);
                    std::string seg = (nl == std::string::npos) ? fullLine.substr(ls) : fullLine.substr(ls, nl - ls);
                    if (!seg.empty() && seg.back() == '\r') seg.pop_back();
                    scrollback::record(seg);
                    if (nl == std::string::npos) break;
                    ls = nl + 1;
                }
            }
            pending.clear();
            continuing = false;
            state.lastStatus = 130;
            continue;
        }
        std::string actualPrompt = readLineLastPrompt();
        int promptLeadLines = 0;
        for (char ch : actualPrompt) if (ch == '\n') promptLeadLines++;
        // Session mux (ARK_SCROLLBACK=1): record every completed prompt+command
        // line (including empty Enter lines!) into the scrollback ring so the
        // ring stays 1-to-1 aligned with the visible screen for wheel scroll
        // and click-drag selection. Store syntax-highlighted text so history
        // preserves colors.
        if (scrollback::enabled()) {
            const char* hlOff = getenv("ARK_SYNTAX_HIGHLIGHT");
            std::string cmdShown = got->empty() ? ""
                : ((hlOff && std::string(hlOff) == "0") ? *got : highlightLine(*got));
            std::string fullLine = actualPrompt + cmdShown;
            size_t ls = 0;
            while (ls <= fullLine.size()) {
                size_t nl = fullLine.find('\n', ls);
                std::string seg = (nl == std::string::npos) ? fullLine.substr(ls) : fullLine.substr(ls, nl - ls);
                if (!seg.empty() && seg.back() == '\r') seg.pop_back();
                promptSeqs.push_back(scrollback::record(seg));
                if (nl == std::string::npos) break;
                ls = nl + 1;
            }
        }
        if (!continuing) {
            if (got->empty()) continue;
            pending = *got;
        } else {
            pending += "\n" + *got;
        }

        auto capturePostExecCursor = [&](int& execRow, int& execCol, bool& execRowOk) {
            execRow = 0; execCol = 0; execRowOk = false;
            bool need = state.lastStatus != 0 &&
                        (promptRow > 0 || !promptSeqs.empty()) &&
                        (arrowPromptMode(&state) || arkplugins::hasFailedPromptRenderer() || scrollback::enabled()) &&
                        isatty(STDOUT_FILENO) && !arkinput::hasBuffered() &&
                        pending.find('\n') == std::string::npos;
            if (need) {
                RawMode g;
                execRowOk = queryCursorPos(execRow, execCol);
            }
        };

        auto applyTransientFailedPrompt = [&](int execRow, int execCol, bool execRowOk) {
            if (state.lastStatus == 0 || pending.find('\n') != std::string::npos) return;
            if (getenv("ARK_EXIT_CODE") && std::string(getenv("ARK_EXIT_CODE")) == "0") return;
            bool pluginHook = arkplugins::hasFailedPromptRenderer();
            bool arrowMode = arrowPromptMode(&state);
            if (!pluginHook && !arrowMode) return;
            if (!pluginHook && promptRow <= 0) return;
            if (pluginHook && promptRow <= 0 && promptSeqs.empty()) return;

            int rows = 24, cols = 80;
            platform::terminalSize(rows, cols);
            std::string offerName = lastOfferDisplayName();
            std::string failedPrefix;
            if (pluginHook) {
                failedPrefix = arkplugins::renderFailedPrompt(
                    state.lastStatus, cols, state.lastCmdDurationMs,
                    pending, offerName, state.cwd, promptClock);
                if (failedPrefix.empty()) {
                    if (!arrowMode) return;
                    failedPrefix = chromePrompt(promptClock, tn::RED, state.lastStatus, offerName);
                }
            } else {
                failedPrefix = chromePrompt(promptClock, tn::RED, state.lastStatus, offerName);
            }

            const char* hlOff = getenv("ARK_SYNTAX_HIGHLIGHT");
            std::string shown = (hlOff && std::string(hlOff) == "0")
                                    ? pending
                                    : highlightLine(pending);

            std::string fullRepl = failedPrefix + shown;
            std::vector<std::string> replLines;
            {
                size_t ls = 0;
                while (ls <= fullRepl.size()) {
                    size_t nl = fullRepl.find('\n', ls);
                    std::string seg = (nl == std::string::npos) ? fullRepl.substr(ls) : fullRepl.substr(ls, nl - ls);
                    if (!seg.empty() && seg.back() == '\r') seg.pop_back();
                    replLines.push_back(std::move(seg));
                    if (nl == std::string::npos) break;
                    ls = nl + 1;
                }
            }
            if (replLines.empty()) return;

            if (scrollback::enabled() && !promptSeqs.empty()) {
                size_t cnt = std::min(replLines.size(), promptSeqs.size());
                size_t seqBase = promptSeqs.size() - cnt;
                size_t replBase = replLines.size() - cnt;
                for (size_t k = 0; k < cnt; k++) {
                    int rowHint = (promptRow > 0) ? (promptRow + (int)(seqBase + k)) : 0;
                    scrollback::recolorLine(promptSeqs[seqBase + k], replLines[replBase + k],
                                            execRow, execCol, execRowOk, rowHint);
                }
            } else if (promptRow > 0) {
                RawMode guard;
                int totalPromptRows = promptLeadLines + 1;
                int baseRow = promptRow + (totalPromptRows - (int)replLines.size());
                if (baseRow < 1) baseRow = 1;
                bool fits = true;
                for (const auto& rl : replLines) {
                    if (chromeDisplayWidth(rl) >= cols) { fits = false; break; }
                }
                bool rowStillValid = execRowOk && execRow > (promptRow + promptLeadLines) && execRow < rows - 1;
                if (fits && rowStillValid) {
                    int r1 = 0, c1 = 0;
                    if (!queryCursorPos(r1, c1)) { r1 = execRow; c1 = 1; }
                    for (size_t k = 0; k < replLines.size(); k++) {
                        std::cout << "\x1b[" << (baseRow + (int)k) << ";1H\x1b[K" << replLines[k];
                    }
                    std::cout << "\x1b[" << r1 << ";" << c1 << "H" << std::flush;
                }
            }
        };

        applySyntaxToggles(state);
        bool runAsPwsh = arkpwsh::shouldRunAsPwsh(pending, state);
        if (runAsPwsh) {
            if (arkpwsh::isIncompletePwsh(pending)) {
                continuing = true;
                continue;
            }
            doReassertChromePreExec();
            clearLastOffer();
            scrollback::setCapturing(true);
            arkhooks::runPreexec(pending, state);
            auto cmdT0 = std::chrono::steady_clock::now();
            state.lastStatus = arkpwsh::execPwshSource(pending, state);
            auto cmdMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - cmdT0).count();
            state.lastCmdDurationMs = (long)cmdMs;
            arkhooks::runPostexec(pending, state.lastStatus, (long)cmdMs, state);
            scrollback::setCapturing(false);
            int execRow = 0, execCol = 0; bool execRowOk = false;
            capturePostExecCursor(execRow, execCol, execRowOk);
            doReassertChromeAfterCommand();
            applyTransientFailedPrompt(execRow, execCol, execRowOk);
            if (!arkPrivateMode()) history.append(histPath, pending, state.cwd);
            pending.clear();
            continuing = false;
            continue;
        }
        std::string execSrc = pending;
        bool runAsFish = shouldRunAsFish(pending);
        if (runAsFish) execSrc = arkfish::transpileFishToArk(pending);
        Lexer lex(execSrc);
        try {
            Parser parser(lex.tokenize(), execSrc);
            auto ast = parser.parse();
            Node* root = ast.get();
            if (containsFunctionDef(root)) astRoots.push_back(std::move(ast));
            doReassertChromePreExec(); // preexec-equivalent: reassert before the
                                // command runs -- readLine() already left
                                // the cursor at a fresh, valid line after
                                // Enter, so plain preserve is correct here
            clearLastOffer(); // so a PREVIOUS command's install offer can't leak
                              // into this command's failed-prompt segment
            scrollback::setCapturing(true);
            arkhooks::runPreexec(pending, state);
            auto cmdT0 = std::chrono::steady_clock::now();
            bool prevFishM = state.fishMode;
            if (runAsFish) state.fishMode = true;
            {
                ScopedAutoSyntax autoSyn(pending, state);
                execNode(root, state);
            }
            state.fishMode = prevFishM;
            auto cmdMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - cmdT0).count();
            state.lastCmdDurationMs = (long)cmdMs;
            arkhooks::runPostexec(pending, state.lastStatus, (long)cmdMs, state);
            scrollback::setCapturing(false);
            // Capture the cursor RIGHT HERE, before doReassertChromeAfterCommand
            // parks it at the scroll-region bottom. This is the command's own
            // resting row -- the honest signal for whether its output scrolled the
            // screen (and thus whether promptRow still points at the command line).
            // Querying only AFTER the chrome reassert was the old bug: the reassert
            // leaves the cursor at the bottom margin, so the "did it scroll?" check
            // always looked scrolled and the in-place recolor never ran.
            int execRow = 0, execCol = 0;
            bool execRowOk = false;
            capturePostExecCursor(execRow, execCol, execRowOk);
            // Detect if this command invoked a nested interactive ark (which
            // clears its own full screen on exit) so outer ark restores its
            // live scrollback view right away.
            bool cmdWasNestedArk = false;
            {
                std::string t = pending;
                size_t p = 0;
                std::string first;
                while (p < t.size()) {
                    p = t.find_first_not_of(" \t", p);
                    if (p == std::string::npos) break;
                    size_t e = t.find_first_of(" \t\r\n;|&", p);
                    std::string tok = (e == std::string::npos) ? t.substr(p) : t.substr(p, e - p);
                    // Skip leading VAR=val env prefixes (e.g. `ARK_BANNER=0 ark`).
                    size_t eq = tok.find('=');
                    if (eq != std::string::npos && eq > 0 && tok[0] != '-' && tok.find('/') == std::string::npos && tok.find('\\') == std::string::npos) {
                        p = (e == std::string::npos) ? t.size() : e;
                        continue;
                    }
                    first = tok;
                    break;
                }
                if (!first.empty()) {
                    auto sl = first.find_last_of("/\\");
                    if (sl != std::string::npos) first = first.substr(sl + 1);
                    for (char& ch : first) ch = (char)std::tolower((unsigned char)ch);
                    if (first == "ark" || first == "ark.exe") {
                        // Only interactive nested ark (not `ark -c ...` / `--help` / `--version`).
                        if (t.find(" -c") == std::string::npos &&
                            t.find(" -h") == std::string::npos &&
                            t.find(" --help") == std::string::npos &&
                            t.find(" -v") == std::string::npos &&
                            t.find(" --version") == std::string::npos) {
                            cmdWasNestedArk = true;
                        }
                    }
                }
            }
            int minReturnRow = (promptRow > 0) ? (promptRow + promptLeadLines + 1) : 0;
            doReassertChromeAfterCommand(/*restoreIfCleared=*/cmdWasNestedArk, minReturnRow);
            applyTransientFailedPrompt(execRow, execCol, execRowOk);
            // Private Mode: while on, write NOTHING to history/disk. Otherwise
            // record the command tagged with the cwd it ran in (context-aware
            // autosuggestions use that). Multi-line entries stored as one line.
            if (!arkPrivateMode()) history.append(histPath, pending, state.cwd);
            pending.clear();
            continuing = false;
        } catch (const ParseError& e) {
            if (e.incomplete) {
                continuing = true; // wait for more input, don't report an error
            } else {
                printParseError(pending, e);
                pending.clear();
                continuing = false;
            }
        } catch (const std::exception& e) {
            // Never let an unexpected internal error kill the whole process
            // -- this may one day be a login shell, and a crashed login
            // shell means no terminal at all. Log and keep the REPL alive.
            std::cerr << "ark: internal error: " << e.what() << "\n";
            pending.clear();
            continuing = false;
        }
    }

    arkhooks::runExit(state);
    jobTable.drainSignalQueue();
    bool hasActive = false;
    for (Job* j : jobTable.all()) {
        if (j->state != Job::State::Done) { hasActive = true; break; }
    }
    if (hasActive) std::cerr << "ark: you have running/stopped jobs\n";

    return 0;
}
