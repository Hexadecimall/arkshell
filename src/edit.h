#pragma once
#include "history.h"
#include "shell_state.h"
#include <functional>
#include <optional>
#include <string>

// RAII raw-mode guard: disables ICANON/ECHO/ISIG for its lifetime, restoring
// whatever mode was in effect on destruction. Exposed (not local to
// edit.cpp) so callers outside readLine() -- e.g. main.cpp's chrome
// repaints -- can also suppress kernel echo for the moment they're writing
// their own cursor-positioning escape sequences, closing the race where a
// keystroke typed during that window gets echoed by the tty driver right in
// the middle of our own output stream.
//
// The actual mode switching is delegated to platform::enterRawMode /
// leaveRawMode so the guard is OS-agnostic; `saved` is an opaque handle owned
// by the platform layer (a termios on POSIX, a console-mode record on Windows).
struct RawMode {
    void* saved = nullptr;
    RawMode();
    ~RawMode();
};

// Arms a 1-second repeating SIGALRM used to drive onIdleTick (see readLine()
// below) on a true wall-clock cadence, independent of typing activity. Call
// once per session, before the first readLine() call.
void installIdleTicker();

// Reads one line interactively using raw termios input, with history recall
// (Up/Down) and basic cursor movement (Left/Right/Backspace). Returns
// nullopt on EOF (Ctrl-D on an empty line).
//
// onIdleTick, if set, is invoked roughly once per second (driven by
// installIdleTicker()'s SIGALRM, checked once per loop iteration here) to
// keep the pinned hardware-stats bar live. This does NOT wait for an idle
// gap in typing -- a naive "call it when select() times out waiting for the
// next byte" approach silently stops ticking during a fast typing burst or
// a terminal paste, since such a wait never times out while bytes keep
// arriving. Checking a signal-set flag once per character instead means the
// tick still lands within about one keystroke of its 1-second deadline no
// matter how fast input is arriving.
// isValidCommand, if set, powers real-time command validation in the syntax
// highlighter: a command-position word for which it returns false is painted
// red (a likely typo). It should resolve builtins / aliases / functions /
// $PATH / slash-paths -- readLine treats it as opaque. Empty = no validation.
std::optional<std::string> readLine(const std::string& prompt, History& history,
                                     const std::function<void()>& onIdleTick = {},
                                     const std::function<bool(const std::string&)>& isValidCommand = {},
                                     const std::function<void()>& onJobsPanel = {},
                                     ShellState* state = nullptr,
                                     const std::string& rightPrompt = "",
                                     const std::function<std::pair<std::string, std::string>()>& rebuildPrompt = {});

// True if the most recent readLine() call was cancelled via Ctrl-C or Escape
// (as opposed to submitting an empty line with Enter). Used by the REPL loop to
// abort multi-line continuations cleanly.
bool readLineWasCancelled();
bool readLineCancelledByCtrlC();
std::string readLineCancelledText();
std::string readLineLastPrompt();
