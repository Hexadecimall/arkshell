#include "completer.h"
#include "arkfeatures.h"
#include "builtins.h"
#include "compat.h"
#include "complete.h"
#include "exec.h"
#include "expand.h"
#include "fish_compat.h"
#include "hooks.h"
#include "jobs.h"
#include "platform.h"
#include "plugin_registry.h"
#include "plugins.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#ifndef _WIN32
#include <fnmatch.h>
#include <glob.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace arkcomplete {
namespace {

struct FishRule {
    std::string shortOpt;   // -s x   -> "-x"
    std::string longOpt;    // -l foo -> "--foo"
    std::string oldOpt;     // -o foo -> "-foo"
    std::string desc;       // -d "description"
    std::string args;       // -a "a b c" or "(cmd)"
    std::string cond;       // -n "condition"
    bool noFiles = false;   // -f / -x
    bool reqArg = false;    // -r / -x
};

struct BashSpec {
    std::string func;       // -F fn
    std::string wordlist;   // -W "a b c"
    std::string command;    // -C cmd
    std::string globPat;    // -G pat
    std::string prefixStr;  // -P prefix
    std::string suffixStr;  // -S suffix
    std::string filterPat;  // -X filterpat
    std::unordered_set<std::string> compopts; // -o default/nospace/filenames/nosort/dirnames/...
    bool files = false;     // -f
    bool dirs = false;      // -d
    bool cmds = false;      // -c
    bool vars = false;      // -v
    bool exports = false;   // -e
    bool aliases = false;   // -a
    bool builtins = false;  // -b
    bool functions = false; // -A function
    bool keywords = false;  // -k / -A keyword
    bool jobs = false;      // -j / -A job
    bool running = false;   // -A running
    bool stopped = false;   // -A stopped
    bool shopts = false;    // -A shopt
    bool setopts = false;   // -A setopt
};

std::unordered_map<std::string, std::vector<FishRule>> g_fishRules;
std::unordered_map<std::string, BashSpec> g_bashSpecs;
BashSpec g_bashDefaultSpec; // complete -D
bool g_hasBashDefaultSpec = false;
BashSpec g_bashEmptySpec;   // complete -E
bool g_hasBashEmptySpec = false;
std::string g_activeBashCompCmd; // currently executing Bash completion command (for `compopt`)
std::unordered_map<std::string, std::string> g_zshCompdefs; // cmd -> _func or =otherCmd
std::vector<CompletionItem>* g_zshCompSink = nullptr;       // active in-process Zsh compsys sink
std::string g_zshCompPrefix;                                // curWord filter for in-process compsys
std::unordered_set<std::string> g_loadedFishCmds;
std::unordered_set<std::string> g_loadedNativeCmds;

bool fileExists(const std::string& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool dirExists(const std::string& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void mkdirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            std::string pre = path.substr(0, i);
            if (!pre.empty()) ::mkdir(pre.c_str(), 0755);
        }
    }
}

void pushUniqueDir(std::vector<std::string>& out, std::unordered_set<std::string>& seen, const std::string& dir) {
    if (dir.empty()) return;
    std::string d = dir;
    while (d.size() > 1 && d.back() == '/') d.pop_back();
    if (seen.insert(d).second) out.push_back(d);
}

// Discover matching subdirectories via glob (e.g. `/Applications/*.app/Contents/Resources/...`,
// `/usr/share/zsh/*/functions`, `~/.rustup/toolchains/*/share/zsh/site-functions`).
void pushGlobDirs(std::vector<std::string>& out, std::unordered_set<std::string>& seen, const std::string& pattern) {
    glob_t gl;
    if (::glob(pattern.c_str(), 0, nullptr, &gl) == 0) {
        for (size_t i = 0; i < gl.gl_pathc; i++) {
            std::string p = gl.gl_pathv[i];
            if (dirExists(p)) pushUniqueDir(out, seen, p);
        }
    }
    globfree(&gl);
}

// User-configured primary + extra folders (always searched first, in order).
std::vector<std::string> userCompletionDirs(const std::string& optionalSubdir = "") {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    std::string primary = arkcompat::primaryCompletionsDir();
    pushUniqueDir(out, seen, primary);
    if (!optionalSubdir.empty()) pushUniqueDir(out, seen, primary + "/" + optionalSubdir);
    for (const auto& d : arkcompat::extraCompletionDirs()) {
        pushUniqueDir(out, seen, d);
        if (!optionalSubdir.empty()) pushUniqueDir(out, seen, d + "/" + optionalSubdir);
    }
    return out;
}

std::vector<std::string> nativeCompletionSearchDirs() {
    return userCompletionDirs("ark");
}

std::vector<std::string> fishCompletionSearchDirs() {
    std::vector<std::string> dirs;
    std::unordered_set<std::string> seen;
    for (const auto& d : userCompletionDirs("fish")) pushUniqueDir(dirs, seen, d);
    if (!arkcompat::completeExternalDirsEnabled()) return dirs;

    if (const char* h = getenv("HOME")) {
        std::string home = h;
        pushUniqueDir(dirs, seen, home + "/.config/fish/completions");
        pushUniqueDir(dirs, seen, home + "/.local/share/fish/vendor_completions.d");
        pushUniqueDir(dirs, seen, home + "/.local/share/fish/generated_completions");
        pushGlobDirs(dirs, seen, home + "/.rustup/toolchains/*/share/fish/vendor_completions.d");
    }
    if (const char* bp = getenv("HOMEBREW_PREFIX"); bp && *bp) {
        pushUniqueDir(dirs, seen, std::string(bp) + "/share/fish/vendor_completions.d");
        pushUniqueDir(dirs, seen, std::string(bp) + "/share/fish/completions");
    }
    for (const char* d : {
             "/opt/homebrew/share/fish/vendor_completions.d",
             "/opt/homebrew/share/fish/completions",
             "/usr/local/share/fish/vendor_completions.d",
             "/usr/local/share/fish/completions",
             "/opt/local/share/fish/vendor_completions.d",
             "/usr/share/fish/vendor_completions.d",
             "/usr/share/fish/completions"}) {
        pushUniqueDir(dirs, seen, d);
    }
    pushGlobDirs(dirs, seen, "/Applications/*.app/Contents/Resources/fish/vendor_completions.d");
    return dirs;
}

std::vector<std::string> bashCompletionSearchDirs() {
    std::vector<std::string> dirs;
    std::unordered_set<std::string> seen;
    for (const auto& d : userCompletionDirs("bash")) pushUniqueDir(dirs, seen, d);
    if (!arkcompat::completeExternalDirsEnabled()) return dirs;

    if (const char* h = getenv("HOME")) {
        std::string home = h;
        pushUniqueDir(dirs, seen, home + "/.config/ark/bash-completions");
        pushUniqueDir(dirs, seen, home + "/.local/share/bash-completion/completions");
        pushUniqueDir(dirs, seen, home + "/.bash_completion.d");
        pushGlobDirs(dirs, seen, home + "/.rustup/toolchains/*/etc/bash_completion.d");
    }
    if (const char* bp = getenv("HOMEBREW_PREFIX"); bp && *bp) {
        pushUniqueDir(dirs, seen, std::string(bp) + "/share/bash-completion/completions");
        pushUniqueDir(dirs, seen, std::string(bp) + "/etc/bash_completion.d");
    }
    for (const char* d : {
             "/opt/homebrew/share/bash-completion/completions",
             "/opt/homebrew/etc/bash_completion.d",
             "/usr/local/share/bash-completion/completions",
             "/usr/local/etc/bash_completion.d",
             "/usr/share/bash-completion/completions",
             "/etc/bash_completion.d"}) {
        pushUniqueDir(dirs, seen, d);
    }
    pushGlobDirs(dirs, seen, "/Applications/*.app/Contents/Resources/bash-completion/completions");
    return dirs;
}

std::vector<std::string> zshCompletionSearchDirs(const ShellState* state = nullptr) {
    std::vector<std::string> dirs;
    std::unordered_set<std::string> seen;
    for (const auto& d : userCompletionDirs("zsh")) pushUniqueDir(dirs, seen, d);
    if (state) {
        for (const auto& fp : state->fpath) pushUniqueDir(dirs, seen, fp);
    }
    if (!arkcompat::completeExternalDirsEnabled()) return dirs;

    if (const char* h = getenv("HOME")) {
        std::string home = h;
        pushUniqueDir(dirs, seen, home + "/.config/ark/zsh-completions");
        pushUniqueDir(dirs, seen, home + "/.zsh/completions");
        pushUniqueDir(dirs, seen, home + "/.zfunc");
        pushUniqueDir(dirs, seen, home + "/.config/zsh/completions");
        pushUniqueDir(dirs, seen, home + "/.oh-my-zsh/completions");
        pushGlobDirs(dirs, seen, home + "/.rustup/toolchains/*/share/zsh/site-functions");
    }
    if (const char* bp = getenv("HOMEBREW_PREFIX"); bp && *bp) {
        pushUniqueDir(dirs, seen, std::string(bp) + "/share/zsh/site-functions");
        pushUniqueDir(dirs, seen, std::string(bp) + "/share/zsh-completions");
    }
    for (const char* d : {
             "/opt/homebrew/share/zsh/site-functions",
             "/opt/homebrew/share/zsh-completions",
             "/usr/local/share/zsh/site-functions",
             "/usr/share/zsh/site-functions",
             "/usr/share/zsh/vendor-completions"}) {
        pushUniqueDir(dirs, seen, d);
    }
    pushGlobDirs(dirs, seen, "/Applications/*.app/Contents/Resources/zsh/site-functions");
    pushGlobDirs(dirs, seen, "/usr/share/zsh/*/functions");
    return dirs;
}

std::string shellSq(const std::string& s) {
    std::string r = "'";
    for (char c : s) r += (c == '\'' ? "'\\''" : std::string(1, c));
    return r + "'";
}

bool isSafeShellIdent(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.' || c == '+')) return false;
    }
    return true;
}

// Run an external helper with a strict wall-clock timeout (ms) so a slow bash/zsh
// completion script can never hang Tab.
std::string runTimedCapture(const std::vector<std::string>& argv, int timeoutMs) {
    if (argv.empty()) return "";
#ifdef _WIN32
    std::string out;
    if (!platform::runCapture(argv, timeoutMs, out)) return "";
    if (out.size() > 256 * 1024) out.resize(256 * 1024);
    return out;
#else
    int pfd[2];
    if (pipe(pfd) != 0) return "";
    BlockSigchld sigchldGuard;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return ""; }
    if (pid == 0) {
        setpgid(0, 0);
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        signal(SIGCHLD, SIG_DFL);
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); dup2(devnull, STDERR_FILENO); close(devnull); }
        std::vector<char*> cargv;
        for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    std::string out;
    char buf[4096];
    bool timedOut = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) { timedOut = true; break; }
        struct pollfd p { pfd[0], POLLIN, 0 };
        int r = poll(&p, 1, (int)std::min<long long>(rem, 50));
        if (r > 0) {
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) {
                out.append(buf, (size_t)n);
                if (out.size() > 256 * 1024) break;
                continue;
            }
            if (n == 0) break;
            if (errno != EAGAIN && errno != EINTR) break;
        } else if (r < 0 && errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    int st = 0;
    if (timedOut) {
        kill(-pid, SIGKILL);
        waitpidRetry(pid, &st, 0);
    } else if (waitpid(pid, &st, WNOHANG) == 0) {
        // Give a just-exited child a moment before killing its process group.
        struct timespec ts{0, 10000000}; // 10ms
        nanosleep(&ts, nullptr);
        if (waitpid(pid, &st, WNOHANG) == 0) kill(-pid, SIGKILL);
        waitpidRetry(pid, &st, 0);
    }
    return out;
#endif
}

