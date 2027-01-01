#include "exec.h"
#include "builtins.h"
#include "compat.h"
#include "expand.h"
#include "fish_compat.h"
#include "pwsh_compat.h"
#include "hooks.h"
#include "arkfeatures.h"
#include "pkgmgr.h"
#include "platform.h"
#include "complete.h"
#include "overlay.h"
#include "scrollback_session.h"
#include "nucapture.h"
#include "chrome.h"
#include "jobs.h"
#include "lexer.h"
#include "parser.h"
#include "win_compat.h"
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <fnmatch.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;
#endif

static bool hasPathSep(const std::string& s) {
    for (char c : s) if (platform::isPathSep(c)) return true;
    return false;
}

static std::string normalizeRedirPath(const std::string& p) {
#ifdef _WIN32
    if (p == "/dev/null") return "NUL";
#endif
    return p;
}

#ifdef _WIN32
static constexpr int kOpenExtraFlags = _O_BINARY | _O_NOINHERIT;

struct CwdGuard {
    std::string saved;
    CwdGuard() {
        char buf[PATH_MAX];
        if (::getcwd(buf, sizeof(buf))) saved = buf;
    }
    ~CwdGuard() {
        if (!saved.empty()) (void)::chdir(saved.c_str());
    }
};

struct EnvSnapshotGuard {
    std::unordered_map<std::string, std::string> saved;
    EnvSnapshotGuard() {
        if (environ) {
            for (char** ep = environ; *ep; ++ep) {
                const char* eq = std::strchr(*ep, '=');
                if (eq && eq > *ep) {
                    saved[std::string(*ep, (size_t)(eq - *ep))] = std::string(eq + 1);
                }
            }
        }
    }
    ~EnvSnapshotGuard() {
        std::vector<std::string> toUnset;
        if (environ) {
            for (char** ep = environ; *ep; ++ep) {
                const char* eq = std::strchr(*ep, '=');
                if (eq && eq > *ep) {
                    std::string k(*ep, (size_t)(eq - *ep));
                    if (!saved.count(k)) toUnset.push_back(std::move(k));
                }
            }
        }
        for (const auto& k : toUnset) ::unsetenv(k.c_str());
        for (const auto& [k, v] : saved) {
            const char* cur = getenv(k.c_str());
            if (!cur || v != cur) ::setenv(k.c_str(), v.c_str(), 1);
        }
    }
};
#else
static constexpr int kOpenExtraFlags = 0;
#endif

// Reports why a command couldn't run. `err` is the errno posix_spawnp returned.
// Only a genuine "not found" (ENOENT) gets the command-not-found treatment
// (spelling / brew-install suggestions); any OTHER failure -- a permission
// problem, an exec-format error, a broken symlink target -- reports the REAL
// reason (strerror) instead of the misleading "command not found". Spelling is
// tried first; the package-manager install offer only when nothing close
// exists (so `gti` -> `git`, not "install gti"). A suggestion identical to what
// was typed is never shown. `allowPrompt` is true only for a plain foreground
// command -- a failed pipeline stage still gets a passive hint but never an
// interactive [y/N] prompt (you don't stop a pipeline to answer a question).
static void reportCommandNotFound(const std::string& name, int err, bool allowPrompt) {
    if (err != ENOENT) { // the file exists but couldn't be executed
        std::cerr << name << ": " << std::strerror(err) << "\n";
        return;
    }
    std::cerr << name << ": command not found\n";
    // Install offer takes priority when `name` is a REAL installable package
    // (bat, wine, fzf...): otherwise a coincidental close spelling ("bat" -> "at",
    // "wine" -> "wish") would hide the offer. offerInstall returns true iff `name`
    // was a known package (offer/hint shown).
    if (offerInstall(name, allowPrompt)) return;
    // Not a package -> a spelling suggestion for a plain typo (gti -> git).
    const char* spellOff = getenv("ARK_SPELLCHECK");
    if (!(spellOff && std::string(spellOff) == "0")) {
        std::string guess = suggestCommand(name);
        if (!guess.empty() && guess != name)
            std::cerr << "ark: did you mean '" << guess << "'?\n";
    }
}

// Autocorrect (ARK_AUTOCORRECT=1): if the command word is an unrunnable typo
// with a HIGH-confidence fix (edit distance 1), silently rewrite it to the
// correction and run THAT -- `gti status` becomes `git status`. Default off:
// running a different command than typed must be near-certain, so this is a
// deliberate opt-in beyond the always-on "did you mean?" suggestion. Only the
// command (argv[0]) is corrected, never arguments; slash-paths are left alone.
// When a shell function/alias AND a $PATH binary are both one edit away, the
// function wins by default: you wrote it, in this shell, on purpose -- it is far
// more likely to be what you meant than a binary that merely happens to have a
// similar name. ARK_AUTOCORRECT_PREFER=binary flips it.
static void maybeAutocorrect(std::vector<std::string>& argv, ShellState& state) {
    const char* on = getenv("ARK_AUTOCORRECT");
    if (!on || std::string(on) != "1" || argv.empty()) return;
    const std::string cmd = argv[0];
    if (cmd.empty() || hasPathSep(cmd)) return; // explicit path: leave it
    if (commandExists(cmd)) return;                                // already runnable
    if (state.functions.count(cmd) || state.aliases.count(cmd)) return;  // already resolvable

    // Nearest shell-defined name (functions and aliases).
    std::string localGuess;
    int localD = 1 << 30;
    const char* localKind = "function";
    for (const auto& kv : state.functions) {
        int d = levenshtein(cmd, kv.first);
        if (d < localD) { localD = d; localGuess = kv.first; localKind = "function"; }
    }
    for (const auto& kv : state.aliases) {
        int d = levenshtein(cmd, kv.first);
        if (d < localD) { localD = d; localGuess = kv.first; localKind = "alias"; }
    }
    std::string binGuess = suggestCommand(cmd);
    int binD = binGuess.empty() ? (1 << 30) : levenshtein(cmd, binGuess);

    // Same confidence bar as before for either source: edit distance 1.
    bool localOk = !localGuess.empty() && localD <= 1;
    bool binOk   = !binGuess.empty()   && binD   <= 1;
    if (!localOk && !binOk) return;

    const char* pref = getenv("ARK_AUTOCORRECT_PREFER");
    bool preferBinary = pref && std::string(pref) == "binary";
    bool useLocal;
    if (localOk != binOk) useLocal = localOk;              // only one candidate
    else if (localD != binD) useLocal = (localD < binD);   // strictly closer wins
    else useLocal = !preferBinary;                          // tie -> the preference

    std::string guess = useLocal ? localGuess : binGuess;
    std::cerr << "ark: correcting '" << cmd << "' → '" << guess << "'"
              << (useLocal ? std::string(" (your ") + localKind + ")" : "") << "\n";
    argv[0] = guess;
}

// Auto-path (ARK_AUTO_PATH=1): if the command word isn't on $PATH but ark's
// background file index knows exactly one executable by that name, run THAT full
// path instead of failing. Off by default; only a bare name (no slash) that PATH
// can't resolve, and only on an unambiguous single match (findIndexedExecutable
// returns "" otherwise), so ark never silently runs the wrong thing.
static void maybeAutoPath(std::vector<std::string>& argv) {
    const char* on = getenv("ARK_AUTO_PATH");
    if (!on || std::string(on) != "1" || argv.empty()) return;
    const std::string cmd = argv[0];
    if (cmd.empty() || hasPathSep(cmd)) return; // already a path
    if (commandExists(cmd)) return;                                // PATH resolves it already
    std::string full = findIndexedExecutable(cmd);
    if (!full.empty()) {
        std::cerr << "ark: " << cmd << " → " << full << "\n";
        argv[0] = full;
    }
}

// Real bug found live: neither Ctrl-C nor Ctrl-Z worked on ANY foreground
// child (a plain external command, a shell script). Root cause: ark ignores
// SIGINT/SIGTSTP/SIGTTIN/SIGTTOU for ITSELF (see main.cpp) so it can't be
// killed/stopped by a stray signal in a cooked-mode gap -- but SIG_IGN
// dispositions are INHERITED ACROSS exec() (unlike custom handlers, which
// reset to default), so every spawned child was BORN with those same
// signals already ignored. The kernel still delivered Ctrl-C/Ctrl-Z
// correctly to the child's process group; the child just had no reaction
// configured for them at all, inherited from ark. Returns the sigset used
// to reset these back to default (SIG_DFL) via posix_spawnattr_setsigdefault
// + POSIX_SPAWN_SETSIGDEF, so a spawned child gets normal signal behavior
// regardless of what ark itself ignores for its own defensive reasons.
#ifndef _WIN32
static sigset_t foregroundDefaultSignals() {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGINT);
    sigaddset(&s, SIGQUIT);
    sigaddset(&s, SIGTSTP);
    sigaddset(&s, SIGTTIN);
    sigaddset(&s, SIGTTOU);
    sigaddset(&s, SIGPIPE);
    return s;
}

static void resetChildSignals() {
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    // Unblock any signals blocked by parent guards (notably BlockSigchld)
    // so forked subshells and exec'd children receive SIGCHLD normally.
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
}
#endif

// True only when THIS shell process is the top-level interactive/monitor shell
// and currently owns the controlling terminal. Subshells ($(...), (...),
// pipeline stages, process substitutions, background jobs) must NEVER call
// setpgid/tcsetpgrp or emit terminal control sequences: their SIGTTOU is
// SIG_DFL, so reclaiming the tty after a grandchild exits immediately stops
// the subshell with SIGTTOU and strands the tty on a dead process group.
static bool canControlTty(const ShellState& state) {
    if (state.subshellDepth > 0 || state.inCmdSubst) return false;
    if (!state.inInteractive && !state.optMonitor) return false;
#ifdef _WIN32
    return platform::isTerminalFd(STDIN_FILENO);
#else
    return isatty(STDIN_FILENO) && tcgetpgrp(STDIN_FILENO) == getpgrp();
#endif
}

namespace {
class ProcessSubstitutionScope {
    inline static ProcessSubstitutionScope* current_ = nullptr;
    ProcessSubstitutionScope* parent_ = current_;
    std::vector<int> endpoints_;
    std::vector<int> pipelineFds_;
    std::vector<pid_t> children_;
    std::vector<std::string> tempFiles_;
#ifdef _WIN32
    struct WriteSub { std::string path; std::string body; ShellState state; };
    std::vector<WriteSub> writeSubs_;
#endif

    std::string start(const std::string& body, char direction, const ShellState& state) {
        // Zsh `=(cmd)` (and on Windows also `<(cmd)` since Windows has no /dev/fd):
        // capture output into a real seekable temp file, cleaned up on scope exit.
#ifdef _WIN32
        if (direction == '=' || direction == '<') {
            std::string tmpl = platform::tempDir() + "/ark_zps_XXXXXX";
            int fd = mkstemp(tmpl.data());
            if (fd < 0)
                throw std::runtime_error(std::string("process substitution: mkstemp: ") + strerror(errno));
            ShellState childState = state;
            std::string captured = captureCommandOutput(body, childState);
            size_t off = 0;
            while (off < captured.size()) {
                ssize_t w = write(fd, captured.data() + off, captured.size() - off);
                if (w > 0) off += (size_t)w;
                else if (w < 0 && errno == EINTR) continue;
                else break;
            }
            close(fd);
            tempFiles_.push_back(tmpl);
            return tmpl;
        }
        // Windows `>(cmd)`: write to a temp file, then feed it as stdin to `body` on scope exit.
        std::string tmpl = platform::tempDir() + "/ark_wps_XXXXXX";
        int fd = mkstemp(tmpl.data());
        if (fd < 0)
            throw std::runtime_error(std::string("process substitution: mkstemp: ") + strerror(errno));
        close(fd);
        writeSubs_.push_back({tmpl, body, state});
        tempFiles_.push_back(tmpl);
        return tmpl;
#else
        if (direction == '=') {
            char tmpl[] = "/tmp/ark_zps_XXXXXX";
            int fd = mkstemp(tmpl);
            if (fd < 0)
                throw std::runtime_error(std::string("process substitution: mkstemp: ") + strerror(errno));
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            ShellState childState = state;
            std::string captured = captureCommandOutput(body, childState);
            size_t off = 0;
            while (off < captured.size()) {
                ssize_t w = write(fd, captured.data() + off, captured.size() - off);
                if (w > 0) off += (size_t)w;
                else if (w < 0 && errno == EINTR) continue;
                else break;
            }
            close(fd);
            std::string path = tmpl;
            tempFiles_.push_back(path);
            return path;
        }
        bool input = (direction == '<');
        Parser parser(Lexer(body).tokenize(), body);
        auto ast = parser.parse();
        int pipeFds[2];
        if (pipe(pipeFds) < 0)
            throw std::runtime_error(std::string("process substitution: pipe: ") + strerror(errno));
        int childEnd = pipeFds[input ? 1 : 0];
        // Keep user redirections (0..9) away from the inherited endpoint.
        int endpoint = fcntl(pipeFds[input ? 0 : 1], F_DUPFD, 10);
        int savedErrno = errno;
        close(pipeFds[input ? 0 : 1]);
        if (endpoint < 0) {
            close(childEnd);
            throw std::runtime_error(std::string("process substitution: dup: ") + strerror(savedErrno));
        }
        std::cout.flush();
        std::cerr.flush();
        fflush(nullptr);
        pid_t pid = fork();
        if (pid < 0) {
            savedErrno = errno;
            close(endpoint); close(childEnd);
            throw std::runtime_error(std::string("process substitution: fork: ") + strerror(savedErrno));
        }
        if (pid == 0) {
            close(endpoint);
            if (pipelineFds_.size() == 3) {
                if (pipelineFds_[0] >= 0 && dup2(pipelineFds_[0], STDIN_FILENO) < 0) _exit(1);
                if (pipelineFds_[1] >= 0 && dup2(pipelineFds_[1], STDOUT_FILENO) < 0) _exit(1);
            }
            // Sibling substitution endpoints and pipeline ends must not keep
            // a reader/writer alive after its actual owner has finished.
            for (int fd : endpoints_) close(fd);
            endpoints_.clear();
            // Ancestor endpoints can be function arguments referenced by the
            // helper, so retain those; only this command's siblings are closed.
            for (auto* scope = this; scope; scope = scope->parent_) {
                for (int fd : scope->pipelineFds_) if (fd >= 0) close(fd);
                scope->pipelineFds_.clear();
                scope->children_.clear();
            }
            current_ = nullptr;
            int target = input ? STDOUT_FILENO : STDIN_FILENO;
            if (dup2(childEnd, target) < 0) _exit(1);
            if (childEnd != target) close(childEnd);
            resetChildSignals();
            // A helper must never claim the terminal or open another PTY.
            setpgid(0, 0);
            setenv("ARK_SCROLLBACK", "0", 1);
            setenv("ARK_OVERLAY", "0", 1);
            setenv("ARK_NU_MODE", "0", 1);
            ShellState childState = state;
            childState.subshellDepth++;
            childState.returnFlag = false;
            childState.loopCtl = ShellState::LoopCtl::None;
            int rc = 1;
            try { rc = execNode(ast.get(), childState); }
            catch (const std::exception& e) { std::cerr << "ark: " << e.what() << '\n'; }
            std::cout.flush(); std::cerr.flush(); fflush(nullptr);
            _exit(rc & 0xff);
        }
        close(childEnd);
        endpoints_.push_back(endpoint); // intentionally inherited across exec
        children_.push_back(pid);
        return "/dev/fd/" + std::to_string(endpoint);
#endif
    }

public:
    explicit ProcessSubstitutionScope(std::vector<int> pipelineFds = {})
        : pipelineFds_(std::move(pipelineFds)) {
        current_ = this;
        setProcessSubstitutionHook([](const std::string& body, char direction, const ShellState& state) {
            if (!current_) throw std::runtime_error("missing process substitution scope");
            return current_->start(body, direction, state);
        });
    }
    void setPipelineFds(std::vector<int> fds) { pipelineFds_ = std::move(fds); }
    void pipelineConnected() { pipelineFds_.clear(); }
    void closeEndpoints() {
        for (int fd : endpoints_) close(fd);
        endpoints_.clear();
    }
    static void detachActiveChildren() {
        if (current_) current_->children_.clear();
    }
    void cleanupNow() {
        closeEndpoints();
        for (pid_t pid : children_) waitpidRetry(pid, nullptr, 0);
        children_.clear();
#ifdef _WIN32
        auto wsubs = std::move(writeSubs_);
        writeSubs_.clear();
        for (auto& ws : wsubs) {
            int rfd = open(ws.path.c_str(), O_RDONLY | kOpenExtraFlags);
            if (rfd >= 0) {
                int savedIn = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 64);
                dup2(rfd, STDIN_FILENO);
                close(rfd);
                {
                    CwdGuard cwdGuard;
                    EnvSnapshotGuard envGuard;
                    ws.state.subshellDepth++;
                    ws.state.returnFlag = false;
                    ws.state.loopCtl = ShellState::LoopCtl::None;
                    try {
                        Parser p(Lexer(ws.body).tokenize(), ws.body);
                        auto ast = p.parse();
                        execNode(ast.get(), ws.state);
                    } catch (const SubshellExit&) {
                    } catch (const std::exception& e) {
                        std::cerr << "ark: " << e.what() << '\n';
                    }
                    std::cout.flush(); fflush(stdout);
                    std::cerr.flush(); fflush(stderr);
                }
                if (savedIn >= 0) { dup2(savedIn, STDIN_FILENO); close(savedIn); }
            }
        }
#endif
        for (const auto& tf : tempFiles_) ::unlink(tf.c_str());
        tempFiles_.clear();
    }
    ~ProcessSubstitutionScope() {
        cleanupNow();
        current_ = parent_;
    }
};
} // namespace

// Writes `body` to an anonymous temp file and returns a read-positioned fd.
// The file is unlinked immediately (or opened _O_TEMPORARY on Windows), so it
// is reclaimed the moment the last fd referencing it closes -- no path
// bookkeeping or cleanup needed. Returns -1 on failure.
static int heredocTempFd(const std::string& body) {
#ifdef _WIN32
    std::string tmpl = platform::tempDir() + "/ark_heredoc_XXXXXX";
    int fd = ark_mkstemp_anon(tmpl.data());
    if (fd == -1) return -1;
#else
    char tmpl[] = "/tmp/ark_heredoc_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd == -1) return -1;
    unlink(tmpl); // fd stays valid; the file is now anonymous
#endif
    size_t off = 0;
    while (off < body.size()) {
        ssize_t w = write(fd, body.data() + off, body.size() - off);
        if (w < 0) { if (errno == EINTR) continue; break; } // retry on the idle-ticker
                                                            // SIGALRM instead of
                                                            // truncating the heredoc
        if (w == 0) break;
        off += (size_t)w;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static std::string heredocBody(const Redirect& r, ShellState& state) {
    if (!r.heredocExpand) return r.target;
    // Unquoted here-doc: honor \$, \\, \`, \<newline>, and backticks before $-expansion.
    std::string prep;
    prep.reserve(r.target.size());
    for (size_t i = 0; i < r.target.size(); i++) {
        char c = r.target[i];
        if (c == '\\' && i + 1 < r.target.size()) {
            char nx = r.target[i + 1];
            if (nx == '\n') { i++; continue; }
            if (nx == '$' || nx == '\\' || nx == '`') {
                prep += '\x02'; prep += nx; prep += '\x02';
                i++;
                continue;
            }
        }
        if (c == '`') {
            i++;
            std::string inner;
            while (i < r.target.size() && r.target[i] != '`') {
                if (r.target[i] == '\\' && i + 1 < r.target.size() &&
                    (r.target[i + 1] == '`' || r.target[i + 1] == '\\' || r.target[i + 1] == '$')) {
                    inner += r.target[++i];
                } else {
                    inner += r.target[i];
                }
                i++;
            }
            prep += "$(" + inner + ")";
            continue;
        }
        prep += c;
    }
    std::string expanded = expandWordMut(prep, state);
    std::string out;
    out.reserve(expanded.size());
    for (size_t i = 0; i < expanded.size(); i++) {
        char c = expanded[i];
        if (c == '\x10' && i + 1 < expanded.size()) { out += (char)((unsigned char)expanded[++i] - 0x40); continue; }
        if (c != '\x01' && c != '\x02') out += c;
    }
    return out;
}

#ifndef _WIN32
// posix_spawn path. Any here-doc opens a temp fd HERE in the parent; those fds
// are pushed to `heredocFds` so the caller closes them after the spawn returns.
static void applyRedirectsFileActions(const std::vector<Redirect>& redirects, posix_spawn_file_actions_t& actions,
                                       ShellState& state, std::vector<int>& heredocFds) {
    auto outFlags = [&](const std::string& path, bool clobber) -> int {
        int fl = O_WRONLY | O_CREAT | O_TRUNC;
        if (state.optNoclobber && !clobber) {
            struct stat sb{};
            if (::stat(path.c_str(), &sb) == 0 && S_ISREG(sb.st_mode))
                return O_WRONLY | O_CREAT | O_EXCL;
        }
        return fl;
    };
    for (const auto& r : redirects) {
        std::string t = (r.kind == Redirect::Kind::In || r.kind == Redirect::Kind::InOut ||
                         r.kind == Redirect::Kind::Out || r.kind == Redirect::Kind::Append ||
                         r.kind == Redirect::Kind::ErrOut || r.kind == Redirect::Kind::BothOut ||
                         r.kind == Redirect::Kind::BothAppend)
                            ? expandNoSplit(r.target, state) : std::string();
        switch (r.kind) {
            case Redirect::Kind::In:
                posix_spawn_file_actions_addopen(&actions, r.fd >= 0 ? r.fd : STDIN_FILENO, t.c_str(), O_RDONLY, 0);
                break;
            case Redirect::Kind::InOut:
                posix_spawn_file_actions_addopen(&actions, r.fd >= 0 ? r.fd : STDIN_FILENO, t.c_str(), O_RDWR | O_CREAT, 0644);
                break;
            case Redirect::Kind::Out:
                posix_spawn_file_actions_addopen(&actions, r.fd >= 0 ? r.fd : STDOUT_FILENO, t.c_str(), outFlags(t, r.clobber), 0644);
                break;
            case Redirect::Kind::Append:
                posix_spawn_file_actions_addopen(&actions, r.fd >= 0 ? r.fd : STDOUT_FILENO, t.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
                break;
            case Redirect::Kind::ErrOut:
                posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, t.c_str(), outFlags(t, r.clobber), 0644);
                break;
            case Redirect::Kind::BothOut:
                posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, t.c_str(), outFlags(t, r.clobber), 0644);
                posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
                break;
            case Redirect::Kind::BothAppend:
                posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, t.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
                posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
                break;
            case Redirect::Kind::DupFd: {
                int dfd = r.dupFd;
                bool doMove = r.moveFd;
                if (!r.dupFdExpr.empty()) {
                    std::string v = expandNoSplit(r.dupFdExpr, state);
                    if (v == "-") {
                        dfd = -1;
                    } else {
                        if (!v.empty() && v.back() == '-') { doMove = true; v.pop_back(); }
                        char* end = nullptr;
                        long parsed = std::strtol(v.c_str(), &end, 10);
                        if (end != v.c_str() && *end == '\0' && parsed >= 0) {
                            dfd = (int)parsed;
                        } else if (r.fd == STDOUT_FILENO) {
                            std::string fpath = doMove ? (v + "-") : v;
                            posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, fpath.c_str(), outFlags(fpath, r.clobber), 0644);
                            posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
                            break;
                        } else {
                            dfd = -1;
                        }
                    }
                }
                if (dfd >= 0) {
                    posix_spawn_file_actions_adddup2(&actions, dfd, r.fd);
                    if (doMove && dfd != r.fd) posix_spawn_file_actions_addclose(&actions, dfd);
                } else {
                    posix_spawn_file_actions_addclose(&actions, r.fd);
                }
                break;
            }
            case Redirect::Kind::HereDoc: {
                int target = r.fd >= 0 ? r.fd : STDIN_FILENO;
                int fd = heredocTempFd(heredocBody(r, state));
                if (fd != -1) {
                    posix_spawn_file_actions_adddup2(&actions, fd, target);
                    if (fd != target) posix_spawn_file_actions_addclose(&actions, fd);
                    heredocFds.push_back(fd);
                }
                break;
            }
            case Redirect::Kind::HereString: {
                int target = r.fd >= 0 ? r.fd : STDIN_FILENO;
                int fd = heredocTempFd(expandNoSplit(r.target, state) + "\n");
                if (fd != -1) {
                    posix_spawn_file_actions_adddup2(&actions, fd, target);
                    if (fd != target) posix_spawn_file_actions_addclose(&actions, fd);
                    heredocFds.push_back(fd);
                }
                break;
            }
        }
    }
}
#endif

