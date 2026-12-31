#pragma once
//
// win_compat.h -- Lightweight POSIX compatibility declarations for native
// Windows builds (_WIN32). Compiled out completely on macOS/Linux/BSD.
//
// Intentionally does NOT include <windows.h> so Win32 macros (ERROR, IN, OUT,
// DELETE, min, max, etc.) never pollute shell headers or parsers. All Win32
// API implementations live in platform_windows.cpp.
//
#ifdef _WIN32

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <direct.h>
#include <dirent.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif

#ifndef F_OK
#define F_OK 0
#endif
#ifndef X_OK
#define X_OK 0
#endif
#ifndef W_OK
#define W_OK 2
#endif
#ifndef R_OK
#define R_OK 4
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0x4000
#endif

#ifndef F_DUPFD
#define F_DUPFD 0
#endif
#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC 1030
#endif
#ifndef F_GETFD
#define F_GETFD 1
#endif
#ifndef F_SETFD
#define F_SETFD 2
#endif
#ifndef F_GETFL
#define F_GETFL 3
#endif
#ifndef F_SETFL
#define F_SETFL 4
#endif
#ifndef FD_CLOEXEC
#define FD_CLOEXEC 1
#endif

// File mode bit fallbacks missing from MinGW <sys/stat.h>
#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_IFSOCK
#define S_IFSOCK 0140000
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) (((m) & S_IFMT) == _S_IFIFO)
#endif
#ifndef S_ISBLK
#define S_ISBLK(m) 0
#endif
#ifndef S_IXUSR
#define S_IXUSR 0100
#endif
#ifndef S_IXGRP
#define S_IXGRP 0010
#endif
#ifndef S_IXOTH
#define S_IXOTH 0001
#endif
#ifndef S_ISUID
#define S_ISUID 04000
#endif
#ifndef S_ISGID
#define S_ISGID 02000
#endif
#ifndef S_ISVTX
#define S_ISVTX 01000
#endif

// POSIX waitpid status macros
#ifndef WNOHANG
#define WNOHANG 1
#endif
#ifndef WUNTRACED
#define WUNTRACED 2
#endif
#ifndef WCONTINUED
#define WCONTINUED 8
#endif
#ifndef WIFEXITED
#define WIFEXITED(s)   (((s) & 0x7f) == 0)
#endif
#ifndef WEXITSTATUS
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#endif
#ifndef WIFSIGNALED
#define WIFSIGNALED(s) (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f)
#endif
#ifndef WTERMSIG
#define WTERMSIG(s)    ((s) & 0x7f)
#endif
#ifndef WIFSTOPPED
#define WIFSTOPPED(s)  (((s) & 0xff) == 0x7f)
#endif
#ifndef WSTOPSIG
#define WSTOPSIG(s)    (((s) >> 8) & 0xff)
#endif
#ifndef WIFCONTINUED
#define WIFCONTINUED(s) ((s) == 0xffff)
#endif

// POSIX signal numbers not defined by Windows CRT <signal.h>
#ifndef SIGHUP
#define SIGHUP   1
#endif
#ifndef SIGQUIT
#define SIGQUIT  3
#endif
#ifndef SIGKILL
#define SIGKILL  9
#endif
#ifndef SIGPIPE
#define SIGPIPE  13
#endif
#ifndef SIGALRM
#define SIGALRM  14
#endif
#ifndef SIGSTOP
#define SIGSTOP  17
#endif
#ifndef SIGTSTP
#define SIGTSTP  18
#endif
#ifndef SIGCONT
#define SIGCONT  19
#endif
#ifndef SIGCHLD
#define SIGCHLD  20
#endif
#ifndef SIGTTIN
#define SIGTTIN  21
#endif
#ifndef SIGTTOU
#define SIGTTOU  22
#endif
#ifndef SIGWINCH
#define SIGWINCH 28
#endif
#ifndef SIGUSR1
#define SIGUSR1  30
#endif
#ifndef SIGUSR2
#define SIGUSR2  31
#endif

// POSIX fnmatch constants
#ifndef FNM_NOMATCH
#define FNM_NOMATCH  1
#endif
#ifndef FNM_PATHNAME
#define FNM_PATHNAME (1 << 0)
#endif
#ifndef FNM_NOESCAPE
#define FNM_NOESCAPE (1 << 1)
#endif
#ifndef FNM_PERIOD
#define FNM_PERIOD   (1 << 2)
#endif
#ifndef FNM_CASEFOLD
#define FNM_CASEFOLD (1 << 4)
#endif