// Expand file-local `$var` references recorded from `set [-l|-g] var val...`
// inside a `.fish` completion file (e.g. ghostty.fish's `set -l commands "..."`).
std::string expandFileVars(const std::string& s, const std::unordered_map<std::string, std::string>& vars) {
    if (vars.empty() || s.find('$') == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '$' && i + 1 < s.size() && (std::isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            size_t j = i + 1;
            while (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            std::string name = s.substr(i + 1, j - i - 1);
            auto it = vars.find(name);
            if (it != vars.end()) out += it->second;
            else out += s.substr(i, j - i);
            i = j - 1;
        } else {
            out += s[i];
        }
    }
    return out;
}

// Tokenize a Fish completion line (quote-aware, preserving whether double-quoted
// tokens may expand file-local `$var`s).
std::vector<std::string> tokenizeFishLine(const std::string& line,
                                          const std::unordered_map<std::string, std::string>* fileVars = nullptr) {
    std::vector<std::string> out;
    std::string cur;
    bool inS = false, inD = false, active = false, expandVars = false;
    auto flushTok = [&]() {
        if (!active) return;
        if (fileVars && expandVars) cur = expandFileVars(cur, *fileVars);
        out.push_back(cur);
        cur.clear();
        active = false;
        expandVars = false;
    };
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (!inS && !inD && c == '#') break;
        if (c == '\\' && i + 1 < line.size()) {
            // Fish treats \' inside single quotes as an escaped single quote, and \t/\n inside double quotes!
            if (inS && (line[i + 1] == '\'' || line[i + 1] == '\\')) { cur += line[++i]; active = true; continue; }
            if (inD && line[i + 1] == 't') { cur += '\t'; i++; active = true; continue; }
            if (inD && line[i + 1] == 'n') { cur += '\n'; i++; active = true; continue; }
            if (!inS) { cur += line[++i]; active = true; continue; }
        }
        if (c == '\'' && !inD) { inS = !inS; active = true; continue; }
        if (c == '"' && !inS) { inD = !inD; active = true; if (inD) expandVars = true; continue; }
        if (!inS && !inD && (c == ' ' || c == '\t')) { flushTok(); continue; }
        if (!inS && c == '$') expandVars = true;
        cur += c; active = true;
    }
    flushTok();
    return out;
}

void parseFishCompleteArgv(const std::vector<std::string>& argv) {
    std::vector<std::string> cmds;
    FishRule r;
    bool erase = false;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if ((a == "-c" || a == "--command") && i + 1 < argv.size()) cmds.push_back(argv[++i]);
        else if (a.rfind("--command=", 0) == 0) cmds.push_back(a.substr(10));
        else if ((a == "-p" || a == "--path") && i + 1 < argv.size()) {
            std::string p = argv[++i];
            size_t sl = p.rfind('/');
            cmds.push_back(sl == std::string::npos ? p : p.substr(sl + 1));
        }
        else if (a.rfind("--path=", 0) == 0) {
            std::string p = a.substr(7);
            size_t sl = p.rfind('/');
            cmds.push_back(sl == std::string::npos ? p : p.substr(sl + 1));
        }
        else if ((a == "-s" || a == "--short-option") && i + 1 < argv.size()) r.shortOpt = argv[++i];
        else if ((a == "-l" || a == "--long-option") && i + 1 < argv.size()) r.longOpt = argv[++i];
        else if ((a == "-o" || a == "--old-option") && i + 1 < argv.size()) r.oldOpt = argv[++i];
        else if ((a == "-d" || a == "--description") && i + 1 < argv.size()) r.desc = argv[++i];
        else if ((a == "-a" || a == "--arguments") && i + 1 < argv.size()) r.args = argv[++i];
        else if ((a == "-n" || a == "--condition") && i + 1 < argv.size()) r.cond = argv[++i];
        else if (a == "-f" || a == "--no-files") r.noFiles = true;
        else if (a == "-F" || a == "--force-files") r.noFiles = false;
        else if (a == "-k" || a == "--keep-order") {}
        else if (a == "-r" || a == "--require-parameter") r.reqArg = true;
        else if (a == "-x" || a == "--exclusive") { r.noFiles = true; r.reqArg = true; }
        else if (a == "-e" || a == "--erase") erase = true;
        else if (a == "-w" || a == "--wraps") {
            if (i + 1 < argv.size()) {
                std::string target = argv[++i];
                for (const auto& c : cmds) {
                    if (g_fishRules.count(target)) {
                        auto& dst = g_fishRules[c];
                        dst.insert(dst.end(), g_fishRules[target].begin(), g_fishRules[target].end());
                    }
                }
            }
        }
    }
    for (const auto& cmd : cmds) {
        if (erase) g_fishRules.erase(cmd);
        else g_fishRules[cmd].push_back(r);
    }
}

// Fast local Homebrew completions (zero `brew` forks!): reads installed Cellar/Caskroom
// dirs and Homebrew's local API name lists directly.
std::vector<std::string> fastBrewLocalList(const std::string& fnName, const std::string& curWord) {
    std::vector<std::string> out;
    auto listDir = [&](const std::string& dir) {
        DIR* d = opendir(dir.c_str());
        if (!d) return;
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string n = e->d_name;
            if (n.empty() || n[0] == '.') continue;
            if (n.rfind(curWord, 0) == 0) out.push_back(n);
            if (out.size() >= 200) break;
        }
        closedir(d);
    };
    auto readNamesFile = [&](const std::string& path) {
        std::ifstream f(path);
        if (!f.is_open()) return false;
        std::string ln;
        while (std::getline(f, ln)) {
            if (!ln.empty() && ln.rfind(curWord, 0) == 0) {
                out.push_back(ln);
                if (out.size() >= 200) break;
            }
        }
        return true;
    };

    std::string prefix = getenv("HOMEBREW_PREFIX") ? getenv("HOMEBREW_PREFIX")
                       : (dirExists("/opt/homebrew") ? "/opt/homebrew" : "/usr/local");
    if (fnName == "__fish_brew_suggest_formulae_installed") {
        listDir(prefix + "/Cellar");
    } else if (fnName == "__fish_brew_suggest_casks_installed") {
        listDir(prefix + "/Caskroom");
    } else if (fnName == "__fish_brew_suggest_formulae_all") {
        const char* h = getenv("HOME");
        std::string home = h ? h : "";
        if (!readNamesFile(home + "/Library/Caches/Homebrew/api/formula_names.txt"))
            readNamesFile(home + "/.config/ark/brew_formulae.cache");
    } else if (fnName == "__fish_brew_suggest_casks_all") {
        const char* h = getenv("HOME");
        std::string home = h ? h : "";
        if (!readNamesFile(home + "/Library/Caches/Homebrew/api/cask_names.txt"))
            readNamesFile(home + "/.config/ark/brew_casks.cache");
    }
    return out;
}