static bool applyRedirectsInChild(const std::vector<Redirect>& redirects, ShellState& state) {
    auto openForOut = [&](const std::string& rawPath, bool clobber, bool append) -> int {
        std::string path = normalizeRedirPath(rawPath);
        if (!append && state.optNoclobber && !clobber) {
            struct stat sb{};
            if (::stat(path.c_str(), &sb) == 0 && S_ISREG(sb.st_mode)) {
                std::cerr << "ark: " << path << ": cannot overwrite existing file\n";
                return -2;
            }
        }
        int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC) | kOpenExtraFlags;
        return open(path.c_str(), flags, 0644);
    };
    auto assignDynFd = [&](const std::string& varName, int openedFd) -> bool {
        int dst = (openedFd >= 10) ? openedFd : fcntl(openedFd, F_DUPFD, 10);
        if (dst < 0) {
            std::cerr << "ark: " << varName << ": " << std::strerror(errno) << "\n";
            close(openedFd);
            return false;
        }
        if (dst != openedFd) close(openedFd);
        state.vars[varName] = std::to_string(dst);
        return true;
    };
    for (const auto& r : redirects) {
        if (r.kind == Redirect::Kind::HereDoc) {
            int fd = heredocTempFd(heredocBody(r, state));
            if (fd == -1) { std::cerr << "ark: heredoc: " << std::strerror(errno) << "\n"; return false; }
            if (!r.fdVar.empty()) { if (!assignDynFd(r.fdVar, fd)) return false; continue; }
            int target = r.fd >= 0 ? r.fd : STDIN_FILENO;
            if (fd != target) { dup2(fd, target); close(fd); }
            continue;
        }
        if (r.kind == Redirect::Kind::HereString) {
            int fd = heredocTempFd(expandNoSplit(r.target, state) + "\n");
            if (fd == -1) { std::cerr << "ark: herestring: " << std::strerror(errno) << "\n"; return false; }
            if (!r.fdVar.empty()) { if (!assignDynFd(r.fdVar, fd)) return false; continue; }
            int target = r.fd >= 0 ? r.fd : STDIN_FILENO;
            if (fd != target) { dup2(fd, target); close(fd); }
            continue;
        }
        if (r.kind == Redirect::Kind::DupFd) {
            int resolvedDup = r.dupFd;
            bool doMove = r.moveFd;
            if (!r.dupFdExpr.empty()) {
                std::string dv = expandNoSplit(r.dupFdExpr, state);
                if (dv == "-") {
                    resolvedDup = -1;
                } else {
                    std::string origDv = dv;
                    if (!dv.empty() && dv.back() == '-') { doMove = true; dv.pop_back(); }
                    char* end = nullptr;
                    long parsed = std::strtol(dv.c_str(), &end, 10);
                    if (end == dv.c_str() || *end != '\0' || parsed < 0) {
                        if (r.fd == STDOUT_FILENO && r.fdVar.empty()) {
                            int fd = openForOut(origDv, r.clobber, false);
                            if (fd == -2) return false;
                            if (fd == -1) { std::cerr << "ark: " << origDv << ": " << std::strerror(errno) << "\n"; return false; }
                            dup2(fd, STDOUT_FILENO);
                            dup2(fd, STDERR_FILENO);
                            if (fd != STDOUT_FILENO && fd != STDERR_FILENO) close(fd);
                            continue;
                        }
                        std::cerr << "ark: " << origDv << ": ambiguous redirect\n";
                        return false;
                    }
                    resolvedDup = (int)parsed;
                }
            }
            if (!r.fdVar.empty()) {
                if (resolvedDup >= 0) {
                    int nfd = fcntl(resolvedDup, F_DUPFD, 10);
                    if (nfd < 0) { std::cerr << "ark: " << resolvedDup << ": " << std::strerror(errno) << "\n"; return false; }
                    if (doMove && resolvedDup != nfd) close(resolvedDup);
                    state.vars[r.fdVar] = std::to_string(nfd);
                } else {
                    auto vit = state.vars.find(r.fdVar);
                    if (vit != state.vars.end() && !vit->second.empty()) {
                        int cfd = std::atoi(vit->second.c_str());
                        if (cfd >= 0) close(cfd);
                    }
                }
                continue;
            }
            if (resolvedDup >= 0) {
                if (dup2(resolvedDup, r.fd) < 0) {
                    std::cerr << "ark: " << resolvedDup << ": " << std::strerror(errno) << "\n";
                    return false;
                }
                if (doMove && resolvedDup != r.fd) close(resolvedDup);
            } else {
                close(r.fd);
            }
            continue;
        }
        std::string t = normalizeRedirPath(expandNoSplit(r.target, state));
        if (r.kind == Redirect::Kind::BothOut || r.kind == Redirect::Kind::BothAppend) {
            int fd = openForOut(t, r.clobber, r.kind == Redirect::Kind::BothAppend);
            if (fd == -2) return false;
            if (fd == -1) { std::cerr << "ark: " << t << ": " << std::strerror(errno) << "\n"; return false; }
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd != STDOUT_FILENO && fd != STDERR_FILENO) close(fd);
            continue;
        }
        int fd = -1, target = -1;
        switch (r.kind) {
            case Redirect::Kind::In: fd = open(t.c_str(), O_RDONLY | kOpenExtraFlags); target = r.fd >= 0 ? r.fd : STDIN_FILENO; break;
            case Redirect::Kind::InOut: fd = open(t.c_str(), O_RDWR | O_CREAT | kOpenExtraFlags, 0644); target = r.fd >= 0 ? r.fd : STDIN_FILENO; break;
            case Redirect::Kind::Out: fd = openForOut(t, r.clobber, false); target = r.fd >= 0 ? r.fd : STDOUT_FILENO; break;
            case Redirect::Kind::Append: fd = openForOut(t, true, true); target = r.fd >= 0 ? r.fd : STDOUT_FILENO; break;
            case Redirect::Kind::ErrOut: fd = openForOut(t, r.clobber, false); target = STDERR_FILENO; break;
            default: break;
        }
        if (fd == -2) return false;
        if (fd == -1) { std::cerr << "ark: " << t << ": " << std::strerror(errno) << "\n"; return false; }
        if (!r.fdVar.empty()) { if (!assignDynFd(r.fdVar, fd)) return false; continue; }
        if (fd != target) { dup2(fd, target); close(fd); }
    }
    return true;
}

static int execNodeNoRedir(Node* node, ShellState& state);
static int callFunction(Node* body, const std::vector<std::string>& argv, ShellState& state);
static bool tryAutoloadFunction(const std::string& name, ShellState& state);

static int redirectTargetFd(const Redirect& r) {
    switch (r.kind) {
        case Redirect::Kind::In:
        case Redirect::Kind::InOut: return r.fd >= 0 ? r.fd : STDIN_FILENO;
        case Redirect::Kind::Out:
        case Redirect::Kind::Append:
        case Redirect::Kind::BothOut:
        case Redirect::Kind::BothAppend: return r.fd >= 0 ? r.fd : STDOUT_FILENO;
        case Redirect::Kind::ErrOut: return STDERR_FILENO;
        case Redirect::Kind::DupFd: return r.fd;
        case Redirect::Kind::HereDoc:
        case Redirect::Kind::HereString: return r.fd >= 0 ? r.fd : STDIN_FILENO;
    }
    return STDOUT_FILENO;
}

static void restoreRedirects(std::vector<std::pair<int, int>>& saved) {
    // Restore in reverse so overlapping targets unwind cleanly; close targets
    // that were originally closed (copy < 0) so user FDs never leak in parent.
    for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
        int target = it->first, copy = it->second;
        if (copy >= 0) { dup2(copy, target); close(copy); }
        else { close(target); }
    }
    saved.clear();
}

static bool applyRedirectsSaving(const std::vector<Redirect>& redirects, ShellState& state,
                                 std::vector<std::pair<int, int>>& saved) {
    saved.clear();
    int maxTarget = 9;
    for (const auto& r : redirects) {
        if (r.kind == Redirect::Kind::BothOut || r.kind == Redirect::Kind::BothAppend) {
            if (STDERR_FILENO > maxTarget) maxTarget = STDERR_FILENO;
        } else {
            int t = redirectTargetFd(r);
            if (t > maxTarget) maxTarget = t;
        }
    }
    int dupFloor = std::max(64, maxTarget + 1);
    std::set<int> alreadySaved;
    auto saveFd = [&](int target) {
        if (!alreadySaved.insert(target).second) return;
        int copy = fcntl(target, F_DUPFD_CLOEXEC, dupFloor);
        saved.emplace_back(target, copy);
    };
    for (const auto& r : redirects) {
        if (!r.fdVar.empty()) continue; // dynamic fd allocation doesn't overwrite existing fds
        if (r.kind == Redirect::Kind::BothOut || r.kind == Redirect::Kind::BothAppend) {
            saveFd(STDOUT_FILENO);
            saveFd(STDERR_FILENO);
            continue;
        }
        saveFd(redirectTargetFd(r));
    }
    if (!applyRedirectsInChild(redirects, state)) {
        restoreRedirects(saved);
        return false;
    }
    return true;
}

struct RedirGuard {
    std::vector<std::pair<int, int>> saved;
    bool ok = true;
    RedirGuard(const std::vector<Redirect>& redirs, ShellState& state) {
        if (!redirs.empty()) {
            std::cout.flush(); fflush(stdout);
            std::cerr.flush(); fflush(stderr);
            ok = applyRedirectsSaving(redirs, state, saved);
        }
    }
    ~RedirGuard() {
        if (!saved.empty()) {
            std::cout.flush(); fflush(stdout);
            std::cerr.flush(); fflush(stderr);
            restoreRedirects(saved);
        }
    }
};

static std::string buildCmdline(Node* node) {
    std::string cmdline;
    auto appendWords = [&](Node* cmd) {
        for (auto& w : cmd->words) { cmdline += w; cmdline += " "; }
    };
    if (node->kind == NodeKind::Pipeline) {
        for (auto& child : node->children) appendWords(child.get());
    } else {
        appendWords(node);
    }
    return cmdline;
}

#ifndef _WIN32
// siblingReadFd is the read end of THIS stage's own output pipe -- the fd the
// parent keeps for the next stage. Every stage's child inherits it and MUST
// close it: otherwise the writer is its OWN phantom reader, so when a later
// stage (e.g. `head`) closes the pipe early, the write never gets EPIPE and the
// stage hangs forever holding the whole pipeline open. -1 for the last stage.
static int runPipelineStage(Node* cmd, ShellState& state, ProcessSubstitutionScope& substitutions,
                            int inFd, int outFd, int siblingReadFd, bool pipeStderr, pid_t& pidOut) {
    substitutions.setPipelineFds({inFd, outFd, siblingReadFd});
    auto isSimpleSpecial = [&]() {
        return cmd->kind == NodeKind::Command && !cmd->words.empty() && !cmd->words[0].empty() &&
               (cmd->words[0][0] == '\x1d' || cmd->words[0][0] == '\x1e');
    };
    if (cmd->kind == NodeKind::Subshell || cmd->kind == NodeKind::If ||
        cmd->kind == NodeKind::While || cmd->kind == NodeKind::Until ||
        cmd->kind == NodeKind::For || cmd->kind == NodeKind::Select ||
        cmd->kind == NodeKind::Case || cmd->kind == NodeKind::Group ||
        cmd->kind == NodeKind::AnonFunc || cmd->kind == NodeKind::TryAlways ||
        cmd->kind == NodeKind::Repeat || isSimpleSpecial()) {
        std::cout.flush();
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) { perror("ark: fork"); pidOut = -1; return 1; }
        if (pid == 0) {
            state.subshellDepth++;
            resetChildSignals();
            if (inFd != -1) { dup2(inFd, STDIN_FILENO); close(inFd); }
            if (outFd != -1) {
                dup2(outFd, STDOUT_FILENO);
                if (pipeStderr) dup2(outFd, STDERR_FILENO);
                close(outFd);
            }
            if (siblingReadFd != -1) close(siblingReadFd);
            substitutions.pipelineConnected();
            if (!applyRedirectsInChild(cmd->redirects, state)) _exit(1);
            int rc = (cmd->kind == NodeKind::Subshell)
                         ? execNode(cmd->children[0].get(), state)
                         : execNodeNoRedir(cmd, state);
            std::cout.flush();
            _exit(rc & 0xff);
        }
        pidOut = pid;
        return 0;
    }

    // Peel prefix `FOO=bar` env assignments in pipeline stages (`FOO=bar env | grep FOO`).
    size_t firstCmdWord = 0;
    std::vector<std::pair<std::string, std::string>> stageEnv;
    while (firstCmdWord < cmd->words.size()) {
        const std::string& w = cmd->words[firstCmdWord];
        size_t eq = w.find('=');
        bool okName = (eq != std::string::npos && eq > 0 && (std::isalpha((unsigned char)w[0]) || w[0] == '_'));
        for (size_t k = 1; okName && k < eq; k++)
            if (!(std::isalnum((unsigned char)w[k]) || w[k] == '_')) okName = false;
        if (!okName) break;
        stageEnv.emplace_back(w.substr(0, eq), expandNoSplit(w.substr(eq + 1), state));
        firstCmdWord++;
    }
    if (firstCmdWord == cmd->words.size()) { pidOut = -1; return 0; }

    std::vector<std::string> tempWords(cmd->words.begin() + firstCmdWord, cmd->words.end());
    bool disableGlob = false;
    while (arkcompat::zshEnabled() && !tempWords.empty()) {
        if (tempWords[0] == "noglob") { disableGlob = true; tempWords.erase(tempWords.begin()); continue; }
        if (tempWords[0] == "nocorrect") { tempWords.erase(tempWords.begin()); continue; }
        break;
    }
    {
        std::set<std::string> visited;
        while (!tempWords.empty()) {
            std::string first = tempWords[0];
            auto ait = state.aliases.find(first);
            if (ait == state.aliases.end() || visited.count(first)) break;
            visited.insert(first);
            Lexer alex(ait->second);
            auto toks = alex.tokenize();
            std::vector<std::string> aliasWords;
            bool onlyWords = true;
            for (auto& t : toks) {
                if (t.kind == TokKind::End) break;
                if (t.kind == TokKind::Word) aliasWords.push_back(t.text);
                else { onlyWords = false; break; }
            }
            if (!onlyWords || aliasWords.empty()) break;
            tempWords.erase(tempWords.begin());
            tempWords.insert(tempWords.begin(), aliasWords.begin(), aliasWords.end());
        }
    }
    auto argv = expandWords(tempWords, state, disableGlob, /*allowDeclNoSplit=*/true);
    if (argv.empty()) { pidOut = -1; return 0; }

    // Apply stage-only env assignments temporarily for spawn/fork.
    struct StageEnvGuard {
        ShellState& st;
        struct Saved { std::string name; bool hadVar; std::string oldVar; bool hadEnv; std::string oldEnv; };
        std::vector<Saved> saved;
        StageEnvGuard(ShellState& s, const std::vector<std::pair<std::string, std::string>>& assigns) : st(s) {
            for (const auto& [k, v] : assigns) {
                Saved sv{k, false, "", false, ""};
                if (auto it = st.vars.find(k); it != st.vars.end()) { sv.hadVar = true; sv.oldVar = it->second; }
                if (const char* e = getenv(k.c_str())) { sv.hadEnv = true; sv.oldEnv = e; }
                saved.push_back(std::move(sv));
                st.vars[k] = v;
                ::setenv(k.c_str(), v.c_str(), 1);
            }
        }
        ~StageEnvGuard() {
            for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                if (it->hadEnv) ::setenv(it->name.c_str(), it->oldEnv.c_str(), 1);
                else ::unsetenv(it->name.c_str());
                if (it->hadVar) st.vars[it->name] = it->oldVar;
                else st.vars.erase(it->name);
            }
        }
    } stageEnvGuard(state, stageEnv);

    if (!state.functions.count(argv[0])) tryAutoloadFunction(argv[0], state);
    auto fnIt = state.functions.find(argv[0]);
    if (fnIt != state.functions.end()) {
        std::cout.flush();
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) { perror("ark: fork"); pidOut = -1; return 1; }
        if (pid == 0) {
            state.subshellDepth++;
            resetChildSignals();
            if (inFd != -1) { dup2(inFd, STDIN_FILENO); close(inFd); }
            if (outFd != -1) {
                dup2(outFd, STDOUT_FILENO);
                if (pipeStderr) dup2(outFd, STDERR_FILENO);
                close(outFd);
            }
            if (siblingReadFd != -1) close(siblingReadFd); // don't be our own reader
            substitutions.pipelineConnected();
            if (!applyRedirectsInChild(cmd->redirects, state)) _exit(1);
            int rc = callFunction(fnIt->second, argv, state);
            std::cout.flush();
            _exit(rc & 0xff);
        }
        pidOut = pid;
        return 0;
    }

    auto& reg = builtinRegistry();
    auto it = state.disabledBuiltins.count(argv[0]) ? reg.end() : reg.find(argv[0]);
    bool isPwshCmd = (it == reg.end()) && arkpwsh::isNativeCmdlet(argv[0]);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    std::vector<int> heredocFds; // parent-side here-doc temp fds, closed after spawn
    if (inFd != -1) {
        posix_spawn_file_actions_adddup2(&actions, inFd, STDIN_FILENO);
        posix_spawn_file_actions_addclose(&actions, inFd);
    }
    if (siblingReadFd != -1) posix_spawn_file_actions_addclose(&actions, siblingReadFd);
    if (outFd != -1) {
        posix_spawn_file_actions_adddup2(&actions, outFd, STDOUT_FILENO);
        if (pipeStderr) posix_spawn_file_actions_adddup2(&actions, outFd, STDERR_FILENO);
        posix_spawn_file_actions_addclose(&actions, outFd);
    }
    if (it == reg.end() && !isPwshCmd) applyRedirectsFileActions(cmd->redirects, actions, state, heredocFds);
    auto closeHeredocFds = [&]() { for (int fd : heredocFds) close(fd); };

    if (it != reg.end() || isPwshCmd) {
        std::cout.flush();
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) {
            perror("ark: fork");
            posix_spawn_file_actions_destroy(&actions);
            closeHeredocFds();
            pidOut = -1;
            return 1;
        }
        if (pid == 0) {
            state.subshellDepth++;
            resetChildSignals();
            if (inFd != -1) { dup2(inFd, STDIN_FILENO); close(inFd); }
            if (outFd != -1) {
                dup2(outFd, STDOUT_FILENO);
                if (pipeStderr) dup2(outFd, STDERR_FILENO);
                close(outFd);
            }
            if (siblingReadFd != -1) close(siblingReadFd); // don't be our own reader
            substitutions.pipelineConnected();
            if (!applyRedirectsInChild(cmd->redirects, state)) _exit(1);
            int rc = isPwshCmd ? arkpwsh::runNativeCmdlet(argv, state) : it->second(argv, state);
            std::cout.flush();
            posix_spawn_file_actions_destroy(&actions);
            _exit(rc & 0xff);
        }
        posix_spawn_file_actions_destroy(&actions);
        closeHeredocFds();
        pidOut = pid;
        return 0;
    }

    std::vector<char*> cargv;
    for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t defaultSigs = foregroundDefaultSignals();
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    posix_spawnattr_setsigdefault(&attr, &defaultSigs);
    posix_spawnattr_setsigmask(&attr, &emptyMask);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);

    pid_t pid;
    int rc = posix_spawnp(&pid, cargv[0], &actions, &attr, cargv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    closeHeredocFds();
    if (rc != 0) {
        reportCommandNotFound(argv[0], rc, /*allowPrompt=*/false); // pipeline stage
        pidOut = -1;
        return 127;
    }
    pidOut = pid;
    return 0;
}

