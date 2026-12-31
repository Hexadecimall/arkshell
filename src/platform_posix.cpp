// platform_posix.cpp -- POSIX backend for platform.h (macOS/Linux/BSD).
//
// Built everywhere except Windows. Under _WIN32 the whole file is compiled out
// so the wildcard-glob Makefile can still pick it up harmlessly on any host.
#ifndef _WIN32

#include "platform.h"

#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <util.h>       // openpty
#else
#include <pty.h>        // openpty (glibc)
#endif

extern char** environ;

namespace platform {

void initTerminal() {}

char pathListSep() { return ':'; }
bool isPathSep(char c) { return c == '/'; }
bool isPathAbsolute(const std::string& path) { return !path.empty() && path[0] == '/'; }
std::string tempDir() {
    if (const char* t = getenv("TMPDIR"); t && *t) return t;
    return "/tmp";
}
std::string nullDevice() { return "/dev/null"; }

std::string currentExecutablePath() {
#if defined(__APPLE__)
    uint32_t sz = 0;
    _NSGetExecutablePath(nullptr, &sz);
    if (sz > 0) {
        std::string raw(sz, '\0');
        if (_NSGetExecutablePath(raw.data(), &sz) == 0) {
            char rp[PATH_MAX];
            if (realpath(raw.c_str(), rp)) return rp;
            return raw.c_str();
        }
    }
#elif defined(__linux__)
    char rp[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", rp, sizeof(rp) - 1);
    if (n > 0) { rp[n] = '\0'; return rp; }
#endif
    return "";
}

bool isExecutablePath(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(path.c_str(), X_OK) == 0;
}

std::string resolveExecutable(const std::string& cmd) {
    if (cmd.empty()) return "";
    if (cmd.find('/') != std::string::npos) return isExecutablePath(cmd) ? cmd : "";
    const char* pathEnv = getenv("PATH");
    if (!pathEnv) return "";
    std::string p(pathEnv);
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find(':', start);
        if (end == std::string::npos) end = p.size();
        std::string dir = (end == start) ? "." : p.substr(start, end - start);
        std::string full = dir + "/" + cmd;
        if (isExecutablePath(full)) return full;
        if (end == p.size()) break;
        start = end + 1;
    }
    return "";
}

// ------------------------------------------------------------------ terminal
bool terminalSize(int& rows, int& cols) {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0)
        return false;
    rows = ws.ws_row;
    cols = ws.ws_col;
    return true;
}

int terminalWidth(int fallback) {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    return fallback;
}

bool isTerminalFd(int fd) { return ::isatty(fd) != 0; }

void restoreTerminal() {
    if (!::isatty(STDOUT_FILENO)) return;
    static const char kRestore[] = "\x1b[?25h\x1b[?2004l";
    (void)!::write(STDOUT_FILENO, kRestore, sizeof(kRestore) - 1);
}

int ctrlCCount() { return 0; }

// ------------------------------------------------------------------ raw mode
void* enterRawMode() {
    termios orig;
    if (tcgetattr(STDIN_FILENO, &orig) != 0) return nullptr;
    termios raw = orig;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= ~(IXON);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return nullptr;
    return new termios(orig);
}

void leaveRawMode(void* saved) {
    if (!saved) return;
    termios* orig = static_cast<termios*>(saved);
    tcsetattr(STDIN_FILENO, TCSANOW, orig);
    delete orig;
}

// ------------------------------------------------- spawn an external program
static int decodeStatus(int status, int& exitStatus) {
    if (WIFEXITED(status)) exitStatus = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) exitStatus = 128 + WTERMSIG(status);
    else exitStatus = 1;
    return 0;
}

pid_t spawnAsync(const std::vector<std::string>& argv,
                 const std::vector<SpawnRedirect>& redirs,
                 int& errOut) {
    errOut = 0;
    if (argv.empty()) { errOut = EINVAL; return -1; }
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (auto& r : redirs) posix_spawn_file_actions_adddup2(&actions, r.hostFd, r.childFd);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    sigset_t dfl;
    sigemptyset(&dfl);
    for (int s : {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE}) sigaddset(&dfl, s);
    posix_spawnattr_setsigdefault(&attr, &dfl);
    posix_spawnattr_setsigmask(&attr, &emptyMask);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, cargv[0], &actions, &attr, cargv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) { errOut = rc; return -1; }
    return pid;
}

