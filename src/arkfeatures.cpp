#include "arkfeatures.h"
#include "builtins.h"
#include "platform.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <csignal>
#include <unordered_set>
#ifndef _WIN32
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>
#include <poll.h>
#endif

// Run a command DIRECTLY (fork + execvp) and capture its stdout; stderr is
// discarded. No shell is involved -- ark is meant to be the only shell on the
// system, so it never routes helper commands through /bin/sh (which may be ark
// itself, or absent). argv[0] is looked up on $PATH. Returns "" on any failure.
// timeoutMs >= 0 bounds how long we'll wait for OUTPUT between reads: if the
// child produces nothing for that long it's killed and "" is returned. A hung
// `brew which-formula` on the command-not-found path used to block the shell
// forever ("periodically ark hangs on command not found"); now it can't.
static std::string captureCommand(const std::vector<std::string>& argv, int timeoutMs = -1) {
    if (argv.empty()) return "";
#ifdef _WIN32
    std::string out;
    if (!platform::runCapture(argv, timeoutMs, out)) return "";
    return out;
#else
    int pipefd[2];
    if (pipe(pipefd) != 0) return "";
    sigset_t chldMask, oldMask;
    sigemptyset(&chldMask);
    sigaddset(&chldMask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chldMask, &oldMask);
    pid_t pid = fork();
    if (pid < 0) {
        sigprocmask(SIG_SETMASK, &oldMask, nullptr);
        close(pipefd[0]);
        close(pipefd[1]);
        return "";
    }
    if (pid == 0) {
        sigprocmask(SIG_SETMASK, &oldMask, nullptr);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        setpgid(0, 0);
        int din = open("/dev/null", O_RDONLY);
        if (din >= 0) { dup2(din, STDIN_FILENO); close(din); }
        dup2(pipefd[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        close(pipefd[0]);
        close(pipefd[1]);
        std::vector<char*> c;
        for (auto& a : argv) c.push_back(const_cast<char*>(a.c_str()));
        c.push_back(nullptr);
        execvp(c[0], c.data());
        _exit(127);
    }
    setpgid(pid, pid);
    close(pipefd[1]);
    std::string out;
    char buf[4096];
    bool killed = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs >= 0 ? timeoutMs : 0);
    for (;;) {
        if (timeoutMs >= 0) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - std::chrono::steady_clock::now()).count();
            if (rem <= 0) { kill(-pid, SIGKILL); kill(pid, SIGKILL); killed = true; break; }
            struct pollfd pfd { pipefd[0], POLLIN, 0 };
            int pr = poll(&pfd, 1, (int)rem);
            if (pr == 0) { kill(-pid, SIGKILL); kill(pid, SIGKILL); killed = true; break; }
            if (pr < 0) { if (errno == EINTR) continue; break; }
        }
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) { out.append(buf, (size_t)n); continue; }
        if (n < 0 && errno == EINTR) continue;
        break; // real EOF (0) or error
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} // don't leak a zombie
    sigprocmask(SIG_SETMASK, &oldMask, nullptr);
    return killed ? std::string() : out;
#endif
}

// Strip terminal backspace-overstrike (what `col -b` does): a byte followed by
// '\b' means "erase the previous output char" -- man pages use it for bold
// (X\bX) and underline (_\bX). Done in-process so ark needs no `col` binary.
static std::string stripOverstrike(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '\b') { if (!out.empty()) out.pop_back(); }
        else out += c;
    }
    return out;
}

// ── Private Mode ────────────────────────────────────────────────────────────
namespace {
bool g_private = false;
} // namespace
bool arkPrivateMode() { return g_private; }
void arkSetPrivateMode(bool on) { g_private = on; }

