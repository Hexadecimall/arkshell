#include "pkgmgr.h"
#include "arkfeatures.h"
#include "chrome.h"
#include "compat.h"
#include "input.h"
#include "jobs.h"
#include "platform.h"
#include "win_compat.h"
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sys/stat.h>
#ifndef _WIN32
#include <spawn.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;
#endif

namespace {

// The last path component of `p` ("/usr/bin/apt-get" → "apt-get").
std::string basenameOf(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    std::string b = (s == std::string::npos) ? p : p.substr(s + 1);
#ifdef _WIN32
    if (b.size() > 4) {
        std::string ext = b.substr(b.size() - 4);
        for (char& c : ext) c = (char)std::tolower((unsigned char)c);
        if (ext == ".exe" || ext == ".cmd" || ext == ".bat") b.resize(b.size() - 4);
    }
#endif
    return b;
}

bool isExec(const std::string& path) {
    return platform::isExecutablePath(path);
}

std::string findOnPath(const std::string& name) {
    return platform::resolveExecutable(name);
}

// Canonical manager type inferred from a binary's basename. Handles the aliases
// that share install syntax (apt/apt-get, pip/pip3). "" if unrecognized.
std::string typeFromBasename(const std::string& base) {
    static const std::pair<const char*, const char*> table[] = {
        {"apt-get", "apt"}, {"apt", "apt"}, {"dnf", "dnf"}, {"yum", "yum"},
        {"pacman", "pacman"}, {"zypper", "zypper"}, {"apk", "apk"},
        {"brew", "brew"}, {"port", "port"}, {"npm", "npm"},
        {"pip3", "pip"}, {"pip", "pip"}, {"cargo", "cargo"},
        {"winget", "winget"}, {"scoop", "scoop"}, {"choco", "choco"},
    };
    for (auto& [bin, type] : table)
        if (base == bin) return type;
    return "";
}

// System package managers need root to install; the language/user managers
// (brew, npm, pip, cargo, scoop) install into user-writable prefixes.
bool isSystemManager(const std::string& type) {
    return type == "apt" || type == "dnf" || type == "yum" || type == "pacman" ||
           type == "zypper" || type == "apk" || type == "port";
}

// A whitespace-trimmed copy (config values may carry a stray space).
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Finalize a PackageManager once its type + path are known (fills needsSudo).
PackageManager finish(const std::string& type, const std::string& path) {
    PackageManager pm;
    pm.name = type;
    pm.path = path;
    pm.needsSudo = isSystemManager(type) && geteuid() != 0;
    return pm;
}

// Autodetect the platform's default manager: first match in priority order.
PackageManager autodetect() {
#if defined(__APPLE__)
    // Homebrew first (Apple Silicon prefix, then Intel/manual), then MacPorts.
    for (const char* p : {"/opt/homebrew/bin/brew", "/usr/local/bin/brew"})
        if (isExec(p)) return finish("brew", p);
    if (isExec("/opt/local/bin/port")) return finish("port", "/opt/local/bin/port");
#elif defined(_WIN32)
    for (const char* n : {"winget", "scoop", "choco"})
        if (std::string p = findOnPath(n); !p.empty()) return finish(typeFromBasename(n), p);
#else // Linux / other Unix
    // Priority: the distro's native manager wins over anything layered on top.
    for (const char* n : {"apt-get", "dnf", "pacman", "zypper", "apk", "yum"})
        if (std::string p = findOnPath(n); !p.empty()) return finish(typeFromBasename(n), p);
    // A Linuxbrew install is a reasonable last resort.
    if (std::string p = findOnPath("brew"); !p.empty()) return finish("brew", p);
#endif
    return {}; // nothing found → invalid
}

// Save termios, drop into cbreak (no canon, no echo), read exactly one byte,
// restore. Returns the byte, or -1 on EOF / not-a-tty / error. This is how the
// install prompt reads y/n without waiting for Enter.
int readKey() {
#ifdef _WIN32
    void* saved = platform::enterRawMode();
    if (!saved) return -1;
    char ch = 0;
    long n = arkinput::readByte(ch, /*retryEINTR=*/true);
    platform::leaveRawMode(saved);
    return n == 1 ? (int)(unsigned char)ch : -1;
#else
    struct termios old;
    if (tcgetattr(STDIN_FILENO, &old) != 0) return -1;
    struct termios raw = old;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    unsigned char ch = 0;
    // ark arms a 1s SIGALRM idle-ticker in interactive mode; without retrying on
    // EINTR the very next tick interrupts this read() and returns -1, which the
    // caller reads as "not y" -- so the [y/N] prompt appeared to instantly answer
    // "no" and drop back to the shell without waiting for a keypress.
    ssize_t n;
    do { n = read(STDIN_FILENO, &ch, 1); } while (n < 0 && errno == EINTR);
    tcsetattr(STDIN_FILENO, TCSANOW, &old);
    return n == 1 ? (int)ch : -1;
#endif
}

// Run the install argv synchronously with the terminal handed to it (its own
// process group + tcsetpgrp), so brew/apt can print progress and sudo can read
// a password, and Ctrl-C interrupts the install without killing ark. Mirrors
// runCommand()'s foreground-spawn setup. Returns the child's exit status.
int runInstall(const std::vector<std::string>& argv) {
#ifdef _WIN32
    // On Windows keep the scroll region pinned (don't erase Ark's chrome bars
    // before winget/scoop/choco runs), silence mouse reporting during the
    // install, and restore VT/cursor/input modes right after the installer exits.
    disableMouseReporting();
    int exitCode = 0;
    int err = platform::spawnWait(argv, {}, exitCode);
    platform::restoreTerminal();
    if (err != 0) {
        std::cerr << "ark: could not run " << argv[0] << ": " << std::strerror(err) << "\n";
        return 127;
    }
    return exitCode;
#else
    releaseScrollRegionForChild();
    disableMouseReporting();
    std::vector<char*> cargv;
    for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setpgroup(&attr, 0); // child leads its own group
    sigset_t dfl;
    sigemptyset(&dfl);
    for (int s : {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU}) sigaddset(&dfl, s);
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    posix_spawnattr_setsigdefault(&attr, &dfl); // undo ark's own SIG_IGNs
    posix_spawnattr_setsigmask(&attr, &emptyMask); // never inherit blocked SIGCHLD
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);