// Evaluate Fish `-n` completion conditions natively in C++ (zero forks!).
bool endsWithStr(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool evalFishCondition(const std::string& cond,
                       const std::vector<std::string>& words,
                       size_t wordIdx,
                       const std::string& curWord,
                       ShellState* state = nullptr) {
    std::string c = cond;
    size_t a = c.find_first_not_of(" \t");
    if (a == std::string::npos) return true;
    c = c.substr(a);

    // Split `; or ` / ` || ` first (lowest precedence), then `; and ` / ` && `
    for (const char* sep : {"; or ", " || "}) {
        size_t p = c.find(sep);
        if (p != std::string::npos)
            return evalFishCondition(c.substr(0, p), words, wordIdx, curWord, state) ||
                   evalFishCondition(c.substr(p + std::strlen(sep)), words, wordIdx, curWord, state);
    }
    for (const char* sep : {"; and ", " && "}) {
        size_t p = c.find(sep);
        if (p != std::string::npos)
            return evalFishCondition(c.substr(0, p), words, wordIdx, curWord, state) &&
                   evalFishCondition(c.substr(p + std::strlen(sep)), words, wordIdx, curWord, state);
    }
    if (c.rfind("not ", 0) == 0) return !evalFishCondition(c.substr(4), words, wordIdx, curWord, state);

    auto toks = tokenizeFishLine(c);
    if (toks.empty()) return true;
    const std::string& fn = toks[0];

    std::vector<std::string> priorNonFlags;
    std::unordered_set<std::string> priorAll;
    for (size_t i = 1; i < wordIdx && i < words.size(); i++) {
        priorAll.insert(words[i]);
        if (!words[i].empty() && words[i][0] != '-') priorNonFlags.push_back(words[i]);
    }
    std::string firstArg = (wordIdx > 1 && words.size() > 1) ? words[1] : "";

    if (fn == "__fish_use_subcommand" || fn == "__fish_is_first_token" || fn == "__fish_is_first_arg" ||
        (fn.rfind("__fish_", 0) == 0 && endsWithStr(fn, "_needs_command"))) {
        return priorNonFlags.empty();
    }
    if (fn == "__fish_seen_subcommand_from" ||
        (fn.rfind("__fish_", 0) == 0 && endsWithStr(fn, "_using_subcommand"))) {
        for (size_t k = 1; k < toks.size(); k++) {
            for (const auto& p : priorNonFlags) if (p == toks[k]) return true;
        }
        return false;
    }
    if (fn == "__fish_brew_command") {
        if (toks.size() == 1) return !firstArg.empty();
        for (size_t k = 1; k < toks.size(); k++) if (firstArg == toks[k]) return true;
        return false;
    }
    if (fn == "__fish_brew_no_subcmd") {
        return wordIdx == 2; // exactly 1 arg (`brew <cmd> <TAB>`)
    }
    if (fn == "__fish_brew_subcommand") {
        if (toks.size() < 3 || wordIdx < 3 || words.size() < 3) return false;
        if (words[1] != toks[1]) return false;
        for (size_t k = 2; k < toks.size(); k++) if (words[2] == toks[k]) return true;
        return false;
    }
    if (fn == "__fish_contains_opt" || fn == "__fish_seen_argument" ||
        fn.find("contains_opt") != std::string::npos) {
        bool nextShort = false, nextLong = false;
        for (size_t k = 1; k < toks.size(); k++) {
            if (toks[k] == "-s") { nextShort = true; continue; }
            if (toks[k] == "-l") { nextLong = true; continue; }
            std::string flag = nextShort ? ("-" + toks[k]) : (nextLong ? ("--" + toks[k]) : ("--" + toks[k]));
            nextShort = nextLong = false;
            if (priorAll.count(flag)) return true;
        }
        return false;
    }
    if (fn == "__fish_prev_arg_in") {
        if (wordIdx == 0 || wordIdx - 1 >= words.size()) return false;
        const std::string& prev = words[wordIdx - 1];
        for (size_t k = 1; k < toks.size(); k++) if (prev == toks[k]) return true;
        return false;
    }
    // `string match [-q] [--] '<glob>' (commandline ...)` (used by ghostty.fish for `+cmd`)
    if (fn == "string" && toks.size() >= 4 && toks[1] == "match") {
        bool invert = false;
        size_t k = 2;
        while (k < toks.size() && !toks[k].empty() && toks[k][0] == '-') {
            if (toks[k] == "--") { k++; break; }
            if (toks[k].find('v') != std::string::npos) invert = true;
            k++;
        }
        if (k < toks.size()) {
            bool m = (::fnmatch(toks[k].c_str(), curWord.c_str(), 0) == 0);
            return invert ? !m : m;
        }
    }
    // Fallback: evaluate real Fish condition commands (e.g. `test -d .git`, custom Fish predicates)
    if (state && (fn == "test" || fn == "[" || fn == "true" || fn == "false" || state->functions.count(fn))) {
        std::string savedBuf = state->vars.count("BUFFER") ? state->vars["BUFFER"] : "";
        std::string line;
        for (size_t k = 0; k < words.size(); k++) { if (k) line += " "; line += words[k]; }
        state->vars["BUFFER"] = line;
        int rc = arkfish::execFishSource(c, "complete-cond", *state);
        state->vars["BUFFER"] = savedBuf;
        return rc == 0;
    }
    return true;
}

std::string findNativeCompletionFile(const std::string& cmd) {
    for (const auto& dir : nativeCompletionSearchDirs()) {
        std::string p = dir + "/" + cmd + ".ark";
        if (fileExists(p)) return p;
    }
    return "";
}

std::string findFishCompletionFile(const std::string& cmd) {
    for (const auto& dir : fishCompletionSearchDirs()) {
        std::string p = dir + "/" + cmd + ".fish";
        if (fileExists(p)) return p;
    }
    return "";
}

std::string findBashCompletionFile(const std::string& cmd) {
    for (const auto& dir : bashCompletionSearchDirs()) {
        for (const std::string& cand : {dir + "/" + cmd, dir + "/" + cmd + ".bash", dir + "/" + cmd + "-completion.bash"}) {
            if (fileExists(cand)) return cand;
        }
    }
    return "";
}

std::string findZshCompletionFile(const std::string& cmd, const ShellState* state = nullptr) {
    for (const auto& dir : zshCompletionSearchDirs(state)) {
        std::string cand = dir + "/_" + cmd;
        if (fileExists(cand)) return cand;
    }
    return "";
}

void ensureNativeLoaded(const std::string& cmd, ShellState& state) {
    if (!arkcompat::completeNativeEnabled() || g_loadedNativeCmds.count(cmd)) return;
    g_loadedNativeCmds.insert(cmd);
    std::string p = findNativeCompletionFile(cmd);
    if (!p.empty()) {
        std::ifstream f(p);
        std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (!src.empty()) execSourceInState(src, state, true);
    }
}

void ensureFishLoaded(const std::string& cmd) {
    if (!arkcompat::completeFishEnabled() || g_loadedFishCmds.count(cmd)) return;
    g_loadedFishCmds.insert(cmd);
    std::string p = findFishCompletionFile(cmd);
    if (!p.empty()) loadFishCompletionFile(p);
}

std::vector<CompletionItem> evalFishRulesFor(const std::string& cmd,
                                             const std::vector<std::string>& words,
                                             size_t wordIdx,
                                             const std::string& curWord,
                                             ShellState& state,
                                             bool& suppressFiles) {
    std::vector<CompletionItem> out;
    auto it = g_fishRules.find(cmd);
    if (it == g_fishRules.end()) return out;

    bool wantFlags = !curWord.empty() && curWord[0] == '-';
    std::string prevWord = (wordIdx > 0 && wordIdx - 1 < words.size()) ? words[wordIdx - 1] : "";
    size_t curEq = curWord.find('=');
    std::string curOptPart = (curEq != std::string::npos) ? curWord.substr(0, curEq) : "";
    std::string curValPart = (curEq != std::string::npos) ? curWord.substr(curEq + 1) : "";

    auto emitArgTokens = [&](const std::string& argSpec, const std::string& fallbackDesc,
                             const std::string& matchPrefix, const std::string& outPrefix) {
        if (argSpec.size() >= 2 && argSpec.front() == '(' && argSpec.back() == ')') {
            std::string inner = argSpec.substr(1, argSpec.size() - 2);
            if (inner.rfind("__fish_brew_suggest_", 0) == 0) {
                for (const auto& item : fastBrewLocalList(inner, matchPrefix))
                    out.push_back({outPrefix + item, fallbackDesc});
            } else if (inner == "__fish_complete_directories") {
                for (const auto& p : completePath(matchPrefix))
                    if (isDirectory(p)) out.push_back({outPrefix + p, fallbackDesc});
            } else if (inner.rfind("__fish_", 0) != 0) {
                std::string cap = captureCommandOutput(inner, state);
                std::istringstream is(cap);
                std::string ln;
                while (std::getline(is, ln)) {
                    if (ln.empty()) continue;
                    size_t tab = ln.find('\t');
                    std::string tok = (tab == std::string::npos) ? ln : ln.substr(0, tab);
                    std::string desc = (tab == std::string::npos) ? fallbackDesc : ln.substr(tab + 1);
                    if (tok.rfind(matchPrefix, 0) == 0) out.push_back({outPrefix + tok, desc});
                }
            }
            return;
        }
        // Fish clap-style multiline / tab-delimited args: "val1\t'desc 1'\nval2\t'desc 2'"
        if (argSpec.find('\n') != std::string::npos || argSpec.find('\t') != std::string::npos) {
            std::istringstream is(argSpec);
            std::string ln;
            while (std::getline(is, ln)) {
                size_t a = ln.find_first_not_of(" \r");
                if (a == std::string::npos) continue;
                ln = ln.substr(a);
                size_t tab = ln.find('\t');
                std::string tok = (tab == std::string::npos) ? ln : ln.substr(0, tab);
                std::string desc = (tab == std::string::npos) ? fallbackDesc : ln.substr(tab + 1);
                if (desc.size() >= 2 && ((desc.front() == '\'' && desc.back() == '\'') ||
                                         (desc.front() == '"' && desc.back() == '"'))) {
                    desc = desc.substr(1, desc.size() - 2);
                }
                if (desc.empty()) desc = fallbackDesc;
                if (!tok.empty() && tok.rfind(matchPrefix, 0) == 0)
                    out.push_back({outPrefix + tok, desc});
            }
            return;
        }
        std::istringstream is(argSpec);
        std::string tok;
        while (is >> tok) {
            if (tok.rfind(matchPrefix, 0) == 0) out.push_back({outPrefix + tok, fallbackDesc});
        }
    };

    for (const auto& r : it->second) {
        if (!r.cond.empty() && !evalFishCondition(r.cond, words, wordIdx, curWord, &state)) continue;

        bool hasOpt = !r.shortOpt.empty() || !r.longOpt.empty() || !r.oldOpt.empty();
        if (!r.shortOpt.empty()) {
            std::string opt = "-" + r.shortOpt;
            if (wantFlags && opt.rfind(curWord, 0) == 0) out.push_back({opt, r.desc});
        }
        if (!r.longOpt.empty()) {
            std::string opt = "--" + r.longOpt;
            if (wantFlags && opt.rfind(curWord, 0) == 0) out.push_back({opt, r.desc});
        }
        if (!r.oldOpt.empty()) {
            std::string opt = "-" + r.oldOpt;
            if (wantFlags && opt.rfind(curWord, 0) == 0) out.push_back({opt, r.desc});
        }

        // Support `--opt=val` inline argument completion for option rules!
        bool eqMatch = false;
        if (hasOpt && !curOptPart.empty()) {
            eqMatch = (!r.longOpt.empty() && curOptPart == "--" + r.longOpt) ||
                      (!r.oldOpt.empty() && curOptPart == "-" + r.oldOpt);
            if (eqMatch) {
                if (r.noFiles) suppressFiles = true;
                if (!r.args.empty()) emitArgTokens(r.args, r.desc, curValPart, curOptPart + "=");
                continue;
            }
        }

        // If this rule belongs to an option flag (`-l foo -r -a "bar baz"`), ONLY
        // emit its `-a` arguments (and honor `-f`/`-x`) when `prevWord` IS that flag!
        bool prevMatchesOpt = false;
        if (hasOpt && !prevWord.empty()) {
            if (!r.shortOpt.empty() && prevWord == "-" + r.shortOpt) prevMatchesOpt = true;
            if (!r.longOpt.empty() && prevWord == "--" + r.longOpt) prevMatchesOpt = true;
            if (!r.oldOpt.empty() && prevWord == "-" + r.oldOpt) prevMatchesOpt = true;
        }
        if (r.noFiles && (!hasOpt || prevMatchesOpt || eqMatch)) suppressFiles = true;
        bool emitArgs = !r.args.empty() && (!hasOpt || prevMatchesOpt);
        if (emitArgs) emitArgTokens(r.args, r.desc, curWord, "");
    }
    return out;
}

std::vector<CompletionItem> evalBashSpec(const BashSpec& sp,
                                         const std::string& cmd,
                                         const std::vector<std::string>& words,
                                         size_t wordIdx,
                                         const std::string& curWord,
                                         ShellState& state,
                                         bool caseInsensitive = false) {
    auto matchesPrefix = [&](const std::string& cand) {
        if (curWord.empty()) return true;
        if (!caseInsensitive) return cand.rfind(curWord, 0) == 0;
        if (cand.size() < curWord.size()) return false;
        for (size_t k = 0; k < curWord.size(); k++) {
            if (std::tolower((unsigned char)cand[k]) != std::tolower((unsigned char)curWord[k])) return false;
        }
        return true;
    };
    std::vector<CompletionItem> out;
    if (!sp.wordlist.empty()) {
        // Split wordlist by $IFS (default space/tab/newline)
        std::string ifs = " \t\n";
        if (auto vit = state.vars.find("IFS"); vit != state.vars.end()) ifs = vit->second;
        auto isIfs = [&](char c) { return ifs.find(c) != std::string::npos; };
        auto isIfsWs = [&](char c) { return (c == ' ' || c == '\t' || c == '\n') && isIfs(c); };
        size_t pos = 0, n = sp.wordlist.size();
        while (pos < n) {
            while (pos < n && isIfsWs(sp.wordlist[pos])) pos++;
            if (pos >= n) break;
            size_t s = pos;
            while (pos < n && !isIfs(sp.wordlist[pos])) pos++;
            std::string tok = sp.wordlist.substr(s, pos - s);
            if (!tok.empty() && matchesPrefix(tok)) out.push_back({tok, ""});
            while (pos < n && isIfsWs(sp.wordlist[pos])) pos++;
            if (pos < n && isIfs(sp.wordlist[pos]) && !isIfsWs(sp.wordlist[pos])) pos++;
        }
    }
    if (!sp.func.empty() && state.functions.count(sp.func)) {
        state.arrays["COMP_WORDS"] = words;
        state.vars["COMP_CWORD"] = std::to_string(wordIdx);
        std::string compLine;
        for (size_t wi = 0; wi < words.size(); wi++) { if (wi) compLine += " "; compLine += words[wi]; }
        state.vars["COMP_LINE"] = compLine;
        state.vars["COMP_POINT"] = std::to_string(compLine.size());
        state.vars["COMP_TYPE"] = "9";
        state.vars["COMP_KEY"] = "9";
        if (!state.vars.count("COMP_WORDBREAKS")) state.vars["COMP_WORDBREAKS"] = " \t\n\"'><=;|&(:";
        state.arrays["COMPREPLY"].clear();
        std::string prev = (wordIdx > 0 && wordIdx - 1 < words.size()) ? words[wordIdx - 1] : "";
        std::string prevActive = g_activeBashCompCmd;
        g_activeBashCompCmd = cmd;
        callNamedFunction(sp.func, {cmd, curWord, prev}, state);
        g_activeBashCompCmd = prevActive;
        for (const auto& c : state.arrays["COMPREPLY"].values())
            out.push_back({c, ""});
    }
    if (!sp.command.empty()) {
        std::string cap = captureCommandOutput(sp.command + " " + shellSq(cmd) + " " + shellSq(curWord), state);
        std::istringstream is(cap);
        std::string ln;
        while (std::getline(is, ln)) if (!ln.empty() && matchesPrefix(ln)) out.push_back({ln, ""});
    }
    if (!sp.globPat.empty()) {
        glob_t gl;
        if (::glob(sp.globPat.c_str(), 0, nullptr, &gl) == 0) {
            for (size_t k = 0; k < gl.gl_pathc; k++) {
                std::string p = gl.gl_pathv[k];
                if (matchesPrefix(p)) out.push_back({p, ""});
            }
        }
        globfree(&gl);
    }
    if (sp.files) {
        for (const auto& p : completePath(curWord)) out.push_back({p, ""});
    }
    if (sp.dirs) {
        for (const auto& p : completePath(curWord)) if (isDirectory(p)) out.push_back({p, ""});
    }
    if (sp.cmds) {
        for (const auto& c : completeCommand(curWord)) out.push_back({c, ""});
    }
    if (sp.vars) {
        for (const auto& kv : state.vars) if (matchesPrefix(kv.first)) out.push_back({kv.first, ""});
    }
    if (sp.exports) {
        for (const auto& k : state.exportedVars) if (matchesPrefix(k)) out.push_back({k, ""});
    }
    if (sp.aliases) {
        for (const auto& kv : state.aliases) if (matchesPrefix(kv.first)) out.push_back({kv.first, ""});
    }
    if (sp.builtins) {
        for (const auto& kv : builtinRegistry()) if (matchesPrefix(kv.first)) out.push_back({kv.first, ""});
    }
    if (sp.functions) {
        for (const auto& kv : state.functions) if (matchesPrefix(kv.first)) out.push_back({kv.first, ""});
    }
    if (sp.keywords) {
        for (const char* kw : {"if","then","else","elif","fi","case","esac","for","select","while","until","do","done","in","function","time","coproc","{","}","[[","]]","!"})
            if (matchesPrefix(kw)) out.push_back({kw, ""});
    }
    if ((sp.jobs || sp.running || sp.stopped) && state.jobs) {
        for (Job* j : state.jobs->all()) {
            if (sp.running && j->state != Job::State::Running) continue;
            if (sp.stopped && j->state != Job::State::Stopped) continue;
            if (matchesPrefix(j->cmdline)) out.push_back({j->cmdline, ""});
        }
    }
    if (sp.shopts) {
        for (const auto& kv : state.shellOpts) if (matchesPrefix(kv.first)) out.push_back({kv.first, ""});
    }
    if (sp.setopts) {
        for (const char* so : {"allexport","braceexpand","emacs","errexit","errtrace","functrace","hashall","monitor","noclobber","noglob","nounset","pipefail","posix","vi","xtrace"})
            if (matchesPrefix(so)) out.push_back({so, ""});
    }
    // Apply -X filterpat (leading '!' inverts filter) and -P prefix / -S suffix
    if (!sp.filterPat.empty()) {
        bool invert = (!sp.filterPat.empty() && sp.filterPat[0] == '!');
        std::string pat = invert ? sp.filterPat.substr(1) : sp.filterPat;
        std::vector<CompletionItem> filtered;
        for (auto& it : out) {
            bool m = zshGlobMatch(pat, it.text);
            if (invert ? m : !m) filtered.push_back(std::move(it));
        }
        out = std::move(filtered);
    }
    if (!sp.prefixStr.empty() || !sp.suffixStr.empty()) {
        for (auto& it : out) it.text = sp.prefixStr + it.text + sp.suffixStr;
    }
    return out;
}

std::vector<CompletionItem> queryBashBridge(const std::string& cmd,
                                            const std::vector<std::string>& words,
                                            size_t wordIdx,
                                            const std::string& curWord) {
    if (!arkcompat::completeBashEnabled()) return {};
    std::string scriptPath = findBashCompletionFile(cmd);
    if (scriptPath.empty()) return {};

    auto sq = [](const std::string& s) {
        std::string r = "'";
        for (char c : s) r += (c == '\'' ? "'\\''" : std::string(1, c));
        return r + "'";
    };
    std::ostringstream sh;
    sh << "for f in /opt/homebrew/share/bash-completion/bash_completion /usr/local/share/bash-completion/bash_completion /usr/share/bash-completion/bash_completion; do [ -r \"$f\" ] && source \"$f\" 2>/dev/null && break; done\n";
    sh << "source " << sq(scriptPath) << " 2>/dev/null\n";
    sh << "COMP_WORDS=(";
    for (size_t i = 0; i < words.size(); i++) { if (i) sh << " "; sh << sq(words[i]); }
    sh << ")\n";
    sh << "COMP_CWORD=" << wordIdx << "\n";
    std::string line;
    for (size_t i = 0; i < words.size(); i++) { if (i) line += " "; line += words[i]; }
    sh << "COMP_LINE=" << sq(line) << "\nCOMP_POINT=" << line.size() << "\n";
    sh << "fn=$(complete -p " << sq(cmd) << " 2>/dev/null | sed -n 's/.*-F \\([^ ]*\\).*/\\1/p')\n";
    sh << "if [ -n \"$fn\" ]; then \"$fn\" " << sq(cmd) << " " << sq(curWord) << " "
       << sq(wordIdx > 0 && wordIdx - 1 < words.size() ? words[wordIdx - 1] : "") << " 2>/dev/null; "
       << "printf '%s\\n' \"${COMPREPLY[@]}\"; fi\n";

    std::string bashBin = (access("/opt/homebrew/bin/bash", X_OK) == 0) ? "/opt/homebrew/bin/bash" : "bash";
    std::string out = runTimedCapture({bashBin, "--noprofile", "--norc", "-c", sh.str()}, 400);
    std::vector<CompletionItem> items;
    std::istringstream is(out);
    std::string ln;
    while (std::getline(is, ln)) {
        if (!ln.empty() && ln.rfind(curWord, 0) == 0) items.push_back({ln, ""});
    }
    return items;
}

std::vector<CompletionItem> queryZshBridge(const std::string& cmd,
                                           const std::vector<std::string>& words,
                                           size_t wordIdx,
                                           const std::string& curWord,
                                           const ShellState& state) {
    if (!arkcompat::completeZshEnabled()) return {};
    std::string targetCmd = cmd;
    std::string targetFn;
    if (auto it = g_zshCompdefs.find(cmd); it != g_zshCompdefs.end()) {
        const std::string& mapped = it->second;
        if (!mapped.empty() && mapped[0] == '=') targetCmd = mapped.substr(1);
        else if (!mapped.empty()) {
            targetFn = mapped;
            targetCmd = (mapped[0] == '_') ? mapped.substr(1) : mapped;
        }
    }
    if (targetFn.empty()) targetFn = "_" + targetCmd;
    if (!isSafeShellIdent(targetCmd) || !isSafeShellIdent(targetFn)) return {};
    std::string funcFile = findZshCompletionFile(targetCmd, &state);
    if (funcFile.empty()) return {};

    std::ostringstream zsh;
    zsh << "emulate -L zsh\n";
    zsh << "words=(";
    for (size_t i = 0; i < words.size(); i++) { if (i) zsh << " "; zsh << shellSq(words[i]); }
    zsh << ")\n";
    zsh << "CURRENT=" << (wordIdx + 1) << "\n";
    zsh << "PREFIX=" << shellSq(curWord) << "; IPREFIX=''; SUFFIX=''\n";
    zsh << "__ark_emitted=0\n";
    zsh << "compadd() { while [[ $1 == -* ]]; do case $1 in -d|-J|-V|-X|-p|-P|-S|-s|-O|-A|-D|-M|-W|-F) shift ;; --) shift; break ;; esac; shift; done; for x in \"$@\"; do __ark_emitted=1; print -r -- \"$x\"; done; }\n";
    zsh << "_describe() { shift; local arr=\"$1\"; for item in \"${(P@)arr}\"; do __ark_emitted=1; print -r -- \"${item%%:*}\t${item#*:}\"; done; }\n";
    zsh << "_arguments() { local spec opt desc; for spec in \"$@\"; do\n"
           "  case $spec in -s|-S|-C|-w|-W|-n|-A|-O|-M|--) continue ;; esac\n"
           "  [[ $spec == \\(*\\)* ]] && spec=\"${spec#*)}\"\n"
           "  [[ $spec == \\** ]] && spec=\"${spec#\\*}\"\n"
           "  [[ $spec == +* ]] && spec=\"${spec#+}\"\n"
           "  opt=\"${spec%%[*=:[]*}\"\n"
           "  if [[ -n $opt && $opt == -* ]]; then\n"
           "    desc=''\n"
           "    if [[ $spec == *\\[*\\]* ]]; then desc=\"${spec#*\\[}\"; desc=\"${desc%%\\]*}\"; fi\n"
           "    __ark_emitted=1\n"
           "    if [[ -n $desc ]]; then print -r -- \"${opt}\t${desc}\"; else print -r -- \"$opt\"; fi\n"
           "  fi\n"
           "done; }\n";
    zsh << "source " << shellSq(funcFile) << " 2>/dev/null\n";
    zsh << "if (( ! __ark_emitted )) && typeset -f " << targetFn << " >/dev/null; then " << targetFn << " 2>/dev/null; fi\n";

    std::string out = runTimedCapture({"zsh", "--no-rcs", "-c", zsh.str()}, 500);
    std::vector<CompletionItem> items;
    std::istringstream is(out);
    std::string ln;
    while (std::getline(is, ln)) {
        if (ln.empty()) continue;
        size_t tab = ln.find('\t');
        std::string tok = (tab == std::string::npos) ? ln : ln.substr(0, tab);
        std::string desc = (tab == std::string::npos) ? "" : ln.substr(tab + 1);
        if (tok.rfind(curWord, 0) == 0) items.push_back({tok, desc});
    }
    return items;
}

size_t countFilesInDir(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    size_t n = 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] != '.') n++;
    }
    closedir(d);
    return n;
}