// ── Universal Variables ─────────────────────────────────────────────────────
namespace {
std::string configDir() {
    const char* home = getenv("HOME");
    return std::string(home ? home : ".") + "/.config/ark";
}
// Parse NAME=VALUE lines into a map. Blank lines / lines without '=' skipped.
std::unordered_map<std::string, std::string> readUvarFile() {
    std::unordered_map<std::string, std::string> m;
    std::ifstream in(uvar::path());
    std::string line;
    while (std::getline(in, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        m[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return m;
}
void writeUvarFile(const std::unordered_map<std::string, std::string>& m) {
    // Sorted for stable diffs / deterministic files.
    std::vector<std::string> keys;
    for (auto& kv : m) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    std::string tmp = uvar::path() + ".tmp." + std::to_string((long)getpid());
    { std::ofstream out(tmp);
      for (auto& k : keys) out << k << "=" << m.at(k) << "\n"; }
    rename(tmp.c_str(), uvar::path().c_str()); // atomic replace
}
std::string g_uvarSignature; // last-seen "size:mtime" to detect changes cheaply
std::unordered_set<std::string> g_lastUvarKeys;
} // namespace

std::string uvar::path() { return configDir() + "/universal"; }

bool uvar::loadInto(std::unordered_map<std::string, std::string>& vars) {
    struct stat st;
    std::string sig;
    if (stat(path().c_str(), &st) == 0)
        sig = std::to_string(st.st_size) + ":" + std::to_string((long long)st.st_mtime);
    if (sig == g_uvarSignature) return false; // unchanged since last load
    g_uvarSignature = sig;
    auto cur = readUvarFile();
    for (const auto& prevKey : g_lastUvarKeys) {
        if (!cur.count(prevKey)) {
            vars.erase(prevKey);
            unsetenv(prevKey.c_str());
        }
    }
    g_lastUvarKeys.clear();
    for (auto& kv : cur) {
        vars[kv.first] = kv.second;
        setenv(kv.first.c_str(), kv.second.c_str(), 1);
        g_lastUvarKeys.insert(kv.first);
    }
    return true;
}

void uvar::set(const std::string& name, const std::string& value) {
    auto m = readUvarFile();
    m[name] = value;
    writeUvarFile(m);
    setenv(name.c_str(), value.c_str(), 1);
    g_uvarSignature.clear(); // force the next loadInto to re-read
}

void uvar::unset(const std::string& name) {
    auto m = readUvarFile();
    m.erase(name);
    writeUvarFile(m);
    unsetenv(name.c_str());
    g_uvarSignature.clear();
}

std::unordered_map<std::string, std::string> uvar::all() { return readUvarFile(); }

// ── Spelling Correction ─────────────────────────────────────────────────────
// Optimal String Alignment (restricted Damerau-Levenshtein): like plain edit
// distance but an ADJACENT TRANSPOSITION costs 1, not 2 -- so `sl`->`ls` and
// `gti`->`git` (the most common real typos) are distance 1, not 2. Uses three
// rolling rows (prev-prev needed for the transposition term).
int levenshtein(const std::string& a, const std::string& b) {
    const size_t n = a.size(), m = b.size();
    if (n == 0) return (int)m;
    if (m == 0) return (int)n;
    std::vector<int> pprev(m + 1), prev(m + 1), cur(m + 1);
    for (size_t j = 0; j <= m; j++) prev[j] = (int)j;
    for (size_t i = 1; i <= n; i++) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= m; j++) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                cur[j] = std::min(cur[j], pprev[j - 2] + 1); // transposition
        }
        pprev = prev;
        prev = cur;
    }
    return prev[m];
}