static volatile sig_atomic_t g_posixSpawnWaitSigint = 0;

int spawnWait(const std::vector<std::string>& argv,
              const std::vector<SpawnRedirect>& redirs,
              int& exitStatus) {
    int err = 0;
    pid_t pid = spawnAsync(argv, redirs, err);
    if (pid < 0) return err;

    // If the interactive shell has SIGINT ignored, temporarily catch SIGINT
    // while waiting so spamming Ctrl-C against a stubborn child (e.g. pwsh)
    // escalates to SIGTERM / SIGKILL instead of hanging forever.
    bool hookedSigint = false;
    struct sigaction oldSa{};
    if (::isatty(STDIN_FILENO) && sigaction(SIGINT, nullptr, &oldSa) == 0 && oldSa.sa_handler == SIG_IGN) {
        g_posixSpawnWaitSigint = 0;
        struct sigaction sa{};
        sa.sa_handler = [](int) { g_posixSpawnWaitSigint = g_posixSpawnWaitSigint + 1; };
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0; // no SA_RESTART: wake waitpid() on Ctrl-C
        if (sigaction(SIGINT, &sa, &oldSa) == 0) hookedSigint = true;
    }

    int status = 0;
    sig_atomic_t handled = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, 0);
        if (w >= 0) break;
        if (errno != EINTR) break;
        if (hookedSigint) {
            sig_atomic_t cur = g_posixSpawnWaitSigint;
            if (cur > handled) {
                handled = cur;
                if (cur == 2) ::kill(pid, SIGTERM);
                else if (cur >= 3) ::kill(pid, SIGKILL);
            }
        }
    }
    if (hookedSigint) sigaction(SIGINT, &oldSa, nullptr);
    return decodeStatus(status, exitStatus);
}

bool runCapture(const std::vector<std::string>& argv,
                int timeoutMs,
                std::string& outStdout,
                int* exitCodeOut,
                bool mergeStderr) {
    outStdout.clear();
    if (argv.empty()) return false;
    int pfd[2];
    if (pipe(pfd) != 0) return false;

    sigset_t block, oldMask;
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, &oldMask);

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        sigprocmask(SIG_SETMASK, &oldMask, nullptr);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        sigset_t empty; sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL); signal(SIGCHLD, SIG_DFL);
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        if (mergeStderr) dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            if (!mergeStderr) dup2(dn, STDERR_FILENO);
            close(dn);
        }
        std::vector<char*> cargv;
        for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);

    bool timedOut = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 600000);
    char buf[4096];
    for (;;) {
        int waitMs = -1;
        if (timeoutMs > 0) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - std::chrono::steady_clock::now()).count();
            if (rem <= 0) { timedOut = true; break; }
            waitMs = (int)rem;
        }
        struct pollfd fds{pfd[0], POLLIN, 0};
        int pr = ::poll(&fds, 1, waitMs);
        if (pr == 0) { timedOut = true; break; }
        if (pr < 0) { if (errno == EINTR) continue; break; }
        ssize_t n = ::read(pfd[0], buf, sizeof(buf));
        if (n > 0) {
            outStdout.append(buf, (size_t)n);
            if (outStdout.size() > 4 * 1024 * 1024) break;
        } else if (n == 0) {
            break;
        } else if (errno != EAGAIN && errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    if (timedOut) { kill(-pid, SIGKILL); kill(pid, SIGKILL); }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    sigprocmask(SIG_SETMASK, &oldMask, nullptr);
    if (exitCodeOut) decodeStatus(st, *exitCodeOut);
    return !timedOut;
}