static int runPipeline(Node* pipeline, ShellState& state) {
    BlockSigchld guard;
    ProcessSubstitutionScope substitutions;

    size_t n = pipeline->children.size();
    std::vector<pid_t> pids(n, -1);
    std::vector<int> spawnRcs(n, 0);
    int prevReadFd = -1;
    pid_t jobPgid = -1;

    bool doJobControl = !pipeline->background && canControlTty(state);
    if (doJobControl && isatty(STDOUT_FILENO))
        releaseScrollRegionForChild();

    for (size_t i = 0; i < n; i++) {
        int pipeFds[2] = {-1, -1};
        bool hasNext = i + 1 < n;
        if (hasNext && pipe(pipeFds) != 0) {
            perror("ark: pipe");
            if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
            spawnRcs[i] = 1;
            break;
        }

        int inFd = prevReadFd;
        int outFd = hasNext ? pipeFds[1] : -1;
        bool pipeErr = (i < pipeline->pipeErr.size()) ? pipeline->pipeErr[i] : false;

        spawnRcs[i] = runPipelineStage(pipeline->children[i].get(), state, substitutions,
                                       inFd, outFd, hasNext ? pipeFds[0] : -1, pipeErr, pids[i]);

        if (doJobControl && pids[i] > 0) {
            if (jobPgid < 0) jobPgid = pids[i];
            setpgid(pids[i], jobPgid);
        }

        if (prevReadFd != -1) close(prevReadFd);
        if (hasNext) { close(pipeFds[1]); prevReadFd = pipeFds[0]; }
        // Close this stage's process-substitution endpoints in the parent now
        // that the stage child has inherited them, so later stages do not
        // inherit them and `>(...)` helpers receive EOF when the stage exits.
        substitutions.closeEndpoints();
    }
    if (prevReadFd != -1) close(prevReadFd);
    substitutions.pipelineConnected();

    pid_t shellPgid = getpgrp();
    if (doJobControl && jobPgid > 0) tcsetpgrp(STDIN_FILENO, jobPgid);

    int status = 0;
    bool stopped = false;
    state.pipestatus.clear();
    for (size_t i = 0; i < pids.size(); i++) {
        pid_t pid = pids[i];
        if (pid == -1) {
            int stStatus = spawnRcs[i];
            state.pipestatus.push_back(stStatus);
            if (state.pipefail) { if (stStatus != 0) status = stStatus; }
            else status = stStatus;
            continue;
        }
        int st = 0;
        waitpidRetry(pid, &st, doJobControl ? WUNTRACED : 0);
        if (WIFSTOPPED(st)) {
            stopped = true;
            status = 128 + WSTOPSIG(st);
            state.pipestatus.push_back(status);
            break;
        }
        int stStatus = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
        state.pipestatus.push_back(stStatus);
        if (state.pipefail) { if (stStatus != 0) status = stStatus; }
        else status = stStatus;
    }

    if (doJobControl && jobPgid > 0) tcsetpgrp(STDIN_FILENO, shellPgid);

    if (stopped) {
        int jobId = 0;
        if (state.jobs) {
            std::vector<pid_t> alive;
            for (pid_t pid : pids) if (pid != -1) alive.push_back(pid);
            jobId = state.jobs->add(jobPgid, alive, buildCmdline(pipeline));
            Job* j = state.jobs->find(jobId);
            if (j) j->state = Job::State::Stopped;
        }
        std::cerr << "\n[" << jobId << "]+  Stopped                 " << buildCmdline(pipeline) << "\n";
    }
    return status;
}
#else
static int runPipeline(Node* pipeline, ShellState& state) {
    ProcessSubstitutionScope substitutions;

    size_t n = pipeline->children.size();
    std::vector<pid_t> pids(n, -1);
    std::vector<int> spawnRcs(n, 0);
    std::vector<std::thread> feederThreads;
    int prevReadFd = -1;

    struct StdioSave {
        int in = -1, out = -1, err = -1;
        StdioSave() {
            std::cout.flush(); fflush(stdout);
            std::cerr.flush(); fflush(stderr);
            in  = fcntl(STDIN_FILENO,  F_DUPFD_CLOEXEC, 64);
            out = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 64);
            err = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 64);
        }
        ~StdioSave() {
            std::cout.flush(); fflush(stdout);
            std::cerr.flush(); fflush(stderr);
            if (in  >= 0) { dup2(in,  STDIN_FILENO);  close(in);  }
            if (out >= 0) { dup2(out, STDOUT_FILENO); close(out); }
            if (err >= 0) { dup2(err, STDERR_FILENO); close(err); }
        }
    };

    for (size_t i = 0; i < n; i++) {
        Node* cmd = pipeline->children[i].get();
        bool hasNext = (i + 1 < n);
        bool pipeErr = (i < pipeline->pipeErr.size()) ? pipeline->pipeErr[i] : false;

        auto isSimpleSpecial = [&]() {
            return cmd->kind == NodeKind::Command && !cmd->words.empty() && !cmd->words[0].empty() &&
                   (cmd->words[0][0] == '\x1d' || cmd->words[0][0] == '\x1e');
        };
        bool isCompound = (cmd->kind == NodeKind::Subshell || cmd->kind == NodeKind::If ||
                           cmd->kind == NodeKind::While || cmd->kind == NodeKind::Until ||
                           cmd->kind == NodeKind::For || cmd->kind == NodeKind::Select ||
                           cmd->kind == NodeKind::Case || cmd->kind == NodeKind::Group ||
                           cmd->kind == NodeKind::AnonFunc || cmd->kind == NodeKind::TryAlways ||
                           cmd->kind == NodeKind::Repeat || isSimpleSpecial());

        // Helper to execute an in-process stage (compound / function / builtin)
        // reading from prevReadFd and feeding any next stage through a real OS
        // pipe (never a disk temp file, so Windows tools like sort.exe never
        // apply disk-file heuristics and always see FILE_TYPE_PIPE).
        auto runInProcessStage = [&](auto&& fn) -> int {
            int capPipe[2] = {-1, -1};
            std::string captured;
            std::thread capReader;
            if (hasNext) {
                if (pipe(capPipe) != 0) {
                    perror("ark: pipe");
                    if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
                    return 1;
                }
                int rfd = capPipe[0];
                capReader = std::thread([rfd, &captured]() {
                    char buf[4096];
                    for (;;) {
                        ssize_t got = read(rfd, buf, sizeof(buf));
                        if (got > 0) { captured.append(buf, (size_t)got); continue; }
                        if (got < 0 && errno == EINTR) continue;
                        break;
                    }
                });
            }
            int rc = 1;
            {
                StdioSave stdioSave;
                if (prevReadFd != -1) dup2(prevReadFd, STDIN_FILENO);
                if (capPipe[1] != -1) {
                    dup2(capPipe[1], STDOUT_FILENO);
                    if (pipeErr) dup2(capPipe[1], STDERR_FILENO);
                    close(capPipe[1]);
                    capPipe[1] = -1;
                }
                CwdGuard cwdGuard;
                EnvSnapshotGuard envGuard;
                ShellState stageState = state;
                stageState.subshellDepth++;
                stageState.returnFlag = false;
                stageState.loopCtl = ShellState::LoopCtl::None;
                stageState.loopCtlLevels = 0;
                try {
                    RedirGuard rguard(cmd->redirects, stageState);
                    if (rguard.ok) rc = fn(stageState);
                    else rc = 1;
                } catch (const SubshellExit& se) {
                    rc = se.code;
                } catch (const std::exception& e) {
                    std::cerr << "ark: " << e.what() << "\n";
                    rc = 1;
                }
            }
            if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
            if (hasNext) {
                if (capReader.joinable()) capReader.join();
                if (capPipe[0] != -1) close(capPipe[0]);
                int nextPipe[2] = {-1, -1};
                if (pipe(nextPipe) == 0) {
                    if (captured.size() <= 32768) {
                        size_t off = 0;
                        while (off < captured.size()) {
                            ssize_t w = write(nextPipe[1], captured.data() + off, captured.size() - off);
                            if (w > 0) off += (size_t)w;
                            else if (w < 0 && errno == EINTR) continue;
                            else break;
                        }
                        close(nextPipe[1]);
                    } else {
                        int wfd = nextPipe[1];
                        feederThreads.emplace_back([wfd, data = std::move(captured)]() {
                            size_t off = 0;
                            while (off < data.size()) {
                                ssize_t w = write(wfd, data.data() + off, data.size() - off);
                                if (w > 0) off += (size_t)w;
                                else if (w < 0 && errno == EINTR) continue;
                                else break;
                            }
                            close(wfd);
                        });
                    }
                    prevReadFd = nextPipe[0];
                }
            }
            return rc & 0xff;
        };

        if (isCompound) {
            spawnRcs[i] = runInProcessStage([&](ShellState& st) {
                return (cmd->kind == NodeKind::Subshell)
                           ? execNode(cmd->children[0].get(), st)
                           : execNodeNoRedir(cmd, st);
            });
            substitutions.closeEndpoints();
            continue;
        }

        // Peel prefix `FOO=bar` env assignments in pipeline stages.
        size_t firstCmdWord = 0;
        std::vector<std::pair<std::string, std::string>> stageEnv;
        while (firstCmdWord < cmd->words.size()) {
            const std::string& w = cmd->words[firstCmdWord];
            size_t eq = w.find('=');
            bool okName = (eq != std::string::npos && eq > 0 && (std::isalpha((unsigned char)w[0]) || w[0] == '_'));
            for (size_t k = 1; okName && k < eq; k++)
                if (!(std::isalnum((unsigned char)w[k]) || w[k] == '_')) okName = false;
            if (!okName) break;
            stageEnv.emplace_back(w.substr(0, eq), expandNoSplit(w.substr(eq + 1), state));
            firstCmdWord++;
        }
        if (firstCmdWord == cmd->words.size()) {
            if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
            spawnRcs[i] = 0;
            continue;
        }

        std::vector<std::string> tempWords(cmd->words.begin() + firstCmdWord, cmd->words.end());
        bool disableGlob = false;
        while (arkcompat::zshEnabled() && !tempWords.empty()) {
            if (tempWords[0] == "noglob") { disableGlob = true; tempWords.erase(tempWords.begin()); continue; }
            if (tempWords[0] == "nocorrect") { tempWords.erase(tempWords.begin()); continue; }
            break;
        }
        {
            std::set<std::string> visited;
            while (!tempWords.empty()) {
                std::string first = tempWords[0];
                auto ait = state.aliases.find(first);
                if (ait == state.aliases.end() || visited.count(first)) break;
                visited.insert(first);
                Lexer alex(ait->second);
                auto toks = alex.tokenize();
                std::vector<std::string> aliasWords;
                bool onlyWords = true;
                for (auto& t : toks) {
                    if (t.kind == TokKind::End) break;
                    if (t.kind == TokKind::Word) aliasWords.push_back(t.text);
                    else { onlyWords = false; break; }
                }
                if (!onlyWords || aliasWords.empty()) break;
                tempWords.erase(tempWords.begin());
                tempWords.insert(tempWords.begin(), aliasWords.begin(), aliasWords.end());
            }
        }
        auto argv = expandWords(tempWords, state, disableGlob, /*allowDeclNoSplit=*/true);
        if (argv.empty()) {
            if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
            spawnRcs[i] = 0;
            continue;
        }

        struct StageEnvGuard {
            ShellState& st;
            struct Saved { std::string name; bool hadVar; std::string oldVar; bool hadEnv; std::string oldEnv; };
            std::vector<Saved> saved;
            StageEnvGuard(ShellState& s, const std::vector<std::pair<std::string, std::string>>& assigns) : st(s) {
                for (const auto& [k, v] : assigns) {
                    Saved sv{k, false, "", false, ""};
                    if (auto it = st.vars.find(k); it != st.vars.end()) { sv.hadVar = true; sv.oldVar = it->second; }
                    if (const char* e = getenv(k.c_str())) { sv.hadEnv = true; sv.oldEnv = e; }
                    saved.push_back(std::move(sv));
                    st.vars[k] = v;
                    ::setenv(k.c_str(), v.c_str(), 1);
                }
            }
            ~StageEnvGuard() {
                for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                    if (it->hadEnv) ::setenv(it->name.c_str(), it->oldEnv.c_str(), 1);
                    else ::unsetenv(it->name.c_str());
                    if (it->hadVar) st.vars[it->name] = it->oldVar;
                    else st.vars.erase(it->name);
                }
            }
        } stageEnvGuard(state, stageEnv);

        if (!state.functions.count(argv[0])) tryAutoloadFunction(argv[0], state);
        if (auto fnIt = state.functions.find(argv[0]); fnIt != state.functions.end()) {
            Node* fnBody = fnIt->second;
            spawnRcs[i] = runInProcessStage([&](ShellState& st) {
                return callFunction(fnBody, argv, st);
            });
            substitutions.closeEndpoints();
            continue;
        }

        auto& reg = builtinRegistry();
        auto bit = state.disabledBuiltins.count(argv[0]) ? reg.end() : reg.find(argv[0]);
        if (bit != reg.end()) {
            auto builtinFn = bit->second;
            spawnRcs[i] = runInProcessStage([&](ShellState& st) {
                return builtinFn(argv, st);
            });
            substitutions.closeEndpoints();
            continue;
        }
        if (arkpwsh::isNativeCmdlet(argv[0])) {
            spawnRcs[i] = runInProcessStage([&](ShellState& st) {
                return arkpwsh::runNativeCmdlet(argv, st);
            });
            substitutions.closeEndpoints();
            continue;
        }
        if (arkcompat::pwshEnabled() && arkpwsh::looksLikeCmdletOrDotNet(argv[0]) &&
            platform::resolveExecutable(argv[0]).empty()) {
            spawnRcs[i] = runInProcessStage([&](ShellState& st) {
                int rc = 127;
                if (arkpwsh::tryRunPwshFallback(argv, st, rc)) return rc;
                reportCommandNotFound(argv[0], ENOENT, false);
                return 127;
            });
            substitutions.closeEndpoints();
            continue;
        }

        // External stage: connect with a real Win32 pipe and spawn asynchronously.
        int pipeFds[2] = {-1, -1};
        if (hasNext && pipe(pipeFds) != 0) {
            perror("ark: pipe");
            if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
            spawnRcs[i] = 1;
            break;
        }

        int launchErr = 0;
        bool redirOk = true;
        pid_t childPid = -1;
        {
            StdioSave stdioSave;
            if (prevReadFd != -1) dup2(prevReadFd, STDIN_FILENO);
            if (hasNext) {
                dup2(pipeFds[1], STDOUT_FILENO);
                if (pipeErr) dup2(pipeFds[1], STDERR_FILENO);
            }
            RedirGuard rguard(cmd->redirects, state);
            redirOk = rguard.ok;
            if (redirOk) {
                childPid = platform::spawnAsync(argv, {}, launchErr);
            }
        }

        if (prevReadFd != -1) { close(prevReadFd); prevReadFd = -1; }
        if (hasNext) { close(pipeFds[1]); prevReadFd = pipeFds[0]; }
        substitutions.closeEndpoints();

        if (!redirOk) {
            spawnRcs[i] = 1;
            pids[i] = -1;
        } else if (childPid < 0) {
            reportCommandNotFound(argv[0], launchErr, /*allowPrompt=*/false);
            spawnRcs[i] = (launchErr == ENOENT) ? 127 : 126;
            pids[i] = -1;
        } else {
            pids[i] = childPid;
            spawnRcs[i] = 0;
        }
    }

    if (prevReadFd != -1) close(prevReadFd);
    substitutions.pipelineConnected();

    int status = 0;
    state.pipestatus.clear();
    for (size_t i = 0; i < pids.size(); i++) {
        int stStatus = 0;
        if (pids[i] == -1) {
            stStatus = spawnRcs[i];
        } else {
            int st = 0;
            waitpidRetry(pids[i], &st, 0);
            stStatus = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
        }
        state.pipestatus.push_back(stStatus);
        if (state.pipefail) { if (stStatus != 0) status = stStatus; }
        else status = stStatus;
    }
    for (auto& t : feederThreads) if (t.joinable()) t.join();
    return status;
}
#endif

static int runFunctionDef(Node* fn, ShellState& state) {
    auto regOne = [&](const std::string& name) {
        state.functions[name] = fn->funcBody.get();
        state.funcDefNodes[name] = fn;
        if (!fn->funcRawBody.empty()) state.funcSources[name] = fn->funcRawBody;
        if (state.zshIndexMode) state.zshFuncs.insert(name);
        else state.zshFuncs.erase(name);
        if (state.fishMode) state.fishFuncs.insert(name);
        else state.fishFuncs.erase(name);
    };
    regOne(fn->funcName);
    for (const auto& extra : fn->extraFuncNames) regOne(extra);
    return 0;
}

static bool g_inReturnTrap = false;
static bool g_inDebugTrap = false;

static int callFunction(Node* body, const std::vector<std::string>& argv, ShellState& state) {
    constexpr size_t kMaxFunctionDepth = 1000;
    if (state.argStack.size() >= kMaxFunctionDepth) {
        std::cerr << argv[0] << ": maximum function recursion depth exceeded\n";
        return 1;
    }
    Node* defNode = (!argv.empty() && state.funcDefNodes.count(argv[0])) ? state.funcDefNodes[argv[0]] : nullptr;
    std::vector<Redirect> noRedirs;
    RedirGuard fnRedirGuard(defNode ? defNode->redirects : noRedirs, state);
    if (!fnRedirGuard.ok) return 1;

    bool prevZshIdx = state.zshIndexMode;
    bool prevFishMode = state.fishMode;
    int prevFishBlock = state.fishBlockEventsDepth;
    std::string prevScriptName = state.scriptName;
    if (!argv.empty() && state.zshFuncs.count(argv[0])) state.zshIndexMode = true;
    if (!argv.empty() && state.fishFuncs.count(argv[0])) state.fishMode = true;
    if (arkcompat::zshEnabled() && !state.shellOpts["nofunction_argzero"] &&
        !argv.empty() && argv[0] != "(anon)") {
        state.scriptName = argv[0];
    }
    std::vector<std::string> params(argv.size() > 1 ? argv.begin() + 1 : argv.end(), argv.end());
    state.argStack.push_back(std::move(params));
    state.funcNameStack.push_back(argv.empty() ? "" : argv[0]);
    state.sourceStack.push_back(prevScriptName);
    state.lineStack.push_back(state.currentLine);
    state.localScopes.emplace_back();
    state.localOptScopes.push_back({false, prevZshIdx, state.pipefail, state.errexit, state.nounset, state.xtrace, {}});

    struct CallFrameGuard {
        ShellState& st;
        bool origZshIdx;
        bool origFishMode;
        int origFishBlock;
        std::string origScriptName;
        ~CallFrameGuard() {
            st.fishBlockEventsDepth = origFishBlock;
            if (!st.localOptScopes.empty()) {
                auto frame = std::move(st.localOptScopes.back());
                st.localOptScopes.pop_back();
                if (frame.active) {
                    st.shellOpts = std::move(frame.shellOpts);
                    st.pipefail = frame.pipefail;
                    st.errexit = frame.errexit;
                    st.nounset = frame.nounset;
                    st.xtrace = frame.xtrace;
                }
            }
            if (!st.localScopes.empty()) {
                for (auto& [name, saved] : st.localScopes.back()) {
                    if (saved.unlocaled) continue;
                    if (saved.existed) st.vars[name] = saved.value;
                    else st.vars.erase(name);
                    if (saved.hadEnv) ::setenv(name.c_str(), saved.envValue.c_str(), 1);
                    else ::unsetenv(name.c_str());
                    if (saved.hadArray) st.arrays[name] = saved.arrayVal;
                    else st.arrays.erase(name);
                    if (saved.hadAssoc) st.assocArrays[name] = saved.assocVal;
                    else st.assocArrays.erase(name);
                    if (saved.wasExported) st.exportedVars.insert(name);
                    else st.exportedVars.erase(name);
                    if (saved.wasReadonly) st.readonlyVars.insert(name);
                    else st.readonlyVars.erase(name);
                    if (saved.wasInteger) st.integerVars.insert(name);
                    else st.integerVars.erase(name);
                    if (saved.wasLower) st.lowerVars.insert(name);
                    else st.lowerVars.erase(name);
                    if (saved.wasUpper) st.upperVars.insert(name);
                    else st.upperVars.erase(name);
                    if (saved.wasUnsetLocal) st.unsetLocalVars.insert(name);
                    else st.unsetLocalVars.erase(name);
                    if (saved.wasEmptyList) st.emptyLists.insert(name);
                    else st.emptyLists.erase(name);
                    if (saved.wasUnique) st.uniqueArrays.insert(name);
                    else st.uniqueArrays.erase(name);
                    if (saved.hadNameref) st.namerefs[name] = saved.namerefVal;
                    else st.namerefs.erase(name);
                    if (name == "PATH" || name == "FPATH" || st.tiedScalars.count(name))
                        syncTiedScalarToArray(name, st);
                    else if (name == "path" || name == "fpath" || st.tiedArrays.count(name))
                        syncTiedArrayToScalar(name, st);
                }
                st.localScopes.pop_back();
            }
            if (!st.argStack.empty()) st.argStack.pop_back();
            if (!st.funcNameStack.empty()) st.funcNameStack.pop_back();
            if (!st.sourceStack.empty()) st.sourceStack.pop_back();
            if (!st.lineStack.empty()) st.lineStack.pop_back();
            st.zshIndexMode = origZshIdx;
            st.fishMode = origFishMode;
            st.scriptName = std::move(origScriptName);
        }
    } frameGuard{state, prevZshIdx, prevFishMode, prevFishBlock, std::move(prevScriptName)};

    int status = execNode(body, state);
    if (state.returnFlag) { status = state.returnStatus; state.returnFlag = false; }
    if (state.traps.count("RETURN") && !g_inReturnTrap) {
        g_inReturnTrap = true;
        int prevSt = state.lastStatus;
        state.lastStatus = status;
        arkhooks::runTrap("RETURN", state);
        state.lastStatus = prevSt;
        g_inReturnTrap = false;
    }
    return status;
}