bool copyFileBytes(const std::string& src, const std::string& dst) {
    struct stat stSrc{}, stDst{};
    if (::stat(src.c_str(), &stSrc) == 0 && ::stat(dst.c_str(), &stDst) == 0 &&
        stSrc.st_dev == stDst.st_dev && stSrc.st_ino == stDst.st_ino) {
        return false; // never truncate a file onto itself
    }
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) return false;
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out << in.rdbuf();
    return out.good();
}

} // namespace

bool isSkippedHelperFile(const std::string& n) {
    if (n.empty() || n[0] == '.') return true;
    auto endsWith = [&](const std::string& sfx) {
        return n.size() >= sfx.size() && n.compare(n.size() - sfx.size(), sfx.size(), sfx) == 0;
    };
    if (endsWith("-prompt.sh") || endsWith(".md") || endsWith(".txt") ||
        endsWith(".zwc") || endsWith(".pyc") || endsWith(".bak") ||
        endsWith(".old") || endsWith("~")) return true;
    if (n == "README" || n == "LICENSE" || n == "COPYING") return true;
    return false;
}

bool loadFishCompletionFile(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return false;
    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // Split into logical lines preserving newlines INSIDE quoted strings (clap_complete
    // emits multi-line `-a "a\t'desc'\nb\t'desc'"`) and joining `\`-newline continuations.
    std::vector<std::string> stmts;
    std::string cur;
    bool inS = false, inD = false;
    for (size_t i = 0; i < raw.size(); i++) {
        char c = raw[i];
        if (c == '\r') continue;
        // Skip Fish `#` comments outside quotes at word boundary so apostrophes like
        // `# cmd's` don't open a quote, while mid-word `#` (e.g. color#1) stays intact.
        if (c == '#' && !inS && !inD &&
            (cur.empty() || cur.back() == ' ' || cur.back() == '\t' || cur.back() == ';')) {
            while (i < raw.size() && raw[i] != '\n') i++;
            if (!cur.empty()) { stmts.push_back(std::move(cur)); cur.clear(); }
            continue;
        }
        if (c == '\\' && i + 1 < raw.size()) {
            if (!inS && !inD && raw[i + 1] == '\n') { i++; continue; }
            cur += c;
            cur += raw[++i];
            continue;
        }
        if (c == '\'' && !inD) inS = !inS;
        else if (c == '"' && !inS) inD = !inD;
        if ((c == '\n' || c == ';') && !inS && !inD) {
            stmts.push_back(std::move(cur));
            cur.clear();
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) stmts.push_back(std::move(cur));

    std::unordered_map<std::string, std::string> fileVars;
    bool loadedAny = false;
    int fnDepth = 0;

    for (const std::string& line : stmts) {
        auto toks = tokenizeFishLine(line, &fileVars);
        if (toks.empty()) continue;

        // Track function blocks so helper `function __fish_...` bodies aren't parsed as top-level rules.
        if (toks[0] == "function") { fnDepth++; continue; }
        if (fnDepth > 0) {
            if (toks[0] == "if" || toks[0] == "for" || toks[0] == "while" || toks[0] == "switch" || toks[0] == "begin") fnDepth++;
            else if (toks[0] == "end") fnDepth--;
            continue;
        }

        // Track file-local `set [-l|-g] NAME VAL...` variables (used by ghostty.fish, etc.)
        if (toks[0] == "set" && toks.size() >= 3) {
            size_t k = 1;
            while (k < toks.size() && !toks[k].empty() && toks[k][0] == '-') k++;
            if (k + 1 < toks.size()) {
                std::string v;
                for (size_t j = k + 1; j < toks.size(); j++) { if (j > k + 1) v += " "; v += toks[j]; }
                fileVars[toks[k]] = v;
            }
            continue;
        }

        if (toks[0] == "complete" && toks.size() >= 3) {
            parseFishCompleteArgv(toks);
            loadedAny = true;
            continue;
        }

        // Homebrew `brew.fish` completion shortcuts:
        if (toks[0] == "__fish_brew_complete_cmd" && toks.size() >= 2) {
            std::string desc;
            for (size_t k = 2; k < toks.size(); k++) { if (k > 2) desc += " "; desc += toks[k]; }
            std::vector<std::string> synth{"complete", "-f", "-c", "brew", "-n", "not __fish_brew_command", "-a", toks[1]};
            if (!desc.empty()) { synth.push_back("-d"); synth.push_back(desc); }
            parseFishCompleteArgv(synth);
            loadedAny = true;
        } else if (toks[0] == "__fish_brew_complete_arg" && toks.size() >= 3) {
            std::vector<std::string> synth{"complete", "-f", "-c", "brew", "-n", "__fish_brew_command " + toks[1]};
            synth.insert(synth.end(), toks.begin() + 2, toks.end());
            parseFishCompleteArgv(synth);
            loadedAny = true;
        } else if (toks[0] == "__fish_brew_complete_sub_cmd" && toks.size() >= 3) {
            std::string desc;
            for (size_t k = 3; k < toks.size(); k++) { if (k > 3) desc += " "; desc += toks[k]; }
            std::vector<std::string> synth{"complete", "-f", "-c", "brew", "-n", "__fish_brew_command " + toks[1] + "; and __fish_brew_no_subcmd", "-a", toks[2]};
            if (!desc.empty()) { synth.push_back("-d"); synth.push_back(desc); }
            parseFishCompleteArgv(synth);
            loadedAny = true;
        } else if (toks[0] == "__fish_brew_complete_sub_arg" && toks.size() >= 4) {
            std::vector<std::string> synth{"complete", "-f", "-c", "brew", "-n", "__fish_brew_subcommand " + toks[1] + " " + toks[2]};
            synth.insert(synth.end(), toks.begin() + 3, toks.end());
            parseFishCompleteArgv(synth);
            loadedAny = true;
        }
    }
    return loadedAny;
}

void clearCache() {
    g_loadedFishCmds.clear();
    g_loadedNativeCmds.clear();
    g_fishRules.clear();
}

std::vector<CompletionItem> completeCommandArgs(
    const std::string& cmd,
    const std::vector<std::string>& words,
    size_t wordIdx,
    const std::string& curWord,
    ShellState& state,
    bool& suppressFiles) {
    suppressFiles = false;
    if (cmd.empty()) return {};

    // 1. Native Ark completion file (<dir>/<cmd>.ark)
    ensureNativeLoaded(cmd, state);

    std::vector<CompletionItem> items;

    // 1b. Registered JSON-RPC & native C/C++/Rust plugin completers
    {
        bool plugSuppress = false;
        auto pres = arkplugins::queryPluginCompletions(cmd, words, wordIdx, curWord, state, plugSuppress);
        if (plugSuppress) suppressFiles = true;
        items.insert(items.end(), pres.begin(), pres.end());
    }

    // 1c. Built-in completions for `ark-plugin` dev, registry & management commands
    if (cmd == "ark-plugin") {
        auto addIf = [&](const char* text, const char* desc) {
            std::string t(text);
            if (curWord.empty() || t.rfind(curWord, 0) == 0) items.push_back({t, desc});
        };
        auto addStrIf = [&](const std::string& t, const std::string& desc) {
            if (curWord.empty() || t.rfind(curWord, 0) == 0) items.push_back({t, desc});
        };
        if (wordIdx == 1) {
            suppressFiles = true;
            addIf("search",    "Search the Ark plugin registry for community plugins");
            addIf("show",      "Show detailed registry card for a plugin");
            addIf("install",   "Install a plugin from the registry, GitHub, URL, or local path");
            addIf("uninstall", "Uninstall a plugin and clean up its files & manifest entries");
            addIf("update",    "Update installed registry plugins to the latest version");
            addIf("outdated",  "List installed registry plugins with newer versions available");
            addIf("registry",  "Manage plugin registries (list, sync, add, remove, path)");
            addIf("publish",   "Validate a local plugin and generate a registry/plugins.json entry");
            addIf("new",       "Scaffold a new Rust, C++, or C plugin project");
            addIf("build",     "Build a Rust, C++, or C plugin project (optionally --load/--install)");
            addIf("rebuild",   "Rebuild and hot-reload a plugin live");
            addIf("sdk",       "Print or sync Ark's embedded C/C++ & Rust SDK");
            addIf("load",      "Load a plugin (.dylib/.so/.dll, RPC bin, .cpp/.c, project dir, or script)");
            addIf("unload",    "Unload a running native or JSON-RPC plugin");
            addIf("reload",    "Hot-reload one plugin or reload startup plugins");
            addIf("info",      "Inspect a loaded or registry plugin");
            addIf("list",      "List all loaded plugins");
            addIf("status",    "Show active syntax modes and plugin summary");
            addIf("bridge",    "Run a foreign shell bridge snippet");
        } else if (words.size() >= 2) {
            const std::string& sub = words[1];
            if (sub == "search" || sub == "find") {
                addIf("--tag",      "Filter by tag");
                addIf("--lang",     "Filter by language (ark, bash, zsh, fish, rust, rust-native, cpp, c)");
                addIf("--from",     "Search only a specific named registry");
                addIf("--json",     "Output search results as JSON");
                addIf("--refresh",  "Force-refresh registry index before searching");
            } else if (sub == "show" || sub == "info") {
                suppressFiles = true;
                for (const auto& kv : arkregistry::cachedRegistryCompletions()) addStrIf(kv.first, kv.second);
                if (sub == "show") addIf("--refresh", "Force-refresh registry index");
            } else if (sub == "install") {
                if (!curWord.empty() && curWord[0] == '-') {
                    addIf("--force",    "Reinstall / overwrite an existing installation");
                    addIf("--as",       "Install under a custom plugin name");
                    addIf("--mode",     "Override plugin loader mode (auto|ark|bash|zsh|fish|native-lib|rpc)");
                    addIf("--from",     "Install from a specific named registry");
                } else {
                    for (const auto& kv : arkregistry::cachedRegistryCompletions()) addStrIf(kv.first, kv.second);
                }
            } else if (sub == "uninstall" || sub == "remove" || sub == "rm") {
                suppressFiles = true;
                for (const auto& kv : arkregistry::installedPluginCompletions()) addStrIf(kv.first, kv.second);
            } else if (sub == "update" || sub == "upgrade") {
                suppressFiles = true;
                for (const auto& kv : arkregistry::installedPluginCompletions()) addStrIf(kv.first, kv.second);
                addIf("--all",   "Update all installed registry plugins");
                addIf("--check", "Check for updates without installing");
                addIf("--force", "Force reinstall even if already at latest version");
            } else if (sub == "outdated") {
                suppressFiles = true;
                addIf("--cached", "Use cached registry index instead of refreshing");
            } else if (sub == "registry" || sub == "registries") {
                suppressFiles = true;
                if (wordIdx == 2) {
                    addIf("list",   "List configured registries and cache status");
                    addIf("sync",   "Force-refresh all configured registries");
                    addIf("add",    "Add a custom registry: ark-plugin registry add <name> <url>");
                    addIf("remove", "Remove a custom registry by name");
                    addIf("path",   "Print the local registry cache directory");
                } else if (wordIdx == 3 && (words[2] == "remove" || words[2] == "rm")) {
                    for (const auto& reg : arkregistry::listRegistries()) {
                        if (!reg.builtin) addStrIf(reg.name, reg.url);
                    }
                }
            } else if (sub == "new" || sub == "init") {
                addIf("--rust",        "Rust JSON-RPC 2.0 crate (default; full crates.io support)");
                addIf("--rust-native", "Rust native in-process cdylib (.dylib/.so/.dll)");
                addIf("--cpp",         "C++20 native in-process shared library");
                addIf("--cpp-rpc",     "C++20 JSON-RPC 2.0 executable");
                addIf("--c",           "C11 native in-process shared library");
                addIf("--dir",         "Target directory for the new project");
            } else if (sub == "build") {
                addIf("--load",    "Hot-load into this Ark session after building");
                addIf("--install", "Install into native-plugins/ or rpc-plugins/ and load");
                addIf("--release", "Build optimized release artifact (default)");
                addIf("--debug",   "Build debug artifact with symbols");
                addIf("--as",      "Override plugin name");
            } else if (sub == "rebuild") {
                addIf("--release", "Rebuild optimized release artifact");
                addIf("--debug",   "Rebuild debug artifact");
            } else if (sub == "sdk") {
                suppressFiles = true;
                addIf("path",      "Print the synced SDK root directory");
                addIf("sync",      "Materialize/update the embedded C/C++ & Rust SDK");
                addIf("cflags",    "Print C++20 compiler include flags (-std=c++20 -I...)");
                addIf("cpp-path",  "Print the C/C++ headers directory");
                addIf("rust-path", "Print the ark-plugin-sdk Rust crate path");
                addIf("--force",   "Force overwrite existing SDK files");
            }
        }
    }

    // 2. Session-registered Bash specs (`complete -F/-W/... cmd`)
    bool rlIcase = arkedit::readlineBool("completion-ignore-case", false);
    if (auto bit = g_bashSpecs.find(cmd); bit != g_bashSpecs.end()) {
        auto res = evalBashSpec(bit->second, cmd, words, wordIdx, curWord, state, rlIcase);
        items.insert(items.end(), res.begin(), res.end());
    } else if (g_hasBashDefaultSpec) {
        auto res = evalBashSpec(g_bashDefaultSpec, cmd, words, wordIdx, curWord, state, rlIcase);
        items.insert(items.end(), res.begin(), res.end());
    }

    // 3. Session-registered Fish/Ark declarative rules + auto-loaded `<cmd>.fish`
    ensureFishLoaded(cmd);
    {
        auto res = evalFishRulesFor(cmd, words, wordIdx, curWord, state, suppressFiles);
        items.insert(items.end(), res.begin(), res.end());
    }

    // 3b. In-process native Zsh compsys function (`compdef fn cmd` or defined `_cmd` function)
    if (items.empty() && arkcompat::completeZshEnabled() && arkcompat::zshEnabled()) {
        std::string targetFn;
        if (auto it = g_zshCompdefs.find(cmd); it != g_zshCompdefs.end()) {
            const std::string& mapped = it->second;
            if (!mapped.empty() && mapped[0] == '=') targetFn = "_" + mapped.substr(1);
            else targetFn = mapped;
        }
        if (targetFn.empty()) targetFn = "_" + cmd;
        if (state.functions.count(targetFn)) {
            auto savedWords = state.arrays["words"];
            bool hadWords = state.arrays.count("words") > 0;
            auto saveVar = [&](const char* k) {
                auto vit = state.vars.find(k);
                return vit != state.vars.end() ? std::make_pair(true, vit->second) : std::make_pair(false, std::string());
            };
            auto sCur = saveVar("CURRENT"), sPfx = saveVar("PREFIX"), sIpfx = saveVar("IPREFIX"), sSfx = saveVar("SUFFIX");
            state.arrays["words"] = words;
            state.vars["CURRENT"] = std::to_string(wordIdx + 1);
            state.vars["PREFIX"] = curWord;
            state.vars["IPREFIX"] = "";
            state.vars["SUFFIX"] = "";

            std::vector<CompletionItem> captured;
            auto* prevSink = g_zshCompSink;
            std::string prevPfx = g_zshCompPrefix;
            g_zshCompSink = &captured;
            g_zshCompPrefix = curWord;
            bool prevZshIdx = state.zshIndexMode;
            state.zshIndexMode = true;
            callNamedFunction(targetFn, {}, state);
            state.zshIndexMode = prevZshIdx;
            g_zshCompSink = prevSink;
            g_zshCompPrefix = prevPfx;

            if (hadWords) state.arrays["words"] = std::move(savedWords);
            else state.arrays.erase("words");
            auto restVar = [&](const char* k, const std::pair<bool, std::string>& sv) {
                if (sv.first) state.vars[k] = sv.second; else state.vars.erase(k);
            };
            restVar("CURRENT", sCur); restVar("PREFIX", sPfx);
            restVar("IPREFIX", sIpfx); restVar("SUFFIX", sSfx);

            for (auto& ci : captured) {
                if (ci.text.rfind(curWord, 0) == 0) items.push_back(std::move(ci));
            }
        }
    }

    // 4. Lazy Bash completion bridge (if nothing matched yet)
    if (items.empty() && arkcompat::completeBashEnabled()) {
        auto res = queryBashBridge(cmd, words, wordIdx, curWord);
        items.insert(items.end(), res.begin(), res.end());
    }

    // 5. Lazy Zsh completion bridge (if nothing matched yet)
    if (items.empty() && arkcompat::completeZshEnabled()) {
        auto res = queryZshBridge(cmd, words, wordIdx, curWord, state);
        items.insert(items.end(), res.begin(), res.end());
    }

    // 6. Dynamic man-page / --help / PowerShell-cmdlet flag completion fallback.
    // Runs BEFORE filename/index completion in edit.cpp and sets suppressFiles
    // when flags match so stray filenames never drown out option flags.
    const char* mpOff = getenv("ARK_MANPAGE_COMPLETE");
    if (items.empty() && wordIdx >= 1 && !curWord.empty() && curWord[0] == '-' &&
        !(mpOff && std::string(mpOff) == "0")) {
        std::string subcmd;
        if (wordIdx >= 2 && words.size() > 1 && !words[1].empty() && words[1][0] != '-') {
            bool plainSub = std::islower((unsigned char)words[1][0]);
            for (char ch : words[1]) {
                if (!(std::isalnum((unsigned char)ch) || ch == '-' || ch == '_')) { plainSub = false; break; }
            }
            if (plainSub) subcmd = words[1];
        }
        auto mflags = manPageFlagsWithDesc(cmd, curWord, subcmd);
        if (!mflags.empty()) {
            for (auto& mf : mflags) items.push_back(CompletionItem{std::move(mf.flag), std::move(mf.desc)});
            suppressFiles = true;
        }
    }

    // Deduplicate preserving first description
    std::sort(items.begin(), items.end(), [](const CompletionItem& a, const CompletionItem& b) {
        return a.text < b.text;
    });
    std::vector<CompletionItem> uniq;
    for (auto& it : items) {
        if (!uniq.empty() && uniq.back().text == it.text) {
            if (uniq.back().desc.empty() && !it.desc.empty()) uniq.back().desc = it.desc;
            continue;
        }
        uniq.push_back(std::move(it));
    }
    return uniq;
}

int b_complete(const std::vector<std::string>& argv, ShellState& state) {
    // Fish `complete -C "cmd arg"` / `complete --do-complete="cmd arg"` programmatic query
    for (size_t i = 1; i < argv.size(); i++) {
        if ((argv[i] == "-C" || argv[i] == "--do-complete") && i + 1 < argv.size() &&
            (argv.size() == 3 || argv[i] == "--do-complete")) {
            std::string line = argv[i + 1];
            bool endsSpace = !line.empty() && std::isspace((unsigned char)line.back());
            std::istringstream is(line);
            std::vector<std::string> ws; std::string w;
            while (is >> w) ws.push_back(w);
            if (endsSpace) ws.push_back("");
            if (ws.empty()) return 0;
            bool sf = false;
            auto items = completeCommandArgs(ws[0], ws, ws.size() - 1, ws.back(), state, sf);
            for (const auto& it : items) {
                if (!it.desc.empty()) std::cout << it.text << "\t" << it.desc << "\n";
                else std::cout << it.text << "\n";
            }
            return 0;
        }
        if (argv[i].rfind("--do-complete=", 0) == 0) {
            std::string line = argv[i].substr(14);
            bool endsSpace = !line.empty() && std::isspace((unsigned char)line.back());
            std::istringstream is(line);
            std::vector<std::string> ws; std::string w;
            while (is >> w) ws.push_back(w);
            if (endsSpace) ws.push_back("");
            if (ws.empty()) return 0;
            bool sf = false;
            auto items = completeCommandArgs(ws[0], ws, ws.size() - 1, ws.back(), state, sf);
            for (const auto& it : items) {
                if (!it.desc.empty()) std::cout << it.text << "\t" << it.desc << "\n";
                else std::cout << it.text << "\n";
            }
            return 0;
        }
    }
    if (argv.size() == 1 || (argv.size() == 2 && argv[1] == "-p")) {
        for (const auto& [cmd, sp] : g_bashSpecs) {
            std::cout << "complete";
            if (!sp.func.empty()) std::cout << " -F " << sp.func;
            if (!sp.wordlist.empty()) std::cout << " -W '" << sp.wordlist << "'";
            if (sp.files) std::cout << " -f";
            if (sp.dirs) std::cout << " -d";
            std::cout << " " << cmd << "\n";
        }
        for (const auto& [cmd, rules] : g_fishRules) {
            std::cout << "complete -c " << cmd << " (" << rules.size() << " rules)\n";
        }
        return 0;
    }

    bool isFish = false;
    bool hasCFlag = false;
    bool hasFishOnlyFlag = false;
    bool hasBashOnlyFlag = false;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "-c" || a == "--command" || a.rfind("--command=", 0) == 0) hasCFlag = true;
        if (a == "-s" || a == "-l" || a == "-n" || a == "-x" || a == "-e" || a == "-w" ||
            a == "--command" || a.rfind("--command=", 0) == 0 ||
            a == "--long-option" || a == "--short-option" || a == "--old-option" ||
            a == "--description" || a == "--arguments" || a == "--condition" ||
            a == "--no-files" || a == "--exclusive" || a == "--require-parameter" ||
            a == "--erase" || a == "--wraps") {
            hasFishOnlyFlag = true;
        }
        if (a == "-F" || a == "-W" || a == "-C" || a == "-G" || a == "-A" || a == "-p" || a == "-D" || a == "-E") {
            hasBashOnlyFlag = true;
        }
    }
    if (hasFishOnlyFlag) {
        isFish = true;
    } else if (hasCFlag && !hasBashOnlyFlag) {
        // Distinguish Fish `complete -f -c mycmd -a "x y"` from Bash `complete -c sudo env`:
        // In Fish, `-a`/`-d`/`-o`/`-r` take arguments or pair with `-c <cmd>`.
        for (size_t i = 1; i < argv.size(); i++) {
            if (argv[i] == "-a" || argv[i] == "-d" || argv[i] == "-o") {
                if (i + 1 < argv.size() && argv[i + 1].find(' ') != std::string::npos) { isFish = true; break; }
                // `-c cmd -a arg` (at least 4 tokens after `complete`)
                if (argv.size() >= 5) { isFish = true; break; }
            }
        }
    }
    if (isFish) {
        parseFishCompleteArgv(argv);
        return 0;
    }

    BashSpec sp;
    bool remove = false, print = false, isDefault = false, isEmpty = false;
    std::vector<std::string> cmds;
    auto applyAction = [&](const std::string& act) {
        if (act == "file") sp.files = true;
        else if (act == "directory") sp.dirs = true;
        else if (act == "command") sp.cmds = true;
        else if (act == "variable") sp.vars = true;
        else if (act == "export") sp.exports = true;
        else if (act == "alias") sp.aliases = true;
        else if (act == "builtin") sp.builtins = true;
        else if (act == "function") sp.functions = true;
        else if (act == "keyword") sp.keywords = true;
        else if (act == "job") sp.jobs = true;
        else if (act == "running") sp.running = true;
        else if (act == "stopped") sp.stopped = true;
        else if (act == "shopt") sp.shopts = true;
        else if (act == "setopt") sp.setopts = true;
    };
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "--") { for (size_t k = i + 1; k < argv.size(); k++) cmds.push_back(argv[k]); break; }
        if (a == "-F" && i + 1 < argv.size()) sp.func = argv[++i];
        else if (a == "-W" && i + 1 < argv.size()) sp.wordlist = argv[++i];
        else if (a == "-C" && i + 1 < argv.size()) sp.command = argv[++i];
        else if (a == "-G" && i + 1 < argv.size()) sp.globPat = argv[++i];
        else if (a == "-P" && i + 1 < argv.size()) sp.prefixStr = argv[++i];
        else if (a == "-S" && i + 1 < argv.size()) sp.suffixStr = argv[++i];
        else if (a == "-X" && i + 1 < argv.size()) sp.filterPat = argv[++i];
        else if (a == "-o" && i + 1 < argv.size()) sp.compopts.insert(argv[++i]);
        else if (a == "-A" && i + 1 < argv.size()) applyAction(argv[++i]);
        else if (a == "-f") sp.files = true;
        else if (a == "-d") sp.dirs = true;
        else if (a == "-c") sp.cmds = true;
        else if (a == "-v") sp.vars = true;
        else if (a == "-e") sp.exports = true;
        else if (a == "-a") sp.aliases = true;
        else if (a == "-b") sp.builtins = true;
        else if (a == "-k") sp.keywords = true;
        else if (a == "-j") sp.jobs = true;
        else if (a == "-r") remove = true;
        else if (a == "-p") print = true;
        else if (a == "-D") isDefault = true;
        else if (a == "-E") isEmpty = true;
        else if (a == "-I") {}
        else if (!a.empty() && a[0] == '-') {}
        else cmds.push_back(a);
    }
    if (remove) {
        if (isDefault) g_hasBashDefaultSpec = false;
        else if (isEmpty) g_hasBashEmptySpec = false;
        else if (cmds.empty()) g_bashSpecs.clear();
        else for (const auto& c : cmds) g_bashSpecs.erase(c);
        return 0;
    }
    if (print) {
        if (isDefault) {
            if (!g_hasBashDefaultSpec) return 1;
            std::cout << "complete";
            if (!g_bashDefaultSpec.func.empty()) std::cout << " -F " << g_bashDefaultSpec.func;
            std::cout << " -D\n";
            return 0;
        }
        if (isEmpty) {
            if (!g_hasBashEmptySpec) return 1;
            std::cout << "complete";
            if (!g_bashEmptySpec.func.empty()) std::cout << " -F " << g_bashEmptySpec.func;
            std::cout << " -E\n";
            return 0;
        }
        for (const auto& c : cmds) {
            auto it = g_bashSpecs.find(c);
            if (it == g_bashSpecs.end()) return 1;
            std::cout << "complete";
            for (const auto& o : it->second.compopts) std::cout << " -o " << o;
            if (!it->second.func.empty()) std::cout << " -F " << it->second.func;
            if (!it->second.wordlist.empty()) std::cout << " -W '" << it->second.wordlist << "'";
            if (!it->second.prefixStr.empty()) std::cout << " -P '" << it->second.prefixStr << "'";
            if (!it->second.suffixStr.empty()) std::cout << " -S '" << it->second.suffixStr << "'";
            if (!it->second.filterPat.empty()) std::cout << " -X '" << it->second.filterPat << "'";
            std::cout << " " << c << "\n";
        }
        return 0;
    }
    if (isDefault) { g_bashDefaultSpec = sp; g_hasBashDefaultSpec = true; }
    if (isEmpty) { g_bashEmptySpec = sp; g_hasBashEmptySpec = true; }
    for (const auto& c : cmds) g_bashSpecs[c] = sp;
    return 0;
}

int b_compgen(const std::vector<std::string>& argv, ShellState& state) {
    BashSpec sp;
    std::string prefix, outVar;
    bool afterDash = false;
    auto applyAction = [&](const std::string& act) {
        if (act == "file") sp.files = true;
        else if (act == "directory") sp.dirs = true;
        else if (act == "command") sp.cmds = true;
        else if (act == "variable") sp.vars = true;
        else if (act == "export") sp.exports = true;
        else if (act == "alias") sp.aliases = true;
        else if (act == "builtin") sp.builtins = true;
        else if (act == "function") sp.functions = true;
        else if (act == "keyword") sp.keywords = true;
        else if (act == "job") sp.jobs = true;
        else if (act == "running") sp.running = true;
        else if (act == "stopped") sp.stopped = true;
        else if (act == "shopt") sp.shopts = true;
        else if (act == "setopt") sp.setopts = true;
    };
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (afterDash) { prefix = a; break; }
        if (a == "--") { afterDash = true; continue; }
        if (a == "-W" && i + 1 < argv.size()) sp.wordlist = argv[++i];
        else if (a == "-G" && i + 1 < argv.size()) sp.globPat = argv[++i];
        else if (a == "-P" && i + 1 < argv.size()) sp.prefixStr = argv[++i];
        else if (a == "-S" && i + 1 < argv.size()) sp.suffixStr = argv[++i];
        else if (a == "-X" && i + 1 < argv.size()) sp.filterPat = argv[++i];
        else if (a == "-F" && i + 1 < argv.size()) sp.func = argv[++i];
        else if (a == "-C" && i + 1 < argv.size()) sp.command = argv[++i];
        else if (a == "-V" && i + 1 < argv.size()) outVar = argv[++i];
        else if (a == "-o" && i + 1 < argv.size()) sp.compopts.insert(argv[++i]);
        else if (a == "-A" && i + 1 < argv.size()) applyAction(argv[++i]);
        else if (a == "-f") sp.files = true;
        else if (a == "-d") sp.dirs = true;
        else if (a == "-c") sp.cmds = true;
        else if (a == "-v") sp.vars = true;
        else if (a == "-e") sp.exports = true;
        else if (a == "-a") sp.aliases = true;
        else if (a == "-b") sp.builtins = true;
        else if (a == "-k") sp.keywords = true;
        else if (a == "-j") sp.jobs = true;
        else if (!a.empty() && a[0] == '-') {}
        else { prefix = a; break; }
    }
    auto items = evalBashSpec(sp, "", {}, 0, prefix, state);
    if (!outVar.empty()) {
        auto& arr = state.arrays[outVar];
        arr.clear();
        for (const auto& it : items) arr.push_back(it.text);
        if (!arr.empty()) state.vars[outVar] = arr.firstVal();
        else state.vars.erase(outVar);
    } else {
        for (const auto& it : items) std::cout << it.text << "\n";
    }
    return items.empty() ? 1 : 0;
}

int b_compopt(const std::vector<std::string>& argv, ShellState&) {
    std::vector<std::string> setOpts, unsetOpts, cmds;
    bool isDefault = false, isEmpty = false;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "-o" && i + 1 < argv.size()) setOpts.push_back(argv[++i]);
        else if (a == "+o" && i + 1 < argv.size()) unsetOpts.push_back(argv[++i]);
        else if (a == "-D") isDefault = true;
        else if (a == "-E") isEmpty = true;
        else if (a == "-I") {}
        else if (!a.empty() && a[0] != '-') cmds.push_back(a);
    }
    auto applyTo = [&](BashSpec& sp) {
        for (const auto& o : setOpts) sp.compopts.insert(o);
        for (const auto& o : unsetOpts) sp.compopts.erase(o);
    };
    if (isDefault && g_hasBashDefaultSpec) { applyTo(g_bashDefaultSpec); return 0; }
    if (isEmpty && g_hasBashEmptySpec) { applyTo(g_bashEmptySpec); return 0; }
    if (cmds.empty()) {
        if (g_activeBashCompCmd.empty()) return 1;
        applyTo(g_bashSpecs[g_activeBashCompCmd]);
        return 0;
    }
    int rc = 0;
    for (const auto& c : cmds) {
        auto it = g_bashSpecs.find(c);
        if (it == g_bashSpecs.end()) { rc = 1; continue; }
        applyTo(it->second);
    }
    return rc;
}

int b_compdef(const std::vector<std::string>& argv, ShellState&) {
    if (!arkcompat::zshEnabled()) return 0;
    if (argv.size() < 2) return 0;
    if (argv[1].find('=') != std::string::npos) {
        for (size_t i = 1; i < argv.size(); i++) {
            size_t eq = argv[i].find('=');
            if (eq != std::string::npos)
                g_zshCompdefs[argv[i].substr(0, eq)] = "=" + argv[i].substr(eq + 1);
        }
        return 0;
    }
    if (argv.size() >= 3) {
        std::string fn = argv[1];
        for (size_t i = 2; i < argv.size(); i++) g_zshCompdefs[argv[i]] = fn;
    }
    return 0;
}

int b_compadd(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    std::string pfx, sfx, descArr, outArr;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
        const std::string& f = argv[i];
        if (f == "--" || f == "-") { i++; break; }
        if ((f == "-P" || f == "-p") && i + 1 < argv.size()) { pfx += argv[++i]; i++; continue; }
        if ((f == "-S" || f == "-s") && i + 1 < argv.size()) { sfx += argv[++i]; i++; continue; }
        if (f == "-d" && i + 1 < argv.size()) { descArr = argv[++i]; i++; continue; }
        if ((f == "-O" || f == "-A") && i + 1 < argv.size()) { outArr = argv[++i]; i++; continue; }
        if ((f == "-J" || f == "-V" || f == "-X" || f == "-x" || f == "-M" || f == "-W" || f == "-F" || f == "-D" || f == "-r" || f == "-R") && i + 1 < argv.size()) {
            i += 2; continue;
        }
        i++;
    }
    std::vector<std::string> descsVec;
    if (!descArr.empty()) {
        auto dit = state.arrays.find(descArr);
        if (dit != state.arrays.end()) descsVec = dit->second.values();
    }
    size_t idx = 0;
    bool added = false;
    for (; i < argv.size(); i++, idx++) {
        std::string cand = pfx + argv[i] + sfx;
        std::string desc = (idx < descsVec.size()) ? descsVec[idx] : "";
        if (!outArr.empty()) {
            if (cand.rfind(g_zshCompPrefix, 0) == 0) { state.arrays[outArr].push_back(cand); added = true; }
        } else if (g_zshCompSink) {
            g_zshCompSink->push_back({cand, desc});
            added = true;
        } else {
            if (!desc.empty()) std::cout << cand << "\t" << desc << "\n";
            else std::cout << cand << "\n";
            added = true;
        }
    }
    return added ? 0 : 1;
}

int b_zsh_describe(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
        if (argv[i] == "-t" && i + 1 < argv.size()) { i += 2; continue; }
        if (argv[i] == "--") { i++; break; }
        i++;
    }
    if (i < argv.size()) i++; // skip description label
    bool added = false;
    for (; i < argv.size(); i++) {
        if (argv[i] == "--") break;
        auto ait = state.arrays.find(argv[i]);
        if (ait == state.arrays.end()) continue;
        for (const auto& entry : ait->second.values()) {
            size_t col = entry.find(':');
            std::string tok = (col == std::string::npos) ? entry : entry.substr(0, col);
            std::string desc = (col == std::string::npos) ? "" : entry.substr(col + 1);
            if (g_zshCompSink) g_zshCompSink->push_back({tok, desc});
            else if (!desc.empty()) std::cout << tok << "\t" << desc << "\n";
            else std::cout << tok << "\n";
            added = true;
        }
    }
    return added ? 0 : 1;
}

int b_zsh_values(const std::vector<std::string>& argv, ShellState&) {
    if (!arkcompat::zshEnabled()) return 1;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
        if ((argv[i] == "-s" || argv[i] == "-S") && i + 1 < argv.size()) { i += 2; continue; }
        if (argv[i] == "--") { i++; break; }
        i++;
    }
    if (i < argv.size()) i++; // skip title
    bool added = false;
    for (; i < argv.size(); i++) {
        const std::string& spec = argv[i];
        size_t lb = spec.find('['), rb = spec.rfind(']');
        std::string tok = (lb == std::string::npos) ? spec : spec.substr(0, lb);
        std::string desc = (lb != std::string::npos && rb != std::string::npos && rb > lb)
                               ? spec.substr(lb + 1, rb - lb - 1) : "";
        if (size_t col = tok.find(':'); col != std::string::npos) tok = tok.substr(0, col);
        if (tok.empty()) continue;
        if (g_zshCompSink) g_zshCompSink->push_back({tok, desc});
        else if (!desc.empty()) std::cout << tok << "\t" << desc << "\n";
        else std::cout << tok << "\n";
        added = true;
    }
    return added ? 0 : 1;
}

int b_zsh_arguments(const std::vector<std::string>& argv, ShellState&) {
    if (!arkcompat::zshEnabled()) return 1;
    bool added = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string spec = argv[i];
        if (spec == "-s" || spec == "-S" || spec == "-C" || spec == "-w" ||
            spec == "-W" || spec == "-n" || spec == "--") continue;
        if ((spec == "-A" || spec == "-O" || spec == "-M") && i + 1 < argv.size()) { i++; continue; }
        if (!spec.empty() && spec[0] == '(') {
            size_t rp = spec.find(')');
            if (rp != std::string::npos) spec = spec.substr(rp + 1);
        }
        if (!spec.empty() && (spec[0] == '*' || spec[0] == '+')) spec = spec.substr(1);
        size_t startOpt = 0;
        while (startOpt < spec.size() && spec[startOpt] == '-') startOpt++;
        size_t cut = spec.find_first_of("[=:*+", startOpt);
        std::string opt = (cut == std::string::npos) ? spec : spec.substr(0, cut);
        if (opt.empty() || opt[0] != '-') continue;
        std::string desc;
        size_t lb = spec.find('['), rb = spec.find(']');
        if (lb != std::string::npos && rb != std::string::npos && rb > lb)
            desc = spec.substr(lb + 1, rb - lb - 1);
        if (g_zshCompSink) g_zshCompSink->push_back({opt, desc});
        else if (!desc.empty()) std::cout << opt << "\t" << desc << "\n";
        else std::cout << opt << "\n";
        added = true;
    }
    return added ? 0 : 1;
}

