// platform_windows.cpp -- Native Win32 backend for platform.h & win_compat.h.
//
// Compiled only under _WIN32 (empty translation unit on macOS/Linux/BSD).
// Uses Win32 Console API, CreateProcessA, ConPTY (CreatePseudoConsole), and
// pure C++20 for POSIX fnmatch/glob so ark runs natively on Windows with zero
// third-party runtime dependencies.
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <share.h>

#include "platform.h"
#include "win_compat.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::mutex g_procMutex;
std::unordered_map<pid_t, HANDLE> g_procHandles;
std::atomic<int> g_ctrlCCount{0};

void terminateProcessTree(DWORD rootPid, HANDLE rootHandle, UINT exitCode) {
    if (rootPid != 0) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            std::vector<std::pair<DWORD, DWORD>> procs; // (pid, ppid)
            PROCESSENTRY32 pe{};
            pe.dwSize = sizeof(pe);
            if (Process32First(snap, &pe)) {
                do {
                    procs.emplace_back(pe.th32ProcessID, pe.th32ParentProcessID);
                } while (Process32Next(snap, &pe));
            }
            CloseHandle(snap);

            std::vector<DWORD> tree;
            tree.push_back(rootPid);
            for (size_t i = 0; i < tree.size(); i++) {
                DWORD parent = tree[i];
                for (const auto& [cpid, cppid] : procs) {
                    if (cppid == parent && cpid != parent &&
                        std::find(tree.begin(), tree.end(), cpid) == tree.end()) {
                        tree.push_back(cpid);
                    }
                }
            }
            // Terminate descendants bottom-up before terminating the root.
            for (size_t i = tree.size(); i > 1; i--) {
                HANDLE ch = OpenProcess(PROCESS_TERMINATE, FALSE, tree[i - 1]);
                if (ch) {
                    TerminateProcess(ch, exitCode);
                    CloseHandle(ch);
                }
            }
        }
    }
    if (rootHandle && rootHandle != INVALID_HANDLE_VALUE) {
        TerminateProcess(rootHandle, exitCode);
    }
}

void registerProcessHandle(pid_t pid, HANDLE hProc) {
    if (pid <= 0 || !hProc || hProc == INVALID_HANDLE_VALUE) return;
    std::lock_guard<std::mutex> lk(g_procMutex);
    auto it = g_procHandles.find(pid);
    if (it != g_procHandles.end() && it->second && it->second != INVALID_HANDLE_VALUE) {
        CloseHandle(it->second);
    }
    g_procHandles[pid] = hProc;
}

HANDLE takeProcessHandle(pid_t pid) {
    std::lock_guard<std::mutex> lk(g_procMutex);
    auto it = g_procHandles.find(pid);
    if (it == g_procHandles.end()) return nullptr;
    HANDLE h = it->second;
    g_procHandles.erase(it);
    return h;
}

HANDLE peekProcessHandle(pid_t pid) {
    std::lock_guard<std::mutex> lk(g_procMutex);
    auto it = g_procHandles.find(pid);
    return (it == g_procHandles.end()) ? nullptr : it->second;
}

BOOL WINAPI arkConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        g_ctrlCCount.fetch_add(1, std::memory_order_relaxed);
        return TRUE; // Never let Ctrl-C terminate ark itself
    }
    return FALSE;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool hasExecutableExt(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    size_t sep = path.find_last_of("/\\");
    if (sep != std::string::npos && dot < sep) return false;
    std::string ext = toLowerAscii(path.substr(dot));
    if (ext == ".ps1") return true;
    const char* pathext = getenv("PATHEXT");
    std::string list = (pathext && *pathext) ? toLowerAscii(pathext) : ".com;.exe;.bat;.cmd;.ps1";
    size_t p = 0;
    while (p <= list.size()) {
        size_t e = list.find(';', p);
        if (e == std::string::npos) e = list.size();
        if (list.substr(p, e - p) == ext) return true;
        if (e == list.size()) break;
        p = e + 1;
    }
    return false;
}

bool isBatchFile(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = toLowerAscii(path.substr(dot));
    return ext == ".bat" || ext == ".cmd";
}

bool isPowerShellFile(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    return toLowerAscii(path.substr(dot)) == ".ps1";
}

bool readShebang(const std::string& path, std::vector<std::string>& interpOut) {
    interpOut.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    char hdr[2] = {0, 0};
    in.read(hdr, 2);
    if (in.gcount() != 2 || hdr[0] != '#' || hdr[1] != '!') return false;
    std::string line;
    std::getline(in, line);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= line.size()) return false;
    size_t end1 = i;
    while (end1 < line.size() && line[end1] != ' ' && line[end1] != '\t') end1++;
    std::string prog = line.substr(i, end1 - i);
    size_t argStart = end1;
    while (argStart < line.size() && (line[argStart] == ' ' || line[argStart] == '\t')) argStart++;
    std::string arg = (argStart < line.size()) ? line.substr(argStart) : "";
    while (!arg.empty() && (arg.back() == ' ' || arg.back() == '\t')) arg.pop_back();

    // Map POSIX `/usr/bin/env <tool>` and `/bin/sh` / `/bin/bash` sensibly on Windows.
    if (prog == "/usr/bin/env" && !arg.empty()) {
        size_t sp = arg.find_first_of(" \t");
        std::string tool = (sp == std::string::npos) ? arg : arg.substr(0, sp);
        interpOut.push_back(tool);
        if (sp != std::string::npos) {
            std::string rest = arg.substr(sp + 1);
            size_t rs = rest.find_first_not_of(" \t");
            if (rs != std::string::npos) interpOut.push_back(rest.substr(rs));
        }
        return true;
    }
    if (prog == "/bin/sh" || prog == "/bin/bash" || prog == "/usr/bin/bash" ||
        prog == "/bin/zsh" || prog == "/usr/bin/zsh") {
        std::string self = platform::currentExecutablePath();
        if (!self.empty()) { interpOut.push_back(self); return true; }
    }
    size_t slash = prog.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? prog : prog.substr(slash + 1);
    std::string resolved = platform::resolveExecutable(prog);
    if (resolved.empty() && !base.empty()) resolved = platform::resolveExecutable(base);
    if (resolved.empty()) return false;
    interpOut.push_back(resolved);
    if (!arg.empty()) interpOut.push_back(arg);
    return true;
}

// Join an argv vector into a single Windows command line per CommandLineToArgvW rules.
std::string buildCommandLine(const std::vector<std::string>& argv) {
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) out += ' ';
        const std::string& a = argv[i];
        bool needQuote = a.empty() || a.find_first_of(" \t\"") != std::string::npos;
        if (!needQuote) { out += a; continue; }
        out += '"';
        size_t backslashes = 0;
        for (char c : a) {
            if (c == '\\') { backslashes++; out += c; continue; }
            if (c == '"') { out.append(backslashes + 1, '\\'); backslashes = 0; }
            else backslashes = 0;
            out += c;
        }
        out.append(backslashes, '\\');
        out += '"';
    }
    return out;
}

// Prepare final executable path + argv (handles PATHEXT, .bat/.cmd, and `#!` scripts).
static std::string toWinBackslashes(std::string s) {
    for (char& c : s) if (c == '/') c = '\\';
    return s;
}

bool prepareLaunchArgv(const std::vector<std::string>& argv,
                       std::vector<std::string>& outArgv,
                       int& errOut) {
    outArgv.clear();
    if (argv.empty() || argv[0].empty()) { errOut = EINVAL; return false; }
    std::string resolved = platform::resolveExecutable(argv[0]);
    if (resolved.empty()) { errOut = ENOENT; return false; }
    resolved = toWinBackslashes(resolved);

    if (isBatchFile(resolved)) {
        const char* comspec = getenv("COMSPEC");
        outArgv.push_back(toWinBackslashes((comspec && *comspec) ? comspec : "cmd.exe"));
        outArgv.push_back("/d");
        outArgv.push_back("/c");
        outArgv.push_back(resolved);
        for (size_t i = 1; i < argv.size(); i++) outArgv.push_back(argv[i]);
        return true;
    }

    if (isPowerShellFile(resolved)) {
        std::string psExe = platform::resolveExecutable("pwsh");
        if (psExe.empty()) psExe = platform::resolveExecutable("powershell");
        if (psExe.empty()) { errOut = ENOENT; return false; }
        outArgv.push_back(toWinBackslashes(psExe));
        outArgv.push_back("-NoProfile");
        outArgv.push_back("-ExecutionPolicy");
        outArgv.push_back("Bypass");
        outArgv.push_back("-File");
        outArgv.push_back(resolved);
        for (size_t i = 1; i < argv.size(); i++) outArgv.push_back(argv[i]);
        return true;
    }

    if (!hasExecutableExt(resolved)) {
        std::vector<std::string> interp;
        if (readShebang(resolved, interp) && !interp.empty()) {
            std::string interpExe = platform::resolveExecutable(interp[0]);
            if (interpExe.empty()) { errOut = ENOENT; return false; }
            outArgv.push_back(toWinBackslashes(interpExe));
            for (size_t i = 1; i < interp.size(); i++) outArgv.push_back(interp[i]);
            outArgv.push_back(resolved);
            for (size_t i = 1; i < argv.size(); i++) outArgv.push_back(argv[i]);
            return true;
        }
    }

    outArgv.push_back(resolved);
    for (size_t i = 1; i < argv.size(); i++) outArgv.push_back(argv[i]);
    return true;
}

int winErrToErrno(DWORD e) {
    switch (e) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_BAD_NETPATH:
            return ENOENT;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
            return EACCES;
        case ERROR_BAD_EXE_FORMAT:
        case ERROR_EXE_MACHINE_TYPE_MISMATCH:
            return ENOEXEC;
        default:
            return EIO;
    }
}

// ------------------------------------------------------------ POSIX fnmatch()
bool matchCharClass(const std::string& cls, unsigned char ch) {
    if (cls == "alnum")  return std::isalnum(ch) != 0;
    if (cls == "alpha")  return std::isalpha(ch) != 0;
    if (cls == "blank")  return ch == ' ' || ch == '\t';
    if (cls == "cntrl")  return std::iscntrl(ch) != 0;
    if (cls == "digit")  return std::isdigit(ch) != 0;
    if (cls == "graph")  return std::isgraph(ch) != 0;
    if (cls == "lower")  return std::islower(ch) != 0;
    if (cls == "print")  return std::isprint(ch) != 0;
    if (cls == "punct")  return std::ispunct(ch) != 0;
    if (cls == "space")  return std::isspace(ch) != 0;
    if (cls == "upper")  return std::isupper(ch) != 0;
    if (cls == "xdigit") return std::isxdigit(ch) != 0;
    return false;
}

bool fnmatchImpl(const char* pat, const char* str, int flags, bool atStart) {
    bool noEsc   = (flags & FNM_NOESCAPE) != 0;
    bool pathNm  = (flags & FNM_PATHNAME) != 0;
    bool period  = (flags & FNM_PERIOD) != 0;
    bool fold    = (flags & FNM_CASEFOLD) != 0;

    auto eq = [&](unsigned char a, unsigned char b) {
        if (fold) return std::tolower(a) == std::tolower(b);
        return a == b;
    };
    auto isSlash = [](char c) { return c == '/' || c == '\\'; };

    const char* p = pat;
    const char* s = str;
    while (*p) {
        char pc = *p;
        if (pc == '*') {
            while (*p == '*') p++;
            if (period && *s == '.' && (atStart || (pathNm && s > str && isSlash(s[-1]))))
                return false;
            if (!*p) {
                if (pathNm) {
                    for (const char* q = s; *q; q++) if (isSlash(*q)) return false;
                }
                return true;
            }
            for (const char* q = s; ; q++) {
                if (fnmatchImpl(p, q, flags, false)) return true;
                if (!*q || (pathNm && isSlash(*q))) break;
            }
            return false;
        }
        if (!*s) return false;
        if (pc == '?') {
            if (pathNm && isSlash(*s)) return false;
            if (period && *s == '.' && (atStart || (pathNm && s > str && isSlash(s[-1]))))
                return false;
            p++; s++; atStart = false;
            continue;
        }
        if (pc == '[') {
            if (pathNm && isSlash(*s)) return false;
            if (period && *s == '.' && (atStart || (pathNm && s > str && isSlash(s[-1]))))
                return false;
            const char* q = p + 1;
            bool neg = false;
            if (*q == '!' || *q == '^') { neg = true; q++; }
            bool matched = false;
            unsigned char sc = (unsigned char)*s;
            unsigned char scCmp = fold ? (unsigned char)std::tolower(sc) : sc;
            bool first = true;
            while (*q && (first || *q != ']')) {
                first = false;
                if (*q == '[' && q[1] == ':') {
                    const char* endc = std::strstr(q + 2, ":]");
                    if (endc) {
                        std::string cname(q + 2, (size_t)(endc - (q + 2)));
                        if (matchCharClass(cname, sc)) matched = true;
                        q = endc + 2;
                        continue;
                    }
                }
                unsigned char lo = (unsigned char)*q++;
                if (!noEsc && lo == '\\' && *q) lo = (unsigned char)*q++;
                unsigned char loCmp = fold ? (unsigned char)std::tolower(lo) : lo;
                if (*q == '-' && q[1] && q[1] != ']') {
                    q++;
                    unsigned char hi = (unsigned char)*q++;
                    if (!noEsc && hi == '\\' && *q) hi = (unsigned char)*q++;
                    unsigned char hiCmp = fold ? (unsigned char)std::tolower(hi) : hi;
                    if (loCmp <= scCmp && scCmp <= hiCmp) matched = true;
                } else {
                    if (loCmp == scCmp) matched = true;
                }
            }
            if (*q != ']') {
                // Unclosed '[' -> literal '['
                if (!eq('[', sc)) return false;
                p++; s++; atStart = false;
                continue;
            }
            if (neg) matched = !matched;
            if (!matched) return false;
            p = q + 1; s++; atStart = false;
            continue;
        }
        if (!noEsc && pc == '\\' && p[1]) {
            p++;
            pc = *p;
        }
        if (pathNm && isSlash(pc) && isSlash(*s)) {
            p++; s++; atStart = false;
            continue;
        }
        if (!eq((unsigned char)pc, (unsigned char)*s)) return false;
        p++; s++; atStart = false;
    }
    return *s == '\0';
}

bool hasGlobMeta(const std::string& seg) {
    for (size_t i = 0; i < seg.size(); i++) {
        if (seg[i] == '\\' && i + 1 < seg.size()) { i++; continue; }
        if (seg[i] == '*' || seg[i] == '?' || seg[i] == '[') return true;
    }
    return false;
}

std::string unescapeGlobLit(const std::string& seg) {
    std::string out;
    for (size_t i = 0; i < seg.size(); i++) {
        if (seg[i] == '\\' && i + 1 < seg.size()) out += seg[++i];
        else out += seg[i];
    }
    return out;
}

void globRecurse(const std::string& curDir,
                 const std::string& displayPrefix,
                 const std::vector<std::string>& segs,
                 size_t idx,
                 int flags,
                 std::vector<std::string>& matches) {
    if (idx >= segs.size()) {
        std::string res = displayPrefix;
        if ((flags & GLOB_MARK) != 0 && !res.empty() && res.back() != '/' && res.back() != '\\') {
            DWORD attrs = GetFileAttributesA(res.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) res += '/';
        }
        matches.push_back(std::move(res));
        return;
    }
    const std::string& seg = segs[idx];
    if (!hasGlobMeta(seg)) {
        std::string lit = unescapeGlobLit(seg);
        std::string nextDisp = displayPrefix.empty() ? lit
                             : (displayPrefix.back() == '/' || displayPrefix.back() == '\\'
                                ? displayPrefix + lit : displayPrefix + "/" + lit);
        std::string nextDisk = curDir.empty() ? lit
                             : (curDir.back() == '/' || curDir.back() == '\\'
                                ? curDir + lit : curDir + "/" + lit);
        if (idx + 1 == segs.size()) {
            if (GetFileAttributesA(nextDisk.c_str()) != INVALID_FILE_ATTRIBUTES) {
                globRecurse(nextDisk, nextDisp, segs, idx + 1, flags, matches);
            }
        } else {
            DWORD attrs = GetFileAttributesA(nextDisk.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                globRecurse(nextDisk, nextDisp, segs, idx + 1, flags, matches);
            }
        }
        return;
    }

    std::string dirToScan = curDir.empty() ? "." : curDir;
    DIR* d = opendir(dirToScan.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (struct dirent* e = readdir(d)) {
        std::string nm = e->d_name;
        if (nm == "." || nm == "..") continue;
        if (ark_fnmatch(seg.c_str(), nm.c_str(), FNM_PERIOD) == 0) {
            names.push_back(nm);
        }
    }
    closedir(d);
    if ((flags & GLOB_NOSORT) == 0) std::sort(names.begin(), names.end());
    for (const auto& nm : names) {
        std::string nextDisp = displayPrefix.empty() ? nm
                             : (displayPrefix.back() == '/' || displayPrefix.back() == '\\'
                                ? displayPrefix + nm : displayPrefix + "/" + nm);
        std::string nextDisk = curDir.empty() ? nm
                             : (curDir.back() == '/' || curDir.back() == '\\'
                                ? curDir + nm : curDir + "/" + nm);
        if (idx + 1 < segs.size()) {
            DWORD attrs = GetFileAttributesA(nextDisk.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) continue;
        }
        globRecurse(nextDisk, nextDisp, segs, idx + 1, flags, matches);
    }
}

} // namespace

// ============================================================================
//  POSIX compatibility implementations (win_compat.h)
// ============================================================================

int ark_setenv(const char* name, const char* value, int overwrite) {
    if (!name || !*name || std::strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!overwrite && getenv(name) != nullptr) return 0;
    const char* v = value ? value : "";
    SetEnvironmentVariableA(name, v);
    return _putenv_s(name, v) == 0 ? 0 : -1;
}

int ark_unsetenv(const char* name) {
    if (!name || !*name || std::strchr(name, '=')) { errno = EINVAL; return -1; }
    SetEnvironmentVariableA(name, nullptr);
    return _putenv_s(name, "") == 0 ? 0 : -1;
}

struct tm* ark_localtime_r(const time_t* t, struct tm* out) {
    if (!t || !out) return nullptr;
    return localtime_s(out, t) == 0 ? out : nullptr;
}

char* ark_realpath(const char* path, char* resolved) {
    if (!path) { errno = EINVAL; return nullptr; }
    char tmp[PATH_MAX];
    if (!_fullpath(tmp, path, sizeof(tmp))) { errno = ENOENT; return nullptr; }
    if (GetFileAttributesA(tmp) == INVALID_FILE_ATTRIBUTES) { errno = ENOENT; return nullptr; }
    for (char* p = tmp; *p; ++p) if (*p == '\\') *p = '/';
    if (resolved) {
        std::strncpy(resolved, tmp, PATH_MAX - 1);
        resolved[PATH_MAX - 1] = '\0';
        return resolved;
    }
    return _strdup(tmp);
}

bool ark_win_is_symlink(const char* path) {
    if (!path || !*path) return false;
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool ark_win_is_executable(const char* path) {
    if (!path || !*path) return false;
    return platform::isExecutablePath(path);
}

int ark_lstat(const char* path, struct stat* st) {
    int rc = ::stat(path, st);
    if (rc == 0 && st && ark_win_is_symlink(path)) {
        st->st_mode = (st->st_mode & ~S_IFMT) | S_IFLNK;
    }
    return rc;
}

ssize_t ark_readlink(const char* path, char* buf, size_t bufsize) {
    if (!path || !buf || bufsize == 0) { errno = EINVAL; return -1; }
    if (!ark_win_is_symlink(path)) { errno = EINVAL; return -1; }
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) { errno = ENOENT; return -1; }
    char tmp[PATH_MAX];
    DWORD n = GetFinalPathNameByHandleA(h, tmp, sizeof(tmp) - 1, FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (n == 0 || n >= sizeof(tmp)) { errno = EIO; return -1; }
    tmp[n] = '\0';
    const char* src = tmp;
    if (std::strncmp(src, "\\\\?\\", 4) == 0) src += 4;
    size_t len = std::strlen(src);
    if (len > bufsize) len = bufsize;
    std::memcpy(buf, src, len);
    return (ssize_t)len;
}

int ark_mkstemp(char* tmpl) {
    return ark_mkstemps(tmpl, 0);
}

int ark_mkstemps(char* tmpl, int suffixlen) {
    if (!tmpl || suffixlen < 0) { errno = EINVAL; return -1; }
    size_t len = std::strlen(tmpl);
    if (len < (size_t)suffixlen + 6 || std::strncmp(tmpl + len - (size_t)suffixlen - 6, "XXXXXX", 6) != 0) {
        errno = EINVAL;
        return -1;
    }
    size_t xPos = len - (size_t)suffixlen - 6;
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dist(0, sizeof(kChars) - 2);
    for (int attempt = 0; attempt < 128; attempt++) {
        for (size_t k = 0; k < 6; k++) tmpl[xPos + k] = kChars[dist(gen)];
        int fd = -1;
        errno_t err = _sopen_s(&fd, tmpl, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT, _SH_DENYNO, _S_IREAD | _S_IWRITE);
        if (err == 0 && fd >= 0) return fd;
    }
    errno = EEXIST;
    return -1;
}

int ark_mkstemp_anon(char* tmpl) {
    if (!tmpl) { errno = EINVAL; return -1; }
    size_t len = std::strlen(tmpl);
    if (len < 6 || std::strcmp(tmpl + len - 6, "XXXXXX") != 0) { errno = EINVAL; return -1; }
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dist(0, sizeof(kChars) - 2);
    for (int attempt = 0; attempt < 128; attempt++) {
        for (size_t k = 0; k < 6; k++) tmpl[len - 6 + k] = kChars[dist(gen)];
        int fd = -1;
        errno_t err = _sopen_s(&fd, tmpl, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_TEMPORARY | _O_NOINHERIT,
                               _SH_DENYNO, _S_IREAD | _S_IWRITE);
        if (err == 0 && fd >= 0) return fd;
    }
    errno = EEXIST;
    return -1;
}

int ark_pipe(int fds[2]) {
    return _pipe(fds, 65536, _O_BINARY | _O_NOINHERIT);
}

int ark_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int rc = 0;
    if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
        int minFd = va_arg(ap, int);
        std::vector<int> held;
        int dupFd = -1;
        for (;;) {
            int d = _dup(fd);
            if (d < 0) { rc = -1; break; }
            if (d >= minFd) { dupFd = d; break; }
            held.push_back(d);
            if (held.size() > 256) { dupFd = d; break; }
        }
        for (int h : held) _close(h);
        if (dupFd >= 0) {
            HANDLE h = (HANDLE)_get_osfhandle(dupFd);
            if (h != INVALID_HANDLE_VALUE) SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
        }
        rc = dupFd;
    } else if (cmd == F_SETFD) {
        int flags = va_arg(ap, int);
        HANDLE h = (HANDLE)_get_osfhandle(fd);
        if (h != INVALID_HANDLE_VALUE) {
            SetHandleInformation(h, HANDLE_FLAG_INHERIT, (flags & FD_CLOEXEC) ? 0 : HANDLE_FLAG_INHERIT);
        }
    } else if (cmd == F_GETFD || cmd == F_GETFL || cmd == F_SETFL) {
        rc = 0;
    }
    va_end(ap);
    return rc;
}

int ark_poll(struct ark_pollfd* fds, unsigned long nfds, int timeoutMs) {
    if (!fds || nfds == 0) {
        if (timeoutMs > 0) Sleep((DWORD)timeoutMs);
        return 0;
    }
    auto start = std::chrono::steady_clock::now();
    for (;;) {
        int ready = 0;
        for (unsigned long i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            HANDLE h = (HANDLE)_get_osfhandle(fds[i].fd);
            if (h == INVALID_HANDLE_VALUE) {
                fds[i].revents = POLLNVAL;
                ready++;
                continue;
            }
            DWORD ftype = GetFileType(h);
            if (ftype == FILE_TYPE_PIPE) {
                DWORD avail = 0;
                if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
                    DWORD err = GetLastError();
                    if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                        fds[i].revents = POLLHUP;
                        ready++;
                    }
                } else if (avail > 0 && (fds[i].events & POLLIN)) {
                    fds[i].revents = POLLIN;
                    ready++;
                }
            } else if (ftype == FILE_TYPE_CHAR) {
                DWORD mode = 0;
                if (GetConsoleMode(h, &mode)) {
                    DWORD nEv = 0;
                    if (GetNumberOfConsoleInputEvents(h, &nEv) && nEv > 0) {
                        std::vector<INPUT_RECORD> recs(std::min<DWORD>(nEv, 32));
                        DWORD got = 0;
                        if (PeekConsoleInputW(h, recs.data(), (DWORD)recs.size(), &got)) {
                            for (DWORD k = 0; k < got; k++) {
                                if (recs[k].EventType == KEY_EVENT && recs[k].Event.KeyEvent.bKeyDown) {
                                    fds[i].revents = POLLIN;
                                    ready++;
                                    break;
                                }
                            }
                        }
                    }
                } else if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0 && (fds[i].events & POLLIN)) {
                    fds[i].revents = POLLIN;
                    ready++;
                }
            } else if (ftype == FILE_TYPE_DISK) {
                if (fds[i].events & POLLIN) { fds[i].revents = POLLIN; ready++; }
            }
        }
        if (ready > 0 || timeoutMs == 0) return ready;
        if (timeoutMs > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start).count();
            if (elapsed >= timeoutMs) return 0;
        }
        Sleep(5);
    }
}

unsigned ark_geteuid() {
    static int cached = -1;
    if (cached >= 0) return (unsigned)cached;
    BOOL isAdmin = FALSE;
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID adminGroup = nullptr;
    if (AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminGroup)) {
        CheckTokenMembership(nullptr, adminGroup, &isAdmin);
        FreeSid(adminGroup);
    }
    cached = isAdmin ? 0 : 1000;
    return (unsigned)cached;
}
unsigned ark_getuid() { return ark_geteuid(); }
unsigned ark_getgid() { return ark_geteuid(); }

pid_t ark_getppid() {
    DWORD self = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32 pe{};
    pe.dwSize = sizeof(pe);
    pid_t ppid = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (pe.th32ProcessID == self) { ppid = (pid_t)pe.th32ParentProcessID; break; }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return ppid;
}

pid_t ark_getpgrp() { return (pid_t)GetCurrentProcessId(); }
int   ark_setpgid(pid_t, pid_t) { return 0; }
pid_t ark_tcgetpgrp(int) { return (pid_t)GetCurrentProcessId(); }
int   ark_tcsetpgrp(int, pid_t) { return 0; }

int ark_gethostname(char* name, size_t len) {
    if (!name || len == 0) { errno = EINVAL; return -1; }
    DWORD sz = (DWORD)len;
    if (!GetComputerNameA(name, &sz)) {
        std::strncpy(name, "windows", len - 1);
        name[len - 1] = '\0';
    }
    return 0;
}

int ark_kill(pid_t pid, int sig) {
    if (pid < 0) pid = -pid;
    if (pid <= 0) { errno = ESRCH; return -1; }
    HANDLE h = peekProcessHandle(pid);
    bool owned = false;
    if (!h) {
        DWORD access = (sig == 0) ? PROCESS_QUERY_LIMITED_INFORMATION : (PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION);
        h = OpenProcess(access, FALSE, (DWORD)pid);
        if (!h) { errno = ESRCH; return -1; }
        owned = true;
    }
    DWORD code = 0;
    BOOL alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    if (sig == 0) {
        if (owned) CloseHandle(h);
        if (!alive) { errno = ESRCH; return -1; }
        return 0;
    }
    int rc = 0;
    if (sig == SIGINT) {
        if (!GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, (DWORD)pid)) {
            if (!TerminateProcess(h, 130)) { errno = EPERM; rc = -1; }
        }
    } else if (sig == SIGTERM || sig == SIGKILL || sig == SIGHUP || sig == SIGQUIT) {
        UINT exitCode = (sig == SIGKILL) ? 137 : 128 + sig;
        if (!TerminateProcess(h, exitCode)) { errno = EPERM; rc = -1; }
    }
    if (owned) CloseHandle(h);
    return rc;
}