namespace {
std::mutex g_cmdCacheMu;
std::string g_cmdPathOverride;
std::vector<std::string> g_cmdNames;
std::unordered_set<std::string> g_cmdSet;
bool g_cmdCacheBuilt = false;
std::atomic<bool> g_cmdCacheWarming{false};

bool isExecutableRegularFile(const std::string& full) {
    return platform::isExecutablePath(full);
}

#ifdef _WIN32
// Fast name-only prefilter for Windows PATH scans: skip .dll/.mui/.lib/.pdb/...
// without touching disk so scanning System32 + Visual Studio takes milliseconds.
bool winNameCouldBeCommand(const std::string& name, std::string& stemOut) {
    stemOut.clear();
    size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return true; // extensionless (#! script)
    std::string ext = name.substr(dot);
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    if (ext == ".exe" || ext == ".cmd" || ext == ".bat" || ext == ".com" || ext == ".ps1") {
        stemOut = name.substr(0, dot);
        return true;
    }
    return false;
}
#endif

void installCmdCacheAtfork() {
#ifndef _WIN32
    static std::once_flag once;
    std::call_once(once, [] {
        pthread_atfork(
            [] { g_cmdCacheMu.lock(); },
            [] { g_cmdCacheMu.unlock(); },
            [] { g_cmdCacheMu.unlock(); });
    });
#endif
}

void buildCommandCacheInto(const std::string& pathStr,
                           std::unordered_set<std::string>& outSet,
                           std::vector<std::string>& outNames) {
    outSet.clear();
    outNames.clear();
    for (auto& kv : builtinRegistry()) {
        if (outSet.insert(kv.first).second) outNames.push_back(kv.first);
    }
    if (!pathStr.empty()) {
        std::unordered_set<std::string> visitedDirs;
        char sep = platform::pathListSep();
        size_t pos = 0;
        while (pos <= pathStr.size()) {
            size_t colon = pathStr.find(sep, pos);
            std::string dir = colon == std::string::npos ? pathStr.substr(pos) : pathStr.substr(pos, colon - pos);
            if (!dir.empty() && visitedDirs.insert(dir).second) {
                if (DIR* d = opendir(dir.c_str())) {
                    struct dirent* e;
                    while ((e = readdir(d)) != nullptr) {
                        std::string name = e->d_name;
                        if (name == "." || name == "..") continue;
#ifdef _WIN32
                        std::string stem;
                        if (!winNameCouldBeCommand(name, stem)) continue;
                        if (!isExecutableRegularFile(dir + "\\" + name)) continue;
                        if (outSet.insert(name).second) outNames.push_back(name);
                        if (!stem.empty() && outSet.insert(stem).second) outNames.push_back(stem);
#else
                        if (!isExecutableRegularFile(dir + "/" + name)) continue;
                        if (outSet.insert(name).second) outNames.push_back(name);
#endif
                    }
                    closedir(d);
                }
            }
            if (colon == std::string::npos) break;
            pos = colon + 1;
        }
    }
}

void ensureCommandCacheLocked() {
    if (g_cmdCacheBuilt) return;
    const char* pathEnv = getenv("PATH");
    buildCommandCacheInto(pathEnv ? std::string(pathEnv) : g_cmdPathOverride, g_cmdSet, g_cmdNames);
    g_cmdCacheBuilt = true;
}
} // namespace

void warmupCommandCache(const std::string& pathSnapshot) {
    installCmdCacheAtfork();
    g_cmdCacheWarming.store(true, std::memory_order_release);
    std::unordered_set<std::string> localSet;
    std::vector<std::string> localNames;
    buildCommandCacheInto(pathSnapshot, localSet, localNames);
    {
        std::lock_guard<std::mutex> lk(g_cmdCacheMu);
        if (!pathSnapshot.empty()) g_cmdPathOverride = pathSnapshot;
        g_cmdSet = std::move(localSet);
        g_cmdNames = std::move(localNames);
        g_cmdCacheBuilt = true;
    }
    g_cmdCacheWarming.store(false, std::memory_order_release);
}

bool commandExists(const std::string& name) {
    if (name.empty()) return false;
    if (builtinRegistry().count(name) > 0) return true;
    installCmdCacheAtfork();
    // If background warmup is still running, don't stall the UI thread on a
    // duplicate full $PATH scan — fall straight through to a direct O(1) lookup.
    if (!g_cmdCacheWarming.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(g_cmdCacheMu);
        ensureCommandCacheLocked();
        if (g_cmdSet.count(name) > 0) return true;
    } else {
        std::lock_guard<std::mutex> lk(g_cmdCacheMu);
        if (g_cmdCacheBuilt && g_cmdSet.count(name) > 0) return true;
    }

    if (!platform::resolveExecutable(name).empty()) {
        if (name.find('/') == std::string::npos && name.find('\\') == std::string::npos) {
            std::lock_guard<std::mutex> lk(g_cmdCacheMu);
            if (g_cmdSet.insert(name).second) g_cmdNames.push_back(name);
        }
        return true;
    }
    return false;
}

std::string suggestCommand(const std::string& typo) {
    if (typo.empty()) return "";
    int budget = typo.size() <= 3 ? 1 : 2;
    std::vector<std::string> namesCopy;
    {
        std::lock_guard<std::mutex> lk(g_cmdCacheMu);
        ensureCommandCacheLocked();
        namesCopy = g_cmdNames;
    }
    std::string best;
    int bestDist = budget + 1;
    for (const auto& name : namesCopy) {
        if ((int)name.size() - (int)typo.size() > budget ||
            (int)typo.size() - (int)name.size() > budget) continue;
        int d = levenshtein(typo, name);
        if (d < bestDist) { bestDist = d; best = name; if (d == 1) break; }
    }
    return bestDist <= budget ? best : "";
}