    BlockSigchld sigchldGuard;
    pid_t pid;
    int rc = posix_spawnp(&pid, cargv[0], nullptr, &attr, cargv.data(), environ);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        std::cerr << "ark: could not run " << argv[0] << ": " << std::strerror(rc) << "\n";
        return 127;
    }
    pid_t shellPgid = getpgrp();
    bool ownTty = tcgetpgrp(STDIN_FILENO) == shellPgid;
    if (ownTty) tcsetpgrp(STDIN_FILENO, pid);
    int status = 0;
    while (waitpid(pid, &status, WUNTRACED) < 0 && errno == EINTR) {}
    if (WIFSTOPPED(status)) {
        kill(-pid, SIGCONT);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    if (ownTty) tcsetpgrp(STDIN_FILENO, shellPgid);
    platform::restoreTerminal();
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
}

} // namespace

PackageManager activePackageManager() {
    const char* cfg = getenv("ARK_PACKAGE_MANAGER");
    if (cfg) {
        std::string v = trim(cfg);
        if (v.empty()) return {}; // explicitly disabled
        // A path (contains '/') is used verbatim; a bare name is resolved on PATH.
        std::string path = v.find('/') != std::string::npos ? v : findOnPath(v);
        if (path.empty() || !isExec(path)) return {};
        std::string type = typeFromBasename(basenameOf(path));
        if (type.empty()) type = basenameOf(path); // unknown tool: use it, generic syntax
        return finish(type, path);
    }
    return autodetect();
}

std::string packageForCommand(const PackageManager& pm, const std::string& cmd) {
    if (!pm.valid() || cmd.empty()) return "";
    // A package name starts with a letter or underscore. Bail early on things
    // that clearly aren't commands -- `2+2`, `2+`, arithmetic typos -- so a
    // not-found line doesn't stall on a slow `brew which-formula` lookup before
    // the next prompt returns.
    if (!(std::isalpha((unsigned char)cmd[0]) || cmd[0] == '_')) return "";
    // Only ever hand safe package-name characters to a package manager.
    for (char c : cmd)
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '+'))
            return "";
    if (pm.name == "brew") return brewFormulaFor(cmd, pm.path); // local catalog lookup ("" if unknown)
    return cmd; // every other manager: assume package name == command name
}