pid_t ark_waitpid(pid_t pid, int* status, int options) {
    DWORD waitMs = (options & WNOHANG) ? 0 : INFINITE;
    if (pid == -1 || pid == 0) {
        std::vector<std::pair<pid_t, HANDLE>> snap;
        {
            std::lock_guard<std::mutex> lk(g_procMutex);
            for (const auto& kv : g_procHandles) snap.push_back(kv);
        }
        if (snap.empty()) { errno = ECHILD; return -1; }
        std::vector<HANDLE> handles;
        handles.reserve(snap.size());
        for (const auto& kv : snap) handles.push_back(kv.second);
        DWORD cnt = (DWORD)std::min<size_t>(handles.size(), MAXIMUM_WAIT_OBJECTS);
        DWORD res = WaitForMultipleObjects(cnt, handles.data(), FALSE, waitMs);
        if (res == WAIT_TIMEOUT) return 0;
        if (res >= WAIT_OBJECT_0 && res < WAIT_OBJECT_0 + cnt) {
            size_t idx = (size_t)(res - WAIT_OBJECT_0);
            pid_t donePid = snap[idx].first;
            HANDLE h = takeProcessHandle(donePid);
            DWORD code = 0;
            if (h) { GetExitCodeProcess(h, &code); CloseHandle(h); }
            if (status) *status = ((int)(code & 0xff)) << 8;
            return donePid;
        }
        errno = ECHILD;
        return -1;
    }

    HANDLE h = peekProcessHandle(pid);
    bool fromMap = (h != nullptr);
    if (!h) {
        h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, (DWORD)pid);
        if (!h) h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
        if (!h) { errno = ECHILD; return -1; }
    }
    if (options & WNOHANG) {
        DWORD res = WaitForSingleObject(h, 0);
        if (res == WAIT_TIMEOUT) {
            if (!fromMap) CloseHandle(h);
            return 0;
        }
        if (res == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(h, &code);
            if (fromMap) takeProcessHandle(pid);
            CloseHandle(h);
            if (status) *status = ((int)(code & 0xff)) << 8;
            return pid;
        }
        if (!fromMap) CloseHandle(h);
        errno = ECHILD;
        return -1;
    }

    int baseCtrlC = g_ctrlCCount.load(std::memory_order_relaxed);
    bool sawCtrlC = false;
    auto firstCtrlC = std::chrono::steady_clock::now();
    for (;;) {
        DWORD res = WaitForSingleObject(h, 50);
        if (res == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(h, &code);
            if (fromMap) takeProcessHandle(pid);
            CloseHandle(h);
            if (status) {
                if (sawCtrlC && (code == 0xC000013A || code == 130))
                    *status = (SIGINT & 0x7f);
                else
                    *status = ((int)(code & 0xff)) << 8;
            }
            return pid;
        }
        if (res != WAIT_TIMEOUT) {
            if (!fromMap) CloseHandle(h);
            errno = ECHILD;
            return -1;
        }
        int curCtrlC = g_ctrlCCount.load(std::memory_order_relaxed);
        if (curCtrlC > baseCtrlC) {
            if (!sawCtrlC) {
                sawCtrlC = true;
                firstCtrlC = std::chrono::steady_clock::now();
            }
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - firstCtrlC).count();
            // Give the child a brief grace window after the first Ctrl-C to exit
            // cleanly on its own CTRL_C_EVENT; force-kill the whole process tree
            // after 250ms or immediately on a second Ctrl-C press.
            if (curCtrlC >= baseCtrlC + 2 || elapsed >= 250) {
                terminateProcessTree((DWORD)pid, h, 130);
                WaitForSingleObject(h, 500);
                if (fromMap) takeProcessHandle(pid);
                CloseHandle(h);
                if (status) *status = (SIGINT & 0x7f);
                return pid;
            }
        }
    }
}

int ark_usleep(unsigned usec) {
    DWORD ms = (usec + 999) / 1000;
    if (ms == 0 && usec > 0) ms = 1;
    Sleep(ms);
    return 0;
}

unsigned ark_sleep(unsigned sec) {
    Sleep(sec * 1000);
    return 0;
}

int ark_fnmatch(const char* pattern, const char* string, int flags) {
    if (!pattern || !string) return FNM_NOMATCH;
    return fnmatchImpl(pattern, string, flags, true) ? 0 : FNM_NOMATCH;
}

int ark_glob(const char* pattern, int flags, int (*/*errfunc*/)(const char*, int), glob_t* pglob) {
    if (!pattern || !pglob) return GLOB_NOMATCH;
    pglob->gl_pathc = 0;
    pglob->gl_pathv = nullptr;
    pglob->gl_offs = 0;

    std::string pat(pattern);
    if ((flags & GLOB_TILDE) && !pat.empty() && pat[0] == '~' &&
        (pat.size() == 1 || pat[1] == '/' || pat[1] == '\\')) {
        const char* home = getenv("HOME");
        if (!home || !*home) home = getenv("USERPROFILE");
        if (home && *home) pat = std::string(home) + pat.substr(1);
    }

    std::string rootDir;
    std::string dispRoot;
    size_t pos = 0;
    if (pat.size() >= 2 && std::isalpha((unsigned char)pat[0]) && pat[1] == ':') {
        if (pat.size() >= 3 && (pat[2] == '/' || pat[2] == '\\')) {
            rootDir = pat.substr(0, 3);
            dispRoot = pat.substr(0, 3);
            pos = 3;
        } else {
            rootDir = pat.substr(0, 2);
            dispRoot = pat.substr(0, 2);
            pos = 2;
        }
    } else if (!pat.empty() && (pat[0] == '/' || pat[0] == '\\')) {
        rootDir = "/";
        dispRoot = "/";
        pos = 1;
    }

    std::vector<std::string> segs;
    while (pos < pat.size()) {
        while (pos < pat.size() && (pat[pos] == '/' || pat[pos] == '\\')) pos++;
        if (pos >= pat.size()) break;
        size_t start = pos;
        while (pos < pat.size() && pat[pos] != '/' && pat[pos] != '\\') pos++;
        segs.push_back(pat.substr(start, pos - start));
    }

    std::vector<std::string> matches;
    if (!segs.empty()) globRecurse(rootDir, dispRoot, segs, 0, flags, matches);

    if (matches.empty()) {
        if (flags & GLOB_NOCHECK) matches.push_back(pattern);
        else return GLOB_NOMATCH;
    }

    char** arr = (char**)std::calloc(matches.size() + 1, sizeof(char*));
    if (!arr) return GLOB_NOMATCH;
    for (size_t i = 0; i < matches.size(); i++) arr[i] = _strdup(matches[i].c_str());
    arr[matches.size()] = nullptr;
    pglob->gl_pathc = matches.size();
    pglob->gl_pathv = arr;
    return 0;
}

void ark_globfree(glob_t* pglob) {
    if (!pglob || !pglob->gl_pathv) return;
    for (size_t i = 0; i < pglob->gl_pathc; i++) std::free(pglob->gl_pathv[i]);
    std::free(pglob->gl_pathv);
    pglob->gl_pathv = nullptr;
    pglob->gl_pathc = 0;
}

// ============================================================================
//  platform:: Windows backend
// ============================================================================

namespace platform {

void initTerminal() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    // Enable ANSI/VT escape sequences on stdout & stderr for Windows Terminal / ConHost.
    for (DWORD stdId : {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE}) {
        HANDLE h = GetStdHandle(stdId);
        DWORD mode = 0;
        if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) {
            SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }

    // Ensure HOME is populated from Windows USERPROFILE / HOMEDRIVE+HOMEPATH.
    const char* home = getenv("HOME");
    if (!home || !*home) {
        const char* up = getenv("USERPROFILE");
        std::string hval;
        if (up && *up) {
            hval = up;
        } else {
            const char* hd = getenv("HOMEDRIVE");
            const char* hp = getenv("HOMEPATH");
            if (hd && hp) hval = std::string(hd) + hp;
        }
        if (!hval.empty()) {
            for (char& c : hval) if (c == '\\') c = '/';
            ark_setenv("HOME", hval.c_str(), 1);
        }
    }
    if (!getenv("USER")) {
        const char* un = getenv("USERNAME");
        if (un && *un) ark_setenv("USER", un, 1);
    }
    if (!getenv("TERM")) {
        ark_setenv("TERM", "xterm-256color", 1);
    }
    if (!getenv("SHELL") || !*getenv("SHELL")) {
        std::string self = currentExecutablePath();
        if (!self.empty()) ark_setenv("SHELL", self.c_str(), 1);
    }

    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (hIn && hIn != INVALID_HANDLE_VALUE) {
        DWORD inMode = 0;
        if (GetConsoleMode(hIn, &inMode)) {
            inMode |= ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
            SetConsoleMode(hIn, inMode);
        }
    }
    SetConsoleCtrlHandler(arkConsoleCtrlHandler, TRUE);
}

