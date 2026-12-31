#pragma once
#include "shell_state.h"
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// ── Event Hook Bus (Ark native + Bash/Zsh/Fish compat bridges) ───────────────
namespace arkhooks {

void add(const std::string& event, const std::string& action);
bool remove(const std::string& event, const std::string& action);
std::vector<std::string> list(const std::string& event);
std::vector<std::pair<std::string, std::string>> listAll();

// Fire a named event with optional positional arguments ($1..).
int emit(const std::string& event, const std::vector<std::string>& args, ShellState& state);

// Lifecycle triggers called by main.cpp / builtins.cpp / exec.cpp:
void runPrecmd(ShellState& state);
void runPreexec(const std::string& cmdline, ShellState& state);
void runPostexec(const std::string& cmdline, int status, long durationMs, ShellState& state);
void runChpwd(const std::string& newCwd, const std::string& oldCwd, ShellState& state);
bool runCommandNotFound(const std::string& cmd, const std::vector<std::string>& argv, ShellState& state);
void runExit(ShellState& state);
void runTrap(const std::string& sigName, ShellState& state);
void notifyVarChange(const std::string& varName, ShellState& state);

int b_ark_hook(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkhooks

// ── Scriptable Line-Editor API (bind, bindkey, zle, commandline, providers) ──
namespace arkedit {

struct LiveEditorContext {
    std::string* buf = nullptr;
    size_t* cursor = nullptr;
    std::string* killBuf = nullptr;
    ShellState* state = nullptr;
    bool needsRedraw = false;
    bool resetPrompt = false;
    bool clearScreen = false;
    bool acceptLine = false;
    bool cancelLine = false;
    std::string postDisplay; // ZLE $POSTDISPLAY / ghost override
    std::function<void(bool)> historyPrefixSearch; // true=backward, false=forward
    std::function<void(bool)> historyStep;         // true=previous, false=next
};

struct KeyBinding {
    std::string rawSeq;    // canonical byte sequence (e.g. "\x12" for Ctrl-R, "\x1b" "c" for Alt-C)
    std::string display;   // user-readable key label
    std::string action;    // widget name, shell function/command, or macro text
    bool isMacro = false;  // bindkey -s: insert literal keystrokes into buffer
    bool isShellCmd = false; // bash `bind -x` / fish `bind` command string
};

struct HighlightRule {
    std::string pattern;   // regex or literal token match
    std::string ansiColor; // e.g. "\x1b[38;2;255;120;0m"
};

void setLiveContext(LiveEditorContext* ctx);
LiveEditorContext* liveContext();

// Parse key specs like `\C-r`, `^R`, `ctrl-r`, `\ec`, `alt-c`, `\e[A`, `tab` into raw bytes.
std::string parseKeySpec(const std::string& spec);

void bindKey(const std::string& keySpec, const std::string& action, bool isMacro = false, bool isShellCmd = false);
bool unbindKey(const std::string& keySpec);
std::optional<KeyBinding> lookupKeyBinding(const std::string& rawSeq);
std::vector<KeyBinding> allBindings();

// Invoke a bound key widget/command against the active LiveEditorContext.
// Syncs ZLE ($BUFFER/$LBUFFER/$RBUFFER/$CURSOR/$POSTDISPLAY) & Bash Readline
// ($READLINE_LINE/$READLINE_POINT) variables before and after.
bool invokeBinding(const KeyBinding& binding, LiveEditorContext& ctx);

// ZLE widget registry (`zle -N widget [fn]`) and async FD watchers (`zle -F fd fn`).
void registerWidget(const std::string& widget, const std::string& fnName);
std::string lookupWidget(const std::string& widget);
std::vector<int> asyncWatchedFds();
void removeAsyncFdWatcher(int fd);
bool dispatchAsyncFdWatcher(int fd, const std::string& err, LiveEditorContext& ctx);

// Pluggable ghost-text providers (for plugins & AI line-completion workers).
void addGhostProvider(const std::string& fnOrCmd);
void clearGhostProviders();
std::string queryGhostProviders(const std::string& buf, size_t cursor, ShellState& state);

// Pluggable syntax highlight rules.
void addHighlightRule(const std::string& pattern, const std::string& colorSpec);
const std::vector<HighlightRule>& highlightRules();

// Readline variable store (`bind 'set completion-ignore-case on'`, `bind -v`/`-V`).
std::string readlineVar(const std::string& name);
bool readlineBool(const std::string& name, bool defVal = false);
void setReadlineVar(const std::string& name, const std::string& val);

// Builtins:
int b_bind(const std::vector<std::string>& argv, ShellState& state);
int b_bindkey(const std::vector<std::string>& argv, ShellState& state);
int b_zle(const std::vector<std::string>& argv, ShellState& state);
int b_commandline(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkedit

// ── Chrome Extension API (ark-chrome custom pills) ───────────────────────────
namespace arkchrome {

struct CustomPill {
    std::string id;
    std::string slot;      // "top" | "bottom-left" | "bottom-right"
    std::string text;      // current displayed text (cached)
    std::string fn;        // optional shell command/fn run on precmd to update `text`
    std::string colorAnsi; // ANSI foreground sequence
};

void addPill(const std::string& slot, const std::string& id, const std::string& textOrFn,
             const std::string& colorSpec, bool dynamic);
bool setPillText(const std::string& id, const std::string& text);
bool removePill(const std::string& id);
std::vector<CustomPill> pillsForSlot(const std::string& slot);
void refreshPills(ShellState& state);

int b_ark_chrome(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkchrome
