#include "arkfeatures.h"
#include "builtins.h"
#include "compat.h"
#include "platform.h"
#include "pwsh_compat.h"
#include "win_compat.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <condition_variable>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <csignal>
#include <thread>
#include <unordered_set>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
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
static std::string captureCommand(const std::vector<std::string>& argv,
                                  int timeoutMs = -1,
                                  bool mergeStderr = false,
                                  const std::vector<std::pair<std::string, std::string>>& envVars = {}) {
    if (argv.empty()) return "";
#ifdef _WIN32
    (void)envVars;
    std::string out;
    if (!platform::runCapture(argv, timeoutMs, out, nullptr, mergeStderr)) return "";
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
        for (const auto& [k, v] : envVars) setenv(k.c_str(), v.c_str(), 1);
        int din = open("/dev/null", O_RDONLY);
        if (din >= 0) { dup2(din, STDIN_FILENO); close(din); }
        dup2(pipefd[1], STDOUT_FILENO);
        if (mergeStderr) {
            dup2(pipefd[1], STDERR_FILENO);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        }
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
        if (n > 0) {
            out.append(buf, (size_t)n);
            if (out.size() > 2 * 1024 * 1024) break;
            continue;
        }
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

// Clean man-page / --help output into plain ASCII-dash text:
//  - strips backspace-overstrike (X\bX / _\bX)
//  - strips ANSI CSI/OSC escape sequences (groff SGR / colorized --help)
//  - normalizes UTF-8 hyphen/minus/en-dash codepoints to ASCII '-'
//  - normalizes CRLF -> LF
static std::string normalizeDocText(const std::string& in) {
    std::string tmp;
    tmp.reserve(in.size());
    for (size_t i = 0; i < in.size(); ) {
        unsigned char c = (unsigned char)in[i];
        if (c == '\b') {
            if (!tmp.empty() && tmp.back() != '\n') tmp.pop_back();
            i++;
            continue;
        }
        if (c == 0x1b) {
            i++;
            if (i < in.size() && in[i] == '[') {
                i++;
                while (i < in.size() && !((unsigned char)in[i] >= 0x40 && (unsigned char)in[i] <= 0x7E)) i++;
                if (i < in.size()) i++;
            } else if (i < in.size() && (in[i] == ']' || in[i] == 'P')) {
                i++;
                while (i < in.size()) {
                    if (in[i] == '\x07') { i++; break; }
                    if (in[i] == '\x1b' && i + 1 < in.size() && in[i + 1] == '\\') { i += 2; break; }
                    i++;
                }
            } else if (i < in.size()) {
                i++;
            }
            continue;
        }
        // UTF-8 U+2010..U+2013 (hyphen/dash) and U+2212 (minus) -> ASCII '-'
        if (c == 0xE2 && i + 2 < in.size()) {
            unsigned char b1 = (unsigned char)in[i + 1];
            unsigned char b2 = (unsigned char)in[i + 2];
            if ((b1 == 0x80 && (b2 >= 0x90 && b2 <= 0x93)) || (b1 == 0x88 && b2 == 0x92)) {
                tmp += '-';
                i += 3;
                continue;
            }
        }
        if (c == '\r') {
            if (i + 1 < in.size() && in[i + 1] == '\n') { i++; continue; }
            tmp += '\n';
            i++;
            continue;
        }
        tmp += (char)c;
        i++;
    }
    return tmp;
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
#ifdef _WIN32
    if (!home || !*home) home = getenv("USERPROFILE");
#endif
    return std::string(home && *home ? home : ".") + "/.config/ark";
}
// Parse NAME=VALUE lines into a map. Blank lines / lines without '=' skipped.
std::unordered_map<std::string, std::string> readUvarFile() {
    std::unordered_map<std::string, std::string> m;
    std::ifstream in(uvar::path());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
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
    std::string dst = uvar::path();
    std::string tmp = dst + ".tmp." + std::to_string((long)getpid());
    { std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      for (auto& k : keys) out << k << "=" << m.at(k) << "\n"; }
#ifdef _WIN32
    if (!MoveFileExA(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::remove(tmp.c_str());
    }
#else
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        std::remove(tmp.c_str());
    }
#endif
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

// ── Man-Page / --help / PowerShell Cmdlet Flag Completion ──────────────────
namespace {
std::mutex g_manMu;
std::condition_variable g_manCv;
std::unordered_map<std::string, std::vector<ManFlag>> g_manCache;
std::unordered_set<std::string> g_manPending;

std::string toLowerFlagStr(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool isValidDocToken(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '+'))
            return false;
    return true;
}

std::string trimDocDesc(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    s = s.substr(a, b - a + 1);
    std::string clean;
    bool prevSp = false;
    for (char c : s) {
        if ((unsigned char)c < 0x20) continue;
        if (c == ' ' || c == '\t') {
            if (!prevSp) clean += ' ';
            prevSp = true;
        } else {
            clean += c;
            prevSp = false;
        }
    }
    if (clean.size() > 72) clean = clean.substr(0, 69) + "...";
    return clean;
}

// Reject BSD-style bundled synopsis option strings like `-ABCFGHILOPRSTUW...`
// (long single-dash runs with multiple consecutive uppercase letters or mixed
// non-word letter clusters), while keeping real single-dash options (`-a`,
// `-maxdepth`, `-Recurse`, `-LiteralPath`, `-v2`).
bool looksLikeBsdFlagBundle(const std::string& flag) {
    if (flag.size() <= 2 || flag[1] == '-') return false;
    if (flag.size() > 28) return true;
    int upperRun = 0, maxUpperRun = 0;
    bool hasLower = false, hasUpper = false;
    for (size_t i = 1; i < flag.size(); i++) {
        unsigned char c = (unsigned char)flag[i];
        if (std::isupper(c)) { hasUpper = true; upperRun++; maxUpperRun = std::max(maxUpperRun, upperRun); }
        else { upperRun = 0; if (std::islower(c)) hasLower = true; }
    }
    if (maxUpperRun >= 3 && hasLower && flag.size() >= 6) return true;
    // All-lowercase/mixed 3+ letter cluster with no vowels is usually a synopsis bundle (e.g. `-lrth`)
    if (flag.size() >= 4 && !hasUpper && flag.find('-') == std::string::npos && flag.find('_') == std::string::npos) {
        bool hasVowel = false;
        for (size_t i = 1; i < flag.size(); i++)
            if (std::strchr("aeiouy", std::tolower((unsigned char)flag[i]))) { hasVowel = true; break; }
        if (!hasVowel) return true;
    }
    return false;
}

std::vector<ManFlag> extractFlagsFromDoc(const std::string& rawText) {
    std::string text = normalizeDocText(rawText);
    std::vector<std::string> lines;
    {
        size_t pos = 0;
        while (pos <= text.size()) {
            size_t nl = text.find('\n', pos);
            lines.push_back(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }

    std::unordered_map<std::string, std::string> flagDesc;
    auto addFlag = [&](const std::string& fl, const std::string& desc) {
        if (fl.size() < 2) return;
        if (fl == "--" || fl == "---") return;
        // Reject divider lines like `-----` or negative numbers like `-10`
        bool anyAlpha = false;
        for (size_t k = 1; k < fl.size(); k++) if (std::isalpha((unsigned char)fl[k])) { anyAlpha = true; break; }
        if (!anyAlpha && fl.size() > 2) return;
        if (looksLikeBsdFlagBundle(fl)) return;
        auto it = flagDesc.find(fl);
        if (it == flagDesc.end()) flagDesc[fl] = desc;
        else if (it->second.empty() && !desc.empty()) it->second = desc;
    };

    auto isFlagChar = [](char c) {
        return std::isalnum((unsigned char)c) || c == '-' || c == '_';
    };

    for (size_t li = 0; li < lines.size(); li++) {
        const std::string& ln = lines[li];
        size_t p = 0;
        while (p < ln.size() && (ln[p] == ' ' || ln[p] == '\t')) p++;
        if (p >= ln.size()) continue;

        // 1. Indented option-definition line: `  -a, --all   show hidden files`
        //    or `  --output=<file>   write output` or `  -Recurse  recurse dirs`.
        if (ln[p] == '-' && p + 1 < ln.size() &&
            (std::isalnum((unsigned char)ln[p + 1]) || ln[p + 1] == '-' || ln[p + 1] == '?' || ln[p + 1] == '@')) {
            std::vector<std::string> lineFlags;
            size_t cur = p;
            size_t descStart = std::string::npos;

            while (cur < ln.size()) {
                if (ln[cur] != '-') break;
                size_t j = cur + 1;
                if (j < ln.size() && ln[j] == '-') j++;
                size_t s = j;
                if (j < ln.size() && (ln[j] == '?' || ln[j] == '@') && j == cur + 1) {
                    j++;
                } else {
                    while (j < ln.size() && isFlagChar(ln[j])) j++;
                }
                if (j > s) {
                    std::string fl = ln.substr(cur, j - cur);
                    while (fl.size() > 2 && fl.back() == '-') fl.pop_back();
                    lineFlags.push_back(fl);
                } else {
                    break;
                }
                cur = j;
                // Skip attached value syntax: `=VAL`, `[=VAL]`, `<arg>`
                if (cur < ln.size() && (ln[cur] == '=' || ln[cur] == '[')) {
                    while (cur < ln.size() && ln[cur] != ' ' && ln[cur] != '\t' && ln[cur] != ',' && ln[cur] != '|') cur++;
                }
                // Check for alias separator (`,`, `|`, `/`) or a single space before `<arg>`/ARG then `,`
                size_t save = cur;
                while (cur < ln.size() && (ln[cur] == ' ' || ln[cur] == '\t')) cur++;
                size_t spLen = cur - save;
                if (cur < ln.size() && (ln[cur] == ',' || ln[cur] == '|' || ln[cur] == '/')) {
                    cur++;
                    while (cur < ln.size() && (ln[cur] == ' ' || ln[cur] == '\t')) cur++;
                    continue;
                }
                // Single-space argument placeholder like `-o <file>, --output <file>` or `-D format   desc`
                if (spLen == 1 && cur < ln.size() && ln[cur] != '-') {
                    size_t argEnd = cur;
                    if (ln[argEnd] == '<' || ln[argEnd] == '[') {
                        char closeC = (ln[argEnd] == '<') ? '>' : ']';
                        while (argEnd < ln.size() && ln[argEnd] != closeC) argEnd++;
                        if (argEnd < ln.size()) argEnd++;
                    } else {
                        while (argEnd < ln.size() && ln[argEnd] != ' ' && ln[argEnd] != '\t' && ln[argEnd] != ',') argEnd++;
                    }
                    size_t afterArg = argEnd;
                    while (afterArg < ln.size() && (ln[afterArg] == ' ' || ln[afterArg] == '\t')) afterArg++;
                    if (afterArg < ln.size() && (ln[afterArg] == ',' || ln[afterArg] == '|')) {
                        cur = afterArg + 1;
                        while (cur < ln.size() && (ln[cur] == ' ' || ln[cur] == '\t')) cur++;
                        continue;
                    }
                    if (afterArg - argEnd >= 2 || (argEnd < ln.size() && ln[argEnd] == '\t')) {
                        descStart = afterArg;
                    }
                    break;
                }
                if (spLen >= 2 || (save < ln.size() && ln[save] == '\t')) {
                    descStart = cur;
                }
                break;
            }

            std::string desc;
            if (descStart != std::string::npos && descStart < ln.size()) {
                desc = trimDocDesc(ln.substr(descStart));
            } else if (li + 1 < lines.size()) {
                // Man-page `.TP` style: flag on one line, description indented on next line.
                size_t np = 0;
                while (np < lines[li + 1].size() && (lines[li + 1][np] == ' ' || lines[li + 1][np] == '\t')) np++;
                if (np > p && np < lines[li + 1].size() && lines[li + 1][np] != '-') {
                    desc = trimDocDesc(lines[li + 1].substr(np));
                }
            }
            for (const auto& fl : lineFlags) addFlag(fl, desc);
        }

        // 2. Synopsis / bracketed flags: `[--color=when]`, `[-D format]`, `[-Recurse]`, `(--foo|--bar)`
        for (size_t i = p; i < ln.size(); i++) {
            if (ln[i] != '-') continue;
            if (i == 0 || !std::strchr("[(,| ", ln[i - 1])) continue;
            // Only accept inline synopsis tokens preceded by `[`, `(`, `|`, `,` (or spaces right after them)
            long k = (long)i - 1;
            while (k >= (long)p && (ln[k] == ' ' || ln[k] == '\t')) k--;
            if (k < (long)p) continue;
            if (ln[k] != '[' && ln[k] != '(' && ln[k] != '|' && ln[k] != ',') continue;

            size_t j = i + 1;
            bool isLong = (j < ln.size() && ln[j] == '-');
            if (isLong) j++;
            size_t s = j;
            while (j < ln.size() && isFlagChar(ln[j])) j++;
            if (j > s) {
                std::string fl = ln.substr(i, j - i);
                while (fl.size() > 2 && fl.back() == '-') fl.pop_back();
                // Inside `[...]` synopsis, accept `--long`, single-char `-x`, or PowerShell `-PascalCase`
                bool psPascal = !isLong && fl.size() >= 3 && std::isupper((unsigned char)fl[1]) &&
                                std::islower((unsigned char)fl[2]);
                if (isLong || fl.size() == 2 || psPascal) addFlag(fl, "");
                i = j - 1;
            }
        }
    }

    std::vector<ManFlag> out;
    out.reserve(flagDesc.size());
    for (auto& [fl, d] : flagDesc) out.push_back(ManFlag{fl, d});
    std::sort(out.begin(), out.end(), [](const ManFlag& a, const ManFlag& b) { return a.flag < b.flag; });
    return out;
}

// Built-in instant parameter table for Ark's native PowerShell cmdlets
// (zero subprocess cost, works on Windows, macOS, and Linux).
std::vector<ManFlag> builtinPwshCmdletFlags(const std::string& cmd) {
    std::string low = toLowerFlagStr(cmd);
    static const std::unordered_map<std::string, std::vector<ManFlag>> kCmdlets = {
        {"get-childitem", {
            {"-Directory", "List directories only"}, {"-File", "List files only"},
            {"-Filter", "Wildcard filter pattern"}, {"-Force", "Include hidden items"},
            {"-Hidden", "Include hidden items"}, {"-LiteralPath", "Literal path"},
            {"-Name", "Return names only"}, {"-Path", "Target path"}, {"-Recurse", "Recurse into subdirectories"},
        }},
        {"gci", {
            {"-Directory", "List directories only"}, {"-File", "List files only"},
            {"-Filter", "Wildcard filter pattern"}, {"-Force", "Include hidden items"},
            {"-Name", "Return names only"}, {"-Path", "Target path"}, {"-Recurse", "Recurse into subdirectories"},
        }},
        {"get-content", {
            {"-First", "First N lines"}, {"-Head", "First N lines"}, {"-Last", "Last N lines"},
            {"-LiteralPath", "Literal file path"}, {"-Path", "File path"},
            {"-Raw", "Read file as a single string"}, {"-Tail", "Last N lines"}, {"-TotalCount", "First N lines"},
        }},
        {"set-content", {
            {"-Append", "Append to file"}, {"-Encoding", "Output encoding"},
            {"-LiteralPath", "Literal file path"}, {"-NoNewline", "Omit trailing newline"},
            {"-Path", "Target file path"}, {"-Value", "Content to write"},
        }},
        {"add-content", {
            {"-Encoding", "Output encoding"}, {"-LiteralPath", "Literal file path"},
            {"-NoNewline", "Omit trailing newline"}, {"-Path", "Target file path"}, {"-Value", "Content to append"},
        }},
        {"new-item", {
            {"-Force", "Overwrite / create parent dirs"}, {"-ItemType", "File or Directory"},
            {"-Name", "Item name"}, {"-Path", "Target path"}, {"-Type", "Item type"}, {"-Value", "Initial content"},
        }},
        {"remove-item", {
            {"-ErrorAction", "Error behavior"}, {"-Force", "Force removal"},
            {"-LiteralPath", "Literal path"}, {"-Path", "Target path"}, {"-Recurse", "Remove recursively"},
        }},
        {"copy-item", {
            {"-Destination", "Destination path"}, {"-Force", "Overwrite existing"},
            {"-LiteralPath", "Literal source path"}, {"-Path", "Source path"}, {"-Recurse", "Copy recursively"},
        }},
        {"move-item", {
            {"-Destination", "Destination path"}, {"-Force", "Overwrite existing"},
            {"-LiteralPath", "Literal source path"}, {"-Path", "Source path"},
        }},
        {"rename-item", {
            {"-Force", "Overwrite existing"}, {"-LiteralPath", "Literal path"},
            {"-NewName", "New item name"}, {"-Path", "Source path"},
        }},
        {"test-path", {
            {"-LiteralPath", "Literal path"}, {"-Path", "Target path"}, {"-PathType", "Any, Container, or Leaf"},
        }},
        {"split-path", {
            {"-Extension", "File extension"}, {"-Leaf", "Last path element"},
            {"-LeafBase", "Filename without extension"}, {"-Parent", "Parent directory"},
            {"-Path", "Target path"}, {"-Qualifier", "Drive/root qualifier"},
        }},
        {"join-path", {
            {"-AdditionalChildPath", "Additional child path"}, {"-ChildPath", "Child path"}, {"-Path", "Base path"},
        }},
        {"select-string", {
            {"-CaseSensitive", "Case-sensitive match"}, {"-LiteralPath", "Literal file path"},
            {"-NotMatch", "Invert match"}, {"-Path", "File path"},
            {"-Pattern", "Regex or text pattern"}, {"-Quiet", "Return True/False only"}, {"-SimpleMatch", "Plain substring match"},
        }},
        {"select-object", {
            {"-First", "Select first N items"}, {"-Last", "Select last N items"},
            {"-Property", "Properties to select"}, {"-Skip", "Skip first N items"}, {"-Unique", "Return unique items"},
        }},
        {"sort-object", {
            {"-CaseSensitive", "Case-sensitive sort"}, {"-Descending", "Sort descending"}, {"-Unique", "Remove duplicates"},
        }},
        {"measure-object", {
            {"-Character", "Count characters"}, {"-Line", "Count lines"}, {"-Word", "Count words"},
        }},
        {"where-object", {
            {"-FilterScript", "Filter scriptblock"}, {"-eq", "Equal"}, {"-ne", "Not equal"},
            {"-gt", "Greater than"}, {"-ge", "Greater or equal"}, {"-lt", "Less than"}, {"-le", "Less or equal"},
            {"-like", "Wildcard match"}, {"-match", "Regex match"},
        }},
        {"foreach-object", {
            {"-MemberName", "Property or method name"}, {"-Process", "Scriptblock per item"},
        }},
        {"convertto-json", {{"-Compress", "Compact single-line JSON"}, {"-Depth", "Max nesting depth"}, {"-InputObject", "Object to convert"}}},
        {"convertfrom-json", {{"-InputObject", "JSON text to parse"}}},
        {"write-host", {
            {"-BackgroundColor", "Background color"}, {"-ForegroundColor", "Text color"},
            {"-NoNewline", "Omit trailing newline"}, {"-Object", "Objects to display"}, {"-Separator", "Item separator"},
        }},
        {"get-date", {{"-Format", ".NET date format"}, {"-UFormat", "Unix strftime format"}}},
        {"start-sleep", {{"-Milliseconds", "Sleep duration in ms"}, {"-Seconds", "Sleep duration in seconds"}}},
        {"start-process", {{"-ArgumentList", "Arguments to pass"}, {"-FilePath", "Executable or document path"}}},
        {"invoke-webrequest", {
            {"-Headers", "HTTP request headers"}, {"-Method", "HTTP method"},
            {"-OutFile", "Save response to file"}, {"-Uri", "Target URL"}, {"-UseBasicParsing", "Basic parsing"},
        }},
        {"invoke-restmethod", {
            {"-Body", "Request body"}, {"-Headers", "HTTP request headers"},
            {"-Method", "HTTP method"}, {"-OutFile", "Save response to file"}, {"-Uri", "Target URL"},
        }},
        {"get-filehash", {{"-Algorithm", "SHA256, SHA512, SHA1, or MD5"}, {"-LiteralPath", "Literal path"}, {"-Path", "File path"}}},
        {"get-random", {{"-Count", "Number of results"}, {"-InputObject", "Choices"}, {"-Maximum", "Exclusive upper bound"}, {"-Minimum", "Inclusive lower bound"}}},
        {"get-command", {{"-ErrorAction", "Error behavior"}, {"-Name", "Command name"}}},
        {"get-variable", {{"-Name", "Variable name"}, {"-ValueOnly", "Output value only"}}},
        {"set-variable", {{"-Name", "Variable name"}, {"-Value", "Variable value"}}},
        {"get-alias", {{"-Name", "Alias name"}}},
        {"set-alias", {{"-Name", "Alias name"}, {"-Value", "Target command"}}},
        {"tee-object", {{"-Append", "Append to file"}, {"-FilePath", "Output file path"}}},
        {"set-location", {{"-LiteralPath", "Literal directory"}, {"-Path", "Target directory"}}},
    };
    auto it = kCmdlets.find(low);
    return (it == kCmdlets.end()) ? std::vector<ManFlag>{} : it->second;
}

std::vector<ManFlag> arkBuiltinCliFlags() {
    return {
        {"-c", "Execute command string"},
        {"-h", "Show usage help"},
        {"-i", "Force interactive mode"},
        {"-l", "Run as login shell"},
        {"-n", "Syntax-check without executing"},
        {"--custom-config=", "Custom startup config file(s)"},
        {"--default-terminal", "Stock bash-like appearance (no chrome/banner)"},
        {"--full-custom", "Disable all Ark chrome/HUD/prompt for custom config"},
        {"--help", "Show usage help"},
        {"--init", "Create ~/.config/ark and exit"},
        {"--login", "Run as login shell"},
        {"--noprofile", "Skip profile files"},
        {"--norc", "Skip startup rc/config files"},
        {"--plugins=", "Enable or disable plugin auto-loading (1|0)"},
        {"--rpc-plugins=", "Enable or disable JSON-RPC binary plugins (1|0)"},
        {"--setup", "Create ~/.config/ark and exit"},
        {"--syntax-bash=", "Bash syntax mode (auto|1|0)"},
        {"--syntax-fish=", "Fish syntax mode (auto|1|0)"},
        {"--syntax-pwsh=", "PowerShell syntax mode (auto|1|0)"},
        {"--syntax-zsh=", "Zsh syntax mode (auto|1|0)"},
        {"--version", "Show ark version"},
    };
}

#ifdef _WIN32
// Read uncompressed local roff man pages installed by Git for Windows / MSYS2
// (e.g. C:\Program Files\Git\usr\share\man\man1\ls.1) without requiring `man.exe`.
std::string readLocalWindowsManText(const std::string& cmd, const std::string& subcmd) {
    std::vector<std::string> dirs;
    if (const char* mp = getenv("MANPATH"); mp && *mp) {
        std::string s(mp);
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t sep = s.find(';', pos);
            std::string d = (sep == std::string::npos) ? s.substr(pos) : s.substr(pos, sep - pos);
            if (!d.empty()) dirs.push_back(d + "\\man1");
            if (sep == std::string::npos) break;
            pos = sep + 1;
        }
    }
    dirs.push_back("C:\\Program Files\\Git\\usr\\share\\man\\man1");
    dirs.push_back("C:\\Program Files\\Git\\mingw64\\share\\man\\man1");
    dirs.push_back("C:\\msys64\\usr\\share\\man\\man1");

    std::vector<std::string> names;
    if (!subcmd.empty()) names.push_back(cmd + "-" + subcmd);
    names.push_back(cmd);

    std::string raw;
    for (const auto& name : names) {
        for (const auto& dir : dirs) {
            std::string p1 = dir + "\\" + name + ".1";
            std::ifstream in(p1, std::ios::binary);
            if (in.is_open()) {
                raw.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                break;
            }
        }
        if (!raw.empty()) break;
    }
    if (raw.empty()) return "";

    // Strip common roff font escapes & option macros into indented option lines.
    std::string out;
    out.reserve(raw.size());
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string ln = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        // Clean `\-` -> `-`, `\fB`/`\fI`/`\fR`/`\fP` -> ""
        std::string clean;
        for (size_t i = 0; i < ln.size(); ) {
            if (ln[i] == '\\' && i + 1 < ln.size()) {
                if (ln[i + 1] == '-') { clean += '-'; i += 2; continue; }
                if (ln[i + 1] == 'f' && i + 2 < ln.size()) { i += 3; continue; }
                if (ln[i + 1] == '&') { i += 2; continue; }
            }
            clean += ln[i++];
        }
        if (clean.rfind(".It Fl ", 0) == 0) {
            out += "  -" + clean.substr(7) + "\n";
        } else if (clean.rfind(".B ", 0) == 0 || clean.rfind(".BI ", 0) == 0 || clean.rfind(".BR ", 0) == 0) {
            size_t sp = clean.find(' ');
            std::string rest = (sp != std::string::npos) ? clean.substr(sp + 1) : "";
            // Remove quotes used in roff macros
            std::string unq;
            for (char ch : rest) if (ch != '"') unq += ch;
            out += "  " + unq + "\n";
        } else if (!clean.empty() && clean[0] != '.') {
            out += "    " + clean + "\n";
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}
#endif

bool isUnsafeForHelpProbe(const std::string& baseLower) {
    static const std::unordered_set<std::string> kSkip = {
        "sudo", "su", "rm", "rmdir", "dd", "mkfs", "fdisk", "format", "diskpart",
        "shutdown", "reboot", "halt", "poweroff", "kill", "killall", "yes", "sleep",
        "cat", "tee", "vi", "vim", "nvim", "nano", "less", "more", "top", "htop",
        "man", "sh", "bash", "zsh", "fish", "cmd", "login", "passwd", "clear", "cls",
        "cd", "pwd", "echo", "printf", "exit", "logout", "true", "false", "read",
    };
    return kSkip.count(baseLower) > 0;
}

std::vector<ManFlag> parseManFlagsWithDesc(const std::string& rawCmd, const std::string& subcmd) {
    if (rawCmd.empty()) return {};
    // Strip path prefix if invoked via explicit path, and `.exe`/`.cmd` for lookup name.
    std::string base = rawCmd;
    size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) base = base.substr(slash + 1);
    std::string lookupName = base;
#ifdef _WIN32
    std::string lowBase = toLowerFlagStr(base);
    for (const char* ext : {".exe", ".cmd", ".bat", ".com"}) {
        size_t el = std::strlen(ext);
        if (lowBase.size() > el && lowBase.compare(lowBase.size() - el, el, ext) == 0) {
            lookupName = base.substr(0, base.size() - el);
            break;
        }
    }
#endif
    if (!isValidDocToken(lookupName)) return {};
    if (!subcmd.empty() && !isValidDocToken(subcmd)) return {};

    std::string lowName = toLowerFlagStr(lookupName);

    // Tier 0: Ark's own CLI flags (instant, no subprocess).
    if (lowName == "ark" && subcmd.empty()) return arkBuiltinCliFlags();

    // Tier 1: PowerShell cmdlet parameters (native table + live pwsh/powershell Get-Command).
    if (arkcompat::pwshEnabled() && subcmd.empty() &&
        (arkpwsh::isNativeCmdlet(lookupName) || arkpwsh::looksLikeCmdletOrDotNet(lookupName))) {
        auto built = builtinPwshCmdletFlags(lookupName);
        if (!built.empty()) return built;
        std::string psExe = arkpwsh::findPwshExecutable();
        if (!psExe.empty()) {
            std::string psCmd = "$ProgressPreference='SilentlyContinue'; "
                                "(Get-Command -Name '" + lookupName + "' -ErrorAction SilentlyContinue).Parameters.Keys "
                                "| ForEach-Object { '-' + $_ }";
            std::string out = captureCommand({psExe, "-NoProfile", "-Command", psCmd}, 2500, false);
            std::vector<ManFlag> pf;
            std::unordered_set<std::string> seen;
            size_t pos = 0;
            while (pos <= out.size()) {
                size_t nl = out.find('\n', pos);
                std::string ln = (nl == std::string::npos) ? out.substr(pos) : out.substr(pos, nl - pos);
                while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ' || ln.back() == '\t')) ln.pop_back();
                if (ln.size() >= 2 && ln[0] == '-' && seen.insert(ln).second)
                    pf.push_back(ManFlag{ln, ""});
                if (nl == std::string::npos) break;
                pos = nl + 1;
            }
            std::sort(pf.begin(), pf.end(), [](const ManFlag& a, const ManFlag& b) { return a.flag < b.flag; });
            if (!pf.empty()) return pf;
        }
    }

    // Tier 2: `man` page (with clean non-interactive PAGER=cat / GROFF_NO_SGR=1).
    static const std::vector<std::pair<std::string, std::string>> kManEnv = {
        {"PAGER", "cat"}, {"MANPAGER", "cat"}, {"GROFF_NO_SGR", "1"},
        {"MAN_KEEP_FORMATTING", "0"}, {"COLUMNS", "120"}, {"NO_COLOR", "1"}, {"CLICOLOR", "0"},
    };
    if (!platform::resolveExecutable("man").empty()) {
        if (!subcmd.empty()) {
            std::string subText = captureCommand({"man", lookupName + "-" + subcmd}, 2500, false, kManEnv);
            auto subFlags = extractFlagsFromDoc(subText);
            if (!subFlags.empty()) return subFlags;
        } else {
            std::string text = captureCommand({"man", lookupName}, 3000, false, kManEnv);
            auto flags = extractFlagsFromDoc(text);
            if (!flags.empty()) return flags;
        }
    }
#ifdef _WIN32
    else {
        std::string localMan = readLocalWindowsManText(lookupName, subcmd);
        if (!localMan.empty()) {
            auto flags = extractFlagsFromDoc(localMan);
            if (!flags.empty()) return flags;
        }
    }
#endif

    // Tier 3: Live `--help` / `-h` / `/?` probe (works on Windows, macOS, and Linux!).
    if (isUnsafeForHelpProbe(lowName)) return {};
    std::string exe = platform::resolveExecutable(rawCmd);
    if (exe.empty()) return {};

    static const std::vector<std::pair<std::string, std::string>> kHelpEnv = {
        {"PAGER", "cat"}, {"GIT_PAGER", "cat"}, {"NO_COLOR", "1"}, {"CLICOLOR", "0"}, {"COLUMNS", "120"},
    };
    std::vector<std::vector<std::string>> probes;
    if (!subcmd.empty()) {
        probes.push_back({exe, subcmd, "--help"});
        probes.push_back({exe, subcmd, "-h"});
        probes.push_back({exe, "help", subcmd});
    } else {
        probes.push_back({exe, "--help"});
        probes.push_back({exe, "-h"});
#ifdef _WIN32
        probes.push_back({exe, "/?"});
#endif
    }
    for (const auto& probe : probes) {
        std::string out = captureCommand(probe, 1500, /*mergeStderr=*/true, kHelpEnv);
        if (out.empty()) continue;
        auto flags = extractFlagsFromDoc(out);
        if (!flags.empty()) return flags;
    }
    return {};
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

void warmupManFlagsAsync(const std::string& cmd, const std::string& subcmd) {
    if (cmd.empty()) return;
    if (const char* off = getenv("ARK_MANPAGE_COMPLETE"); off && std::string(off) == "0") return;
    if (!isValidDocToken(cmd)) return;
    if (!subcmd.empty() && !isValidDocToken(subcmd)) return;
    std::string key = subcmd.empty() ? cmd : (cmd + " " + subcmd);
    {
        std::lock_guard<std::mutex> lk(g_manMu);
        if (g_manCache.count(key) || g_manPending.count(key)) return;
        g_manPending.insert(key);
    }
    std::thread([cmd, subcmd, key]() {
        auto parsed = parseManFlagsWithDesc(cmd, subcmd);
        {
            std::lock_guard<std::mutex> lk(g_manMu);
            g_manCache[key] = std::move(parsed);
            g_manPending.erase(key);
        }
        g_manCv.notify_all();
    }).detach();
}

std::vector<ManFlag> manPageFlagsWithDesc(const std::string& cmd,
                                          const std::string& prefix,
                                          const std::string& subcmd) {
    auto lookupCached = [&](const std::string& c, const std::string& sc) -> std::vector<ManFlag> {
        std::string key = sc.empty() ? c : (c + " " + sc);
        {
            std::unique_lock<std::mutex> lk(g_manMu);
            g_manCv.wait(lk, [&]() {
                return g_manCache.count(key) != 0 || g_manPending.count(key) == 0;
            });
            auto it = g_manCache.find(key);
            if (it != g_manCache.end()) return it->second;
            g_manPending.insert(key);
        }
        auto parsed = parseManFlagsWithDesc(c, sc);
        {
            std::lock_guard<std::mutex> lk(g_manMu);
            g_manCache[key] = parsed;
            g_manPending.erase(key);
        }
        g_manCv.notify_all();
        return parsed;
    };

    std::vector<ManFlag> all;
    if (!subcmd.empty()) {
        all = lookupCached(cmd, subcmd);
    }
    if (all.empty()) {
        all = lookupCached(cmd, "");
    }
    if (prefix.empty()) return all;

    // PowerShell cmdlets match parameters case-insensitively (`-rec` -> `-Recurse`).
    bool icase = arkcompat::pwshEnabled() &&
                 (arkpwsh::isNativeCmdlet(cmd) || arkpwsh::looksLikeCmdletOrDotNet(cmd));
    std::string lowPfx = icase ? toLowerFlagStr(prefix) : prefix;
    std::vector<ManFlag> out;
    for (const auto& mf : all) {
        if (mf.flag.size() < prefix.size()) continue;
        bool match = icase
            ? (toLowerFlagStr(mf.flag.substr(0, prefix.size())) == lowPfx)
            : (mf.flag.compare(0, prefix.size(), prefix) == 0);
        if (match) out.push_back(mf);
    }
    return out;
}

std::vector<std::string> manPageFlags(const std::string& cmd, const std::string& prefix) {
    auto items = manPageFlagsWithDesc(cmd, prefix, "");
    std::vector<std::string> out;
    out.reserve(items.size());
    for (auto& mf : items) out.push_back(std::move(mf.flag));
    return out;
}