char pathListSep() { return ';'; }

bool isPathSep(char c) { return c == '/' || c == '\\'; }

bool isPathAbsolute(const std::string& path) {
    if (path.empty()) return false;
    if (path[0] == '/' || path[0] == '\\') return true;
    return path.size() >= 2 && std::isalpha((unsigned char)path[0]) && path[1] == ':';
}

std::string tempDir() {
    char buf[PATH_MAX];
    DWORD n = GetTempPathA(sizeof(buf), buf);
    if (n > 0 && n < sizeof(buf)) {
        std::string s(buf, n);
        for (char& c : s) if (c == '\\') c = '/';
        while (s.size() > 3 && s.back() == '/') s.pop_back();
        return s;
    }
    const char* t = getenv("TEMP");
    if (!t || !*t) t = getenv("TMP");
    return (t && *t) ? std::string(t) : ".";
}

std::string nullDevice() { return "NUL"; }

std::string currentExecutablePath() {
    char buf[PATH_MAX];
    DWORD n = GetModuleFileNameA(nullptr, buf, sizeof(buf) - 1);
    if (n == 0 || n >= sizeof(buf)) return "";
    buf[n] = '\0';
    for (DWORD i = 0; i < n; i++) if (buf[i] == '\\') buf[i] = '/';
    return std::string(buf, n);
}

static bool couldBeShebangScript(const std::string& path) {
    size_t sep = path.find_last_of("/\\");
    size_t start = (sep == std::string::npos) ? 0 : sep + 1;
    size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot <= start) return true; // extensionless file
    std::string ext = toLowerAscii(path.substr(dot));
    return ext == ".sh" || ext == ".bash" || ext == ".zsh" || ext == ".fish" ||
           ext == ".py" || ext == ".pl" || ext == ".rb" || ext == ".awk";
}

bool isExecutablePath(const std::string& path) {
    if (path.empty()) return false;
    DWORD attrs = GetFileAttributesA(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
    if (hasExecutableExt(path)) return true;
    // Only inspect extensionless / script files for `#!` so PATH scans never
    // open thousands of .dll / .mui / .sys / .lib files in System32 or VS dirs.
    if (!couldBeShebangScript(path)) return false;
    std::ifstream in(path, std::ios::binary);
    char hdr[2] = {0, 0};
    if (in.is_open() && in.read(hdr, 2) && hdr[0] == '#' && hdr[1] == '!') return true;
    return false;
}

static std::string probeWithPathExt(const std::string& candidate) {
    if (isExecutablePath(candidate)) return candidate;
    static const char* kDefaultExts[] = {".exe", ".cmd", ".bat", ".com", ".ps1"};
    const char* pathext = getenv("PATHEXT");
    if (pathext && *pathext) {
        std::string pe(pathext);
        size_t p = 0;
        while (p <= pe.size()) {
            size_t e = pe.find(';', p);
            if (e == std::string::npos) e = pe.size();
            std::string ext = pe.substr(p, e - p);
            if (!ext.empty()) {
                std::string full = candidate + ext;
                DWORD attrs = GetFileAttributesA(full.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
                    return full;
            }
            if (e == pe.size()) break;
            p = e + 1;
        }
    } else {
        for (const char* ext : kDefaultExts) {
            std::string full = candidate + ext;
            DWORD attrs = GetFileAttributesA(full.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
                return full;
        }
    }
    return "";
}

std::string resolveExecutable(const std::string& cmd) {
    if (cmd.empty()) return "";
    if (cmd.find('/') != std::string::npos || cmd.find('\\') != std::string::npos ||
        (cmd.size() >= 2 && cmd[1] == ':')) {
        return probeWithPathExt(cmd);
    }
    const char* pathEnv = getenv("PATH");
    if (!pathEnv) return "";
    std::string p(pathEnv);
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find(';', start);
        if (end == std::string::npos) end = p.size();
        std::string dir = (end == start) ? "." : p.substr(start, end - start);
        while (dir.size() > 3 && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
        std::string cand = dir + "\\" + cmd;
        std::string hit = probeWithPathExt(cand);
        if (!hit.empty()) return hit;
        if (end == p.size()) break;
        start = end + 1;
    }
    return "";
}

// ------------------------------------------------------------------ terminal
bool terminalSize(int& rows, int& cols) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (h == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(h, &info)) return false;
    cols = info.srWindow.Right - info.srWindow.Left + 1;
    rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    return rows > 0 && cols > 0;
}

int terminalWidth(int fallback) {
    int r = 0, c = 0;
    return terminalSize(r, c) ? c : fallback;
}

bool isTerminalFd(int fd) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    return GetConsoleMode(h, &mode) != 0;
}

void restoreTerminal() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
    HANDLE hIn  = GetStdHandle(STD_INPUT_HANDLE);

    for (HANDLE h : {hOut, hErr}) {
        DWORD mode = 0;
        if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) {
            SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(hOut, &mode)) {
            CONSOLE_CURSOR_INFO ci{};
            if (!GetConsoleCursorInfo(hOut, &ci) || ci.dwSize == 0) ci.dwSize = 25;
            ci.bVisible = TRUE;
            SetConsoleCursorInfo(hOut, &ci);
            // Re-show cursor (DECTCEM ?25h), drop ConPTY/child win32-input-mode
            // (?9001l), focus events (?1004l), bracketed paste (?2004l), and clear
            // any stuck Windows Terminal taskbar progress indicator (OSC 9;4;0).
            static const char kRestoreVt[] = "\x1b[?25h\x1b[?9001l\x1b[?1004l\x1b[?2004l\x1b]9;4;0\x07";
            DWORD written = 0;
            WriteConsoleA(hOut, kRestoreVt, (DWORD)(sizeof(kRestoreVt) - 1), &written, nullptr);
        }
    }
    if (hIn && hIn != INVALID_HANDLE_VALUE) {
        DWORD inMode = 0;
        if (GetConsoleMode(hIn, &inMode)) {
            // Ensure mouse/quick-edit and basic console input aren't left wedged
            // after an installer/package manager (e.g. winget) exits.
            DWORD cleanIn = inMode;
            cleanIn &= ~(ENABLE_MOUSE_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT);
            cleanIn |= ENABLE_EXTENDED_FLAGS | ENABLE_QUICK_EDIT_MODE |
                       ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
            SetConsoleMode(hIn, cleanIn);
        }
    }
}

int ctrlCCount() {
    return g_ctrlCCount.load(std::memory_order_relaxed);
}

// ------------------------------------------------------------------ raw mode
struct SavedMode { HANDLE in, out; DWORD inMode, outMode; };

void* enterRawMode() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD inMode = 0, outMode = 0;
    if (!GetConsoleMode(in, &inMode) || !GetConsoleMode(out, &outMode)) return nullptr;

    DWORD rawIn = inMode;
    rawIn &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT |
               ENABLE_QUICK_EDIT_MODE);
    rawIn |= ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT |
             ENABLE_MOUSE_INPUT | ENABLE_EXTENDED_FLAGS;

    DWORD rawOut = outMode;
    rawOut |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;

    if (!SetConsoleMode(in, rawIn) || !SetConsoleMode(out, rawOut)) return nullptr;
    CONSOLE_CURSOR_INFO ci{};
    if (GetConsoleCursorInfo(out, &ci) && !ci.bVisible) {
        if (ci.dwSize == 0) ci.dwSize = 25;
        ci.bVisible = TRUE;
        SetConsoleCursorInfo(out, &ci);
    }
    // Ensure Windows Terminal / ConPTY stays out of win32-input-mode (?9001h)
    // and focus-event reporting (?1004h) while ark's VT line editor is active,
    // and keep the cursor visible (?25h).
    static const char kResetModes[] = "\x1b[?25h\x1b[?9001l\x1b[?1004l";
    DWORD written = 0;
    WriteConsoleA(out, kResetModes, (DWORD)(sizeof(kResetModes) - 1), &written, nullptr);
    return new SavedMode{ in, out, inMode, outMode };
}

void leaveRawMode(void* saved) {
    if (!saved) return;
    SavedMode* s = static_cast<SavedMode*>(saved);
    SetConsoleMode(s->in, s->inMode);
    // Always preserve ENABLE_VIRTUAL_TERMINAL_PROCESSING so a child that cleared
    // VT output before RawMode ran cannot leave ark's chrome rendering broken.
    SetConsoleMode(s->out, s->outMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    delete s;
}

// ------------------------------------------------- spawn an external program
static HANDLE dupInheritable(HANDLE src) {
    if (!src || src == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE out = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &out,
                         0, TRUE, DUPLICATE_SAME_ACCESS)) {
        return INVALID_HANDLE_VALUE;
    }
    return out;
}

pid_t spawnAsync(const std::vector<std::string>& argv,
                 const std::vector<SpawnRedirect>& redirs,
                 int& errOut) {
    errOut = 0;
    std::vector<std::string> launchArgv;
    if (!prepareLaunchArgv(argv, launchArgv, errOut)) return -1;

    HANDLE rawIn  = (HANDLE)_get_osfhandle(STDIN_FILENO);
    HANDLE rawOut = (HANDLE)_get_osfhandle(STDOUT_FILENO);
    HANDLE rawErr = (HANDLE)_get_osfhandle(STDERR_FILENO);
    if (rawIn == INVALID_HANDLE_VALUE)  rawIn  = GetStdHandle(STD_INPUT_HANDLE);
    if (rawOut == INVALID_HANDLE_VALUE) rawOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (rawErr == INVALID_HANDLE_VALUE) rawErr = GetStdHandle(STD_ERROR_HANDLE);

    for (const auto& r : redirs) {
        HANDLE h = (HANDLE)_get_osfhandle(r.hostFd);
        if (r.childFd == STDIN_FILENO)       rawIn  = h;
        else if (r.childFd == STDOUT_FILENO) rawOut = h;
        else if (r.childFd == STDERR_FILENO) rawErr = h;
    }

    HANDLE inhIn  = dupInheritable(rawIn);
    HANDLE inhOut = dupInheritable(rawOut);
    HANDLE inhErr = dupInheritable(rawErr);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = (inhIn  != INVALID_HANDLE_VALUE) ? inhIn  : rawIn;
    si.hStdOutput = (inhOut != INVALID_HANDLE_VALUE) ? inhOut : rawOut;
    si.hStdError  = (inhErr != INVALID_HANDLE_VALUE) ? inhErr : rawErr;

    std::string cmdline = buildCommandLine(launchArgv);
    std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
    mutableCmd.push_back('\0');

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr,
                             /*bInheritHandles=*/TRUE, 0, nullptr, nullptr, &si, &pi);
    DWORD lastErr = ok ? 0 : GetLastError();

    if (inhIn  != INVALID_HANDLE_VALUE) CloseHandle(inhIn);
    if (inhOut != INVALID_HANDLE_VALUE) CloseHandle(inhOut);
    if (inhErr != INVALID_HANDLE_VALUE) CloseHandle(inhErr);

    if (!ok) {
        errOut = winErrToErrno(lastErr);
        return -1;
    }
    CloseHandle(pi.hThread);
    pid_t pid = (pid_t)pi.dwProcessId;
    registerProcessHandle(pid, pi.hProcess);
    return pid;
}

int spawnWait(const std::vector<std::string>& argv,
              const std::vector<SpawnRedirect>& redirs,
              int& exitStatus) {
    bool redirStdin = false;
    for (const auto& r : redirs) if (r.childFd == STDIN_FILENO) redirStdin = true;
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD savedInMode = 0;
    bool changedInMode = false;
    if (!redirStdin && hIn && hIn != INVALID_HANDLE_VALUE && GetConsoleMode(hIn, &savedInMode)) {
        if (!(savedInMode & ENABLE_PROCESSED_INPUT)) {
            DWORD m = (savedInMode | ENABLE_PROCESSED_INPUT) & ~ENABLE_VIRTUAL_TERMINAL_INPUT;
            if (SetConsoleMode(hIn, m)) changedInMode = true;
        }
    }
    int err = 0;
    pid_t pid = spawnAsync(argv, redirs, err);
    if (pid < 0) {
        if (changedInMode) SetConsoleMode(hIn, savedInMode);
        return err;
    }
    int st = 0;
    ark_waitpid(pid, &st, 0);
    if (changedInMode) SetConsoleMode(hIn, savedInMode);
    if (WIFSIGNALED(st)) {
        int sig = WTERMSIG(st);
        if (sig == SIGINT || sig == SIGQUIT) {
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
            DWORD w = 0;
            if (hOut && hOut != INVALID_HANDLE_VALUE) WriteConsoleA(hOut, "\n", 1, &w, nullptr);
        }
        exitStatus = 128 + sig;
    } else {
        exitStatus = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    }
    return 0;
}

bool runCapture(const std::vector<std::string>& argv,
                int timeoutMs,
                std::string& outStdout,
                int* exitCodeOut,
                bool mergeStderr) {
    outStdout.clear();
    int err = 0;
    std::vector<std::string> launchArgv;
    if (!prepareLaunchArgv(argv, launchArgv, err)) return false;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0)) return false;
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    HANDLE nulIn  = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE nulErr = mergeStderr ? INVALID_HANDLE_VALUE
                                : CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = (nulIn != INVALID_HANDLE_VALUE) ? nulIn : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = outWrite;
    si.hStdError  = mergeStderr ? outWrite
                                : ((nulErr != INVALID_HANDLE_VALUE) ? nulErr : outWrite);

    std::string cmdline = buildCommandLine(launchArgv);
    std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
    mutableCmd.push_back('\0');

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr,
                             TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(outWrite);
    if (nulIn != INVALID_HANDLE_VALUE)  CloseHandle(nulIn);
    if (nulErr != INVALID_HANDLE_VALUE) CloseHandle(nulErr);
    if (!ok) {
        CloseHandle(outRead);
        return false;
    }

    // Drain stdout on a worker thread so WaitForSingleObject enforces timeout cleanly.
    std::thread reader([&]() {
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(outRead, buf, sizeof(buf), &got, nullptr) && got > 0) {
            outStdout.append(buf, got);
            if (outStdout.size() > 4 * 1024 * 1024) break;
        }
    });

    DWORD waitLimit = (timeoutMs > 0) ? (DWORD)timeoutMs : INFINITE;
    DWORD wr = WaitForSingleObject(pi.hProcess, waitLimit);
    bool timedOut = (wr == WAIT_TIMEOUT);
    if (timedOut) {
        TerminateProcess(pi.hProcess, 137);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (reader.joinable()) reader.join();
    CloseHandle(outRead);
    if (exitCodeOut) *exitCodeOut = (int)(code & 0xff);
    return !timedOut;
}

