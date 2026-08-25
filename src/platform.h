#pragma once
//
// platform.h -- ark's OS abstraction layer (Phase 1 of the Windows port).
//
// ark is built on POSIX primitives (fork/posix_spawn/termios/openpty/ioctl).
// This header isolates the SMALL set of terminal/process operations that map
// CLEANLY onto both POSIX and Win32, so the rest of the tree can call these
// instead of raw syscalls. Two backends implement it:
//
//   platform_posix.cpp    -- built everywhere EXCEPT Windows (termios, ioctl,
//                            posix_spawn, openpty).
//   platform_windows.cpp  -- built only under _WIN32 (Console API, CreateProcess,
//                            ConPTY). The whole file is #ifdef _WIN32, so on
//                            macOS/Linux it compiles to an empty translation unit.
//
// IMPORTANT SCOPE NOTE: this layer intentionally covers only the operations that
// have a faithful cross-platform mapping:
//   * terminal raw mode          (termios  <-> SetConsoleMode)
//   * terminal size query        (TIOCGWINSZ <-> GetConsoleScreenBufferInfo)
//   * spawn an EXTERNAL program with wired fds  (posix_spawn <-> CreateProcess)
//   * open/read/write/resize/close a pty        (openpty <-> ConPTY)
//
// It deliberately does NOT abstract fork()-based shell-internal execution
// (subshells, command substitution, running a shell function as a pipeline
// stage). Those have no clean Windows equivalent and remain POSIX-only for
// Phase 1. See the roadmap in the port report for the recommended strategy.
//
#include <string>
#include <vector>

namespace platform {

// ------------------------------------------------------------------ terminal
//
// Query the controlling terminal's size. Returns false if it can't be
// determined (not a tty, redirected, etc.), leaving rows/cols untouched.
// POSIX: ioctl(TIOCGWINSZ). Windows: GetConsoleScreenBufferInfo on the output
// handle.
bool terminalSize(int& rows, int& cols);

// Convenience: current terminal width in columns, or `fallback` if unknown.
int terminalWidth(int fallback = 80);

// ------------------------------------------------------------------ raw mode
//
// Put the controlling terminal into character-at-a-time "raw" input mode
// (no canonical line editing, no echo, no signal-generating keys, no flow
// control) and return an opaque handle holding the PREVIOUS mode. Pass that
// handle to leaveRawMode() to restore. Returns nullptr on failure (e.g. stdin
// is not a tty); leaveRawMode(nullptr) is a safe no-op.
//
// POSIX: tcgetattr/tcsetattr on a termios saved in the handle.
// Windows: GetConsoleMode/SetConsoleMode (clear ENABLE_LINE_INPUT/ECHO/
//   PROCESSED_INPUT, set ENABLE_VIRTUAL_TERMINAL_INPUT; and set
//   ENABLE_VIRTUAL_TERMINAL_PROCESSING on the output handle so ANSI escapes
//   ark already emits are interpreted).
void* enterRawMode();
void  leaveRawMode(void* saved);

// ------------------------------------------------- spawn an external program
//
// Redirect one child fd from a host fd for the duration of the spawn: the
// child sees `childFd` (0/1/2) as a dup of `hostFd`. Used to wire a pipe or
// file onto a child's stdio. This mirrors the SUBSET of posix_spawn
// file-actions that maps to CreateProcess's STARTUPINFO hStd* handles.
struct SpawnRedirect {
    int childFd;  // fd number inside the child (STDIN/OUT/ERR_FILENO)
    int hostFd;   // fd in this process to dup onto childFd
};

// Spawn `argv[0]` (PATH-searched) as an EXTERNAL program with the given fd
// redirections, wait for it, and report its exit status. Returns 0 on success
// (child ran to completion; exitStatus set to its 0..255 code, or 128+signal
// on POSIX signal death). Returns a nonzero errno-style code if the program
// could not be launched (exitStatus untouched).
//
// This is the CLEANLY portable spawn path (external command, no shared shell
// state). It is provided and compiled on POSIX so the interface is proven, but
// the existing exec.cpp call sites are NOT yet migrated onto it in Phase 1 --
// they carry job-control/process-group/scrollback concerns this minimal
// signature doesn't model yet. See roadmap.
//
// POSIX: posix_spawnp + waitpid. Windows: CreateProcess + WaitForSingleObject
//   + GetExitCodeProcess (argv joined/quoted into a command line).
int spawnWait(const std::vector<std::string>& argv,
              const std::vector<SpawnRedirect>& redirs,
              int& exitStatus);

// --------------------------------------------------------------- pseudo-tty
//
// A pseudo-terminal pair with a child running on the slave end. On POSIX this
// is openpty()+fork()+exec on the slave; on Windows this is ConPTY
// (CreatePseudoConsole) + CreateProcess with
// PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE_ATTRIBUTE. The host talks to the child
// only through master read/write here -- the same shape the relay() loops in
// scrollback_session.cpp / nucapture.cpp need.
struct Pty;  // opaque, backend-defined

// Open a pty sized rows x cols and start argv[0] on its slave end. Returns a
// heap Pty* on success (free with ptyClose), or nullptr on failure.
Pty* ptyOpen(const std::vector<std::string>& argv, int rows, int cols);

// Read up to n bytes of child output from the master. Returns bytes read,
// 0 at EOF (child exited and drained), or -1 on error.
long ptyRead(Pty* p, char* buf, unsigned long n);

// Write n bytes to the child's input. Returns bytes written or -1.
long ptyWrite(Pty* p, const char* buf, unsigned long n);

// Tell the child its terminal was resized. POSIX: ioctl(TIOCSWINSZ) on the
// master. Windows: ResizePseudoConsole.
void ptyResize(Pty* p, int rows, int cols);

// Reap the child (blocking) and return its exit status the way spawnWait does.
// Safe to call after ptyRead hits EOF. Does NOT free the Pty.
int ptyWait(Pty* p, int& exitStatus);

// Close the master, tear down the pty, and free the Pty.
void ptyClose(Pty* p);

} // namespace platform