static bool containsFuncDefNode(Node* n) {
    if (!n) return false;
    if (n->kind == NodeKind::FunctionDef) return true;
    for (auto& c : n->children) if (containsFuncDefNode(c.get())) return true;
    for (auto& cl : n->caseClauses) if (containsFuncDefNode(cl.second.get())) return true;
    return containsFuncDefNode(n->funcBody.get());
}

int execSourceInState(const std::string& source, ShellState& state, bool retainAst) {
    if (source.empty()) return 0;
    static std::vector<std::unique_ptr<Node>> retainedRoots;
    try {
        Lexer lex(source);
        Parser parser(lex.tokenize(), source);
        auto ast = parser.parse();
        Node* root = ast.get();
        if (retainAst && containsFuncDefNode(root)) retainedRoots.push_back(std::move(ast));
        return execNode(root, state);
    } catch (const std::exception& e) {
        std::cerr << "ark: " << e.what() << "\n";
        return 1;
    }
}

static bool tryAutoloadFunction(const std::string& name, ShellState& state) {
    if (!state.autoloadFuncs.count(name)) return false;
    for (const auto& dir : state.fpath) {
        if (dir.empty()) continue;
        std::string full = dir + "/" + name;
        std::ifstream f(full);
        if (!f.is_open()) continue;
        std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        state.autoloadFuncs.erase(name);
        bool prevZshIdx = state.zshIndexMode;
        if (arkcompat::zshEnabled()) state.zshIndexMode = true;
        // Zsh autoload files either define `name() { ... }` or contain the function body directly.
        if (body.find(name + "()") != std::string::npos || body.find("function " + name) != std::string::npos) {
            execSourceInState(body, state, /*retainAst=*/true);
        } else {
            std::string wrapped = name + "() {\n" + body + "\n}\n";
            execSourceInState(wrapped, state, /*retainAst=*/true);
        }
        state.zshIndexMode = prevZshIdx;
        return state.functions.count(name) > 0;
    }
    return false;
}

int callNamedFunction(const std::string& name, const std::vector<std::string>& args, ShellState& state) {
    if (!state.functions.count(name)) tryAutoloadFunction(name, state);
    auto it = state.functions.find(name);
    if (it == state.functions.end()) return 127;
    std::vector<std::string> fullArgv;
    fullArgv.push_back(name);
    fullArgv.insert(fullArgv.end(), args.begin(), args.end());
    return callFunction(it->second, fullArgv, state);
}

int execCommandBypass(const std::vector<std::string>& argv, ShellState& state,
                      bool bypassFunctions, bool onlyBuiltin) {
    if (argv.empty()) return 0;
    auto& reg = builtinRegistry();
    auto bit = reg.find(argv[0]);
    if (bit != reg.end()) return bit->second(argv, state);
    if (onlyBuiltin) {
        std::cerr << "builtin: " << argv[0] << ": not a shell builtin\n";
        return 1;
    }
    if (!bypassFunctions) {
        auto fit = state.functions.find(argv[0]);
        if (fit != state.functions.end()) return callFunction(fit->second, argv, state);
    }
    if (!commandExists(argv[0])) {
        reportCommandNotFound(argv[0], ENOENT, /*allowPrompt=*/false);
        return 127;
    }
    bool interactive = nucapture::isInteractiveCommand(argv[0]);
    return runProgramForBuiltin(argv, state, interactive);
}

struct ParsedAssignment {
    std::string name;
    bool hasSubscript = false;
    std::string subscriptRaw;
    bool append = false;
    bool isArrayLit = false;
    std::string rhsRaw;
};

static bool parseAssignmentWord(const std::string& word, ParsedAssignment& out) {
    if (word.empty()) return false;
    char c0 = word[0];
    if (!(std::isalpha((unsigned char)c0) || c0 == '_')) return false;
    size_t i = 0;
    while (i < word.size() && (std::isalnum((unsigned char)word[i]) || word[i] == '_')) i++;
    if (i == 0 || i >= word.size()) return false;
    out.name = word.substr(0, i);
    out.hasSubscript = false;
    out.append = false;
    out.isArrayLit = false;

    if (word[i] == '[') {
        int depth = 1;
        size_t j = i + 1;
        while (j < word.size() && depth > 0) {
            if (word[j] == '[') depth++;
            else if (word[j] == ']') { depth--; if (depth == 0) break; }
            j++;
        }
        if (depth != 0 || j >= word.size()) return false;
        out.hasSubscript = true;
        out.subscriptRaw = word.substr(i + 1, j - i - 1);
        i = j + 1;
    }
    if (i < word.size() && word[i] == '+') { out.append = true; i++; }
    if (i >= word.size() || word[i] != '=') return false;
    out.rhsRaw = word.substr(i + 1);
    if (!out.rhsRaw.empty() && out.rhsRaw[0] == '\x1c') {
        out.isArrayLit = true;
        out.rhsRaw = out.rhsRaw.substr(1);
    }
    return true;
}

static long long arithMutEval(const std::string& expr, ShellState& state, bool* ok = nullptr);
static int evalDBracket(const std::string& inner, ShellState& state);

static bool applyPureAssignment(const ParsedAssignment& pa, ShellState& state) {
    std::string name = resolveNameref(pa.name, state);
    if (state.readonlyVars.count(name)) {
        std::cerr << "ark: " << name << ": readonly variable\n";
        return false;
    }
    state.unsetLocalVars.erase(name);
    if (pa.isArrayLit) {
        if (state.assocArrays.count(name)) {
            auto pairs = parseAssocLiteral(pa.rhsRaw, state);
            if (!pa.append) state.assocArrays[name].clear();
            for (auto& [k, v] : pairs) state.assocArrays[name][k] = v;
        } else {
            auto sa = parseSparseArrayLiteral(pa.rhsRaw, state);
            if (!pa.append) {
                state.arrays[name] = std::move(sa);
            } else {
                auto& dst = state.arrays[name];
                if (dst.empty() && name == "path") syncTiedScalarToArray("PATH", state);
                if (dst.empty() && name == "fpath" && !state.fpath.empty()) dst = state.fpath;
                if (dst.empty() && state.vars.count(name) && !state.vars[name].empty())
                    dst.push_back(state.vars[name]);
                dst.append(sa);
            }
            syncTiedArrayToScalar(name, state);
            if (state.arrays[name].has(0)) state.vars[name] = state.arrays[name].get(0);
            else if (!state.arrays[name].empty()) state.vars[name] = state.arrays[name].firstVal();
            else state.vars.erase(name);
        }
        arkhooks::notifyVarChange(name, state);
        return true;
    }

    std::string value = expandNoSplit(pa.rhsRaw, state);
    if (state.lowerVars.count(name)) for (char& c : value) c = (char)std::tolower((unsigned char)c);
    if (state.upperVars.count(name)) for (char& c : value) c = (char)std::toupper((unsigned char)c);
    if (state.integerVars.count(name)) {
        value = std::to_string(arithMutEval(value, state));
    }
    if (pa.hasSubscript) {
        if (state.assocArrays.count(name)) {
            std::string key = expandNoSplit(pa.subscriptRaw, state);
            if (pa.append) state.assocArrays[name][key] += value;
            else state.assocArrays[name][key] = value;
        } else {
            long long idx = arithMutEval(expandNoSplit(pa.subscriptRaw, state), state);
            bool existedAsArray = state.arrays.count(name) > 0;
            auto& arr = state.arrays[name];
            // Bash promotes an existing scalar variable to element [0] on first
            // indexed element assignment (e.g. `local buff='x'; buff[1]='y'`).
            if (!existedAsArray && state.vars.count(name)) {
                arr.set(0, state.vars[name]);
            }
            if (state.zshIndexMode) {
                if (idx > 0) idx--;
                else if (idx < 0) idx = arr.maxKey() + 1 + idx;
            } else if (idx < 0) {
                idx = arr.resolveBashIndex(idx);
            }
            if (idx < 0) {
                std::cerr << "ark: " << name << ": bad array subscript\n";
                return false;
            }
            if (pa.append) arr.set(idx, arr.get(idx) + value);
            else arr.set(idx, value);
            syncTiedArrayToScalar(name, state);
            if (idx == 0) state.vars[name] = arr.get(0);
        }
        arkhooks::notifyVarChange(name, state);
        return true;
    }

    if (pa.append) {
        if (state.integerVars.count(name)) {
            long long cur = arithMutEval(getScalarVar(name, state), state);
            long long add = arithMutEval(value, state);
            value = std::to_string(cur + add);
        } else {
            value = getScalarVar(name, state) + value;
            if (state.lowerVars.count(name)) for (char& c : value) c = (char)std::tolower((unsigned char)c);
            if (state.upperVars.count(name)) for (char& c : value) c = (char)std::toupper((unsigned char)c);
        }
    }
    state.arrays.erase(name);
    state.assocArrays.erase(name);
    state.vars[name] = value;
    if (arkcompat::zshEnabled()) {
        if (name == "PROMPT") state.vars["PS1"] = value;
        else if (name == "PS1") state.vars["PROMPT"] = value;
        else if (name == "RPROMPT") state.vars["RPS1"] = value;
        else if (name == "RPS1") state.vars["RPROMPT"] = value;
        else if (name == "PROMPT2") state.vars["PS2"] = value;
        else if (name == "PS2") state.vars["PROMPT2"] = value;
        else if (name == "RPROMPT2") state.vars["RPS2"] = value;
        else if (name == "RPS2") state.vars["RPROMPT2"] = value;
    }
    if (state.optAllexport) state.exportedVars.insert(name);
    if (name == "PATH" || state.exportedVars.count(name) || getenv(name.c_str()))
        ::setenv(name.c_str(), value.c_str(), 1);
    syncTiedScalarToArray(name, state);
    arkhooks::notifyVarChange(name, state);
    return true;
}

// Sentinels the lexer stamps on captured `(( ... ))` / `[[ ... ]]` words (see
// lexer.cpp). Detected as the sole word of a Command node so these constructs
// never go through normal command lookup/expansion.
static const char SENT_ARITH = '\x1e';
static const char SENT_COND  = '\x1d';