int b_compset(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled() || argv.size() < 3) return 1;
    if (argv[1] == "-P") {
        std::string pfx = state.vars["PREFIX"];
        std::string pat = argv[2];
        for (size_t len = pfx.size(); len > 0; len--) {
            if (zshGlobMatch(pat, pfx.substr(0, len))) {
                state.vars["IPREFIX"] += pfx.substr(0, len);
                state.vars["PREFIX"] = pfx.substr(len);
                g_zshCompPrefix = state.vars["PREFIX"];
                return 0;
            }
        }
        return 1;
    }
    if (argv[1] == "-S") {
        std::string sfx = state.vars["SUFFIX"];
        std::string pat = argv[2];
        for (size_t pos = 0; pos < sfx.size(); pos++) {
            if (zshGlobMatch(pat, sfx.substr(pos))) {
                state.vars["ISUFFIX"] = sfx.substr(pos) + state.vars["ISUFFIX"];
                state.vars["SUFFIX"] = sfx.substr(0, pos);
                return 0;
            }
        }
        return 1;
    }
    if (argv[1] == "-n") {
        int n = std::atoi(argv[2].c_str());
        int cur = std::atoi(state.vars["CURRENT"].c_str());
        if (n < 1 || cur < n) return 1;
        auto w = state.arrays["words"].values();
        if ((size_t)(n - 1) <= w.size()) {
            w.erase(w.begin(), w.begin() + (n - 1));
            state.arrays["words"].assignVec(w);
            state.vars["CURRENT"] = std::to_string(cur - (n - 1));
            return 0;
        }
        return 1;
    }
    return 1;
}

int b_ark_completions(const std::vector<std::string>& argv, ShellState& state) {
    std::string sub = argv.size() >= 2 ? argv[1] : "dirs";

    if (sub == "dirs" || sub == "status") {
        std::cout << "primary: " << arkcompat::primaryCompletionsDir()
                  << " (" << countFilesInDir(arkcompat::primaryCompletionsDir()) << " entries)\n";
        auto extras = arkcompat::extraCompletionDirs();
        if (!extras.empty()) {
            std::cout << "extra (ARK_COMPLETION_DIRS):\n";
            for (const auto& d : extras)
                std::cout << "  " << d << " (" << countFilesInDir(d) << " entries)\n";
        }
        std::cout << "external dirs: " << (arkcompat::completeExternalDirsEnabled() ? "enabled" : "disabled") << "\n";
        auto printDirs = [](const char* label, const std::vector<std::string>& ds) {
            std::cout << label << ":\n";
            for (const auto& d : ds) {
                if (dirExists(d)) std::cout << "  " << d << " (" << countFilesInDir(d) << " files)\n";
            }
        };
        if (arkcompat::completeFishEnabled()) printDirs("fish search dirs", fishCompletionSearchDirs());
        if (arkcompat::completeBashEnabled()) printDirs("bash search dirs", bashCompletionSearchDirs());
        if (arkcompat::completeZshEnabled())  printDirs("zsh search dirs", zshCompletionSearchDirs(&state));
        return 0;
    }

    if (sub == "which" && argv.size() >= 3) {
        const std::string& cmd = argv[2];
        bool any = false;
        if (auto p = findNativeCompletionFile(cmd); !p.empty()) { std::cout << "ark   " << p << "\n"; any = true; }
        if (auto p = findFishCompletionFile(cmd); !p.empty())   { std::cout << "fish  " << p << "\n"; any = true; }
        if (auto p = findBashCompletionFile(cmd); !p.empty())   { std::cout << "bash  " << p << "\n"; any = true; }
        if (auto p = findZshCompletionFile(cmd, &state); !p.empty()) { std::cout << "zsh   " << p << "\n"; any = true; }
        if (!any) { std::cout << cmd << ": no completion file found\n"; return 1; }
        return 0;
    }

    if (sub == "set-dir" && argv.size() >= 3) {
        std::string dir = expandHome(argv[2]);
        mkdirs(dir);
        state.vars["ARK_COMPLETIONS_DIR"] = dir;
        ::setenv("ARK_COMPLETIONS_DIR", dir.c_str(), 1);
        clearCache();
        g_fishRules.clear();
        std::cout << "ARK_COMPLETIONS_DIR=" << dir << "\n";
        return 0;
    }

    if (sub == "reset-dir") {
        state.vars.erase("ARK_COMPLETIONS_DIR");
        ::unsetenv("ARK_COMPLETIONS_DIR");
        clearCache();
        g_fishRules.clear();
        std::cout << "ARK_COMPLETIONS_DIR=" << arkcompat::primaryCompletionsDir() << " (default)\n";
        return 0;
    }

    if (sub == "add-dir" && argv.size() >= 3) {
        std::string dir = expandHome(argv[2]);
        auto extras = arkcompat::extraCompletionDirs();
        bool dup = false;
        for (const auto& d : extras) if (d == dir) { dup = true; break; }
        if (!dup) extras.push_back(dir);
        std::string next;
        char sep = platform::pathListSep();
        for (size_t i = 0; i < extras.size(); i++) { if (i) next += sep; next += extras[i]; }
        state.vars["ARK_COMPLETION_DIRS"] = next;
        ::setenv("ARK_COMPLETION_DIRS", next.c_str(), 1);
        clearCache();
        g_fishRules.clear();
        std::cout << "ARK_COMPLETION_DIRS=" << next << "\n";
        return 0;
    }

    if (sub == "rm-dir" && argv.size() >= 3) {
        std::string dir = expandHome(argv[2]);
        auto extras = arkcompat::extraCompletionDirs();
        std::string next;
        char sep = platform::pathListSep();
        for (const auto& d : extras) {
            if (d == dir) continue;
            if (!next.empty()) next += sep;
            next += d;
        }
        if (next.empty()) {
            state.vars.erase("ARK_COMPLETION_DIRS");
            ::unsetenv("ARK_COMPLETION_DIRS");
        } else {
            state.vars["ARK_COMPLETION_DIRS"] = next;
            ::setenv("ARK_COMPLETION_DIRS", next.c_str(), 1);
        }
        clearCache();
        g_fishRules.clear();
        std::cout << "ARK_COMPLETION_DIRS=" << next << "\n";
        return 0;
    }

    if (sub == "external") {
        if (argv.size() >= 3) {
            std::string v = argv[2];
            bool on = (v == "1" || v == "on" || v == "true" || v == "yes");
            state.vars["ARK_COMPLETE_EXTERNAL_DIRS"] = on ? "1" : "0";
            ::setenv("ARK_COMPLETE_EXTERNAL_DIRS", on ? "1" : "0", 1);
            clearCache();
            g_fishRules.clear();
        }
        std::cout << "ARK_COMPLETE_EXTERNAL_DIRS=" << (arkcompat::completeExternalDirsEnabled() ? "1" : "0") << "\n";
        return 0;
    }

    if (sub == "reload") {
        clearCache();
        g_fishRules.clear();
        std::cout << "ark: completion cache cleared\n";
        return 0;
    }

    if (sub == "list") {
        std::string filter = argv.size() >= 3 ? argv[2] : "";
        std::unordered_map<std::string, std::string> found; // cmd -> "flavor  path"
        auto scan = [&](const std::vector<std::string>& ds, const std::string& flavor) {
            for (const auto& d : ds) {
                DIR* dp = opendir(d.c_str());
                if (!dp) continue;
                struct dirent* e;
                while ((e = readdir(dp)) != nullptr) {
                    std::string n = e->d_name;
                    if (isSkippedHelperFile(n)) continue;
                    if (!fileExists(d + "/" + n)) continue;
                    std::string cmd;
                    if (flavor == "ark" && n.size() > 4 && n.compare(n.size() - 4, 4, ".ark") == 0) cmd = n.substr(0, n.size() - 4);
                    else if (flavor == "fish" && n.size() > 5 && n.compare(n.size() - 5, 5, ".fish") == 0) cmd = n.substr(0, n.size() - 5);
                    else if (flavor == "zsh" && n.size() > 1 && n[0] == '_') cmd = n.substr(1);
                    else if (flavor == "bash") {
                        if (n.size() > 5 && n.compare(n.size() - 5, 5, ".fish") == 0) continue;
                        if (n.size() > 4 && n.compare(n.size() - 4, 4, ".ark") == 0) continue;
                        if (n[0] == '_') continue;
                        if (n.size() > 16 && n.compare(n.size() - 16, 16, "-completion.bash") == 0) cmd = n.substr(0, n.size() - 16);
                        else if (n.size() > 5 && n.compare(n.size() - 5, 5, ".bash") == 0) cmd = n.substr(0, n.size() - 5);
                        else cmd = n;
                    }
                    if (cmd.empty()) continue;
                    if (!filter.empty() && cmd.rfind(filter, 0) != 0) continue;
                    if (!found.count(cmd)) found[cmd] = flavor + "\t" + d + "/" + n;
                }
                closedir(dp);
            }
        };
        scan(nativeCompletionSearchDirs(), "ark");
        if (arkcompat::completeFishEnabled()) scan(fishCompletionSearchDirs(), "fish");
        if (arkcompat::completeBashEnabled()) scan(bashCompletionSearchDirs(), "bash");
        if (arkcompat::completeZshEnabled())  scan(zshCompletionSearchDirs(&state), "zsh");
        std::vector<std::string> cmds;
        for (const auto& kv : found) cmds.push_back(kv.first);
        std::sort(cmds.begin(), cmds.end());
        for (const auto& c : cmds) std::cout << c << "\t" << found[c] << "\n";
        return 0;
    }

    if (sub == "sync") {
        bool force = false;
        std::string customSrc;
        for (size_t i = 2; i < argv.size(); i++) {
            if (argv[i] == "--force" || argv[i] == "-f") force = true;
            else customSrc = expandHome(argv[i]);
        }
        std::string dest = arkcompat::primaryCompletionsDir();
        while (dest.size() > 1 && dest.back() == '/') dest.pop_back();
        mkdirs(dest);
        size_t copied = 0;
        auto importFrom = [&](const std::vector<std::string>& ds, bool onlyVendor) {
            for (const auto& d : ds) {
                if (d == dest || d.rfind(dest + "/", 0) == 0) continue;
                // Skip the 1,200+ OS built-in /usr/share/zsh/*/functions during sync (already read live!)
                if (onlyVendor && d.rfind("/usr/share/zsh/", 0) == 0) continue;
                DIR* dp = opendir(d.c_str());
                if (!dp) continue;
                struct dirent* e;
                while ((e = readdir(dp)) != nullptr) {
                    std::string n = e->d_name;
                    if (isSkippedHelperFile(n)) continue;
                    std::string src = d + "/" + n;
                    if (!fileExists(src)) continue;
                    std::string dst = dest + "/" + n;
                    if ((force || !fileExists(dst)) && copyFileBytes(src, dst)) copied++;
                }
                closedir(dp);
            }
        };
        if (!customSrc.empty()) {
            importFrom({customSrc}, false);
        } else {
            if (arkcompat::completeFishEnabled()) importFrom(fishCompletionSearchDirs(), true);
            if (arkcompat::completeBashEnabled()) importFrom(bashCompletionSearchDirs(), true);
            if (arkcompat::completeZshEnabled())  importFrom(zshCompletionSearchDirs(&state), true);
        }
        clearCache();
        g_fishRules.clear();
        std::cout << "ark-completions: synced " << copied << " completion file(s) into " << dest << "\n";
        return 0;
    }

    std::cerr << "usage: ark-completions <dirs|list|which|set-dir|reset-dir|add-dir|rm-dir|external|sync|reload> [arg]\n";
    return 2;
}

} // namespace arkcomplete