// ── Man-Page Flag Completion ────────────────────────────────────────────────
namespace {
std::mutex g_manMu;
std::unordered_map<std::string, std::vector<std::string>> g_manCache;

// Pull every -x / --long-opt token out of a command's man page. We render it
// with `col -b` to strip backspace-overstrike bold, then scan for flag-shaped
// tokens. Deliberately permissive (grabs any "-word" at a token boundary):
// over-completion is harmless, a missed flag is the only real failure.
std::vector<std::string> parseManFlags(const std::string& cmd) {
    std::vector<std::string> flags;
    // Guard the command name -- only run man on a plain command token, never
    // anything with shell metacharacters (this string reaches a shell).
    for (char c : cmd)
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '+'))
            return flags;
    // Run `man <cmd>` directly (no shell) and strip overstrike in-process.
    std::string text = stripOverstrike(captureCommand({"man", cmd}, 4000));
    std::unordered_set<std::string> seen;

    // Accept a flag only where an option is DEFINED, not merely mentioned. In a
    // man page, option definitions are the first token on their (indented) line
    // (`     -A   Include...`, `-D format`, `-a, --all`) or appear inside a
    // SYNOPSIS group (`[-l]`, `(-a|-b)`). Example/usage lines (`$ ls -lioF`,
    // `ls -lt /var/log`) have other words before the flag on the same line, so
    // they're rejected -- that's what kept leaking `-lioF`/`-lt` into `ls -<Tab>`.
    auto definitionContext = [&](size_t i) -> bool {
        long k = (long)i - 1;
        while (k >= 0 && (text[k] == ' ' || text[k] == '\t')) k--; // skip inline indent
        if (k < 0 || text[k] == '\n') return true;                 // first token on its line
        char c = text[k];
        return c == '[' || c == '(' || c == ',' || c == '|' || c == '/'; // synopsis / alias separators
    };

    size_t i = 0;
    while (i < text.size()) {
        // A flag starts with '-' at a token boundary AND in a definition context
        // (an option being defined/listed, not used in an example or prose).
        if (text[i] == '-' && (i == 0 || strchr(" \t\n,([", text[i - 1])) && definitionContext(i)) {
            size_t j = i + 1;
            if (j < text.size() && text[j] == '-') j++; // long option
            size_t s = j;
            while (j < text.size() &&
                   (std::isalnum((unsigned char)text[j]) || text[j] == '-' || text[j] == '_'))
                j++;
            if (j > s) { // at least one name char after the dashes
                std::string flag = text.substr(i, j - i);
                if (flag.size() >= 2 && seen.insert(flag).second) flags.push_back(flag);
            }
            i = j;
        } else {
            i++;
        }
    }
    std::sort(flags.begin(), flags.end());
    return flags;
}
} // namespace

// ── Homebrew command-not-found ──────────────────────────────────────────────
namespace {
std::string brewPath() {
    // The two canonical brew locations (Apple Silicon, then Intel/manual).
    for (const char* p : {"/opt/homebrew/bin/brew", "/usr/local/bin/brew"})
        if (access(p, X_OK) == 0) return p;
    return "";
}
// Command-not-found must never launch Homebrew. Its own API name files are
// already maintained by brew update/install; older Ark caches remain useful
// offline fallbacks, even after their former seven-day expiry.
struct BrewNamesFile {
    std::unordered_set<std::string> names;
    struct stat stamp{};
    bool loaded = false;

    bool contains(const std::string& path, const std::string& token) {
        struct stat st{};
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            loaded = false;
            names.clear();
            return false;
        }
#if defined(__APPLE__)
        bool sameTime = st.st_mtimespec.tv_sec == stamp.st_mtimespec.tv_sec &&
                        st.st_mtimespec.tv_nsec == stamp.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
        bool sameTime = st.st_mtime == stamp.st_mtime;
#else
        bool sameTime = st.st_mtim.tv_sec == stamp.st_mtim.tv_sec &&
                        st.st_mtim.tv_nsec == stamp.st_mtim.tv_nsec;
#endif
        if (!loaded || !sameTime || st.st_size != stamp.st_size || st.st_ino != stamp.st_ino) {
            names.clear();
            std::ifstream in(path);
            std::string line;
            while (std::getline(in, line)) {
                size_t first = line.find_first_not_of(" \t\r");
                if (first == std::string::npos) continue;
                line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
                // Ignore section headers/diagnostics in legacy brew output.
                bool valid = std::all_of(line.begin(), line.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == '-' || c == '_' || c == '.' ||
                           c == '+' || c == '@' || c == '/';
                });
                if (valid) names.insert(std::move(line));
            }
            stamp = st;
            loaded = !in.bad();
        }
        return names.count(token) != 0;
    }
};
std::mutex g_brewMu;
std::unordered_map<std::string, BrewNamesFile> g_brewFiles;