int runProgramForBuiltin(const std::vector<std::string>& argv, ShellState& state, bool interactive) {
    if (argv.empty()) return 0;
    bool ownTty = canControlTty(state) && isatty(STDOUT_FILENO);

    // Line-oriented program: capture into the scrollback ring exactly like a
    // normal external command, so its output stays wheel-scrollable afterwards.
    if (!interactive && scrollback::enabled() && state.jobs && ownTty) {
        int st = scrollback::runForeground(argv, *state.jobs);
        if (st >= 0) return st;   // -1 == PTY setup failed; fall through to spawn
    }

    // Interactive TUI (or capture unavailable): hand over a CLEAN terminal -- drop
    // the pinned band so the program owns the whole screen, and silence ark's SGR
    // mouse reporting so it can't collide with the program's. The next prompt's
    // reassertChrome()/init() restores both. Only when WE own the tty.
    if (ownTty) {
        if (interactive) releaseScrollRegionForChild();
        if (scrollback::enabled()) disableMouseReporting();
    }
    std::cout.flush(); fflush(stdout);
#ifdef _WIN32
    int exitStatus = 0;
    int err = platform::spawnWait(argv, {}, exitStatus);
    if (err != 0) return (err == ENOENT) ? 127 : 1;
    return exitStatus;
#else
    std::vector<char*> cargv;
    for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    BlockSigchld guard;
    pid_t pid = fork();                 // ARK_RAW_SPAWN_OK: the sanctioned helper
    if (pid < 0) return 1;
    if (pid == 0) {
        resetChildSignals();
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    int status = 0;
    waitpidRetry(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
}

static int runCommand(Node* cmd, ShellState& state) {
    if (cmd->line > 0) state.currentLine = cmd->line;
    if (state.traps.count("DEBUG") && !g_inDebugTrap) {
        std::string bc;
        for (size_t wi = 0; wi < cmd->words.size(); wi++) {
            if (wi) bc += " ";
            for (char c : cmd->words[wi]) if (c != '\x01' && c != '\x02' && c != SENT_ARITH && c != SENT_COND) bc += c;
        }
        state.bashCommand = bc;
        g_inDebugTrap = true;
        int prevSt = state.lastStatus;
        arkhooks::runTrap("DEBUG", state);
        state.lastStatus = prevSt;
        g_inDebugTrap = false;
    }

    if (!cmd->words.empty() && !cmd->words[0].empty()) {
        char s0 = cmd->words[0][0];
        if (s0 == SENT_ARITH) {
            RedirGuard rguard(cmd->redirects, state);
            if (!rguard.ok) return 1;
            return arithMutEval(cmd->words[0].substr(1), state) != 0 ? 0 : 1;
        }
        if (s0 == SENT_COND) {
            RedirGuard rguard(cmd->redirects, state);
            if (!rguard.ok) return 1;
            return evalDBracket(cmd->words[0].substr(1), state);
        }
    }
    size_t firstCmdWord = 0;
    std::vector<ParsedAssignment> parsedAssigns;
    while (firstCmdWord < cmd->words.size()) {
        ParsedAssignment pa;
        if (!parseAssignmentWord(cmd->words[firstCmdWord], pa)) break;
        parsedAssigns.push_back(std::move(pa));
        firstCmdWord++;
    }

    if (firstCmdWord == cmd->words.size() && (!parsedAssigns.empty() || !cmd->redirects.empty())) {
        RedirGuard rguard(cmd->redirects, state);
        if (!rguard.ok) return 1;
        if (parsedAssigns.empty()) return 0;
        state.hasCmdSubStatus = false;
        state.nounsetTriggered = false;
        int rc = 0;
        for (const auto& pa : parsedAssigns) {
            if (!applyPureAssignment(pa, state)) rc = 1;
        }
        if (state.nounsetTriggered) { state.nounsetTriggered = false; return 1; }
        return rc != 0 ? rc : (state.hasCmdSubStatus ? state.lastCmdSubStatus : 0);
    }

    std::vector<std::pair<std::string, std::string>> assignments;
    for (const auto& pa : parsedAssigns) {
        assignments.emplace_back(pa.name, expandNoSplit(pa.rhsRaw, state));
    }

    std::vector<std::string> tempWords(cmd->words.begin() + firstCmdWord, cmd->words.end());

    // PowerShell assignments (`$env:FOO = "bar"`, `$env:PATH += ";..."`, `$x = 42`)
    if (parsedAssigns.empty() && !tempWords.empty()) {
        int pwshAssignRc = 0;
        if (arkpwsh::tryHandleAssignment(tempWords, state, pwshAssignRc)) {
            if (!cmd->redirects.empty()) {
                RedirGuard rguard(cmd->redirects, state);
                if (!rguard.ok) return 1;
            }
            return pwshAssignRc;
        }
    }

    // Zsh precommand modifiers: `noglob` and `nocorrect` (may be chained).
    bool disableGlob = false, disableCorrect = false;
    while (arkcompat::zshEnabled() && !tempWords.empty()) {
        if (tempWords[0] == "noglob") { disableGlob = true; tempWords.erase(tempWords.begin()); continue; }
        if (tempWords[0] == "nocorrect") { disableCorrect = true; tempWords.erase(tempWords.begin()); continue; }
        break;
    }

    bool expandAliasesOn = !(state.shellOpts.count("expandaliases") && !state.shellOpts.at("expandaliases"));
    if (expandAliasesOn) {
        std::set<std::string> visited;
        while (!tempWords.empty()) {
            std::string first = tempWords[0];
            auto ait = state.aliases.find(first);
            if (ait == state.aliases.end() || visited.count(first)) break;
            visited.insert(first);
            Lexer alex(ait->second);
            auto toks = alex.tokenize();
            std::vector<std::string> aliasWords;
            bool onlyWords = true;
            for (auto& t : toks) {
                if (t.kind == TokKind::End) break;
                if (t.kind == TokKind::Word) aliasWords.push_back(t.text);
                else { onlyWords = false; break; }
            }
            if (!onlyWords || aliasWords.empty()) break;
            tempWords.erase(tempWords.begin());
            tempWords.insert(tempWords.begin(), aliasWords.begin(), aliasWords.end());
            while (arkcompat::zshEnabled() && !tempWords.empty()) {
                if (tempWords[0] == "noglob") { disableGlob = true; tempWords.erase(tempWords.begin()); continue; }
                if (tempWords[0] == "nocorrect") { disableCorrect = true; tempWords.erase(tempWords.begin()); continue; }
                break;
            }
        }
        if (arkcompat::zshEnabled() && !state.globalAliases.empty()) {
            std::vector<std::string> expandedG;
            for (size_t wi = 0; wi < tempWords.size(); wi++) {
                auto git = state.globalAliases.find(tempWords[wi]);
                if (wi > 0 && git != state.globalAliases.end()) {
                    Lexer glex(git->second);
                    bool onlyW = true;
                    std::vector<std::string> gw;
                    for (auto& t : glex.tokenize()) {
                        if (t.kind == TokKind::End) break;
                        if (t.kind == TokKind::Word) gw.push_back(t.text);
                        else { onlyW = false; break; }
                    }
                    if (onlyW && !gw.empty()) {
                        expandedG.insert(expandedG.end(), gw.begin(), gw.end());
                        continue;
                    }
                }
                expandedG.push_back(tempWords[wi]);
            }
            tempWords = std::move(expandedG);
        }
    }

    // Expand command words BEFORE prefix env assignments mutate state.vars/environ
    // (POSIX: `FOO=old; FOO=new echo "$FOO"` prints `old`, while `FOO=new env` sees `new`).
    state.nounsetTriggered = false;
    auto argv = expandWords(tempWords, state, disableGlob, /*allowDeclNoSplit=*/true);
    if (state.nounsetTriggered) { state.nounsetTriggered = false; return 1; }
    if (argv.empty()) {
        if (!cmd->redirects.empty()) {
            RedirGuard rguard(cmd->redirects, state);
            if (!rguard.ok) return 1;
        }
        return 0;
    }
    state.lastArg = argv.back();

    // Apply prefix assignments strictly for this command's duration, tracking
    // state.vars and environ independently and unwinding in reverse order.
    struct EnvRestore {
        ShellState& st;
        struct Entry { std::string name; bool hadVar; std::string oldVar; bool hadEnv; std::string oldEnv; };
        std::vector<Entry> entries;
        EnvRestore(ShellState& s, const std::vector<std::pair<std::string, std::string>>& assigns) : st(s) {
            for (const auto& [name, value] : assigns) {
                Entry e{name, false, "", false, ""};
                if (auto vit = st.vars.find(name); vit != st.vars.end()) { e.hadVar = true; e.oldVar = vit->second; }
                if (const char* prev = getenv(name.c_str())) { e.hadEnv = true; e.oldEnv = prev; }
                entries.push_back(std::move(e));
                st.vars[name] = value;
                ::setenv(name.c_str(), value.c_str(), 1);
            }
        }
        ~EnvRestore() {
            for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
                if (it->hadEnv) ::setenv(it->name.c_str(), it->oldEnv.c_str(), 1);
                else ::unsetenv(it->name.c_str());
                if (it->hadVar) st.vars[it->name] = it->oldVar;
                else st.vars.erase(it->name);
            }
        }
    } envRestore(state, assignments);

    if (state.xtrace) {
        std::cerr << "+";
        for (const auto& a : argv) std::cerr << " " << a;
        std::cerr << "\n";
    }

    if (!state.functions.count(argv[0])) tryAutoloadFunction(argv[0], state);
    auto fnIt = state.functions.find(argv[0]);
    if (fnIt != state.functions.end()) {
        RedirGuard rguard(cmd->redirects, state);
        if (!rguard.ok) return 1;
        return callFunction(fnIt->second, argv, state);
    }

    auto& reg = builtinRegistry();
    auto it = state.disabledBuiltins.count(argv[0]) ? reg.end() : reg.find(argv[0]);

    // Zsh suffix aliases (`alias -s ext=handler`): tokenize multi-word handlers and check functions too.
    if (arkcompat::zshEnabled() && it == reg.end() && !state.suffixAliases.empty() &&
        !commandExists(argv[0])) {
        size_t dot = argv[0].rfind('.');
        size_t sl = argv[0].find_last_of("/\\");
        if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) {
            std::string ext = argv[0].substr(dot + 1);
            auto sit = state.suffixAliases.find(ext);
            if (sit != state.suffixAliases.end()) {
                Lexer slex(sit->second);
                std::vector<std::string> hwords;
                for (const auto& t : slex.tokenize()) {
                    if (t.kind == TokKind::End) break;
                    if (t.kind == TokKind::Word) hwords.push_back(expandNoSplit(t.text, state));
                }
                if (!hwords.empty()) {
                    argv.insert(argv.begin(), hwords.begin(), hwords.end());
                    if (!state.functions.count(argv[0])) tryAutoloadFunction(argv[0], state);
                    if (auto sfn = state.functions.find(argv[0]); sfn != state.functions.end()) {
                        RedirGuard rguard(cmd->redirects, state);
                        if (!rguard.ok) return 1;
                        return callFunction(sfn->second, argv, state);
                    }
                    it = state.disabledBuiltins.count(argv[0]) ? reg.end() : reg.find(argv[0]);
                }
            }
        }
    }

    bool autoCdOff = getenv("ARK_AUTOCD") && std::string(getenv("ARK_AUTOCD")) == "0"; // config toggle
    if (!autoCdOff && it == reg.end() && argv.size() == 1 && cmd->redirects.empty()) {
        struct stat st;
        if (stat(argv[0].c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            return reg.at("cd")({"cd", argv[0]}, state);
        }
    }

    if (it != reg.end()) {
        if (argv[0] == "exec" && argv.size() == 1 && !cmd->redirects.empty()) {
            // Permanent shell-level redirects (`exec 3>file`, `exec {fd}< <(cmd)`, `exec {fd}<&-`).
            std::cout.flush(); fflush(stdout);
            std::cerr.flush(); fflush(stderr);
            if (!applyRedirectsInChild(cmd->redirects, state)) return 1;
            ProcessSubstitutionScope::detachActiveChildren();
            return 0;
        }
        RedirGuard rguard(cmd->redirects, state);
        if (!rguard.ok) return 1;
        return it->second(argv, state);
    }

    // Native PowerShell cmdlets (`Get-ChildItem`, `Write-Output`, `Select-String`, `Test-Path`, etc.)
    if (arkpwsh::isNativeCmdlet(argv[0])) {
        RedirGuard rguard(cmd->redirects, state);
        if (!rguard.ok) return 1;
        return arkpwsh::runNativeCmdlet(argv, state);
    }

    const std::string beforeFixups = argv[0];
    if (!disableCorrect) maybeAutocorrect(argv, state); // ARK_AUTOCORRECT=1: fix a typo'd command before spawning
    maybeAutoPath(argv);    // ARK_AUTO_PATH=1: resolve a non-$PATH program via the file index

    if (argv[0] != beforeFixups) {
        auto fnIt2 = state.functions.find(argv[0]);
        if (fnIt2 != state.functions.end()) {
            RedirGuard rguard(cmd->redirects, state);
            if (!rguard.ok) return 1;
            return callFunction(fnIt2->second, argv, state);
        }
        auto it2 = state.disabledBuiltins.count(argv[0]) ? reg.end() : reg.find(argv[0]);
        if (it2 != reg.end()) {
            RedirGuard rguard(cmd->redirects, state);
            if (!rguard.ok) return 1;
            return it2->second(argv, state);
        }
    }

    // Owned scrollback (ARK_SCROLLBACK=1): run a plain foreground external
    // command on a session-owned PTY so its output is captured into the
    // persistent scrollback ring (wheel up to scroll back after it finishes).
    // Skipped for redirects (they need the posix_spawn file-actions path), when
    // ark doesn't own the tty, for missing commands (so command-not-found
    // suggestions still fire), and for interactive/TUI programs (real job
    // control / Ctrl-Z). Falls through to the normal spawn on PTY failure.
    // Log every gate condition by value. When a command's output "disappears on
    // scroll" it is because it skipped this captured path and never entered the
    // ring -- and this readout says exactly WHICH condition sent it down the
    // normal path, so nobody has to bisect the five clauses by hand again.
    bool jobCtl = canControlTty(state);
    bool ownTtyOut = jobCtl && isatty(STDOUT_FILENO);
    // Allow plain 2>&1 / >&2 fd-dups through the PTY capture path too (a PTY
    // already merges stdout & stderr onto the same slave tty).
    bool redirsSafeForPty = true;
    for (const auto& rd : cmd->redirects) {
        bool isDupStderrToStdout = (rd.kind == Redirect::Kind::DupFd && rd.fd == 2 && rd.dupFd == 1);
        bool isDupStdoutToStderr = (rd.kind == Redirect::Kind::DupFd && rd.fd == 1 && rd.dupFd == 2);
        if (!isDupStderrToStdout && !isDupStdoutToStderr) { redirsSafeForPty = false; break; }
    }
    // Interpreters & subshells (python3, node, bash, sh) are only interactive
    // when invoked with no script arguments (as REPLs). Non-interactive script
    // invocations like `python3 build.py` or `bash build.sh` capture cleanly!
    auto isInteractiveInvocation = [&]() -> bool {
        if (!nucapture::isInteractiveCommand(argv[0])) return false;
        if (argv.size() <= 1) return true;
        std::string b = argv[0];
        auto sl = b.find_last_of("/\\");
        if (sl != std::string::npos) b = b.substr(sl + 1);
#ifdef _WIN32
        for (char& c : b) c = (char)std::tolower((unsigned char)c);
        if (b.size() > 4 && b.compare(b.size() - 4, 4, ".exe") == 0) b.resize(b.size() - 4);
#endif
        if (b == "ping") return false;
        if (b == "cmd") {
            for (size_t i = 1; i < argv.size(); i++) {
                std::string lo = argv[i];
                for (char& ch : lo) ch = (char)std::tolower((unsigned char)ch);
                if (lo == "/c") return false;
            }
            return true;
        }
        if (b == "powershell" || b == "pwsh") {
            for (size_t i = 1; i < argv.size(); i++) {
                std::string lo = argv[i];
                for (char& ch : lo) ch = (char)std::tolower((unsigned char)ch);
                if (lo == "-c" || lo == "-command" || lo == "-f" || lo == "-file" || lo == "-encodedcommand")
                    return false;
            }
            return true;
        }
        if (b == "python" || b == "python3" || b == "node" || b == "deno" || b == "bun" ||
            b == "bash" || b == "sh" || b == "zsh" || b == "fish") {
            for (size_t i = 1; i < argv.size(); i++) {
                if (argv[i] == "-i" || argv[i] == "--interactive") return true;
            }
            return false;
        }
        return true;
    };
    bool isInteractInv = isInteractiveInvocation();
    {
        bool gEnabled  = scrollback::enabled();
        bool gNoRedir  = redirsSafeForPty;
        bool gOwnTty   = ownTtyOut;
        bool gExists   = commandExists(argv[0]);
        bool gInteract = isInteractInv;
        arkScrollDebug("CAPTURE GATE  cmd='%s'  enabled=%d noredir=%d owntty=%d exists=%d interactive=%d",
                       argv[0].c_str(), (int)gEnabled, (int)gNoRedir, (int)gOwnTty, (int)gExists, (int)gInteract);
    }
    bool skipWinConpty = false;
#ifdef _WIN32
    {
        // Windows package managers (winget/scoop/choco) launch UAC/MSI/EXE
        // installers and drive native console spinners directly; running them
        // on the real console (with Ark's scroll region kept pinned) avoids
        // ConPTY's screen clear and win32-input-mode leakage while keeping
        // Ark's chrome visible.
        std::string b = argv[0];
        auto sl = b.find_last_of("/\\");
        if (sl != std::string::npos) b = b.substr(sl + 1);
        for (char& c : b) c = (char)std::tolower((unsigned char)c);
        if (b.size() > 4 && b.compare(b.size() - 4, 4, ".exe") == 0) b.resize(b.size() - 4);
        if (b == "winget" || b == "scoop" || b == "choco") skipWinConpty = true;
    }
#endif
    if (!skipWinConpty && scrollback::enabled() && state.jobs && redirsSafeForPty
        && ownTtyOut
        && commandExists(argv[0])
        && !isInteractInv) {
        std::cout.flush(); fflush(stdout);
        arkScrollDebug("CAPTURED PATH  cmd='%s' -> runForeground (region kept, bars pinned)", argv[0].c_str());
        int st = scrollback::runForeground(argv, *state.jobs);
        if (st >= 0) return st;
        arkScrollDebug("CAPTURED PATH  cmd='%s' -> runForeground FAILED (-1), falling through to normal path", argv[0].c_str());
    }

    // Overlay compositor (ARK_OVERLAY=1, experimental): run the command through
    // ark's own PTY so its output can be mirrored into the pinned "deadzone" AND
    // captured for ark's own scrollback. Only for a plain foreground command with
    // no redirects (those still need the posix_spawn file-actions path); a PTY
    // setup failure returns -1 and falls through to the normal spawn below.
    if (overlay::enabled() && cmd->redirects.empty() && ownTtyOut) {
        std::cout.flush();
        fflush(stdout);
        int st = overlay::run(argv, environ);
        if (st >= 0) return st;
    }

    // Nu-mode structured auto-format (ARK_NU_MODE=1): run a plain foreground
    // external command through a PTY and, if its whole output is a JSON document,
    // render it as a nu table; otherwise stream it through unchanged. Skipped for
    // redirects/pipes (output isn't terminal-bound), non-terminals, when ark
    // doesn't own the tty (a `cmd &` wrapper), for known interactive/TUI tools
    // (they keep the normal path + real job control), and for commands that don't
    // exist (so the command-not-found path below still gives its suggestions).
    if (nucapture::enabled() && cmd->redirects.empty() && ownTtyOut
        && !nucapture::isInteractiveCommand(argv[0]) && commandExists(argv[0])) {
        std::cout.flush();
        fflush(stdout);
        int st = nucapture::run(argv, environ);
        if (st >= 0) return st;
    }

#ifdef _WIN32
    bool interactive = nucapture::needsFullScreenDirectly(argv.empty() ? "" : argv[0]);
    const char* chromeEnv = getenv("ARK_CHROME");
    bool chromeOn = !(chromeEnv && std::string(chromeEnv) == "0");
    bool keepPinned = chromeOn && !interactive;
    if (!keepPinned && ownTtyOut && commandExists(argv[0]))
        releaseScrollRegionForChild();
    if (scrollback::enabled() && ownTtyOut) {
        disableMouseReporting();
        scrollback::markLiveUncaptured();
    }

    std::cout.flush();
    std::cerr.flush();
    fflush(stdout);
    fflush(stderr);

    int launchErr = 0;
    pid_t pid = -1;
    bool redirOk = true;
    {
        RedirGuard rguard(cmd->redirects, state);
        redirOk = rguard.ok;
        if (redirOk) {
            pid = platform::spawnAsync(argv, {}, launchErr);
        }
    }
    if (!redirOk) return 1;
    if (pid < 0) {
        if (launchErr == ENOENT) {
            int pwshRc = 0;
            {
                RedirGuard psRedir(cmd->redirects, state);
                if (psRedir.ok && arkpwsh::tryRunPwshFallback(argv, state, pwshRc))
                    return pwshRc;
            }
            if (arkhooks::runCommandNotFound(argv[0], argv, state))
                return 0;
        }
        {
            RedirGuard errRedir(cmd->redirects, state);
            reportCommandNotFound(argv[0], launchErr, /*allowPrompt=*/cmd->redirects.empty() && state.inInteractive && state.subshellDepth == 0);
        }
        return (launchErr == ENOENT) ? 127 : 126;
    }

    int status = 0;
    waitpidRetry(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (sig == SIGINT || sig == SIGQUIT) { std::cout << "\n"; std::cout.flush(); }
        return 128 + sig;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#else
    std::vector<char*> cargv;
    for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    std::vector<int> heredocFds; // parent-side here-doc temp fds, closed after spawn
    applyRedirectsFileActions(cmd->redirects, actions, state, heredocFds);

    // Give a top-level foreground command its own process group and hand off
    // the controlling terminal to it when job control is active (subshells and
    // command substitutions keep their existing process group and never touch
    // tcsetpgrp). Always reset default signals and unblock SIGCHLD (blocked by
    // BlockSigchld below) via POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK.
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t defaultSigs = foregroundDefaultSignals();
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    posix_spawnattr_setsigdefault(&attr, &defaultSigs);
    posix_spawnattr_setsigmask(&attr, &emptyMask);
    short spawnFlags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
    if (jobCtl) {
        posix_spawnattr_setpgroup(&attr, 0);
        spawnFlags |= POSIX_SPAWN_SETPGROUP;
    }
    posix_spawnattr_setflags(&attr, spawnFlags);

    // Hand the child the full screen (drop ark's pinned-bar scroll region) so a
    // pager/editor/TUI -- man, less, vim, top, lazygit -- isn't trapped in the
    // 2..N-1 band and renders correctly. Only when WE currently own the terminal
    // (a `cmd &` background wrapper must not touch the real foreground's screen).
    // reassertChrome() at the next command boundary re-establishes the region.
    // ...but ONLY when there's actually something to exec. Releasing ERASES the
    // pinned bottom bar (see releaseScrollRegionForChild) on the assumption a
    // child is about to take the screen. For a command that doesn't exist, no
    // child ever runs -- yet the bar was wiped anyway, so a typo made the stats
    // bar blink out and back, and an install offer sat at its `[y/N]` prompt
    // with the bar missing for as long as it waited. Checking first costs one
    // PATH lookup that posix_spawnp would do regardless.
    bool interactive = nucapture::needsFullScreenDirectly(argv.empty() ? "" : argv[0]);
    arkScrollDebug("NORMAL PATH  cmd='%s'  redirects=%d  interactive=%d  owntty=%d",
                   argv.empty() ? "?" : argv[0].c_str(), (int)!cmd->redirects.empty(),
                   (int)interactive, (int)ownTtyOut);
    // Drop the pinned-bar scroll region ONLY for a genuine full-screen program
    // (vim/less/man/top -- the interactive set), which needs the whole screen. A
    // LINE-ORIENTED command (a plain command, a pipe stage like `seq | cat`, a
    // redirect) must KEEP the region so its output scrolls inside the band and
    // the pinned bars stay put -- dropping it for every command was the leak
    // ("sometimes Ghostty takes over"). This is gated on CHROME being on, NOT on
    // scrollback: the bars are painted (and their region reserved) by chrome
    // whether or not the owned-scrollback ring is active, so both need the same
    // protection. When chrome is off there's no region to preserve, so the
    // original always-release path stands.
    const char* chromeEnv = getenv("ARK_CHROME");
    bool chromeOn = !(chromeEnv && std::string(chromeEnv) == "0");
    bool keepPinned = chromeOn && !interactive;
    if (!keepPinned && ownTtyOut && commandExists(argv[0]))
        releaseScrollRegionForChild();

    // Silence ark's scroll-back mouse reporting for the child's lifetime (the
    // next prompt re-enables it). Without this, moving/clicking the mouse while a
    // foreground command runs emits "<b;x;yM" SGR reports that leak as raw text
    // and into the child's stdin -- same fix as scrollback::relay does for the
    // captured path. Only when WE own the tty (not a `cmd &` background wrapper).
    if (scrollback::enabled() && ownTtyOut) {
        disableMouseReporting();
        scrollback::markLiveUncaptured();
    }

    // Flush buffered stdout/stderr before spawning an external child so piped
    // builtin output always precedes external command output in exact order.
    std::cout.flush();
    std::cerr.flush();
    fflush(stdout);
    fflush(stderr);

    // Same SIGCHLD race as above, guarded the same way.
    BlockSigchld guard;
    pid_t pid;
    int rc = posix_spawnp(&pid, cargv[0], &actions, &attr, cargv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    for (int fd : heredocFds) close(fd); // parent-side here-doc temp fds
    if (rc != 0) {
        if (!cmd->redirects.empty() && commandExists(argv[0])) {
            std::cerr << "ark: " << argv[0] << ": cannot apply redirect: " << std::strerror(rc) << "\n";
            return 1;
        }
        if (rc == ENOENT) {
            int pwshRc = 0;
            {
                RedirGuard psRedir(cmd->redirects, state);
                if (psRedir.ok && arkpwsh::tryRunPwshFallback(argv, state, pwshRc))
                    return pwshRc;
            }
            if (arkhooks::runCommandNotFound(argv[0], argv, state))
                return 0;
        }
        {
            RedirGuard errRedir(cmd->redirects, state);
            reportCommandNotFound(argv[0], rc, /*allowPrompt=*/cmd->redirects.empty() && state.inInteractive && state.subshellDepth == 0);
        }
        return (rc == ENOENT) ? 127 : 126;
    }

    pid_t shellPgid = getpgrp();
    // Only hand the terminal to the child if THIS top-level interactive shell
    // owns it right now (never inside subshells / command substitutions /
    // background wrappers).
    bool isForeground = jobCtl;
    if (isForeground) tcsetpgrp(STDIN_FILENO, pid); // pid doubles as the job's pgid
    int status = 0;
    waitpidRetry(pid, &status, isForeground ? WUNTRACED : 0); // WUNTRACED: notice Ctrl-Z/SIGTSTP
                                                              // (a stop), not just an exit
    if (isForeground) tcsetpgrp(STDIN_FILENO, shellPgid);

    if (WIFSTOPPED(status)) {
        int jobId = 0;
        if (state.jobs) {
            jobId = state.jobs->add(pid, {pid}, buildCmdline(cmd));
            Job* j = state.jobs->find(jobId);
            if (j) j->state = Job::State::Stopped; // JobTable::add() defaults
                                                     // to Running; correct it
                                                     // immediately since this
                                                     // job is already stopped
        }
        std::cerr << "\n[" << jobId << "]+  Stopped                 " << argv[0] << "\n";
        return 128 + WSTOPSIG(status); // matches the 128+signal convention
                                        // used elsewhere for signal-based
                                        // termination status
    }
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        // Ctrl-C (SIGINT) / Ctrl-\ (SIGQUIT) leave the cursor mid-line, right
        // after the terminal's echoed ^C / ^\ (no newline follows it). Drop to a
        // fresh line so the next prompt -- or a program run right after -- doesn't
        // collide with it (the "^Csudo:" overlap). Matches bash, and mirrors the
        // leading '\n' the Ctrl-Z (WIFSTOPPED) branch above already emits.
        if (sig == SIGINT || sig == SIGQUIT) { std::cout << "\n"; std::cout.flush(); }
        return 128 + sig; // standard 128+signal termination status
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
}

static bool globMatch(const std::string& pattern, const std::string& text, bool icase = false) {
    if (icase) return zshGlobMatch("(#i)" + pattern, text);
    return zshGlobMatch(pattern, text);
}

static int g_condDepth = 0;

struct CondDepthGuard {
    CondDepthGuard() { g_condDepth++; }
    ~CondDepthGuard() { g_condDepth--; }
};

static int runIf(Node* ifn, ShellState& state) {
    int cond = 0;
    {
        CondDepthGuard cg;
        cond = execNode(ifn->children[0].get(), state);
    }
    if (cond == 0) return execNode(ifn->children[1].get(), state);
    if (ifn->children.size() > 2) return execNode(ifn->children[2].get(), state);
    return 0;
}

// Handles break/continue after a loop-body execution. Returns true if the
// enclosing loop should STOP (a break that targets this level, or a
// break/continue targeting an OUTER level -- which we let propagate by
// leaving loopCtl set and decrementing the level). Sets `doContinue` when
// this iteration should just advance to the next.
static bool consumeLoopCtl(ShellState& state, bool& stopLoop) {
    stopLoop = false;
    if (state.loopCtl == ShellState::LoopCtl::None) return false;
    if (state.loopCtlLevels > 1) {
        // Targets an outer loop: consume one level here and propagate up by
        // stopping this loop with loopCtl still set.
        state.loopCtlLevels--;
        stopLoop = true;
        return true;
    }
    // Targets THIS loop.
    bool wasBreak = state.loopCtl == ShellState::LoopCtl::Break;
    state.loopCtl = ShellState::LoopCtl::None;
    state.loopCtlLevels = 0;
    stopLoop = wasBreak;      // break stops the loop; continue does not
    return true;              // handled (caller checks stopLoop / else continues)
}

static int runWhile(Node* wn, ShellState& state) {
    int status = 0;
    bool isUntil = (wn->kind == NodeKind::Until);
    state.loopDepth++;
    struct DepthGuard { int& d; ~DepthGuard() { d--; } } dg{state.loopDepth};
    for (;;) {
        int condRc = 0;
        {
            CondDepthGuard cg;
            condRc = execNode(wn->children[0].get(), state);
        }
        if (state.returnFlag) break;
        bool stopLoop = false;
        if (consumeLoopCtl(state, stopLoop)) {
            if (stopLoop) break;
            continue;
        }
        bool go = isUntil ? (condRc != 0) : (condRc == 0);
        if (!go) break;
        status = execNode(wn->children[1].get(), state);
        if (state.returnFlag) break;
        if (consumeLoopCtl(state, stopLoop) && stopLoop) break;
    }
    if (state.loopDepth == 1) { state.loopCtl = ShellState::LoopCtl::None; state.loopCtlLevels = 0; }
    return status;
}

static int runSelect(Node* sn, ShellState& state) {
    int status = 0;
    auto items = expandWords(sn->forWords, state);
    if (items.empty()) return 0;
    state.loopDepth++;
    struct DepthGuard { int& d; ~DepthGuard() { d--; } } dg{state.loopDepth};
    std::string ps3 = getScalarVar("PS3", state);
    if (ps3.empty()) ps3 = "#? ";
    for (;;) {
        for (size_t i = 0; i < items.size(); i++)
            std::cerr << (i + 1) << ") " << items[i] << "\n";
        std::cerr << ps3 << std::flush;
        std::string line;
        for (;;) {
            char c;
            ssize_t n = ::read(STDIN_FILENO, &c, 1);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { if (line.empty()) goto done_select; break; }
            if (c == '\n') break;
            line += c;
        }
        state.vars["REPLY"] = line;
        long choice = std::strtol(line.c_str(), nullptr, 10);
        if (choice >= 1 && (size_t)choice <= items.size())
            state.vars[sn->forVar] = items[(size_t)choice - 1];
        else
            state.vars[sn->forVar] = "";
        status = execNode(sn->children[0].get(), state);
        if (state.returnFlag) break;
        bool stopLoop;
        if (consumeLoopCtl(state, stopLoop) && stopLoop) break;
    }
done_select:
    if (state.loopDepth == 1) { state.loopCtl = ShellState::LoopCtl::None; state.loopCtlLevels = 0; }
    return status;
}

static int runFor(Node* fn, ShellState& state) {
    int status = 0;
    state.loopDepth++;
    struct DepthGuard { int& d; ~DepthGuard() { d--; } } dg{state.loopDepth};

    // C-style loop: `for (( init; cond; step ))`. Marked by forVar == "\x1e"; the
    // three arithmetic clauses live in forWords. An empty condition means "true"
    // (an infinite loop, e.g. `for ((;;))`). Clauses run through the mutable
    // arithmetic evaluator so `i++` and `i=0` take effect on shell variables.
    if (fn->forVar == std::string(1, SENT_ARITH)) {
        const std::string& init = fn->forWords.size() > 0 ? fn->forWords[0] : "";
        const std::string& cond = fn->forWords.size() > 1 ? fn->forWords[1] : "";
        const std::string& step = fn->forWords.size() > 2 ? fn->forWords[2] : "";
        if (!init.empty()) arithMutEval(init, state);
        for (;;) {
            if (!cond.empty() && arithMutEval(cond, state) == 0) break;
            status = execNode(fn->children[0].get(), state);
            if (state.returnFlag) break;
            bool stopLoop;
            if (consumeLoopCtl(state, stopLoop) && stopLoop) break;
            if (!step.empty()) arithMutEval(step, state);
        }
        if (state.loopDepth == 1) { state.loopCtl = ShellState::LoopCtl::None; state.loopCtlLevels = 0; }
        return status;
    }

    // Expand the word list with FULL expansion (glob + split), so
    // `for f in *.txt` iterates once per matching file, and `for w in $LIST`
    // iterates over the split words -- not the raw single word.
    auto items = expandWords(fn->forWords, state);
    std::vector<std::string> varNames;
    varNames.push_back(resolveNameref(fn->forVar, state));
    for (const auto& ev : fn->extraForVars) varNames.push_back(resolveNameref(ev, state));
    size_t step = varNames.size();
    for (size_t idx = 0; idx < items.size(); idx += step) {
        for (size_t vi = 0; vi < step; vi++) {
            const std::string& varName = varNames[vi];
            if (state.readonlyVars.count(varName)) {
                std::cerr << "ark: " << varName << ": readonly variable\n";
                return 1;
            }
            std::string val = (idx + vi < items.size()) ? items[idx + vi] : "";
            state.arrays.erase(varName);
            state.assocArrays.erase(varName);
            state.vars[varName] = val;
            if (varName == "PATH" || state.exportedVars.count(varName) || getenv(varName.c_str()))
                ::setenv(varName.c_str(), val.c_str(), 1);
            syncTiedScalarToArray(varName, state);
        }
        status = execNode(fn->children[0].get(), state);
        if (state.returnFlag) break; // `return` inside the loop body
        bool stopLoop;
        if (consumeLoopCtl(state, stopLoop) && stopLoop) break;
    }
    // A `break N`/`continue N` that targeted more levels than actually exist
    // leaves loopCtl set as it propagates up; at the OUTERMOST loop (depth 1,
    // DepthGuard hasn't decremented yet) clear it, or it would poison every
    // statement after the loop (runList stops on any non-None loopCtl).
    if (state.loopDepth == 1) { state.loopCtl = ShellState::LoopCtl::None; state.loopCtlLevels = 0; }
    return status;
}

static int runCase(Node* cn, ShellState& state) {
    std::string word = expandNoSplit(cn->caseWord, state);
    int rc = 0;
    bool fallingThrough = false;
    for (size_t ci = 0; ci < cn->caseClauses.size(); ci++) {
        auto& clause = cn->caseClauses[ci];
        bool matched = fallingThrough;
        if (!matched) {
            const std::string& pat = clause.first;
            // Split alternatives on unquoted '|' and escape glob metachars inside quoted spans.
            auto expandCaseAlt = [&](const std::string& rawAlt) -> std::string {
                std::string exp = expandWordMut(rawAlt, state);
                std::string out;
                bool inDq = false, inSq = false;
                for (size_t i = 0; i < exp.size(); i++) {
                    char c = exp[i];
                    bool escLit = false;
                    if (c == '\x10' && i + 1 < exp.size()) {
                        c = (char)((unsigned char)exp[++i] - 0x40);
                        escLit = true;
                    }
                    if (!escLit) {
                        if (c == '\x01' && !inSq) { inDq = !inDq; continue; }
                        if (c == '\x02') { if (!inDq) inSq = !inSq; continue; }
                    }
                    if ((inDq || inSq) && (c == '*' || c == '?' || c == '[' || c == ']' || c == '\\' ||
                                           (arkcompat::zshEnabled() && (c == '(' || c == ')' || c == '|' || c == '<' || c == '>')))) {
                        out += '\\';
                    }
                    out += c;
                }
                return out;
            };
            size_t start = 0;
            bool inDq = false, inSq = false;
            int parenDepth = 0;
            for (size_t k = 0; k <= pat.size(); k++) {
                if (k < pat.size()) {
                    if (pat[k] == '\x01' && !inSq) { inDq = !inDq; continue; }
                    if (pat[k] == '\x02') { if (!inDq) inSq = !inSq; continue; }
                    if (!inDq && !inSq) {
                        if (pat[k] == '(') { parenDepth++; continue; }
                        if (pat[k] == ')' && parenDepth > 0) { parenDepth--; continue; }
                    }
                    if (inDq || inSq || parenDepth > 0 || pat[k] != '|') continue;
                }
                std::string alt = pat.substr(start, k - start);
                if (globMatch(expandCaseAlt(alt), word)) { matched = true; break; }
                start = k + 1;
            }
        }
        if (matched) {
            rc = execNode(clause.second.get(), state);
            CaseTerm term = ci < cn->caseTerms.size() ? cn->caseTerms[ci] : CaseTerm::Break;
            if (term == CaseTerm::Break) return rc;
            fallingThrough = (term == CaseTerm::Fallthrough);
        }
    }
    return rc;
}

// ── Mutable 64-bit integer arithmetic evaluator: powers `(( ... ))`, `$(( ... ))`, `for ((;;))` ──
namespace {
struct ArithMut {
    const std::string& s;
    size_t pos = 0;
    ShellState& st;
    bool ok = true;
    bool eval = true;
    int depth = 0;
    ArithMut(const std::string& str, ShellState& state, int d = 0) : s(str), st(state), depth(d) {}

    struct Target {
        std::string name;
        bool hasSub = false;
        std::string subRaw;
    };

    void skipSpace() { while (pos < s.size() && std::isspace((unsigned char)s[pos])) pos++; }

    long long parseNumberLiteral(const std::string& str, size_t& p) {
        size_t j = p;
        size_t dEnd = j;
        while (dEnd < str.size() && std::isdigit((unsigned char)str[dEnd])) dEnd++;
        if (dEnd > j && dEnd < str.size() && str[dEnd] == '#') {
            long long base = std::strtoll(str.substr(j, dEnd - j).c_str(), nullptr, 10);
            if (base >= 2 && base <= 64) {
                size_t k = dEnd + 1;
                unsigned long long val = 0;
                while (k < str.size()) {
                    unsigned char ch = (unsigned char)str[k];
                    int digit = -1;
                    if (ch >= '0' && ch <= '9') digit = ch - '0';
                    else if (ch >= 'a' && ch <= 'z') digit = 10 + (ch - 'a');
                    else if (ch >= 'A' && ch <= 'Z') digit = (base <= 36) ? (10 + (ch - 'A')) : (36 + (ch - 'A'));
                    else if (ch == '@') digit = 62;
                    else if (ch == '_') digit = 63;
                    if (digit < 0 || digit >= base) break;
                    val = val * (unsigned long long)base + (unsigned long long)digit;
                    k++;
                }
                p = k;
                return (long long)val;
            }
        }
        char* end = nullptr;
        long long v = std::strtoll(str.c_str() + j, &end, 0);
        p = (size_t)(end - str.c_str());
        return v;
    }

    long long evalStrValue(const std::string& v) {
        size_t start = 0;
        while (start < v.size() && std::isspace((unsigned char)v[start])) start++;
        if (start >= v.size()) return 0;
        if (depth >= 8) return std::strtoll(v.c_str() + start, nullptr, 0);
        ArithMut sub(v, st, depth + 1);
        sub.pos = start;
        return sub.parseComma();
    }

    long long readTarget(const Target& tgt) {
        std::string n = resolveNameref(tgt.name, st);
        if (tgt.hasSub) {
            if (auto mit = st.assocArrays.find(n); mit != st.assocArrays.end()) {
                std::string k = expandNoSplit(tgt.subRaw, st);
                auto kit = mit->second.find(k);
                return (kit == mit->second.end()) ? 0 : evalStrValue(kit->second);
            }
            ArithMut sub(tgt.subRaw, st, depth + 1);
            long long idx = sub.parseComma();
            if (auto ait = st.arrays.find(n); ait != st.arrays.end()) {
                if (st.zshIndexMode) {
                    if (idx > 0) idx--;
                    else if (idx < 0) idx = ait->second.maxKey() + 1 + idx;
                    else return 0;
                } else if (idx < 0) {
                    idx = ait->second.resolveBashIndex(idx);
                }
                bool found = false;
                std::string val = ait->second.get(idx, &found);
                return found ? evalStrValue(val) : 0;
            }
            if (idx == 0) return evalStrValue(getScalarVar(n, st));
            return 0;
        }
        std::string v = getScalarVar(n, st);
        return v.empty() ? 0 : evalStrValue(v);
    }

    void writeTarget(const Target& tgt, long long val) {
        if (!eval || tgt.name.empty()) return;
        std::string n = resolveNameref(tgt.name, st);
        if (st.readonlyVars.count(n)) {
            std::cerr << "ark: " << n << ": readonly variable\n";
            ok = false;
            return;
        }
        st.unsetLocalVars.erase(n);
        std::string v = std::to_string(val);
        if (tgt.hasSub) {
            if (st.assocArrays.count(n)) {
                std::string k = expandNoSplit(tgt.subRaw, st);
                st.assocArrays[n][k] = v;
                return;
            }
            ArithMut sub(tgt.subRaw, st, depth + 1);
            long long idx = sub.parseComma();
            auto& arr = st.arrays[n];
            if (st.zshIndexMode) {
                if (idx > 0) idx--;
                else if (idx < 0) idx = arr.maxKey() + 1 + idx;
            } else if (idx < 0) {
                idx = arr.resolveBashIndex(idx);
            }
            if (idx < 0) { ok = false; return; }
            arr.set(idx, v);
            if (idx == 0) st.vars[n] = v;
            return;
        }
        if (st.arrays.count(n)) {
            st.arrays[n].set(0, v);
            st.vars[n] = v;
        } else {
            st.assocArrays.erase(n);
            st.vars[n] = v;
        }
        if (st.optAllexport) st.exportedVars.insert(n);
        if (n == "PATH" || st.exportedVars.count(n) || getenv(n.c_str()))
            ::setenv(n.c_str(), v.c_str(), 1);
    }

    std::string readName() {
        size_t j = pos;
        while (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
        std::string n = s.substr(pos, j - pos);
        pos = j;
        return n;
    }

    bool readTargetSyntax(Target& out) {
        if (pos >= s.size() || !(std::isalpha((unsigned char)s[pos]) || s[pos] == '_')) return false;
        out.name = readName();
        out.hasSub = false;
        out.subRaw.clear();
        if (pos < s.size() && s[pos] == '[') {
            int br = 1;
            size_t j = pos + 1;
            while (j < s.size() && br > 0) {
                if (s[j] == '\\' && j + 1 < s.size()) { j += 2; continue; }
                if (s[j] == '[') br++;
                else if (s[j] == ']') { br--; if (br == 0) break; }
                j++;
            }
            if (br == 0 && j < s.size()) {
                out.hasSub = true;
                out.subRaw = s.substr(pos + 1, j - pos - 1);
                pos = j + 1;
            }
        }
        return true;
    }

    long long parsePrimary() {
        skipSpace();
        if (pos >= s.size()) { ok = false; return 0; }
        char c = s[pos];
        if (c == '(') {
            pos++;
            long long v = parseComma();
            skipSpace();
            if (pos < s.size() && s[pos] == ')') pos++; else ok = false;
            return v;
        }
        if (std::isdigit((unsigned char)c)) {
            return parseNumberLiteral(s, pos);
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            Target tgt;
            readTargetSyntax(tgt);
            if (pos + 1 < s.size() && s[pos] == '+' && s[pos+1] == '+') {
                pos += 2;
                long long cur = eval ? readTarget(tgt) : 0;
                writeTarget(tgt, cur + 1);
                return cur;
            }
            if (pos + 1 < s.size() && s[pos] == '-' && s[pos+1] == '-') {
                pos += 2;
                long long cur = eval ? readTarget(tgt) : 0;
                writeTarget(tgt, cur - 1);
                return cur;
            }
            return eval ? readTarget(tgt) : 0;
        }
        ok = false;
        return 0;
    }
    long long parseUnary() {
        skipSpace();
        if (pos + 1 < s.size() && s[pos] == '+' && s[pos+1] == '+') {
            pos += 2; skipSpace();
            Target tgt;
            if (readTargetSyntax(tgt)) {
                long long v = eval ? readTarget(tgt) + 1 : 0;
                writeTarget(tgt, v);
                return v;
            }
            ok = false; return 0;
        }
        if (pos + 1 < s.size() && s[pos] == '-' && s[pos+1] == '-') {
            pos += 2; skipSpace();
            Target tgt;
            if (readTargetSyntax(tgt)) {
                long long v = eval ? readTarget(tgt) - 1 : 0;
                writeTarget(tgt, v);
                return v;
            }
            ok = false; return 0;
        }
        if (pos < s.size() && s[pos] == '!') { pos++; return !parseUnary(); }
        if (pos < s.size() && s[pos] == '~') { pos++; return ~parseUnary(); }
        if (pos < s.size() && s[pos] == '-') { pos++; return -parseUnary(); }
        if (pos < s.size() && s[pos] == '+') { pos++; return parseUnary(); }
        return parsePower();
    }
    long long parsePower() {
        long long b = parsePrimary();
        skipSpace();
        if (pos + 1 < s.size() && s[pos] == '*' && s[pos+1] == '*') {
            pos += 2;
            long long e = parseUnary();
            if (e < 0) return 0;
            if (e > 1024) e = 1024;
            unsigned long long r = 1, ub = (unsigned long long)b;
            for (long long k = 0; k < e; k++) r *= ub;
            return (long long)r;
        }
        return b;
    }
    bool eat(const char* op) { skipSpace(); size_t n = std::strlen(op); if (s.compare(pos, n, op) == 0) { pos += n; return true; } return false; }
    long long parseMul() { long long v = parseUnary(); for (;;) { skipSpace();
        if (pos<s.size() && s[pos]=='*' && !(pos+1<s.size()&&s[pos+1]=='*')) { pos++; v = v * parseUnary(); }
        else if (pos<s.size() && s[pos]=='/') { pos++; long long d = parseUnary(); v = (eval && d && !(v==LLONG_MIN && d==-1)) ? v / d : (d==-1 ? v : 0); }
        else if (pos<s.size() && s[pos]=='%') { pos++; long long d = parseUnary(); v = (eval && d && !(v==LLONG_MIN && d==-1)) ? v % d : 0; }
        else break; } return v; }
    long long parseAdd() { long long v = parseMul(); for (;;) { skipSpace();
        if (pos<s.size() && s[pos]=='+' && !(pos+1<s.size()&&s[pos+1]=='+')) { pos++; v = v + parseMul(); }
        else if (pos<s.size() && s[pos]=='-' && !(pos+1<s.size()&&s[pos+1]=='-')) { pos++; v = v - parseMul(); }
        else break; } return v; }
    long long parseShift() { long long v = parseAdd(); for (;;) {
        if (eat("<<")) { long long n = parseAdd(); v = (n>=0&&n<64) ? (long long)((unsigned long long)v << n) : 0; }
        else if (eat(">>")) { long long n = parseAdd(); v = (n>=0&&n<64) ? (v >> n) : 0; }
        else break; } return v; }
    long long parseRel() { long long v = parseShift(); for (;;) {
        if (eat("<=")) v = (v <= parseShift());
        else if (eat(">=")) v = (v >= parseShift());
        else if (eat("<")) v = (v < parseShift());
        else if (eat(">")) v = (v > parseShift());
        else break; } return v; }
    long long parseEq() { long long v = parseRel(); for (;;) {
        if (eat("==")) v = (v == parseRel());
        else if (eat("!=")) v = (v != parseRel());
        else break; } return v; }
    long long parseBAnd() { long long v = parseEq(); while (true) { skipSpace(); if (pos<s.size() && s[pos]=='&' && !(pos+1<s.size()&&s[pos+1]=='&')) { pos++; v = v & parseEq(); } else break; } return v; }
    long long parseBXor() { long long v = parseBAnd(); while (true) { skipSpace(); if (pos<s.size() && s[pos]=='^') { pos++; v = v ^ parseBAnd(); } else break; } return v; }
    long long parseBOr()  { long long v = parseBXor(); while (true) { skipSpace(); if (pos<s.size() && s[pos]=='|' && !(pos+1<s.size()&&s[pos+1]=='|')) { pos++; v = v | parseBXor(); } else break; } return v; }
    long long parseLAnd() {
        long long v = parseBOr();
        while (eat("&&")) {
            bool prev = eval;
            if (!v) eval = false;
            long long r = parseBOr();
            eval = prev;
            v = (v && r);
        }
        return v;
    }
    long long parseLOr() {
        long long v = parseLAnd();
        while (eat("||")) {
            bool prev = eval;
            if (v) eval = false;
            long long r = parseLAnd();
            eval = prev;
            v = (v || r);
        }
        return v;
    }
    long long parseTernary() {
        long long c = parseLOr();
        skipSpace();
        if (pos < s.size() && s[pos] == '?') {
            pos++;
            bool prev = eval;
            eval = prev && (c != 0);
            long long a = parseAssign();
            eval = prev;
            skipSpace();
            if (pos < s.size() && s[pos] == ':') pos++; else ok = false;
            eval = prev && (c == 0);
            long long b = parseAssign();
            eval = prev;
            return c ? a : b;
        }
        return c;
    }
    long long parseAssign() {
        skipSpace();
        size_t save = pos;
        Target tgt;
        if (readTargetSyntax(tgt)) {
            skipSpace();
            int adv = 0;
            if (pos < s.size() && s[pos] == '=' && !(pos+1<s.size() && s[pos+1]=='=')) { adv = 1; }
            else if (pos+1 < s.size() && s[pos+1] == '=' && std::strchr("+-*/%&|^", s[pos])) { adv = 2; }
            else if (pos+2 < s.size() && (s.compare(pos,3,"<<=")==0 || s.compare(pos,3,">>=")==0)) { adv = 3; }
            char kind = (adv == 1) ? '=' : (adv >= 2 ? s[pos] : 0);
            if (adv > 0) {
                pos += adv;
                long long rhs = parseAssign();
                if (!eval) return 0;
                long long cur = readTarget(tgt);
                long long res = rhs;
                switch (kind) {
                    case '=': res = rhs; break;
                    case '+': res = cur + rhs; break;
                    case '-': res = cur - rhs; break;
                    case '*': res = cur * rhs; break;
                    case '/': res = (rhs && !(cur==LLONG_MIN && rhs==-1)) ? cur / rhs : (rhs==-1 ? cur : 0); break;
                    case '%': res = (rhs && !(cur==LLONG_MIN && rhs==-1)) ? cur % rhs : 0; break;
                    case '&': res = cur & rhs; break;
                    case '|': res = cur | rhs; break;
                    case '^': res = cur ^ rhs; break;
                    case '<': res = (rhs>=0&&rhs<64) ? (long long)((unsigned long long)cur << rhs) : 0; break;
                    case '>': res = (rhs>=0&&rhs<64) ? (cur >> rhs) : 0; break;
                }
                writeTarget(tgt, res);
                return res;
            }
            pos = save;
        }
        return parseTernary();
    }
    long long parseComma() { long long v = parseAssign(); while (true) { skipSpace(); if (pos<s.size() && s[pos]==',') { pos++; v = parseAssign(); } else break; } return v; }
};
} // namespace

static long long arithMutEval(const std::string& expr, ShellState& state, bool* ok) {
    std::string expanded = expr;
    if (expr.find('$') != std::string::npos || expr.find('`') != std::string::npos ||
        expr.find('\x01') != std::string::npos || expr.find('\x02') != std::string::npos) {
        std::string raw = expandWordMut(expr, state);
        expanded.clear();
        expanded.reserve(raw.size());
        for (char c : raw) if (c != '\x01' && c != '\x02') expanded += c;
    }
    size_t i = 0;
    while (i < expanded.size() && std::isspace((unsigned char)expanded[i])) i++;
    if (i >= expanded.size()) { if (ok) *ok = true; return 0; }
    ArithMut e(expanded, state);
    long long v = e.parseComma();
    if (ok) *ok = e.ok;
    return v;
}

long long evalArithExpr(const std::string& expr, ShellState& state) {
    return arithMutEval(expr, state);
}

int builtinLet(const std::vector<std::string>& argv, ShellState& state) {
    long long last = 0;
    for (size_t k = 1; k < argv.size(); k++) last = arithMutEval(argv[k], state);
    return last != 0 ? 0 : 1;
}

// ── `[[ ... ]]` extended-test evaluator ──────────────────────────────────────
namespace {
struct DBTok { std::string raw; bool quoted; enum { WORD, LP, RP, AND, OR, NOT } type; };

// Expand a raw `[[ ]]` operand (which still carries literal quote chars):
// $-expansion applies outside quotes and inside "double" quotes, but 'single'
// quotes are literal. Quote characters are removed. No field splitting or
// pathname globbing (that's the caller's job for the RHS of ==/!=). expandWord
// only does $-expansion and leaves the \x01/\x02 sentinels in, so we never route
// quotes through it -- we strip them here and expand each unquoted/dq segment.
std::string dbDecodeAnsiC(const std::string& raw, size_t& i) {
    // Assumes raw[i] == '$' && raw[i+1] == '\''
    i += 2;
    std::string out;
    while (i < raw.size() && raw[i] != '\'') {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char e = raw[++i];
            switch (e) {
                case 'n': out += '\n'; break; case 't': out += '\t'; break;
                case 'r': out += '\r'; break; case 'e': case 'E': out += '\033'; break;
                case '\\': out += '\\'; break; case '\'': out += '\''; break;
                case '"': out += '"'; break;
                case 'x': {
                    int v = 0, cnt = 0;
                    while (cnt < 2 && i + 1 < raw.size() && std::isxdigit((unsigned char)raw[i + 1])) {
                        char d = raw[++i];
                        v = v * 16 + (d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                        cnt++;
                    }
                    if (cnt > 0) out += (char)v; else out += "\\x";
                    break;
                }
                default: out += '\\'; out += e; break;
            }
            i++;
        } else {
            out += raw[i++];
        }
    }
    if (i < raw.size()) i++;
    return out;
}

std::string dbExpand(const std::string& raw, ShellState& state) {
    std::string result;
    size_t i = 0, n = raw.size();
    while (i < n) {
        char c = raw[i];
        if (c == '$' && i + 1 < n && raw[i + 1] == '\'') {
            result += dbDecodeAnsiC(raw, i);
        } else if (c == '\'') {
            i++; while (i < n && raw[i] != '\'') result += raw[i++]; if (i < n) i++;
        } else if (c == '"') {
            i++; std::string seg;
            while (i < n && raw[i] != '"') {
                if (raw[i] == '\\' && i + 1 < n) {
                    char nx = raw[i + 1];
                    if (nx == '$') { seg += '\x02'; seg += '$'; seg += '\x02'; i += 2; continue; }
                    if (nx == '"' || nx == '\\' || nx == '`') { seg += nx; i += 2; continue; }
                }
                seg += raw[i++];
            }
            if (i < n) i++;
            result += expandNoSplit(seg, state);
        } else if (c == '\\' && i + 1 < n) {
            result += raw[i + 1]; i += 2;
        } else {
            std::string seg;
            while (i < n && raw[i] != '\'' && raw[i] != '"' && raw[i] != '\\' &&
                   !(raw[i] == '$' && i + 1 < n && raw[i + 1] == '\'')) seg += raw[i++];
            result += expandNoSplit(seg, state);
        }
    }
    return result;
}

std::string dbExpandGlobPattern(const std::string& raw, ShellState& state) {
    auto escapeGlob = [](const std::string& s) {
        std::string r;
        for (char c : s) {
            if (c == '*' || c == '?' || c == '[' || c == ']' || c == '\\' ||
                c == '(' || c == ')' || c == '|' ||
                (arkcompat::zshEnabled() && (c == '<' || c == '>')))
                r += '\\';
            r += c;
        }
        return r;
    };
    std::string result;
    size_t i = 0, n = raw.size();
    while (i < n) {
        char c = raw[i];
        if (c == '$' && i + 1 < n && raw[i + 1] == '\'') {
            result += escapeGlob(dbDecodeAnsiC(raw, i));
        } else if (c == '\'') {
            i++; std::string seg;
            while (i < n && raw[i] != '\'') seg += raw[i++];
            if (i < n) i++;
            result += escapeGlob(seg);
        } else if (c == '"') {
            i++; std::string seg;
            while (i < n && raw[i] != '"') {
                if (raw[i] == '\\' && i + 1 < n) {
                    char nx = raw[i + 1];
                    if (nx == '$') { seg += '\x02'; seg += '$'; seg += '\x02'; i += 2; continue; }
                    if (nx == '"' || nx == '\\' || nx == '`') { seg += nx; i += 2; continue; }
                }
                seg += raw[i++];
            }
            if (i < n) i++;
            result += escapeGlob(expandNoSplit(seg, state));
        } else if (c == '\\' && i + 1 < n) {
            result += escapeGlob(std::string(1, raw[i + 1]));
            i += 2;
        } else {
            std::string seg;
            while (i < n && raw[i] != '\'' && raw[i] != '"' && raw[i] != '\\' &&
                   !(raw[i] == '$' && i + 1 < n && raw[i + 1] == '\'')) seg += raw[i++];
            result += expandNoSplit(seg, state);
        }
    }
    return result;
}

std::vector<DBTok> dbTokenize(const std::string& in) {
    std::vector<DBTok> toks;
    size_t i = 0, n = in.size();
    auto isSep = [](char c) { return c == ' ' || c == '\t'; };
    while (i < n) {
        while (i < n && isSep(in[i])) i++;
        if (i >= n) break;
        bool afterPatternOp = !toks.empty() && toks.back().type == DBTok::WORD &&
                              !toks.back().quoted &&
                              (toks.back().raw == "=~" || toks.back().raw == "==" ||
                               toks.back().raw == "="  || toks.back().raw == "!=");
        if (!afterPatternOp && in[i] == '(') { toks.push_back({"(", false, DBTok::LP}); i++; continue; }
        if (!afterPatternOp && in[i] == ')') { toks.push_back({")", false, DBTok::RP}); i++; continue; }
        if (in[i] == '&' && i+1 < n && in[i+1] == '&') { toks.push_back({"&&", false, DBTok::AND}); i += 2; continue; }
        if (in[i] == '|' && i+1 < n && in[i+1] == '|') { toks.push_back({"||", false, DBTok::OR}); i += 2; continue; }
        if (!afterPatternOp && in[i] == '!' && (i+1 >= n || isSep(in[i+1]) || in[i+1] == '(')) { toks.push_back({"!", false, DBTok::NOT}); i++; continue; }
        // a word: read until whitespace or a structural boundary, keeping quotes and regex/glob parens
        std::string w; bool quoted = false;
        int parenDepth = 0;
        while (i < n && (parenDepth > 0 || !isSep(in[i]))) {
            char c = in[i];
            if (c == '\\' && i + 1 < n) { w += c; w += in[i + 1]; i += 2; continue; }
            if (c == '$' && i + 1 < n && in[i + 1] == '\'') {
                quoted = true; w += "$'"; i += 2;
                while (i < n && in[i] != '\'') { if (in[i] == '\\' && i + 1 < n) w += in[i++]; w += in[i++]; }
                if (i < n) w += in[i++];
                continue;
            }
            if (c == '$' && i + 1 < n && (in[i + 1] == '(' || in[i + 1] == '{')) {
                char open = in[i + 1], close = (open == '(' ? ')' : '}');
                w += c; w += open; i += 2;
                int d = 1;
                while (i < n && d > 0) {
                    if (in[i] == '\\' && i + 1 < n) { w += in[i++]; w += in[i++]; continue; }
                    if (in[i] == '\'') { w += in[i++]; while (i < n && in[i] != '\'') w += in[i++]; if (i < n) w += in[i++]; continue; }
                    if (in[i] == '"')  { w += in[i++]; while (i < n && in[i] != '"') { if (in[i] == '\\' && i + 1 < n) w += in[i++]; w += in[i++]; } if (i < n) w += in[i++]; continue; }
                    if (in[i] == open) d++;
                    else if (in[i] == close) d--;
                    w += in[i++];
                }
                continue;
            }
            if (c == '`') {
                w += c; i++;
                while (i < n && in[i] != '`') { if (in[i] == '\\' && i + 1 < n) w += in[i++]; w += in[i++]; }
                if (i < n) w += in[i++];
                continue;
            }
            if (c == '\'') { quoted = true; w += c; i++; while (i < n && in[i] != '\'') w += in[i++]; if (i<n) { w += in[i++]; } continue; }
            if (c == '"')  { quoted = true; w += c; i++; while (i < n && in[i] != '"')  { if (in[i]=='\\' && i+1<n) { w += in[i++]; } w += in[i++]; } if (i<n) { w += in[i++]; } continue; }
            if (afterPatternOp) {
                if (c == '(') parenDepth++;
                else if (c == ')') { if (parenDepth > 0) parenDepth--; else break; }
            } else {
                if (c == '(' || c == ')') break;
            }
            if (parenDepth == 0 && ((c == '&' && i+1<n && in[i+1]=='&') || (c == '|' && i+1<n && in[i+1]=='|'))) break;
            w += c; i++;
        }
        toks.push_back({w, quoted, DBTok::WORD});
    }
    return toks;
}

struct DBParser {
    const std::vector<DBTok>& t;
    size_t i = 0;
    ShellState& st;
    bool eval = true;
    int syntaxErr = 0;
    DBParser(const std::vector<DBTok>& toks, ShellState& state) : t(toks), st(state) {}

    bool isBinOp(const std::string& s) {
        static const std::set<std::string> ops = {
            "==","=","!=","=~","<",">","-eq","-ne","-lt","-le","-gt","-ge","-nt","-ot","-ef"};
        return ops.count(s) > 0;
    }
    bool isUnOp(const std::string& s) {
        static const std::set<std::string> ops = {
            "-a","-e","-f","-d","-r","-w","-x","-s","-z","-n","-L","-h","-b","-c","-p","-S",
            "-g","-u","-k","-O","-G","-N","-t","-v","-o","-R"};
        return ops.count(s) > 0;
    }
    bool fileTest(const std::string& op, const std::string& path) {
        if (op == "-t") {
            char* end = nullptr;
            long fd = std::strtol(path.c_str(), &end, 10);
            return end != path.c_str() && *end == '\0' && fd >= 0 && isatty((int)fd) != 0;
        }
        struct stat sb;
        bool ex = (stat(path.c_str(), &sb) == 0);
        struct stat lsb; bool lex = (lstat(path.c_str(), &lsb) == 0);
        if (op == "-e" || op == "-a") return ex;
        if (op == "-f") return ex && S_ISREG(sb.st_mode);
        if (op == "-d") return ex && S_ISDIR(sb.st_mode);
        if (op == "-b") return ex && S_ISBLK(sb.st_mode);
        if (op == "-c") return ex && S_ISCHR(sb.st_mode);
        if (op == "-p") return ex && S_ISFIFO(sb.st_mode);
        if (op == "-S") return ex && S_ISSOCK(sb.st_mode);
        if (op == "-L" || op == "-h") return lex && S_ISLNK(lsb.st_mode);
        if (op == "-s") return ex && sb.st_size > 0;
        if (op == "-r") return access(path.c_str(), R_OK) == 0;
        if (op == "-w") return access(path.c_str(), W_OK) == 0;
#ifdef _WIN32
        if (op == "-x") return ex && (S_ISDIR(sb.st_mode) || platform::isExecutablePath(path));
#else
        if (op == "-x") return access(path.c_str(), X_OK) == 0;
#endif
        if (op == "-g") return ex && (sb.st_mode & S_ISGID);
        if (op == "-u") return ex && (sb.st_mode & S_ISUID);
        if (op == "-k") return ex && (sb.st_mode & S_ISVTX);
#ifdef _WIN32
        if (op == "-O") return ex;
        if (op == "-G") return ex;
#else
        if (op == "-O") return ex && (unsigned)sb.st_uid == (unsigned)geteuid();
        if (op == "-G") return ex && (unsigned)sb.st_gid == (unsigned)getegid();
#endif
        if (op == "-N") return ex && sb.st_mtime > sb.st_atime;
        return false;
    }

    bool parseOr() {
        bool v = parseAnd();
        while (i < t.size() && t[i].type == DBTok::OR) {
            i++;
            bool prev = eval;
            if (v) eval = false;
            bool r = parseAnd();
            eval = prev;
            v = v || r;
        }
        return v;
    }
    bool parseAnd() {
        bool v = parseNot();
        while (i < t.size() && t[i].type == DBTok::AND) {
            i++;
            bool prev = eval;
            if (!v) eval = false;
            bool r = parseNot();
            eval = prev;
            v = v && r;
        }
        return v;
    }
    bool parseNot() { if (i < t.size() && t[i].type == DBTok::NOT) { i++; return !parseNot(); } return parsePrimary(); }
    bool parsePrimary() {
        if (i >= t.size()) return false;
        if (t[i].type == DBTok::LP) { i++; bool v = parseOr(); if (i < t.size() && t[i].type == DBTok::RP) i++; return v; }
        // Check binary test BEFORE unary test so `[[ -f == -f ]]` and `[[ -n == -z ]]` work!
        if (t[i].type == DBTok::WORD && i + 2 < t.size() &&
            t[i+1].type == DBTok::WORD && !t[i+1].quoted && isBinOp(t[i+1].raw)) {
            std::string lhsRaw = t[i].raw;
            std::string op = t[i+1].raw;
            std::string rhsRaw = t[i+2].raw;
            i += 3;
            if (!eval) return false;
            std::string lhs = dbExpand(lhsRaw, st);
            std::string rhs = dbExpand(rhsRaw, st);
            bool icase = st.shellOpts.count("nocasematch") && st.shellOpts.at("nocasematch");
            if (op == "==" || op == "=")
                return globMatch(dbExpandGlobPattern(rhsRaw, st), lhs, icase);
            if (op == "!=")
                return !globMatch(dbExpandGlobPattern(rhsRaw, st), lhs, icase);
            if (op == "=~") {
                try {
                    auto reFlags = std::regex::extended;
                    if (icase) reFlags |= std::regex::icase;
                    std::regex re(rhs, reFlags);
                    std::smatch m;
                    bool ok = std::regex_search(lhs, m, re);
                    st.arrays["BASH_REMATCH"].clear();
                    if (ok) {
                        for (size_t g = 0; g < m.size(); g++) st.arrays["BASH_REMATCH"].push_back(m[g].str());
                        if (arkcompat::zshEnabled()) {
                            st.vars["MATCH"] = m[0].str();
                            st.vars["MBEGIN"] = std::to_string((long)m.position(0) + 1);
                            st.vars["MEND"] = std::to_string((long)(m.position(0) + m.length(0)));
                            st.arrays["match"].clear();
                            st.arrays["mbegin"].clear();
                            st.arrays["mend"].clear();
                            for (size_t g = 1; g < m.size(); g++) {
                                st.arrays["match"].push_back(m[g].str());
                                if (m[g].matched) {
                                    st.arrays["mbegin"].push_back(std::to_string((long)m.position(g) + 1));
                                    st.arrays["mend"].push_back(std::to_string((long)(m.position(g) + m.length(g))));
                                } else {
                                    st.arrays["mbegin"].push_back("-1");
                                    st.arrays["mend"].push_back("-1");
                                }
                            }
                        }
                    }
                    return ok;
                } catch (...) { syntaxErr = 2; return false; }
            }
            if (op == "<") return lhs < rhs;
            if (op == ">") return lhs > rhs;
            if (op == "-eq" || op == "-ne" || op == "-lt" || op == "-le" || op == "-gt" || op == "-ge") {
                long long a = evalArithExpr(lhs, st), b = evalArithExpr(rhs, st);
                if (op == "-eq") return a == b;
                if (op == "-ne") return a != b;
                if (op == "-lt") return a < b;
                if (op == "-le") return a <= b;
                if (op == "-gt") return a > b;
                if (op == "-ge") return a >= b;
            }
            struct stat sa, sb2; bool ea = stat(lhs.c_str(), &sa) == 0, eb = stat(rhs.c_str(), &sb2) == 0;
            if (op == "-nt") return ea && (!eb || sa.st_mtime > sb2.st_mtime);
            if (op == "-ot") return eb && (!ea || sa.st_mtime < sb2.st_mtime);
            if (op == "-ef") return ea && eb && sa.st_dev == sb2.st_dev && sa.st_ino == sb2.st_ino;
            return false;
        }
        // unary test:  -f FILE  /  -z STR ...
        if (t[i].type == DBTok::WORD && !t[i].quoted && isUnOp(t[i].raw) &&
            i + 1 < t.size() && t[i+1].type == DBTok::WORD) {
            std::string op = t[i].raw;
            std::string argRaw = t[i+1].raw;
            i += 2;
            if (!eval) return false;
            std::string arg = dbExpand(argRaw, st);
            if (op == "-z") return arg.empty();
            if (op == "-n") return !arg.empty();
            if (op == "-R") return st.namerefs.count(arg) > 0;
            if (op == "-v") {
                size_t lb = arg.find('[');
                if (lb != std::string::npos && arg.back() == ']') {
                    std::string aname = resolveNameref(arg.substr(0, lb), st);
                    std::string key = arg.substr(lb + 1, arg.size() - lb - 2);
                    if (auto mit = st.assocArrays.find(aname); mit != st.assocArrays.end())
                        return mit->second.count(key) > 0;
                    if (auto ait = st.arrays.find(aname); ait != st.arrays.end()) {
                        if (key == "@" || key == "*") return !ait->second.empty();
                        long long idx = evalArithExpr(key, st);
                        long long adj = st.zshIndexMode
                                            ? (idx > 0 ? idx - 1 : (idx < 0 ? ait->second.maxKey() + 1 + idx : -1))
                                            : (idx < 0 ? ait->second.resolveBashIndex(idx) : idx);
                        return adj >= 0 && ait->second.has(adj);
                    }
                    return false;
                }
                std::string rn = resolveNameref(arg, st);
                if (st.vars.count(rn) > 0 || st.arrays.count(rn) > 0 || st.assocArrays.count(rn) > 0) return true;
                if (st.unsetLocalVars.count(rn)) return false;
                return getenv(rn.c_str()) != nullptr;
            }
            if (op == "-o") {
                std::string norm;
                for (char ch : arg) if (ch != '_' && ch != '-') norm += (char)std::tolower((unsigned char)ch);
                bool neg = false;
                if (norm != "nounset" && norm != "nomatch" && norm != "notify" &&
                    norm != "noclobber" && norm != "noglob" &&
                    norm.rfind("no", 0) == 0 && norm.size() > 2) { neg = true; norm = norm.substr(2); }
                auto checkFlag = [&](bool val) { return neg ? !val : val; };
                if (norm == "emacs") return checkFlag(st.optEmacs);
                if (norm == "vi" || norm == "nvim") return checkFlag(st.optVi);
                if (norm == "history") return checkFlag(st.optHistory);
                if (norm == "posix") return checkFlag(st.optPosix);
                if (norm == "noglob") return checkFlag(st.optNoglob);
                if (norm == "noclobber") return checkFlag(st.optNoclobber);
                if (norm == "allexport") return checkFlag(st.optAllexport);
                if (norm == "braceexpand") return checkFlag(st.optBraceexpand);
                if (norm == "errtrace") return checkFlag(st.optErrtrace);
                if (norm == "functrace") return checkFlag(st.optFunctrace);
                if (norm == "monitor") return checkFlag(st.optMonitor || st.inInteractive);
                if (norm == "hashall") return checkFlag(st.optHashall);
                if (norm == "pipefail") return checkFlag(st.pipefail);
                if (norm == "errexit") return checkFlag(st.errexit);
                if (norm == "nounset") return checkFlag(st.nounset);
                if (norm == "xtrace") return checkFlag(st.xtrace);
                if (auto oit = st.shellOpts.find(norm); oit != st.shellOpts.end()) return checkFlag(oit->second);
                const char* v = getenv(("ARK_" + arg).c_str());
                return v && std::string(v) == "1";
            }
            return fileTest(op, arg);
        }
        // single word: true iff non-empty after expansion
        std::string raw = t[i].raw;
        i++;
        if (!eval) return false;
        std::string v = dbExpand(raw, st);
        return !v.empty();
    }
};
} // namespace

static int evalDBracket(const std::string& inner, ShellState& state) {
    auto toks = dbTokenize(inner);
    if (toks.empty()) return 1;
    DBParser p(toks, state);
    bool res = p.parseOr();
    if (p.syntaxErr != 0) return p.syntaxErr;
    return res ? 0 : 1;
}

static int runList(Node* list, ShellState& state) {
    int status = 0;
    for (size_t i = 0; i < list->children.size(); i++) {
        Node* stmt = list->children[i].get();
        JoinOp prevJoin = i > 0 ? list->children[i - 1]->joinOp : JoinOp::None;
        if (prevJoin == JoinOp::And && status != 0) continue;
        if (prevJoin == JoinOp::Or && status == 0) continue;
        bool isCondPart = (stmt->joinOp == JoinOp::And || stmt->joinOp == JoinOp::Or || stmt->negate);
        if (isCondPart) {
            CondDepthGuard cg;
            status = execNode(stmt, state);
        } else {
            status = execNode(stmt, state);
        }
        state.lastStatus = status;
        if (status != 0 && g_condDepth == 0 && !isCondPart) {
            if (state.traps.count("ERR")) arkhooks::runTrap("ERR", state);
            if (state.errexit && !state.inInteractive) {
                state.returnStatus = status;
                state.returnFlag = true;
                break;
            }
        }
        if (state.returnFlag || state.loopCtl != ShellState::LoopCtl::None) break;
    }
    return status;
}

static int runSubshell(Node* node, ShellState& state) {
    std::cout.flush();
    fflush(stdout);
#ifdef _WIN32
    CwdGuard cwdGuard;
    EnvSnapshotGuard envGuard;
    ShellState childState = state;
    childState.subshellDepth++;
    childState.inCmdSubst = true;
    childState.returnFlag = false;
    childState.loopCtl = ShellState::LoopCtl::None;
    childState.loopCtlLevels = 0;
    RedirGuard rguard(node->redirects, childState);
    if (!rguard.ok) return 1;
    int rc = 0;
    try {
        rc = execNode(node->children[0].get(), childState);
    } catch (const SubshellExit& se) {
        rc = se.code;
    }
    std::cout.flush(); fflush(stdout);
    std::cerr.flush(); fflush(stderr);
    return rc & 0xff;
#else
    BlockSigchld guard;
    pid_t pid = fork();
    if (pid < 0) { perror("ark: fork"); return 1; }
    if (pid == 0) {
        state.subshellDepth++;
        state.inCmdSubst = true;
        resetChildSignals();
        if (!applyRedirectsInChild(node->redirects, state)) _exit(1);
        int rc = execNode(node->children[0].get(), state);
        std::cout.flush();
        _exit(rc & 0xff);
    }
    int status = 0;
    waitpidRetry(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
#endif
}

static int execNodeDispatch(Node* node, ShellState& state) {
    switch (node->kind) {
        case NodeKind::List:
            return runList(node, state);
        case NodeKind::Command: {
            int rc = runCommand(node, state);
            state.pipestatus = {rc};
            return rc;
        }
        case NodeKind::Pipeline: {
            // Capture a foreground pipeline into the scrollback ring the same way
            // runCommand() captures a single command: run the WHOLE pipeline in a
            // session-owned PTY child whose body is plain runPipeline, so builtin
            // stages, functions, aliases and pipefail all behave exactly as before.
            // Pipelines were the one path that never touched the ring -- `du -sh *
            // | sort -h`, `ls | grep x`, anything piped vanished the moment you
            // scrolled, because the scroll repaint had nothing to paint. General by
            // construction: no per-command knowledge. Background pipelines and
            // non-owned ttys keep the direct path; a PTY failure (-1) falls back.
            // The gate is logged by value so a "disappears on scroll" report reads
            // straight off the debug log instead of being bisected by hand.
            bool gEnabled = scrollback::enabled();
            bool gFg      = !node->background;
            bool gOwnTty  = canControlTty(state) && isatty(STDOUT_FILENO);
            // Same class rule as runCommand(): a stage that is an interactive /
            // TUI program (the kInteractive set -- fzf, vim, top, python...) keeps
            // the direct tty and real job control, so `ls | fzf` and `x | vim -`
            // behave exactly like their single-command forms. Checked on each
            // stage's raw leading word with the lexer's quoting sentinels removed.
            bool gInteract = false;
            for (size_t si = 0; si < node->children.size(); si++) {
                auto& stage = node->children[si];
                if (stage->kind != NodeKind::Command || stage->words.empty()) continue;
                std::string w;
                for (char c : stage->words[0]) if (c != '\x01' && c != '\x02') w += c;
                if (!nucapture::isInteractiveCommand(w)) continue;
                // Non-interactive script/pipe invocations (`curl ... | sh`,
                // `... | bash -s ...`, `... | python3 -c ...`) should still be
                // captured into scrollback!
                std::string b = w;
                if (auto sl = b.find_last_of("/\\"); sl != std::string::npos) b = b.substr(sl + 1);
                for (char& ch : b) ch = (char)std::tolower((unsigned char)ch);
                if (b.size() > 4 && b.compare(b.size() - 4, 4, ".exe") == 0) b.resize(b.size() - 4);
                bool isScriptShell = (b == "bash" || b == "sh" || b == "zsh" || b == "fish" ||
                                      b == "python" || b == "python3" || b == "node" || b == "deno" || b == "bun" ||
                                      b == "pwsh" || b == "powershell" || b == "cmd" || b == "ping");
                if (isScriptShell) {
                    bool explicitI = false;
                    for (size_t wi = 1; wi < stage->words.size(); wi++) {
                        std::string a;
                        for (char c : stage->words[wi]) if (c != '\x01' && c != '\x02') a += c;
                        if (a == "-i" || a == "--interactive") { explicitI = true; break; }
                    }
                    if (!explicitI && (si > 0 || stage->words.size() > 1)) continue;
                }
                gInteract = true;
                break;
            }
            arkScrollDebug("CAPTURE GATE  pipeline  enabled=%d foreground=%d owntty=%d interactive=%d",
                           (int)gEnabled, (int)gFg, (int)gOwnTty, (int)gInteract);
            if (gEnabled && state.jobs && gFg && gOwnTty && !gInteract) {
                std::cout.flush(); fflush(stdout);
                int st = scrollback::runForegroundBody(
                    [node, &state] {
                        ShellState childState = state;
                        childState.subshellDepth++;
                        return runPipeline(node, childState);
                    }, "pipeline", *state.jobs);
                if (st >= 0) return st;
                arkScrollDebug("CAPTURE GATE  pipeline -> runForegroundBody FAILED (-1), falling through");
            }
            if (gEnabled && gFg && gOwnTty) scrollback::markLiveUncaptured();
            return runPipeline(node, state);
        }
        case NodeKind::Subshell:
            return runSubshell(node, state);
        case NodeKind::Group:
            // No fork, unlike Subshell: a brace group runs in the CURRENT shell,
            // so `cd`, assignments and `return` inside it are visible to the caller.
            return execNode(node->children[0].get(), state);
        case NodeKind::If:
            return runIf(node, state);
        case NodeKind::While:
        case NodeKind::Until:
            return runWhile(node, state);
        case NodeKind::For:
            return runFor(node, state);
        case NodeKind::Select:
            return runSelect(node, state);
        case NodeKind::Case:
            return runCase(node, state);
        case NodeKind::FunctionDef:
            return runFunctionDef(node, state);
        case NodeKind::AnonFunc: {
            std::vector<std::string> callArgv{"(anon)"};
            auto expandedArgs = expandWords(node->words, state);
            callArgv.insert(callArgv.end(), expandedArgs.begin(), expandedArgs.end());
            return callFunction(node->funcBody.get(), callArgv, state);
        }
        case NodeKind::TryAlways: {
            Node* alwaysNode = node->children[1].get();
            struct AlwaysGuard {
                Node* alwaysBody;
                ShellState& st;
                bool& threw;
                ~AlwaysGuard() {
                    bool savedRet = st.returnFlag;
                    int savedRetSt = st.returnStatus;
                    auto savedLoop = st.loopCtl;
                    int savedLevels = st.loopCtlLevels;
                    st.vars["TRY_BLOCK_ERROR"] = threw ? "1" : "0";
                    st.returnFlag = false;
                    st.loopCtl = ShellState::LoopCtl::None;
                    st.loopCtlLevels = 0;
                    try { execNode(alwaysBody, st); } catch (...) {}
                    if (st.vars["TRY_BLOCK_ERROR"] == "0") threw = false;
                    if (!st.returnFlag && savedRet) { st.returnFlag = true; st.returnStatus = savedRetSt; }
                    if (st.loopCtl == ShellState::LoopCtl::None && savedLoop != ShellState::LoopCtl::None) {
                        st.loopCtl = savedLoop; st.loopCtlLevels = savedLevels;
                    }
                }
            };
            bool threw = false;
            int rc = 0;
            {
                AlwaysGuard ag{alwaysNode, state, threw};
                try {
                    rc = execNode(node->children[0].get(), state);
                } catch (...) {
                    threw = true;
                }
            }
            if (threw) return 1;
            return rc;
        }
        case NodeKind::Repeat: {
            long long count = arithMutEval(expandNoSplit(node->forVar, state), state);
            int status = 0;
            state.loopDepth++;
            struct DepthGuard { int& d; ~DepthGuard() { d--; } } dg{state.loopDepth};
            for (long long k = 0; k < count; k++) {
                status = execNode(node->children[0].get(), state);
                if (state.returnFlag) break;
                bool stopLoop;
                if (consumeLoopCtl(state, stopLoop) && stopLoop) break;
            }
            if (state.loopDepth == 1) { state.loopCtl = ShellState::LoopCtl::None; state.loopCtlLevels = 0; }
            return status;
        }
        case NodeKind::Time: {
#ifndef _WIN32
            struct rusage ruBefore{}, ruAfter{};
            getrusage(RUSAGE_CHILDREN, &ruBefore);
#endif
            auto t0 = std::chrono::steady_clock::now();
            int rc = node->children.empty() ? 0 : execNode(node->children[0].get(), state);
            auto t1 = std::chrono::steady_clock::now();
            double realSec = std::chrono::duration<double>(t1 - t0).count();
#ifndef _WIN32
            getrusage(RUSAGE_CHILDREN, &ruAfter);
            double userSec = (ruAfter.ru_utime.tv_sec - ruBefore.ru_utime.tv_sec) +
                             (ruAfter.ru_utime.tv_usec - ruBefore.ru_utime.tv_usec) / 1e6;
            double sysSec  = (ruAfter.ru_stime.tv_sec - ruBefore.ru_stime.tv_sec) +
                             (ruAfter.ru_stime.tv_usec - ruBefore.ru_stime.tv_usec) / 1e6;
#else
            double userSec = 0.0;
            double sysSec  = 0.0;
#endif
            char buf[256];
            if (node->timePosix) {
                std::snprintf(buf, sizeof(buf), "real %.2f\nuser %.2f\nsys %.2f\n", realSec, userSec, sysSec);
                std::cerr << buf;
            } else if (state.vars.count("TIMEFORMAT")) {
                const std::string& tf = state.vars["TIMEFORMAT"];
                if (!tf.empty()) {
                    std::string out;
                    for (size_t i = 0; i < tf.size(); i++) {
                        if (tf[i] == '%' && i + 1 < tf.size()) {
                            size_t p = i + 1;
                            int prec = 3;
                            bool longFmt = false;
                            if (p < tf.size() && std::isdigit((unsigned char)tf[p])) prec = tf[p++] - '0';
                            if (p < tf.size() && tf[p] == 'l') { longFmt = true; p++; }
                            if (p < tf.size()) {
                                char k = tf[p];
                                double val = (k == 'R') ? realSec : (k == 'U' ? userSec : (k == 'S' ? sysSec : -1.0));
                                if (val >= 0.0) {
                                    if (longFmt) {
                                        int mins = (int)(val / 60.0);
                                        double secs = val - mins * 60.0;
                                        std::snprintf(buf, sizeof(buf), "%dm%.*fs", mins, prec, secs);
                                    } else {
                                        std::snprintf(buf, sizeof(buf), "%.*f", prec, val);
                                    }
                                    out += buf;
                                    i = p;
                                    continue;
                                }
                                if (k == 'P') {
                                    double pct = realSec > 0 ? 100.0 * (userSec + sysSec) / realSec : 0.0;
                                    std::snprintf(buf, sizeof(buf), "%.2f", pct);
                                    out += buf;
                                    i = p;
                                    continue;
                                }
                                if (k == '%') { out += '%'; i = p; continue; }
                            }
                        }
                        out += tf[i];
                    }
                    std::cerr << out << "\n";
                }
            } else {
                auto fmtMinSec = [&](double s) {
                    int m = (int)(s / 60.0);
                    double rem = s - m * 60.0;
                    char b[64];
                    std::snprintf(b, sizeof(b), "%dm%.3fs", m, rem);
                    return std::string(b);
                };
                std::cerr << "\nreal\t" << fmtMinSec(realSec)
                          << "\nuser\t" << fmtMinSec(userSec)
                          << "\nsys\t"  << fmtMinSec(sysSec) << "\n";
            }
            std::cerr.flush();
            return rc;
        }
        case NodeKind::Coproc: {
            if (node->children.empty()) return 1;
#ifdef _WIN32
            Node* cnode = node->children[0].get();
            std::vector<std::string> cargv;
            bool useSubArk = (cnode->kind != NodeKind::Command || cnode->words.empty());
            if (!useSubArk) {
                cargv = expandWords(cnode->words, state);
                if (cargv.empty()) return 1;
                // Builtins / shell functions / aliases inside simple coproc run via sub-ark
                if (builtinRegistry().count(cargv[0]) || state.functions.count(cargv[0])) {
                    useSubArk = true;
                }
            }
            if (useSubArk) {
                if (node->funcRawBody.empty()) {
                    std::cerr << "ark: coproc: empty coprocess body\n";
                    return 1;
                }
                std::string selfExe = platform::currentExecutablePath();
                if (selfExe.empty()) selfExe = "ark.exe";
                cargv = {selfExe, "-c", node->funcRawBody};
            }
            platform::PipeProcess pp;
            if (!platform::spawnPipe(cargv, pp, /*muteStderr=*/false)) {
                std::cerr << "ark: coproc: failed to start '" << cargv[0] << "'\n";
                return 1;
            }
            int rfd = fcntl(pp.fromChild, F_DUPFD, 10);
            if (rfd >= 0) close(pp.fromChild); else rfd = pp.fromChild;
            int wfd = fcntl(pp.toChild, F_DUPFD, 10);
            if (wfd >= 0) close(pp.toChild); else wfd = pp.toChild;
            std::string cname = node->coprocName.empty() ? "COPROC" : node->coprocName;
            state.arrays[cname].clear();
            state.arrays[cname].set(0, std::to_string(rfd));
            state.arrays[cname].set(1, std::to_string(wfd));
            state.vars[cname] = std::to_string(rfd);
            state.vars[cname + "_PID"] = std::to_string(pp.pid);
            state.lastBgPid = pp.pid;
            if (state.jobs) state.jobs->add(pp.pid, {pp.pid}, "coproc " + cname);
            return 0;
#else
            int toChild[2], fromChild[2];
            if (pipe(toChild) != 0) { perror("ark: coproc pipe"); return 1; }
            if (pipe(fromChild) != 0) { close(toChild[0]); close(toChild[1]); perror("ark: coproc pipe"); return 1; }
            std::cout.flush(); fflush(stdout);
            pid_t pid = fork();
            if (pid < 0) {
                close(toChild[0]); close(toChild[1]); close(fromChild[0]); close(fromChild[1]);
                perror("ark: coproc fork");
                return 1;
            }
            if (pid == 0) {
                state.subshellDepth++;
                resetChildSignals();
                dup2(toChild[0], STDIN_FILENO);
                dup2(fromChild[1], STDOUT_FILENO);
                close(toChild[0]); close(toChild[1]);
                close(fromChild[0]); close(fromChild[1]);
                int rc = execNode(node->children[0].get(), state);
                std::cout.flush();
                _exit(rc & 0xff);
            }
            close(toChild[0]);
            close(fromChild[1]);
            int rfd = fcntl(fromChild[0], F_DUPFD, 10);
            if (rfd >= 0) { close(fromChild[0]); } else { rfd = fromChild[0]; }
            int wfd = fcntl(toChild[1], F_DUPFD, 10);
            if (wfd >= 0) { close(toChild[1]); } else { wfd = toChild[1]; }
            std::string cname = node->coprocName.empty() ? "COPROC" : node->coprocName;
            state.arrays[cname].clear();
            state.arrays[cname].set(0, std::to_string(rfd));
            state.arrays[cname].set(1, std::to_string(wfd));
            state.vars[cname] = std::to_string(rfd);
            state.vars[cname + "_PID"] = std::to_string(pid);
            state.lastBgPid = pid;
            if (state.jobs) state.jobs->add(pid, {pid}, "coproc " + cname);
            return 0;
#endif
        }
        default:
            std::cerr << "ark: internal error: unimplemented node kind\n";
            return 1;
    }
}

// Background (`&`) is valid on any Command or Pipeline, at any nesting depth
// (POSIX allows it anywhere a pipeline appears, e.g. inside an if-branch) --
// handled centrally here so every node kind gets it uniformly instead of
// duplicating background logic in runCommand AND runPipeline separately.
static int execNodeNoRedir(Node* node, ShellState& state) {
    if (node->background && node->kind != NodeKind::List && node->kind != NodeKind::FunctionDef) {
        std::cout.flush();
        fflush(stdout);
#ifdef _WIN32
        if (node->kind == NodeKind::Command && !node->words.empty() &&
            !node->words[0].empty() && node->words[0][0] != SENT_ARITH && node->words[0][0] != SENT_COND) {
            size_t firstCmd = 0;
            std::vector<std::pair<std::string, std::string>> bgAssigns;
            while (firstCmd < node->words.size()) {
                ParsedAssignment pa;
                if (!parseAssignmentWord(node->words[firstCmd], pa)) break;
                bgAssigns.emplace_back(pa.name, expandNoSplit(pa.rhsRaw, state));
                firstCmd++;
            }
            if (firstCmd < node->words.size()) {
                std::vector<std::string> bgWords(node->words.begin() + firstCmd, node->words.end());
                auto bgArgv = expandWords(bgWords, state, false, /*allowDeclNoSplit=*/true);
                auto& reg = builtinRegistry();
                if (!bgArgv.empty() && !state.functions.count(bgArgv[0]) && !reg.count(bgArgv[0])) {
                    EnvSnapshotGuard envGuard;
                    for (const auto& [k, v] : bgAssigns) ::setenv(k.c_str(), v.c_str(), 1);
                    RedirGuard rguard(node->redirects, state);
                    if (!rguard.ok) return 1;
                    int launchErr = 0;
                    pid_t pid = platform::spawnAsync(bgArgv, {}, launchErr);
                    if (pid < 0) {
                        reportCommandNotFound(bgArgv[0], launchErr, /*allowPrompt=*/false);
                        return (launchErr == ENOENT) ? 127 : 126;
                    }
                    state.lastBgPid = pid;
                    if (state.jobs) state.jobs->add(pid, {pid}, buildCmdline(node));
                    return 0;
                }
            }
        }
        // Fallback for compound/builtin background nodes on Windows (no fork):
        // execute cleanly in isolated subshell state so parent state is preserved.
        {
            CwdGuard cwdGuard;
            EnvSnapshotGuard envGuard;
            ShellState childState = state;
            childState.subshellDepth++;
            childState.returnFlag = false;
            childState.loopCtl = ShellState::LoopCtl::None;
            childState.loopCtlLevels = 0;
            bool savedBg = node->background;
            node->background = false;
            try { (void)execNodeDispatch(node, childState); } catch (const SubshellExit&) {}
            node->background = savedBg;
        }
        return 0;
#else
        pid_t pid = fork();
        if (pid < 0) { perror("ark: fork"); return 1; }
        if (pid == 0) {
            state.subshellDepth++;
            resetChildSignals();
            setpgid(0, 0);
            int rc = execNodeDispatch(node, state);
            std::cout.flush();
            _exit(rc & 0xff);
        }
        setpgid(pid, pid);
        state.lastBgPid = pid;
        if (state.jobs) state.jobs->add(pid, {pid}, buildCmdline(node));
        return 0;
#endif
    }
    int status = execNodeDispatch(node, state);
    if (node->negate) status = (status == 0) ? 1 : 0; // leading `!`
    return status;
}

int execNode(Node* node, ShellState& state) {
    ProcessSubstitutionScope substitutions;
    bool wrap = !node->redirects.empty() &&
                (node->kind == NodeKind::If || node->kind == NodeKind::While ||
                 node->kind == NodeKind::Until || node->kind == NodeKind::For ||
                 node->kind == NodeKind::Select || node->kind == NodeKind::Case ||
                 node->kind == NodeKind::Group || node->kind == NodeKind::AnonFunc ||
                 node->kind == NodeKind::TryAlways || node->kind == NodeKind::Repeat);
    if (!wrap) return execNodeNoRedir(node, state);
    RedirGuard rguard(node->redirects, state);
    if (!rguard.ok) return 1;
    return execNodeNoRedir(node, state);
}

std::string captureCommandOutput(const std::string& cmd, ShellState& state) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return "";

    std::cout.flush();
    fflush(stdout);
#ifdef _WIN32
    int savedOut = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 64);
    if (savedOut < 0) {
        close(pipefd[0]); close(pipefd[1]);
        return "";
    }
    if (dup2(pipefd[1], STDOUT_FILENO) < 0) {
        close(savedOut);
        close(pipefd[0]); close(pipefd[1]);
        return "";
    }
    close(pipefd[1]);

    // Drain pipefd[0] concurrently on a reader thread so command substitutions
    // emitting arbitrary amounts of output (>4KB) never block on pipe capacity.
    std::string output;
    int readFd = pipefd[0];
    std::thread reader([readFd, &output]() {
        char buf[4096];
        for (;;) {
            ssize_t n = read(readFd, buf, sizeof(buf));
            if (n > 0) { output.append(buf, (size_t)n); continue; }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    });

    int rc = 0;
    {
        CwdGuard cwdGuard;
        EnvSnapshotGuard envGuard;
        ShellState childState = state;
        childState.subshellDepth++;
        childState.inCmdSubst = true;
        childState.returnFlag = false;
        childState.loopCtl = ShellState::LoopCtl::None;
        childState.loopCtlLevels = 0;
        try {
            std::string runCmd = childState.fishMode ? arkfish::transpileFishToArk(cmd) : cmd;
            Lexer lex(runCmd);
            Parser parser(lex.tokenize(), runCmd);
            auto ast = parser.parse();
            rc = execNode(ast.get(), childState);
        } catch (const SubshellExit& se) {
            rc = se.code;
        } catch (const std::exception&) {
            rc = 1;
        }
        std::cout.flush();
        fflush(stdout);
    }

    // Restoring STDOUT_FILENO closes the last write-end reference to the pipe,
    // signaling EOF to the reader thread.
    dup2(savedOut, STDOUT_FILENO);
    close(savedOut);
    reader.join();
    close(readFd);

    state.hasCmdSubStatus = true;
    state.lastCmdSubStatus = rc & 0xff;
    return output;
#else
    BlockSigchld guard;
    pid_t pid = fork();
    if (pid < 0) {
        perror("ark: fork");
        close(pipefd[0]); close(pipefd[1]);
        return "";
    }
    if (pid == 0) {
        state.subshellDepth++;
        state.inCmdSubst = true;
        resetChildSignals();
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int rc = 0;
        try {
            std::string runCmd = state.fishMode ? arkfish::transpileFishToArk(cmd) : cmd;
            Lexer lex(runCmd);
            Parser parser(lex.tokenize(), runCmd);
            auto ast = parser.parse();
            rc = execNode(ast.get(), state);
        } catch (const std::exception&) {
            rc = 1;
        }
        std::cout.flush();
        _exit(rc & 0xff);
    }

    close(pipefd[1]);
    std::string output;
    char buf[4096];
    for (;;) {
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) { output.append(buf, (size_t)n); continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(pipefd[0]);
    int status = 0;
    waitpidRetry(pid, &status, 0);
    state.hasCmdSubStatus = true;
    state.lastCmdSubStatus = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
    return output;
#endif
}