// POSIX glob constants & struct
#ifndef GLOB_ERR
#define GLOB_ERR     (1 << 0)
#define GLOB_MARK    (1 << 1)
#define GLOB_NOSORT  (1 << 2)
#define GLOB_NOCHECK (1 << 4)
#define GLOB_TILDE   (1 << 12)
#define GLOB_NOMATCH 3
struct ark_glob_t {
    size_t gl_pathc;
    char** gl_pathv;
    size_t gl_offs;
};
using glob_t = ark_glob_t;
#endif

// Minimal poll() support for Windows fds (pipes/console)
#ifndef POLLIN
#define POLLIN   0x0001
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020
struct ark_pollfd {
    int   fd;
    short events;
    short revents;
};
#define pollfd ark_pollfd
using nfds_t = unsigned long;
#endif

// Environment & time helpers
int        ark_setenv(const char* name, const char* value, int overwrite);
int        ark_unsetenv(const char* name);
struct tm* ark_localtime_r(const time_t* t, struct tm* out);

// Filesystem & path helpers
char*   ark_realpath(const char* path, char* resolved);
int     ark_lstat(const char* path, struct stat* st);
ssize_t ark_readlink(const char* path, char* buf, size_t bufsize);
int     ark_mkstemp(char* tmpl);
int     ark_mkstemps(char* tmpl, int suffixlen);
int     ark_mkstemp_anon(char* tmpl);
int     ark_pipe(int fds[2]);
int     ark_fcntl(int fd, int cmd, ...);
int     ark_poll(struct ark_pollfd* fds, unsigned long nfds, int timeoutMs);
bool    ark_win_is_symlink(const char* path);
bool    ark_win_is_executable(const char* path);

// Process, user, host helpers
unsigned ark_getuid();
unsigned ark_geteuid();
unsigned ark_getgid();
pid_t    ark_getppid();
pid_t    ark_getpgrp();
int      ark_setpgid(pid_t pid, pid_t pgid);
pid_t    ark_tcgetpgrp(int fd);
int      ark_tcsetpgrp(int fd, pid_t pgid);
int      ark_gethostname(char* name, size_t len);
int      ark_kill(pid_t pid, int sig);
pid_t    ark_waitpid(pid_t pid, int* status, int options);
int      ark_usleep(unsigned usec);
unsigned ark_sleep(unsigned sec);

// POSIX pattern matching & globbing
int  ark_fnmatch(const char* pattern, const char* string, int flags);
int  ark_glob(const char* pattern, int flags, int (*errfunc)(const char*, int), glob_t* pglob);
void ark_globfree(glob_t* pglob);

static inline int ark_mkdir_compat(const char* path, unsigned /*mode*/) {
    return _mkdir(path);
}

static inline char* ark_ttyname(int fd) {
    static char kCon[] = "con";
    return _isatty(fd) ? kCon : nullptr;
}

#define ttyname     ark_ttyname

#define setenv      ark_setenv
#define unsetenv    ark_unsetenv
#define localtime_r ark_localtime_r
#define realpath    ark_realpath
#define lstat       ark_lstat
#define readlink    ark_readlink
#define mkstemp     ark_mkstemp
#define mkstemps    ark_mkstemps
#define pipe        ark_pipe
#define fcntl       ark_fcntl
#define poll        ark_poll
#define getuid      ark_getuid
#define geteuid     ark_geteuid
#define getgid      ark_getgid
#define getegid     ark_getgid
#define getppid     ark_getppid
#define getpgrp     ark_getpgrp
#define setpgid     ark_setpgid
#define tcgetpgrp   ark_tcgetpgrp
#define tcsetpgrp   ark_tcsetpgrp
#define gethostname ark_gethostname
#define kill        ark_kill
#define waitpid     ark_waitpid
#define usleep      ark_usleep
#define sleep       ark_sleep
#define fnmatch     ark_fnmatch
#define glob        ark_glob
#define globfree    ark_globfree
#define mkdir(p, m) ark_mkdir_compat((p), (m))

#endif // _WIN32
