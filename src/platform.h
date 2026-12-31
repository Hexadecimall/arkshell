#pragma once
//
// platform.h -- ark's OS abstraction layer (POSIX + native Windows).
//
// Isolates terminal, path/executable resolution, process spawning, pipe
// capture, and pseudo-terminal (openpty / ConPTY) operations behind one clean
// interface implemented in platform_posix.cpp and platform_windows.cpp.
//
#include <string>
#include <sys/types.h>
#include <vector>

namespace platform {

// ------------------------------------------------------------------ startup
// One-time terminal/environment initialization.
// Windows: enables UTF-8 console codepages, enables ANSI VT processing on
// stdout/stderr, normalizes HOME from USERPROFILE if unset, and installs a
// console Ctrl-C handler so foreground interrupts do not kill the shell.
// POSIX: no-op.
void initTerminal();

// --------------------------------------------------------- paths & executables
// PATH list separator: ';' on Windows, ':' on POSIX.
char pathListSep();

// True if `c` is a directory separator ('/' or '\\' on Windows, '/' on POSIX).
bool isPathSep(char c);

// True if `path` is absolute ('/...' or 'X:/...' / 'X:\...' on Windows).
bool isPathAbsolute(const std::string& path);

// Directory suitable for temporary files ("/tmp" on POSIX, %TEMP% on Windows).
std::string tempDir();

// Null device path ("/dev/null" on POSIX, "NUL" on Windows).
std::string nullDevice();

// Absolute path to the currently running ark binary ("" if unavailable).
std::string currentExecutablePath();

// True if `path` points to a regular, executable file (honoring PATHEXT and
// `#!` shebang scripts on Windows).
bool isExecutablePath(const std::string& path);

// Resolve `cmd` (either explicit path or PATH lookup) to an executable file
// path, honoring PATHEXT (.exe/.cmd/.bat/.com) on Windows. Empty if not found.
std::string resolveExecutable(const std::string& cmd);

// ------------------------------------------------------------------ terminal
// Query the controlling terminal's size. Returns false if unavailable.
bool terminalSize(int& rows, int& cols);

// Convenience: current terminal width in columns, or `fallback` if unknown.
int terminalWidth(int fallback = 80);

// True if `fd` is connected to an interactive terminal / console.
bool isTerminalFd(int fd);

// Restore clean interactive terminal state after a foreground child exits
// (cursor visibility ?25h, Win32 VT processing + cursor info, input flags,
// clear win32-input-mode ?9001l / focus ?1004l / stuck progress OSC 9;4;0).
void restoreTerminal();

// Monotonic count of console Ctrl-C / Ctrl-Break events observed (Windows).
// Returns 0 on POSIX (where SIGINT is handled via POSIX signal semantics).
int ctrlCCount();

// ------------------------------------------------------------------ raw mode
// Put stdin into character-at-a-time raw mode (VT escape sequences enabled)
// and return an opaque handle holding the previous mode. Pass to leaveRawMode()
// to restore. Returns nullptr on failure; leaveRawMode(nullptr) is a no-op.
void* enterRawMode();
void  leaveRawMode(void* saved);

// ------------------------------------------------- spawn an external program
// Redirect one child fd from a host fd for the duration of the spawn.
struct SpawnRedirect {
    int childFd;  // fd number inside the child (0/1/2)
    int hostFd;   // fd in this process to dup onto childFd
};

// Spawn `argv[0]` asynchronously with optional stdio redirects. Returns the
// child PID (>0) on success and sets errOut = 0; returns -1 on failure with
// an errno-style error code in errOut (ENOENT, EACCES, etc.).
// On Windows, resolves PATHEXT, wraps .bat/.cmd via cmd.exe /c, interprets
// `#!` shebangs, and registers the process handle so waitpid()/kill() work.
pid_t spawnAsync(const std::vector<std::string>& argv,
                 const std::vector<SpawnRedirect>& redirs,
                 int& errOut);

// Spawn `argv[0]` synchronously, wait for it, and report its exit status.
// Returns 0 on launch success (exitStatus populated), nonzero errno on failure.
int spawnWait(const std::vector<std::string>& argv,
              const std::vector<SpawnRedirect>& redirs,
              int& exitStatus);

// Spawn `argv[0]` with stdout captured and stdin/stderr redirected to null,
// enforcing a wall-clock timeout (ms <= 0 means no timeout). Returns true if
// the process started and finished before timeout; fills outStdout and optional
// exitCodeOut.
bool runCapture(const std::vector<std::string>& argv,
                int timeoutMs,
                std::string& outStdout,
                int* exitCodeOut = nullptr,
                bool mergeStderr = false);

// Bidirectional pipe subprocess (used by clangd LSP and JSON-RPC plugins).
struct PipeProcess {
    pid_t pid = -1;
    int toChild = -1;
    int fromChild = -1;
};

// Start `argv[0]` connected via stdin/stdout pipes. Returns true on success.
bool spawnPipe(const std::vector<std::string>& argv,
               PipeProcess& out,
               bool muteStderr = true);

// --------------------------------------------------------------- pseudo-tty
// A pseudo-terminal pair with a child running on the slave end (openpty on
// POSIX; ConPTY CreatePseudoConsole on Windows).
struct Pty;  // opaque, backend-defined

Pty* ptyOpen(const std::vector<std::string>& argv, int rows, int cols);
long ptyRead(Pty* p, char* buf, unsigned long n);
long ptyWrite(Pty* p, const char* buf, unsigned long n);
bool ptyPollReadable(Pty* p, int timeoutMs);
void ptyResize(Pty* p, int rows, int cols);
int  ptyWait(Pty* p, int& exitStatus);
bool ptyTryWait(Pty* p, int& exitStatus);
void ptyTerminate(Pty* p, int exitCode = 130);
void ptyClose(Pty* p);

// --------------------------------------------------------- dynamic libraries
// Load native C/C++/Rust shared library plugins (.dylib / .so / .dll).
void* dlOpen(const std::string& path, std::string& errOut);
void* dlSym(void* handle, const char* symbol);
void  dlClose(void* handle);

} // namespace platform
