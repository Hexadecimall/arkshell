// platform_posix.cpp -- POSIX backend for platform.h (macOS/Linux/BSD).
//
// Built everywhere except Windows. Under _WIN32 the whole file is compiled out
// so the wildcard-glob Makefile can still pick it up harmlessly on any host.
#ifndef _WIN32

#include "platform.h"

#include <cerrno>
#include <cstring>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <util.h>       // openpty
#else
#include <pty.h>        // openpty (glibc)
#endif

extern char** environ;

namespace platform {

// ------------------------------------------------------------------ terminal
bool terminalSize(int& rows, int& cols) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0)
        return false;
    rows = ws.ws_row;
    cols = ws.ws_col;
    return true;
}

int terminalWidth(int fallback) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    return fallback;
}

// ------------------------------------------------------------------ raw mode
void* enterRawMode() {
    termios orig;
    if (tcgetattr(STDIN_FILENO, &orig) != 0) return nullptr;
    termios raw = orig;
    // Mirror edit.cpp's RawMode exactly: clear IEXTEN (so Ctrl-R/Ctrl-V reach
    // us instead of the tty driver's extended input processing) and IXON (so
    // Ctrl-S/Ctrl-Q are ordinary bytes, not XON/XOFF flow control).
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

int spawnWait(const std::vector<std::string>& argv,
              const std::vector<SpawnRedirect>& redirs,
              int& exitStatus) {
    if (argv.empty()) return EINVAL;

    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (auto& r : redirs) {
        posix_spawn_file_actions_adddup2(&actions, r.hostFd, r.childFd);
    }

    pid_t pid;
    int rc = posix_spawnp(&pid, cargv[0], &actions, nullptr, cargv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return rc;

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return decodeStatus(status, exitStatus);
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

    pid_t pid = fork();  // NOTE: pty-child fork is inherent to the POSIX model;
                         // the Windows backend uses ConPTY+CreateProcess instead.
    if (pid < 0) { close(master); close(slave); return nullptr; }
    if (pid == 0) {
        // Child: make the slave our controlling terminal + stdio, then exec.
        close(master);
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);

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
    return decodeStatus(status, exitStatus);
}

void ptyClose(Pty* p) {
    if (!p) return;
    if (p->master >= 0) close(p->master);
    delete p;
}

} // namespace platform

#endif // !_WIN32