std::string brewApiCache() {
    if (const char* cache = getenv("HOMEBREW_CACHE"); cache && *cache)
        return std::string(cache) + "/api";
    const char* home = getenv("HOME");
#if defined(__APPLE__)
    return home ? std::string(home) + "/Library/Caches/Homebrew/api" : "";
#else
    if (const char* cache = getenv("XDG_CACHE_HOME"); cache && *cache)
        return std::string(cache) + "/Homebrew/api";
    return home ? std::string(home) + "/.cache/Homebrew/api" : "";
#endif
}

// Caller holds g_brewMu. Stat on each lookup notices updates in a running
// session without maintaining stale per-command positive/negative results.
bool brewCatalogContains(const std::string& token, bool cask) {
    std::string api = brewApiCache();
    std::vector<std::string> paths;
    if (!api.empty()) {
        paths.push_back(api + (cask ? "/cask_names.txt" : "/formula_names.txt"));
        if (!cask) paths.push_back(api + "/formula_aliases.txt");
    }
    paths.push_back(configDir() + (cask ? "/brew_casks.cache" : "/brew_formulae.cache"));
    for (const auto& path : paths)
        if (g_brewFiles[path].contains(path, token)) return true;
    // Without local metadata, omit the offer instead of stalling on a
    // subprocess/network lookup. A later brew update supplies the catalogs.
    return false;
}
} // namespace

bool brewIsCask(const std::string& token, const std::string& brew) {
    if (token.empty() || (brew.empty() ? brewPath().empty() : access(brew.c_str(), X_OK) != 0)) return false;
    std::lock_guard<std::mutex> lk(g_brewMu);
    // Formulae take precedence, matching brewFormulaFor and brew install.
    // A known formula never needs a cask lookup merely to print its offer.
    return !brewCatalogContains(token, false) && brewCatalogContains(token, true);
}

std::string brewFormulaFor(const std::string& cmd, const std::string& brew) {
    if (cmd.empty()) return "";
    if (const char* off = getenv("ARK_BREW_SUGGEST"); off && std::string(off) == "0") return "";
    for (char c : cmd)
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '+'))
            return "";
    if (brew.empty() ? brewPath().empty() : access(brew.c_str(), X_OK) != 0) return "";
    static const std::unordered_map<std::string, std::string> kCmdToFormula = {
        {"rg", "ripgrep"}, {"http", "httpie"}, {"convert", "imagemagick"},
        {"magick", "imagemagick"}, {"gsed", "gnu-sed"}, {"gtar", "gnu-tar"},
        {"grealpath", "coreutils"}, {"exa", "exa"}, {"pygmentize", "pygments"},
    };
    std::lock_guard<std::mutex> lk(g_brewMu);
    if (auto m = kCmdToFormula.find(cmd);
        m != kCmdToFormula.end() && brewCatalogContains(m->second, false))
        return m->second;
    if (brewCatalogContains(cmd, false)) return cmd;
    for (const std::string& candidate : {cmd, cmd + "-stable", cmd + "@stable", cmd + "-lts"})
        if (brewCatalogContains(candidate, true)) return candidate;
    return "";
}

std::vector<std::string> manPageFlags(const std::string& cmd, const std::string& prefix) {
    std::vector<std::string> all;
    {
        std::lock_guard<std::mutex> lk(g_manMu);
        auto it = g_manCache.find(cmd);
        if (it == g_manCache.end()) {
            all = parseManFlags(cmd);
            g_manCache[cmd] = all;
        } else {
            all = it->second;
        }
    }
    if (prefix.empty()) return all;
    std::vector<std::string> out;
    for (auto& f : all)
        if (f.size() >= prefix.size() && f.compare(0, prefix.size(), prefix) == 0)
            out.push_back(f);
    return out;
}