std::vector<std::string> installArgv(const PackageManager& pm, const std::string& pkg) {
    std::vector<std::string> a;
    if (pm.needsSudo) a.push_back("sudo");
    a.push_back(pm.path);
    const std::string& n = pm.name;
    if (n == "pacman")      { a.push_back("-S"); a.push_back("--noconfirm"); }
    else if (n == "apk")    { a.push_back("add"); }
    else if (n == "npm")    { a.push_back("install"); a.push_back("-g"); }
    else if (n == "cargo")  { a.push_back("install"); }
    else if (n == "apt" || n == "dnf" || n == "yum" || n == "zypper" || n == "choco") {
        a.push_back("install"); a.push_back("-y");
    } else { // brew, port, pip, winget, scoop, and the generic default
        a.push_back("install");
        // brew casks (GUI apps, wine, ...) install with `--cask`.
        if (n == "brew" && brewIsCask(pkg, pm.path)) a.push_back("--cask");
    }
    a.push_back(pkg);
    return a;
}

std::string installCmdline(const PackageManager& pm, const std::string& pkg) {
    std::string s;
    for (auto& w : installArgv(pm, pkg)) { if (!s.empty()) s += ' '; s += w; }
    return s;
}

// ── Last-offer state, for the transient failed-command prompt ────────────────
// When ark offers an install for a failed command, that command's own prompt
// line is repainted with a segment naming the manager:
//   16:02 Homebrew x127 ❯ vcpkg
// The repaint happens AFTER the command (and after the offer) has finished, so
// the offer records itself here and main.cpp reads it back. Cleared before each
// command so a stale name can't leak onto a later, unrelated failure.
static std::string g_lastOfferDisplay;

void clearLastOffer() { g_lastOfferDisplay.clear(); }
std::string lastOfferDisplayName() { return g_lastOfferDisplay; }

// pm.name is the canonical TYPE ("brew"); this is the label users know the tool
// by. Anything unmapped falls back to the canonical name.
std::string packageManagerDisplayName(const std::string& canonical) {
    if (canonical == "brew")   return "Homebrew";
    if (canonical == "port")   return "MacPorts";
    if (canonical == "apt" || canonical == "apt-get") return "APT";
    if (canonical == "dnf")    return "DNF";
    if (canonical == "yum")    return "YUM";
    if (canonical == "pacman") return "Pacman";
    if (canonical == "zypper") return "Zypper";
    if (canonical == "apk")    return "apk";
    if (canonical == "winget") return "winget";
    if (canonical == "scoop")  return "Scoop";
    return canonical;
}

bool offerInstall(const std::string& cmd, bool allowPrompt) {
    if (arkcompat::fullCustomEnabled()) return false;
    if (const char* off = getenv("ARK_BREW_SUGGEST"); off && std::string(off) == "0") return false;
    PackageManager pm = activePackageManager();
    if (!pm.valid()) return false;
    std::string pkg = packageForCommand(pm, cmd);
    if (pkg.empty()) return false;
    std::string how = installCmdline(pm, pkg);

    // From here on `cmd` IS a known installable package, so every path returns
    // true -- the caller uses that to prefer this offer over a spelling
    // suggestion. (The return no longer means "was installed".)
    bool interactive = allowPrompt && isatty(STDIN_FILENO) && isatty(STDERR_FILENO);
    if (!interactive) {
        // A passive hint, but never noise in a script (stderr not a TTY).
        if (isatty(STDERR_FILENO))
            std::cerr << "ark: '" << cmd << "' isn't installed — install it with:  " << how << "\n";
        return true;
    }

    g_lastOfferDisplay = packageManagerDisplayName(pm.name);
    std::cerr << "ark: '" << cmd << "' not found. install with " << pm.name
              << "?  \x1b[2m" << how << "\x1b[0m  [y/N] " << std::flush;
    int c = readKey();
    if (c == 'y' || c == 'Y') {
        std::cerr << "y\n" << std::flush;
        runInstall(installArgv(pm, pkg));
        return true;
    }
    std::cerr << (c == 'n' || c == 'N' ? "n" : "") << "\n" << std::flush;
    return true;
}