bool spawnPipe(const std::vector<std::string>& argv,
               PipeProcess& out,
               bool muteStderr) {
    out = PipeProcess{};
    if (argv.empty()) return false;
    int toC[2], fromC[2];
    if (pipe(toC) != 0) return false;
    if (pipe(fromC) != 0) { close(toC[0]); close(toC[1]); return false; }

    pid_t pid = fork();
    if (pid < 0) {
        close(toC[0]); close(toC[1]); close(fromC[0]); close(fromC[1]);
        return false;
    }
    if (pid == 0) {
        sigset_t empty; sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL); signal(SIGCHLD, SIG_DFL);
        dup2(toC[0], STDIN_FILENO);
        dup2(fromC[1], STDOUT_FILENO);
        if (muteStderr) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        }
        close(toC[0]); close(toC[1]);
        close(fromC[0]); close(fromC[1]);
        std::vector<char*> cargv;
        for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    close(toC[0]);
    close(fromC[1]);
    fcntl(toC[1], F_SETFD, FD_CLOEXEC);
    fcntl(fromC[0], F_SETFD, FD_CLOEXEC);
    out.pid = pid;
    out.toChild = toC[1];
    out.fromChild = fromC[0];
    return true;
}

// --------------------------------------------------------------- pseudo-tty
struct Pty {
    int   master = -1;
    pid_t pid    = -1;
};

Pty* ptyOpen(const std::vector<std::string>& argv, int rows, int cols) {
    if (argv.empty()) return nullptr;

    struct winsize ws{};
    ws.ws_row = (unsigned short)rows;
    ws.ws_col = (unsigned short)cols;

    int master = -1, slave = -1;
    if (openpty(&master, &slave, nullptr, nullptr, &ws) != 0) return nullptr;

    pid_t pid = fork();
    if (pid < 0) { close(master); close(slave); return nullptr; }
    if (pid == 0) {
        close(master);
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        sigset_t empty; sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL); signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL); signal(SIGTTOU, SIG_DFL); signal(SIGCHLD, SIG_DFL);

        std::vector<char*> cargv;
        for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    close(slave);
    Pty* p = new Pty();
    p->master = master;
    p->pid = pid;
    return p;
}

long ptyRead(Pty* p, char* buf, unsigned long n) {
    if (!p) return -1;
    return ::read(p->master, buf, n);
}

long ptyWrite(Pty* p, const char* buf, unsigned long n) {
    if (!p) return -1;
    return ::write(p->master, buf, n);
}

bool ptyPollReadable(Pty* p, int timeoutMs) {
    if (!p || p->master < 0) return false;
    struct pollfd pfd{p->master, POLLIN, 0};
    int pr = ::poll(&pfd, 1, timeoutMs);
    return pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR));
}

void ptyResize(Pty* p, int rows, int cols) {
    if (!p) return;
    struct winsize ws{};
    ws.ws_row = (unsigned short)rows;
    ws.ws_col = (unsigned short)cols;
    ioctl(p->master, TIOCSWINSZ, &ws);
}

int ptyWait(Pty* p, int& exitStatus) {
    if (!p || p->pid < 0) return ECHILD;
    int status = 0;
    while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR) {}
    p->pid = -1;
    return decodeStatus(status, exitStatus);
}

bool ptyTryWait(Pty* p, int& exitStatus) {
    if (!p || p->pid < 0) return true;
    int status = 0;
    pid_t r = waitpid(p->pid, &status, WNOHANG);
    if (r <= 0) return false;
    p->pid = -1;
    decodeStatus(status, exitStatus);
    return true;
}

void ptyTerminate(Pty* p, int /*exitCode*/) {
    if (!p || p->pid <= 0) return;
    ::kill(-p->pid, SIGTERM);
    ::kill(p->pid, SIGTERM);
}

void ptyClose(Pty* p) {
    if (!p) return;
    if (p->master >= 0) close(p->master);
    delete p;
}

void* dlOpen(const std::string& path, std::string& errOut) {
    errOut.clear();
    void* h = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* e = ::dlerror();
        errOut = e ? e : "dlopen failed";
    }
    return h;
}

void* dlSym(void* handle, const char* symbol) {
    if (!handle || !symbol) return nullptr;
    return ::dlsym(handle, symbol);
}

void dlClose(void* handle) {
    if (handle) ::dlclose(handle);
}

} // namespace platform

#endif // !_WIN32