bool spawnPipe(const std::vector<std::string>& argv,
               PipeProcess& out,
               bool muteStderr) {
    out = PipeProcess{};
    int err = 0;
    std::vector<std::string> launchArgv;
    if (!prepareLaunchArgv(argv, launchArgv, err)) return false;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE inRead = nullptr, inWrite = nullptr;
    HANDLE outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, &sa, 0)) return false;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0)) { CloseHandle(inRead); CloseHandle(inWrite); return false; }
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    HANDLE nulErr = INVALID_HANDLE_VALUE;
    if (muteStderr) {
        nulErr = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    }

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = inRead;
    si.hStdOutput = outWrite;
    si.hStdError  = (nulErr != INVALID_HANDLE_VALUE) ? nulErr : GetStdHandle(STD_ERROR_HANDLE);

    std::string cmdline = buildCommandLine(launchArgv);
    std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
    mutableCmd.push_back('\0');

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr,
                             TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (nulErr != INVALID_HANDLE_VALUE) CloseHandle(nulErr);
    if (!ok) {
        CloseHandle(inWrite);
        CloseHandle(outRead);
        return false;
    }
    CloseHandle(pi.hThread);
    pid_t pid = (pid_t)pi.dwProcessId;
    registerProcessHandle(pid, pi.hProcess);

    out.pid = pid;
    out.toChild = _open_osfhandle((intptr_t)inWrite, _O_WRONLY | _O_BINARY);
    out.fromChild = _open_osfhandle((intptr_t)outRead, _O_RDONLY | _O_BINARY);
    if (out.toChild < 0 || out.fromChild < 0) {
        if (out.toChild >= 0) _close(out.toChild); else CloseHandle(inWrite);
        if (out.fromChild >= 0) _close(out.fromChild); else CloseHandle(outRead);
        ark_kill(pid, SIGKILL);
        ark_waitpid(pid, nullptr, 0);
        out = PipeProcess{};
        return false;
    }
    return true;
}

// --------------------------------------------------------------- pseudo-tty
// ConPTY (Windows 10 1809+): CreatePseudoConsole + PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE.
struct Pty {
    HPCON  hpc       = nullptr;
    HANDLE toChild   = nullptr;
    HANDLE fromChild = nullptr;
    PROCESS_INFORMATION pi{};
    int    rows = 0, cols = 0;
    bool   waited = false;
    int    cachedExit = 0;
};

Pty* ptyOpen(const std::vector<std::string>& argv, int rows, int cols) {
    int err = 0;
    std::vector<std::string> launchArgv;
    if (!prepareLaunchArgv(argv, launchArgv, err)) return nullptr;

    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, nullptr, 0)) return nullptr;
    if (!CreatePipe(&outRead, &outWrite, nullptr, 0)) { CloseHandle(inRead); CloseHandle(inWrite); return nullptr; }

    HPCON hpc = nullptr;
    COORD size{ (SHORT)std::max(cols, 1), (SHORT)std::max(rows, 1) };
    HRESULT hr = CreatePseudoConsole(size, inRead, outWrite, 0, &hpc);
    if (FAILED(hr)) {
        CloseHandle(inRead); CloseHandle(inWrite);
        CloseHandle(outRead); CloseHandle(outWrite);
        return nullptr;
    }

    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    bool ok = si.lpAttributeList &&
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize) &&
        UpdateProcThreadAttribute(si.lpAttributeList, 0,
            PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr);

    PROCESS_INFORMATION pi{};
    if (ok) {
        std::string cmdline = buildCommandLine(launchArgv);
        std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
        mutableCmd.push_back('\0');
        ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr,
                            FALSE, EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, nullptr, &si.StartupInfo, &pi);
    }

    if (si.lpAttributeList) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    }
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (!ok) {
        ClosePseudoConsole(hpc);
        CloseHandle(inWrite); CloseHandle(outRead);
        return nullptr;
    }

    Pty* p = new Pty();
    p->hpc = hpc;
    p->toChild = inWrite;
    p->fromChild = outRead;
    p->pi = pi;
    p->rows = rows; p->cols = cols;
    return p;
}

long ptyRead(Pty* p, char* buf, unsigned long n) {
    if (!p || !p->fromChild) return -1;
    DWORD got = 0;
    if (!ReadFile(p->fromChild, buf, (DWORD)n, &got, nullptr)) {
        DWORD e = GetLastError();
        return (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED) ? 0 : -1;
    }
    return (long)got;
}

long ptyWrite(Pty* p, const char* buf, unsigned long n) {
    if (!p || !p->toChild) return -1;
    DWORD wrote = 0;
    if (!WriteFile(p->toChild, buf, (DWORD)n, &wrote, nullptr)) return -1;
    return (long)wrote;
}

bool ptyPollReadable(Pty* p, int timeoutMs) {
    if (!p || !p->fromChild) return false;
    auto start = std::chrono::steady_clock::now();
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(p->fromChild, nullptr, 0, nullptr, &avail, nullptr)) return true; // EOF/broken
        if (avail > 0) return true;
        if (timeoutMs == 0) return false;
        if (timeoutMs > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start).count();
            if (elapsed >= timeoutMs) return false;
        }
        Sleep(5);
    }
}

void ptyResize(Pty* p, int rows, int cols) {
    if (!p || !p->hpc) return;
    COORD size{ (SHORT)std::max(cols, 1), (SHORT)std::max(rows, 1) };
    ResizePseudoConsole(p->hpc, size);
    p->rows = rows; p->cols = cols;
}

int ptyWait(Pty* p, int& exitStatus) {
    if (!p) return EINVAL;
    if (p->waited) { exitStatus = p->cachedExit; return 0; }
    WaitForSingleObject(p->pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(p->pi.hProcess, &code);
    p->waited = true;
    p->cachedExit = (int)(code & 0xff);
    exitStatus = p->cachedExit;
    return 0;
}

bool ptyTryWait(Pty* p, int& exitStatus) {
    if (!p) return true;
    if (p->waited) { exitStatus = p->cachedExit; return true; }
    if (WaitForSingleObject(p->pi.hProcess, 0) != WAIT_OBJECT_0) return false;
    DWORD code = 1;
    GetExitCodeProcess(p->pi.hProcess, &code);
    p->waited = true;
    p->cachedExit = (int)(code & 0xff);
    exitStatus = p->cachedExit;
    return true;
}

void ptyTerminate(Pty* p, int exitCode) {
    if (!p) return;
    terminateProcessTree(p->pi.dwProcessId, p->pi.hProcess, (UINT)exitCode);
}

void ptyClose(Pty* p) {
    if (!p) return;
    if (p->hpc)        ClosePseudoConsole(p->hpc);
    if (p->pi.hThread) CloseHandle(p->pi.hThread);
    if (p->pi.hProcess)CloseHandle(p->pi.hProcess);
    if (p->toChild)    CloseHandle(p->toChild);
    if (p->fromChild)  CloseHandle(p->fromChild);
    delete p;
}

void* dlOpen(const std::string& path, std::string& errOut) {
    errOut.clear();
    HMODULE h = LoadLibraryA(path.c_str());
    if (!h) {
        DWORD code = GetLastError();
        errOut = "LoadLibraryA failed (error " + std::to_string((unsigned long)code) + ")";
    }
    return reinterpret_cast<void*>(h);
}

void* dlSym(void* handle, const char* symbol) {
    if (!handle || !symbol) return nullptr;
    return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(handle), symbol));
}

void dlClose(void* handle) {
    if (handle) FreeLibrary(reinterpret_cast<HMODULE>(handle));
}

} // namespace platform

#endif // _WIN32
