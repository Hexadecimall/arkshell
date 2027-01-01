#include "hooks.h"
#include "compat.h"
#include "exec.h"
#include "expand.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <fcntl.h>
#include <fstream>
#ifndef _WIN32
#include <poll.h>
#endif
#include <unordered_map>
#include <unordered_set>

// ── Helper: parse color name or 6-hex into ANSI truecolor foreground ─────────
static std::string parseColorAnsi(const std::string& spec) {
    if (spec.empty()) return "\x1b[38;2;125;207;255m"; // cyan default
    if (spec[0] == '\x1b') return spec;
    std::string s = spec;
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    if (s == "blue")   return "\x1b[38;2;122;162;247m";
    if (s == "green")  return "\x1b[38;2;158;206;106m";
    if (s == "red")    return "\x1b[38;2;247;118;142m";
    if (s == "purple" || s == "magenta") return "\x1b[38;2;187;154;247m";
    if (s == "pink")   return "\x1b[38;2;255;92;205m";
    if (s == "cyan")   return "\x1b[38;2;125;207;255m";
    if (s == "yellow") return "\x1b[38;2;224;175;104m";
    if (s == "orange") return "\x1b[38;2;255;158;100m";
    if (s == "white" || s == "fg") return "\x1b[38;2;192;202;245m";
    if (s == "dim" || s == "gray") return "\x1b[38;2;86;95;137m";
    std::string hex = (!s.empty() && s[0] == '#') ? s.substr(1) : s;
    if (hex.size() == 6 && hex.find_first_not_of("0123456789abcdef") == std::string::npos) {
        int r = (int)std::strtol(hex.substr(0, 2).c_str(), nullptr, 16);
        int g = (int)std::strtol(hex.substr(2, 2).c_str(), nullptr, 16);
        int b = (int)std::strtol(hex.substr(4, 2).c_str(), nullptr, 16);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "\x1b[38;2;%d;%d;%dm", r, g, b);
        return buf;
    }
    return "\x1b[38;2;125;207;255m";
}

// ============================================================================
//  arkhooks — Event Hook Bus + Bash/Zsh/Fish Hook Bridges
// ============================================================================
namespace arkhooks {
namespace {

std::unordered_map<std::string, std::vector<std::string>> g_hooks;
int g_hookDepth = 0;           // allows nested `emit` up to kMaxHookDepth while preventing infinite loops
static constexpr int kMaxHookDepth = 16;
bool g_inExitDispatch = false; // dedicated exit guard so `exit` inside a hook still fires EXIT
std::unordered_set<std::string> g_activeTraps; // prevents recursive trap (e.g. `trap 'false' ERR`)

struct HookDepthGuard {
    int& depth;
    explicit HookDepthGuard(int& d) : depth(d) { depth++; }
    ~HookDepthGuard() { depth--; }
};

struct HookDispatchGuard {
    bool& flag;
    explicit HookDispatchGuard(bool& f) : flag(f) { flag = true; }
    ~HookDispatchGuard() { flag = false; }
};

struct ActiveTrapGuard {
    std::string sig;
    explicit ActiveTrapGuard(std::string s) : sig(std::move(s)) { g_activeTraps.insert(sig); }
    ~ActiveTrapGuard() { g_activeTraps.erase(sig); }
};

struct HookControlGuard {
    ShellState& st;
    int savedStatus;
    bool savedRetFlag;
    int savedRetStatus;
    ShellState::LoopCtl savedLoopCtl;
    int savedLoopLevels;
    explicit HookControlGuard(ShellState& s)
        : st(s), savedStatus(s.lastStatus), savedRetFlag(s.returnFlag),
          savedRetStatus(s.returnStatus), savedLoopCtl(s.loopCtl),
          savedLoopLevels(s.loopCtlLevels) {
        st.returnFlag = false;
        st.loopCtl = ShellState::LoopCtl::None;
        st.loopCtlLevels = 0;
    }
    ~HookControlGuard() {
        st.lastStatus = savedStatus;
        st.returnFlag = savedRetFlag;
        st.returnStatus = savedRetStatus;
        st.loopCtl = savedLoopCtl;
        st.loopCtlLevels = savedLoopLevels;
    }
};

int runAction(const std::string& action, const std::vector<std::string>& args, ShellState& state) {
    if (action.empty()) return 0;
    // If `action` is a single identifier naming a shell function, call it directly with args.
    bool isIdent = true;
    for (char c : action) {
        if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.')) { isIdent = false; break; }
    }
    if (isIdent && (state.functions.count(action) || state.autoloadFuncs.count(action))) {
        return callNamedFunction(action, args, state);
    }
    // Otherwise run as a shell snippet with args temporarily bound on argStack.
    bool pushed = false;
    if (!args.empty()) { state.argStack.push_back(args); pushed = true; }
    int rc = execSourceInState(action, state, /*retainAst=*/true);
    if (pushed && !state.argStack.empty()) state.argStack.pop_back();
    return rc;
}

} // namespace

void add(const std::string& event, const std::string& action) {
    if (event.empty() || action.empty()) return;
    auto& vec = g_hooks[event];
    if (std::find(vec.begin(), vec.end(), action) == vec.end()) vec.push_back(action);
}

bool remove(const std::string& event, const std::string& action) {
    auto it = g_hooks.find(event);
    if (it == g_hooks.end()) return false;
    auto& vec = it->second;
    auto pos = std::find(vec.begin(), vec.end(), action);
    if (pos == vec.end()) return false;
    vec.erase(pos);
    return true;
}

std::vector<std::string> list(const std::string& event) {
    auto it = g_hooks.find(event);
    return it != g_hooks.end() ? it->second : std::vector<std::string>{};
}

std::vector<std::pair<std::string, std::string>> listAll() {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [ev, vec] : g_hooks)
        for (const auto& a : vec) out.emplace_back(ev, a);
    std::sort(out.begin(), out.end());
    return out;
}

int emit(const std::string& event, const std::vector<std::string>& args, ShellState& state) {
    if (state.fishBlockEventsDepth > 0 || g_hookDepth >= kMaxHookDepth) return 0;
    auto it = g_hooks.find(event);
    if (it == g_hooks.end() || it->second.empty()) return 0;
    HookDepthGuard guard(g_hookDepth);
    HookControlGuard ctlGuard(state);
    auto copy = it->second; // copy in case a hook mutates the list
    int lastRc = 0;
    for (const auto& act : copy) {
        lastRc = runAction(act, args, state);
    }
    return lastRc;
}

void runPrecmd(ShellState& state) {
    if (g_hookDepth > 0) return;
    HookDepthGuard guard(g_hookDepth);
    HookControlGuard ctlGuard(state);

    // 1. Native Ark precmd hooks
    if (auto it = g_hooks.find("precmd"); it != g_hooks.end()) {
        auto copy = it->second;
        for (const auto& act : copy) runAction(act, {}, state);
    }
    // 2. Bash PROMPT_COMMAND bridge (scalar or array)
    if (arkcompat::bashEnabled()) {
        if (auto ait = state.arrays.find("PROMPT_COMMAND"); ait != state.arrays.end()) {
            auto cmds = ait->second.values();
            for (const auto& cmd : cmds) if (!cmd.empty()) execSourceInState(cmd, state, true);
        } else if (auto vit = state.vars.find("PROMPT_COMMAND"); vit != state.vars.end() && !vit->second.empty()) {
            execSourceInState(vit->second, state, true);
        }
    }
    // 3. Zsh precmd_functions bridge + precmd() function
    if (arkcompat::zshEnabled()) {
        if (state.functions.count("precmd")) callNamedFunction("precmd", {}, state);
        if (auto ait = state.arrays.find("precmd_functions"); ait != state.arrays.end()) {
            auto fns = ait->second.values();
            for (const auto& fn : fns) if (!fn.empty()) runAction(fn, {}, state);
        }
    }
    // 4. Fish fish_prompt event listeners
    if (arkcompat::fishEnabled()) {
        if (auto it = g_hooks.find("fish_prompt"); it != g_hooks.end()) {
            auto copy = it->second;
            for (const auto& act : copy) runAction(act, {}, state);
        }
    }

    // Refresh any dynamic chrome pills once per prompt boundary (skip in full-custom mode).
    if (!arkcompat::fullCustomEnabled()) arkchrome::refreshPills(state);
}

void runPreexec(const std::string& cmdline, ShellState& state) {
    if (g_hookDepth > 0) return;
    HookDepthGuard guard(g_hookDepth);
    HookControlGuard ctlGuard(state);
    std::vector<std::string> args{cmdline};

    if (auto it = g_hooks.find("preexec"); it != g_hooks.end()) {
        auto copy = it->second;
        for (const auto& act : copy) runAction(act, args, state);
    }
    if (arkcompat::zshEnabled()) {
        if (state.functions.count("preexec")) callNamedFunction("preexec", args, state);
        if (auto ait = state.arrays.find("preexec_functions"); ait != state.arrays.end()) {
            auto fns = ait->second.values();
            for (const auto& fn : fns) if (!fn.empty()) runAction(fn, args, state);
        }
    }
    if (arkcompat::fishEnabled()) {
        if (auto it = g_hooks.find("fish_preexec"); it != g_hooks.end()) {
            auto copy = it->second;
            for (const auto& act : copy) runAction(act, args, state);
        }
    }
}

void runPostexec(const std::string& cmdline, int status, long durationMs, ShellState& state) {
    if (g_hookDepth > 0) return;
    HookDepthGuard guard(g_hookDepth);
    HookControlGuard ctlGuard(state);
    std::vector<std::string> args{cmdline, std::to_string(status), std::to_string(durationMs)};

    if (auto it = g_hooks.find("postexec"); it != g_hooks.end()) {
        auto copy = it->second;
        for (const auto& act : copy) runAction(act, args, state);
    }
    if (arkcompat::fishEnabled()) {
        if (auto it = g_hooks.find("fish_postexec"); it != g_hooks.end()) {
            auto copy = it->second;
            for (const auto& act : copy) runAction(act, {cmdline}, state);
        }
    }
}

void runChpwd(const std::string& newCwd, const std::string& oldCwd, ShellState& state) {
    if (g_hookDepth > 0) return;
    HookDepthGuard guard(g_hookDepth);
    HookControlGuard ctlGuard(state);
    std::vector<std::string> args{newCwd, oldCwd};

    if (auto it = g_hooks.find("chpwd"); it != g_hooks.end()) {
        auto copy = it->second;
        for (const auto& act : copy) runAction(act, args, state);
    }
    if (arkcompat::zshEnabled()) {
        if (state.functions.count("chpwd")) callNamedFunction("chpwd", args, state);
        if (auto ait = state.arrays.find("chpwd_functions"); ait != state.arrays.end()) {
            auto fns = ait->second.values();
            for (const auto& fn : fns) if (!fn.empty()) runAction(fn, args, state);
        }
    }
    if (arkcompat::fishEnabled()) {
        if (auto it = g_hooks.find("var_change:PWD"); it != g_hooks.end()) {
            auto copy = it->second;
            for (const auto& act : copy) runAction(act, {"VARIABLE", "SET", "PWD"}, state);
        }
    }
}

bool runCommandNotFound(const std::string& cmd, const std::vector<std::string>& argv, ShellState& state) {
    if (g_hookDepth > 0) return false;
    HookDepthGuard guard(g_hookDepth);
    HookControlGuard ctlGuard(state);
    bool handled = false;
    if (auto it = g_hooks.find("command_not_found"); it != g_hooks.end() && !it->second.empty()) {
        auto copy = it->second;
        for (const auto& act : copy) {
            if (runAction(act, argv, state) == 0) { handled = true; break; }
        }
    }
    if (!handled && arkcompat::bashEnabled() && state.functions.count("command_not_found_handle")) {
        if (callNamedFunction("command_not_found_handle", argv, state) == 0) handled = true;
    }
    if (!handled && arkcompat::zshEnabled() && state.functions.count("command_not_found_handler")) {
        if (callNamedFunction("command_not_found_handler", argv, state) == 0) handled = true;
    }
    if (!handled && arkcompat::fishEnabled() && state.functions.count("fish_command_not_found")) {
        if (callNamedFunction("fish_command_not_found", argv, state) == 0) handled = true;
    }
    (void)cmd;
    return handled;
}

void runTrap(const std::string& sigName, ShellState& state) {
    if (g_activeTraps.count(sigName)) return;
    auto it = state.traps.find(sigName);
    if (it == state.traps.end() || it->second.empty()) return;
    std::string body = it->second;
    ActiveTrapGuard trapGuard(sigName);
    HookControlGuard ctlGuard(state);
    execSourceInState(body, state, /*retainAst=*/true);
}

void runExit(ShellState& state) {
    if (g_inExitDispatch) return;
    HookDispatchGuard exitGuard(g_inExitDispatch);
    HookControlGuard ctlGuard(state);
    runTrap("EXIT", state);
    if (auto it = g_hooks.find("exit"); it != g_hooks.end()) {
        auto copy = it->second;
        for (const auto& act : copy) runAction(act, {}, state);
    }
    if (arkcompat::zshEnabled()) {
        if (state.functions.count("zshexit")) callNamedFunction("zshexit", {}, state);
        if (auto ait = state.arrays.find("zshexit_functions"); ait != state.arrays.end()) {
            auto fns = ait->second.values();
            for (const auto& fn : fns) if (!fn.empty()) runAction(fn, {}, state);
        }
    }
    if (arkcompat::fishEnabled()) {
        if (auto it = g_hooks.find("fish_exit"); it != g_hooks.end()) {
            auto copy = it->second;
            for (const auto& act : copy) runAction(act, {}, state);
        }
    }
}

void notifyVarChange(const std::string& varName, ShellState& state) {
    if (state.fishBlockEventsDepth > 0 || g_hookDepth >= kMaxHookDepth) return;
    std::string ev = "var_change:" + varName;
    auto it = g_hooks.find(ev);
    if (it == g_hooks.end() || it->second.empty()) return;
    emit(ev, {"VARIABLE", "SET", varName}, state);
}

int b_ark_hook(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2 || argv[1] == "list") {
        std::string filter = argv.size() >= 3 ? argv[2] : "";
        if (!filter.empty()) {
            for (const auto& a : list(filter)) std::cout << filter << "  " << a << "\n";
        } else {
            for (const auto& [ev, act] : listAll()) std::cout << ev << "  " << act << "\n";
        }
        return 0;
    }
    const std::string& sub = argv[1];
    if (sub == "add" && argv.size() >= 4) {
        if (argv[2] == "ghost_provider") {
            arkedit::addGhostProvider(argv[3]);
            return 0;
        }
        if (argv[2] == "highlight_rule" && argv.size() >= 5) {
            arkedit::addHighlightRule(argv[3], argv[4]);
            return 0;
        }
        std::string action = argv[3];
        for (size_t i = 4; i < argv.size(); i++) action += " " + argv[i];
        add(argv[2], action);
        return 0;
    }
    if ((sub == "remove" || sub == "rm" || sub == "del") && argv.size() >= 4) {
        std::string action = argv[3];
        for (size_t i = 4; i < argv.size(); i++) action += " " + argv[i];
        return remove(argv[2], action) ? 0 : 1;
    }
    if (sub == "emit" && argv.size() >= 3) {
        std::vector<std::string> args(argv.begin() + 3, argv.end());
        return emit(argv[2], args, state);
    }
    std::cerr << "usage: ark-hook <add|remove|list|emit> [event] [action...]\n";
    return 2;
}

} // namespace arkhooks

// ============================================================================
//  arkedit — Scriptable Line Editor (bind / bindkey / zle / commandline)
// ============================================================================
namespace arkedit {
namespace {

LiveEditorContext* g_liveCtx = nullptr;
std::unordered_map<std::string, KeyBinding> g_bindings;
std::unordered_map<std::string, std::unordered_map<std::string, KeyBinding>> g_keymapBindings;
std::unordered_map<std::string, std::string> g_widgets; // zle widgetName -> function name
std::unordered_map<int, std::string> g_asyncFdWatchers; // zle -F fd -> callback fn name
std::vector<std::string> g_ghostProviders;
std::vector<HighlightRule> g_highlightRules;

std::unordered_map<std::string, std::string>& rlVars() {
    static std::unordered_map<std::string, std::string> vars = {
        {"bell-style", "audible"},
        {"bind-tty-special-chars", "on"},
        {"colored-completion-prefix", "off"},
        {"colored-stats", "off"},
        {"comment-begin", "#"},
        {"completion-display-width", "-1"},
        {"completion-ignore-case", "off"},
        {"completion-map-case", "off"},
        {"completion-prefix-display-length", "0"},
        {"completion-query-items", "100"},
        {"convert-meta", "off"},
        {"disable-completion", "off"},
        {"echo-control-characters", "on"},
        {"editing-mode", "emacs"},
        {"enable-bracketed-paste", "on"},
        {"enable-keypad", "off"},
        {"enable-meta-key", "on"},
        {"expand-tilde", "off"},
        {"history-preserve-point", "off"},
        {"history-size", "-1"},
        {"horizontal-scroll-mode", "off"},
        {"input-meta", "on"},
        {"keymap", "emacs"},
        {"mark-directories", "on"},
        {"mark-modified-lines", "off"},
        {"mark-symlinked-directories", "off"},
        {"match-hidden-files", "on"},
        {"menu-complete-display-prefix", "off"},
        {"meta-flag", "on"},
        {"output-meta", "on"},
        {"page-completions", "on"},
        {"print-completions-horizontally", "off"},
        {"revert-all-at-newline", "off"},
        {"show-all-if-ambiguous", "off"},
        {"show-all-if-unmodified", "off"},
        {"show-mode-in-prompt", "off"},
        {"skip-completed-text", "off"},
        {"visible-stats", "off"},
    };
    return vars;
}

std::string normKeymapName(const std::string& km) {
    if (km.empty() || km == "emacs-standard" || km == "emacs-meta" || km == "emacs-ctlx") return "emacs";
    return km;
}

std::string formatRlKey(const std::string& raw) {
    std::string out;
    for (unsigned char c : raw) {
        if (c == '\x1b') out += "\\e";
        else if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 32) { out += "\\C-"; out += (char)('a' + c - 1); }
        else if (c == 127) out += "\\C-?";
        else if (c >= 128) { char b[8]; std::snprintf(b, sizeof(b), "\\x%02x", c); out += b; }
        else out += (char)c;
    }
    return out;
}

} // namespace

std::string readlineVar(const std::string& name) {
    auto it = rlVars().find(name);
    return it != rlVars().end() ? it->second : "";
}
bool readlineBool(const std::string& name, bool defVal) {
    auto it = rlVars().find(name);
    if (it == rlVars().end()) return defVal;
    std::string low = it->second;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);
    return low == "on" || low == "1" || low == "true" || low == "yes";
}
void setReadlineVar(const std::string& name, const std::string& val) {
    rlVars()[name] = val;
}

void setLiveContext(LiveEditorContext* ctx) { g_liveCtx = ctx; }
LiveEditorContext* liveContext() { return g_liveCtx; }

std::string parseKeySpec(const std::string& spec) {
    if (spec.empty()) return "";
    // Friendly names: ctrl-x, alt-x, tab, enter, escape, up, down, left, right
    std::string low = spec;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);
    if (low == "tab") return "\t";
    if (low == "enter" || low == "return") return "\r";
    if (low == "escape" || low == "esc") return "\x1b";
    if (low == "up") return "\x1b[A";
    if (low == "down") return "\x1b[B";
    if (low == "right") return "\x1b[C";
    if (low == "left") return "\x1b[D";
    if (low == "home") return "\x1b[H";
    if (low == "end") return "\x1b[F";
    if (low.rfind("ctrl-", 0) == 0 && low.size() == 6) {
        char ch = low[5];
        if (ch >= 'a' && ch <= 'z') return std::string(1, (char)(ch - 'a' + 1));
    }
    if ((low.rfind("alt-", 0) == 0 || low.rfind("meta-", 0) == 0)) {
        size_t dash = low.find('-');
        std::string tail = spec.substr(dash + 1);
        return std::string(1, '\x1b') + parseKeySpec(tail);
    }

    // Parse escape/caret notation: \C-x, \M-x, \e, \xHH, ^X, \cx (fish)
    std::string out;
    for (size_t i = 0; i < spec.size(); i++) {
        char c = spec[i];
        if (c == '^' && i + 1 < spec.size()) {
            char n = spec[++i];
            if (n == '?') out += '\x7f';
            else if (n == '[') out += '\x1b';
            else out += (char)(std::toupper((unsigned char)n) & 0x1f);
            continue;
        }
        if (c == '\\' && i + 1 < spec.size()) {
            char e = spec[++i];
            if (e == 'e' || e == 'E') { out += '\x1b'; continue; }
            if (e == 'a') { out += '\a'; continue; }
            if (e == 'b') { out += '\b'; continue; }
            if (e == 'd') { out += '\x7f'; continue; }
            if (e == 'f') { out += '\f'; continue; }
            if (e == 'n') { out += '\n'; continue; }
            if (e == 'r') { out += '\r'; continue; }
            if (e == 't') { out += '\t'; continue; }
            if (e == 'v') { out += '\v'; continue; }
            if (e == '\\') { out += '\\'; continue; }
            if (e == '"') { out += '"'; continue; }
            if (e == '\'') { out += '\''; continue; }
            if (e == 'C' && i + 2 < spec.size() && spec[i + 1] == '-') {
                i += 2;
                if (spec[i] == '?') out += '\x7f';
                else if (spec[i] == '@') out += '\0';
                else out += (char)(std::toupper((unsigned char)spec[i]) & 0x1f);
                continue;
            }
            if (e == 'M' && i + 2 < spec.size() && spec[i + 1] == '-') {
                i += 2;
                out += '\x1b';
                if (spec[i] == '\\' && i + 3 < spec.size() && spec[i + 1] == 'C' && spec[i + 2] == '-') {
                    i += 3;
                    out += (char)(std::toupper((unsigned char)spec[i]) & 0x1f);
                } else {
                    out += spec[i];
                }
                continue;
            }
            if (e == 'c' && i + 1 < spec.size()) { // fish `\cr`
                out += (char)(std::toupper((unsigned char)spec[++i]) & 0x1f);
                continue;
            }
            if (e == 'x') {
                int v = 0, cnt = 0;
                while (cnt < 2 && i + 1 < spec.size() && std::isxdigit((unsigned char)spec[i + 1])) {
                    char ch = spec[++i];
                    v = v * 16 + (ch <= '9' ? ch - '0' : std::tolower((unsigned char)ch) - 'a' + 10);
                    cnt++;
                }
                if (cnt > 0) out += (char)v;
                else out += 'x';
                continue;
            }
            if (e >= '0' && e <= '7') {
                int v = e - '0', cnt = 1;
                while (cnt < 3 && i + 1 < spec.size() && spec[i + 1] >= '0' && spec[i + 1] <= '7') {
                    v = v * 8 + (spec[++i] - '0');
                    cnt++;
                }
                out += (char)v;
                continue;
            }
            out += e;
            continue;
        }
        out += c;
    }
    return out;
}

void bindKey(const std::string& keySpec, const std::string& action, bool isMacro, bool isShellCmd) {
    std::string raw = parseKeySpec(keySpec);
    if (raw.empty()) return;
    g_bindings[raw] = KeyBinding{raw, keySpec, action, isMacro, isShellCmd};
}

bool unbindKey(const std::string& keySpec) {
    std::string raw = parseKeySpec(keySpec);
    return g_bindings.erase(raw) > 0;
}

std::optional<KeyBinding> lookupKeyBinding(const std::string& rawSeq) {
    auto it = g_bindings.find(rawSeq);
    if (it == g_bindings.end()) return std::nullopt;
    return it->second;
}

std::vector<KeyBinding> allBindings() {
    std::vector<KeyBinding> out;
    for (const auto& kv : g_bindings) out.push_back(kv.second);
    std::sort(out.begin(), out.end(), [](const KeyBinding& a, const KeyBinding& b) { return a.display < b.display; });
    return out;
}

void registerWidget(const std::string& widget, const std::string& fnName) {
    g_widgets[widget] = fnName.empty() ? widget : fnName;
}

std::string lookupWidget(const std::string& widget) {
    auto it = g_widgets.find(widget);
    return it != g_widgets.end() ? it->second : "";
}

std::vector<int> asyncWatchedFds() {
    std::vector<int> fds;
    fds.reserve(g_asyncFdWatchers.size());
    for (const auto& [fd, _] : g_asyncFdWatchers) fds.push_back(fd);
    return fds;
}

void removeAsyncFdWatcher(int fd) {
    g_asyncFdWatchers.erase(fd);
}

bool dispatchAsyncFdWatcher(int fd, const std::string& err, LiveEditorContext& ctx) {
    auto it = g_asyncFdWatchers.find(fd);
    if (it == g_asyncFdWatchers.end()) return false;
    std::string fn = it->second;
    if (!ctx.state) return false;
    std::vector<std::string> args{std::to_string(fd)};
    if (!err.empty()) args.push_back(err);
    callNamedFunction(fn, args, *ctx.state);
    if (fcntl(fd, F_GETFD) < 0) g_asyncFdWatchers.erase(fd);
    return true;
}

static bool runBuiltinWidget(const std::string& name, LiveEditorContext& ctx) {
    if (!ctx.buf || !ctx.cursor) return false;
    auto& buf = *ctx.buf;
    auto& cur = *ctx.cursor;
    if (name == "beginning-of-line") { cur = 0; ctx.needsRedraw = true; return true; }
    if (name == "end-of-line") { cur = buf.size(); ctx.needsRedraw = true; return true; }
    if (name == "forward-char") { if (cur < buf.size()) cur++; ctx.needsRedraw = true; return true; }
    if (name == "backward-char") { if (cur > 0) cur--; ctx.needsRedraw = true; return true; }
    if (name == "forward-word") {
        while (cur < buf.size() && !std::isalnum((unsigned char)buf[cur])) cur++;
        while (cur < buf.size() && std::isalnum((unsigned char)buf[cur])) cur++;
        ctx.needsRedraw = true; return true;
    }
    if (name == "backward-word") {
        while (cur > 0 && !std::isalnum((unsigned char)buf[cur - 1])) cur--;
        while (cur > 0 && std::isalnum((unsigned char)buf[cur - 1])) cur--;
        ctx.needsRedraw = true; return true;
    }
    if (name == "delete-char") {
        if (cur < buf.size()) { buf.erase(cur, 1); ctx.needsRedraw = true; }
        return true;
    }
    if (name == "backward-delete-char") {
        if (cur > 0) { buf.erase(--cur, 1); ctx.needsRedraw = true; }
        return true;
    }
    if (name == "kill-word") {
        size_t e = cur;
        while (e < buf.size() && !std::isalnum((unsigned char)buf[e])) e++;
        while (e < buf.size() && std::isalnum((unsigned char)buf[e])) e++;
        if (ctx.killBuf) *ctx.killBuf = buf.substr(cur, e - cur);
        buf.erase(cur, e - cur);
        ctx.needsRedraw = true; return true;
    }
    if (name == "transpose-chars") {
        if (buf.size() >= 2 && cur > 0) {
            size_t p = (cur == buf.size()) ? cur - 1 : cur;
            std::swap(buf[p - 1], buf[p]);
            if (cur < buf.size()) cur++;
            ctx.needsRedraw = true;
        }
        return true;
    }
    if (name == "upcase-word" || name == "downcase-word" || name == "capitalize-word") {
        size_t p = cur;
        while (p < buf.size() && !std::isalnum((unsigned char)buf[p])) p++;
        bool first = true;
        while (p < buf.size() && std::isalnum((unsigned char)buf[p])) {
            if (name == "upcase-word") buf[p] = (char)std::toupper((unsigned char)buf[p]);
            else if (name == "downcase-word") buf[p] = (char)std::tolower((unsigned char)buf[p]);
            else buf[p] = first ? (char)std::toupper((unsigned char)buf[p]) : (char)std::tolower((unsigned char)buf[p]);
            first = false; p++;
        }
        cur = p;
        ctx.needsRedraw = true; return true;
    }
    if (name == "history-search-backward" || name == "history-beginning-search-backward") {
        if (ctx.historyPrefixSearch) ctx.historyPrefixSearch(true);
        ctx.needsRedraw = true; return true;
    }
    if (name == "history-search-forward" || name == "history-beginning-search-forward") {
        if (ctx.historyPrefixSearch) ctx.historyPrefixSearch(false);
        ctx.needsRedraw = true; return true;
    }
    if (name == "previous-history" || name == "up-line-or-history") {
        if (ctx.historyStep) ctx.historyStep(true);
        ctx.needsRedraw = true; return true;
    }
    if (name == "next-history" || name == "down-line-or-history") {
        if (ctx.historyStep) ctx.historyStep(false);
        ctx.needsRedraw = true; return true;
    }
    if (name == "accept-line" || name == "execute") { ctx.acceptLine = true; return true; }
    if (name == "send-break" || name == "cancel" || name == "abort") { ctx.cancelLine = true; return true; }
    if (name == "kill-line") {
        if (ctx.killBuf) *ctx.killBuf = buf.substr(cur);
        buf.erase(cur);
        ctx.needsRedraw = true;
        return true;
    }
    if (name == "backward-kill-line" || name == "unix-line-discard") {
        if (ctx.killBuf) *ctx.killBuf = buf.substr(0, cur);
        buf.erase(0, cur);
        cur = 0;
        ctx.needsRedraw = true;
        return true;
    }
    if (name == "backward-kill-word" || name == "unix-word-rubout") {
        size_t s = cur;
        while (s > 0 && std::isspace((unsigned char)buf[s - 1])) s--;
        while (s > 0 && !std::isspace((unsigned char)buf[s - 1])) s--;
        if (ctx.killBuf) *ctx.killBuf = buf.substr(s, cur - s);
        buf.erase(s, cur - s);
        cur = s;
        ctx.needsRedraw = true;
        return true;
    }
    if (name == "yank") {
        if (ctx.killBuf && !ctx.killBuf->empty()) {
            buf.insert(cur, *ctx.killBuf);
            cur += ctx.killBuf->size();
            ctx.needsRedraw = true;
        }
        return true;
    }
    if (name == "clear-screen") {
        ctx.clearScreen = true;
        ctx.needsRedraw = true;
        return true;
    }
    if (name == "repaint" || name == "redisplay" || name == "redraw-current-line" || name == "reset-prompt") {
        ctx.needsRedraw = true;
        return true;
    }
    if (name == "noop" || name == "do-nothing") return true;
    return false;
}

bool invokeBinding(const KeyBinding& binding, LiveEditorContext& ctx) {
    if (!ctx.buf || !ctx.cursor) return false;
    if (binding.isMacro) {
        std::string txt = parseKeySpec(binding.action);
        bool runIt = false;
        if (!txt.empty() && (txt.back() == '\n' || txt.back() == '\r')) {
            txt.pop_back();
            runIt = true;
        }
        ctx.buf->insert(*ctx.cursor, txt);
        *ctx.cursor += txt.size();
        ctx.needsRedraw = true;
        if (runIt) ctx.acceptLine = true;
        return true;
    }
    if (!binding.isShellCmd && runBuiltinWidget(binding.action, ctx)) return true;
    if (!ctx.state) return false;

    ShellState& st = *ctx.state;
    // Sync ZLE & Readline state variables BEFORE executing the widget.
    std::string origBuf = *ctx.buf;
    size_t origCur = *ctx.cursor;
    st.vars["BUFFER"] = origBuf;
    st.vars["LBUFFER"] = origBuf.substr(0, std::min(origCur, origBuf.size()));
    st.vars["RBUFFER"] = origBuf.substr(std::min(origCur, origBuf.size()));
    st.vars["CURSOR"] = std::to_string(origCur);
    st.vars["POSTDISPLAY"] = ctx.postDisplay;
    st.vars["READLINE_LINE"] = origBuf;
    st.vars["READLINE_POINT"] = std::to_string(origCur);
    st.vars["READLINE_MARK"] = "0";
    ::setenv("READLINE_LINE", origBuf.c_str(), 1);
    ::setenv("READLINE_POINT", std::to_string(origCur).c_str(), 1);
    ::setenv("READLINE_MARK", "0", 1);

    struct LivePtrGuard {
        LiveEditorContext* prev;
        explicit LivePtrGuard(LiveEditorContext* c) : prev(g_liveCtx) { g_liveCtx = c; }
        ~LivePtrGuard() { g_liveCtx = prev; }
    } liveGuard(&ctx);

    std::string fn = lookupWidget(binding.action);
    if (!fn.empty()) {
        callNamedFunction(fn, {}, st);
    } else if (st.functions.count(binding.action)) {
        callNamedFunction(binding.action, {}, st);
    } else {
        execSourceInState(binding.action, st, /*retainAst=*/true);
    }

    // Sync back any edits made via BUFFER/LBUFFER/RBUFFER/CURSOR or READLINE_LINE/READLINE_POINT
    // (unless `commandline` already mutated *ctx.buf directly!).
    bool directBufEdited = (*ctx.buf != origBuf || *ctx.cursor != origCur);
    if (!directBufEdited) {
        if (st.vars["BUFFER"] != origBuf) {
            *ctx.buf = st.vars["BUFFER"];
            *ctx.cursor = std::min(*ctx.cursor, ctx.buf->size());
            ctx.needsRedraw = true;
        } else if (st.vars["LBUFFER"] != origBuf.substr(0, std::min(origCur, origBuf.size())) ||
                   st.vars["RBUFFER"] != origBuf.substr(std::min(origCur, origBuf.size()))) {
            *ctx.buf = st.vars["LBUFFER"] + st.vars["RBUFFER"];
            *ctx.cursor = st.vars["LBUFFER"].size();
            ctx.needsRedraw = true;
        } else if (st.vars["READLINE_LINE"] != origBuf) {
            *ctx.buf = st.vars["READLINE_LINE"];
            *ctx.cursor = std::min(*ctx.cursor, ctx.buf->size());
            ctx.needsRedraw = true;
        }
        if (st.vars["CURSOR"] != std::to_string(origCur)) {
            long nc = std::strtol(st.vars["CURSOR"].c_str(), nullptr, 10);
            if (nc < 0) nc = 0;
            *ctx.cursor = std::min((size_t)nc, ctx.buf->size());
            ctx.needsRedraw = true;
        } else if (st.vars["READLINE_POINT"] != std::to_string(origCur)) {
            long nc = std::strtol(st.vars["READLINE_POINT"].c_str(), nullptr, 10);
            if (nc < 0) nc = 0;
            *ctx.cursor = std::min((size_t)nc, ctx.buf->size());
            ctx.needsRedraw = true;
        }
    }
    if (st.vars["POSTDISPLAY"] != ctx.postDisplay) {
        ctx.postDisplay = st.vars["POSTDISPLAY"];
        ctx.needsRedraw = true;
    }
    ctx.needsRedraw = true;
    return true;
}

void addGhostProvider(const std::string& fnOrCmd) {
    if (!fnOrCmd.empty() && std::find(g_ghostProviders.begin(), g_ghostProviders.end(), fnOrCmd) == g_ghostProviders.end())
        g_ghostProviders.push_back(fnOrCmd);
}
void clearGhostProviders() { g_ghostProviders.clear(); }

std::string queryGhostProviders(const std::string& buf, size_t cursor, ShellState& state) {
    if (g_ghostProviders.empty() || buf.empty()) return "";
    state.vars["ARK_GHOST_BUFFER"] = buf;
    state.vars["ARK_GHOST_CURSOR"] = std::to_string(cursor);
    for (const auto& prov : g_ghostProviders) {
        std::string out = captureCommandOutput(prov, state);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        if (!out.empty()) {
            // If provider returned full line extending buf, return the suffix.
            if (out.size() > buf.size() && out.compare(0, buf.size(), buf) == 0)
                return out.substr(buf.size());
            return out;
        }
    }
    return "";
}

void addHighlightRule(const std::string& pattern, const std::string& colorSpec) {
    if (pattern.empty()) return;
    g_highlightRules.push_back(HighlightRule{pattern, parseColorAnsi(colorSpec)});
}
const std::vector<HighlightRule>& highlightRules() { return g_highlightRules; }

// Builtin `bind`: full Bash Readline + Fish + Ark native support:
//   bind 'set var val' | bind '"\e[A": history-search-backward' | bind -x '"\C-r": fn'
//   bind -l | -p | -P | -s | -S | -v | -V | -X | -m keymap | -r key | -q fn | -u fn | -f file
int b_bind(const std::vector<std::string>& argv, ShellState&) {
    static const std::vector<std::string> kRlFuncs = {
        "abort", "accept-line", "backward-char", "backward-delete-char", "backward-kill-line",
        "backward-kill-word", "backward-word", "beginning-of-history", "beginning-of-line",
        "capitalize-word", "clear-screen", "complete", "delete-char", "downcase-word",
        "edit-and-execute-command", "end-of-history", "end-of-line", "forward-char",
        "forward-search-history", "forward-word", "history-search-backward", "history-search-forward",
        "kill-line", "kill-word", "menu-complete", "next-history", "previous-history",
        "redraw-current-line", "reverse-search-history", "self-insert", "transpose-chars",
        "unix-line-discard", "unix-word-rubout", "upcase-word", "yank"
    };
    bool optL = false, optP = false, optCapP = false, optS = false, optCapS = false;
    bool optV = false, optCapV = false, optCapX = false, optX = false, optR = false;
    std::string keymap = "emacs", queryFn, unbindFn, initFile;
    std::vector<std::string> specs;

    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "--") { for (size_t k = i + 1; k < argv.size(); k++) specs.push_back(argv[k]); break; }
        if (a.size() >= 2 && a[0] == '-') {
            bool allKnown = true;
            for (size_t k = 1; k < a.size(); k++) {
                char f = a[k];
                if (f == 'l') optL = true;
                else if (f == 'p') optP = true;
                else if (f == 'P') optCapP = true;
                else if (f == 's') optS = true;
                else if (f == 'S') optCapS = true;
                else if (f == 'v') optV = true;
                else if (f == 'V') optCapV = true;
                else if (f == 'X') optCapX = true;
                else if (f == 'x') optX = true;
                else if (f == 'r' || f == 'e') optR = true;
                else if ((f == 'm' || f == 'M') && i + 1 < argv.size()) { keymap = normKeymapName(argv[++i]); break; }
                else if (f == 'q' && i + 1 < argv.size()) { queryFn = argv[++i]; break; }
                else if (f == 'u' && i + 1 < argv.size()) { unbindFn = argv[++i]; break; }
                else if (f == 'f' && i + 1 < argv.size()) { initFile = argv[++i]; break; }
                else { allKnown = false; break; }
            }
            if (allKnown) continue;
        }
        specs.push_back(a);
    }

    auto& kmMap = (keymap == "emacs") ? g_bindings : g_keymapBindings[keymap];

    auto processReadlineSpec = [&](const std::string& rawLine, bool forceShellCmd) {
        size_t a = rawLine.find_first_not_of(" \t\r\n");
        if (a == std::string::npos || rawLine[a] == '#') return;
        std::string line = rawLine.substr(a);
        // `set <var> <val>`
        if (line.rfind("set ", 0) == 0 || line.rfind("set\t", 0) == 0) {
            size_t vs = line.find_first_not_of(" \t", 3);
            if (vs == std::string::npos) return;
            size_t ve = line.find_first_of(" \t", vs);
            if (ve == std::string::npos) return;
            std::string vname = line.substr(vs, ve - vs);
            size_t vals = line.find_first_not_of(" \t", ve);
            if (vals == std::string::npos) return;
            size_t vale = line.find_last_not_of(" \t\r\n");
            setReadlineVar(vname, line.substr(vals, vale - vals + 1));
            return;
        }
        // Parse `"keyseq": rhs` or `keyseq: rhs`
        std::string keyPart, rhsPart;
        if (line[0] == '"') {
            size_t j = 1;
            while (j < line.size()) {
                if (line[j] == '\\' && j + 1 < line.size()) { j += 2; continue; }
                if (line[j] == '"') break;
                j++;
            }
            if (j >= line.size()) return;
            keyPart = line.substr(1, j - 1);
            size_t col = line.find(':', j + 1);
            if (col == std::string::npos) return;
            rhsPart = line.substr(col + 1);
        } else {
            size_t col = line.find(':');
            if (col == std::string::npos) return;
            keyPart = line.substr(0, col);
            rhsPart = line.substr(col + 1);
        }
        size_t rs = rhsPart.find_first_not_of(" \t");
        if (rs == std::string::npos) return;
        size_t re = rhsPart.find_last_not_of(" \t\r\n");
        rhsPart = rhsPart.substr(rs, re - rs + 1);
        bool isQuotedRhs = rhsPart.size() >= 2 &&
                           ((rhsPart.front() == '"' && rhsPart.back() == '"') ||
                            (rhsPart.front() == '\'' && rhsPart.back() == '\''));
        std::string action = isQuotedRhs ? rhsPart.substr(1, rhsPart.size() - 2) : rhsPart;
        bool isMacro = (!forceShellCmd && isQuotedRhs);
        std::string rawSeq = parseKeySpec(keyPart);
        if (rawSeq.empty()) return;
        kmMap[rawSeq] = KeyBinding{rawSeq, keyPart, action, isMacro, forceShellCmd};
    };

    if (!initFile.empty()) {
        std::ifstream f(initFile);
        if (!f.is_open()) { std::cerr << "bind: " << initFile << ": cannot read\n"; return 1; }
        std::string ln;
        while (std::getline(f, ln)) processReadlineSpec(ln, false);
        return 0;
    }
    if (optL) {
        for (const auto& fn : kRlFuncs) std::cout << fn << "\n";
        return 0;
    }
    if (optV || optCapV) {
        std::vector<std::string> keys;
        for (const auto& kv : rlVars()) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) {
            if (optV) std::cout << "set " << k << " " << rlVars()[k] << "\n";
            else std::cout << k << " is set to `" << rlVars()[k] << "'\n";
        }
        return 0;
    }
    if (!queryFn.empty()) {
        std::vector<std::string> keys;
        for (const auto& [raw, kb] : kmMap)
            if (!kb.isMacro && !kb.isShellCmd && kb.action == queryFn) keys.push_back("\"" + formatRlKey(raw) + "\"");
        if (keys.empty()) { std::cout << queryFn << " is not bound to any keys.\n"; return 0; }
        std::cout << queryFn << " can be invoked via ";
        for (size_t k = 0; k < keys.size(); k++) { if (k) std::cout << ", "; std::cout << keys[k]; }
        std::cout << ".\n";
        return 0;
    }
    if (!unbindFn.empty()) {
        for (auto it = kmMap.begin(); it != kmMap.end(); ) {
            if (!it->second.isMacro && !it->second.isShellCmd && it->second.action == unbindFn) it = kmMap.erase(it);
            else ++it;
        }
        return 0;
    }
    if (optR) {
        for (const auto& sp : specs) {
            std::string raw = parseKeySpec(sp);
            kmMap.erase(raw);
        }
        return 0;
    }
    if (optP || optCapP || optS || optCapS || optCapX) {
        for (const auto& [raw, kb] : kmMap) {
            std::string fk = formatRlKey(raw);
            if (optCapX && kb.isShellCmd) {
                std::cout << "\"" << fk << "\": \"" << kb.action << "\"\n";
            } else if ((optS || optCapS) && kb.isMacro) {
                if (optS) std::cout << "\"" << fk << "\": \"" << kb.action << "\"\n";
                else std::cout << "\"" << fk << "\" outputs \"" << kb.action << "\"\n";
            } else if ((optP || optCapP) && !kb.isMacro && !kb.isShellCmd) {
                if (optP) std::cout << "\"" << fk << "\": " << kb.action << "\n";
                else std::cout << kb.action << " can be found on \"" << fk << "\".\n";
            }
        }
        return 0;
    }
    if (specs.empty()) return 0;
    if (optX) {
        for (const auto& sp : specs) processReadlineSpec(sp, true);
        return 0;
    }
    if (specs.size() == 1) {
        processReadlineSpec(specs[0], false);
        return 0;
    }
    // Fish / Ark form: `bind <key> <action...>`
    // Recognize built-in editor widget names when passed as a single token so
    // `bind '\ck' kill-line` runs the native widget instead of spawning a command.
    std::string action = specs[1];
    for (size_t k = 2; k < specs.size(); k++) action += " " + specs[k];
    bool isWidget = (specs.size() == 2) &&
                    (std::find(kRlFuncs.begin(), kRlFuncs.end(), action) != kRlFuncs.end() ||
                     action == "up-line-or-history" || action == "down-line-or-history" ||
                     action == "history-beginning-search-backward" || action == "history-beginning-search-forward" ||
                     action == "send-break" || action == "cancel" || action == "repaint" ||
                     action == "redisplay" || action == "reset-prompt" || action == "noop" ||
                     action == "do-nothing" || !lookupWidget(action).empty());
    bindKey(specs[0], action, false, !isWidget);
    return 0;
}

// Zsh `bindkey [-s|-r|-e|-v|-M map] [key [widget]]`
int b_bindkey(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) {
        std::cerr << "bindkey: zsh syntax disabled (set ARK_SYNTAX_ZSH=auto)\n";
        return 1;
    }
    if (argv.size() == 1 || (argv.size() == 2 && argv[1] == "-L")) {
        for (const auto& b : allBindings())
            std::cout << "bindkey " << (b.isMacro ? "-s " : "") << "'" << b.display << "' " << b.action << "\n";
        return 0;
    }
    bool macro = false, remove = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-s") macro = true;
        else if (argv[i] == "-r") remove = true;
        else if (argv[i] == "-e") { state.optEmacs = true; state.optVi = false; state.shellOpts["keymap_emacs"] = true; state.shellOpts["keymap_vi"] = false; }
        else if (argv[i] == "-v") { state.optVi = true; state.optEmacs = false; state.shellOpts["keymap_vi"] = true; state.shellOpts["keymap_emacs"] = false; }
        else if (argv[i] == "-M" && i + 1 < argv.size()) { i++; }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (remove) {
        if (i < argv.size()) unbindKey(argv[i]);
        return 0;
    }
    if (i + 1 < argv.size()) {
        bindKey(argv[i], argv[i + 1], macro, false);
    }
    return 0;
}

// Zsh `zle [-N widget [fn] | -R | reset-prompt | accept-line | widget]`
int b_zle(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    if (argv.size() < 2) return 0;
    if (argv[1] == "-N") {
        if (argv.size() < 3) return 1;
        registerWidget(argv[2], argv.size() >= 4 ? argv[3] : argv[2]);
        return 0;
    }
    if (argv[1] == "-R" || argv[1] == "reset-prompt" || argv[1] == ".reset-prompt" ||
        argv[1] == "redisplay" || argv[1] == ".redisplay") {
        if (g_liveCtx) {
            g_liveCtx->needsRedraw = true;
            if (argv[1] == "reset-prompt" || argv[1] == ".reset-prompt") g_liveCtx->resetPrompt = true;
        }
        return 0;
    }
    if (argv[1] == "-l") {
        for (const auto& [w, f] : g_widgets) std::cout << w << " (" << f << ")\n";
        return 0;
    }
    if (argv[1] == "-F") {
        size_t idx = 2;
        bool listFmt = false;
        if (idx < argv.size() && (argv[idx] == "-L" || argv[idx] == "-w")) {
            listFmt = (argv[idx] == "-L");
            idx++;
        }
        if (idx >= argv.size()) {
            for (const auto& [wfd, wfn] : g_asyncFdWatchers) {
                if (listFmt) std::cout << "zle -F " << wfd << " " << wfn << "\n";
                else std::cout << wfd << " " << wfn << "\n";
            }
            return 0;
        }
        int fd = std::atoi(argv[idx].c_str());
        if (idx + 1 >= argv.size()) {
            g_asyncFdWatchers.erase(fd);
            return 0;
        }
        std::string cb = argv[idx + 1];
        if (fd >= 0) {
            g_asyncFdWatchers[fd] = cb;
            if (!g_liveCtx) {
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLIN | POLLHUP;
                int pr = ::poll(&pfd, 1, 100);
                if (pr > 0) {
                    std::string errStr = (pfd.revents & POLLERR) ? "err"
                                       : ((pfd.revents & POLLHUP) && !(pfd.revents & POLLIN) ? "hup" : "");
                    std::vector<std::string> cbArgs{argv[idx]};
                    if (!errStr.empty()) cbArgs.push_back(errStr);
                    callNamedFunction(cb, cbArgs, state);
                    if (fcntl(fd, F_GETFD) < 0) g_asyncFdWatchers.erase(fd);
                }
            }
        }
        return 0;
    }
    if (g_liveCtx) {
        if (runBuiltinWidget(argv[1], *g_liveCtx)) return 0;
        std::string fn = lookupWidget(argv[1]);
        if (!fn.empty()) return callNamedFunction(fn, {}, state);
    }
    return 0;
}

// Fish `commandline [-b|-c|-C|-i|-r|-a|-t|-f action] [text]`
int b_commandline(const std::vector<std::string>& argv, ShellState& state) {
    std::string fallbackBuf = state.vars.count("BUFFER") ? state.vars["BUFFER"] : "";
    size_t fallbackCur = state.vars.count("CURSOR") ? (size_t)std::max(0L, std::strtol(state.vars["CURSOR"].c_str(), nullptr, 10)) : fallbackBuf.size();
    std::string& buf = (g_liveCtx && g_liveCtx->buf) ? *g_liveCtx->buf : fallbackBuf;
    size_t& cur = (g_liveCtx && g_liveCtx->cursor) ? *g_liveCtx->cursor : fallbackCur;

    bool replace = false, insert = false, append = false, cutAtCur = false, curToken = false, showCur = false;
    bool tokenize = false, tokensExpanded = false, showLine = false, isValid = false, curProc = false;
    std::string funcAction;
    std::vector<std::string> texts;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "-r" || a == "--replace") replace = true;
        else if (a == "-i" || a == "--insert") insert = true;
        else if (a == "-a" || a == "--append") append = true;
        else if (a == "-c" || a == "--cut-at-cursor") cutAtCur = true;
        else if (a == "-t" || a == "--current-token") curToken = true;
        else if (a == "-C" || a == "--cursor") showCur = true;
        else if (a == "-o" || a == "--tokenize") tokenize = true;
        else if (a == "-x" || a == "--tokens-expanded") { tokenize = true; tokensExpanded = true; }
        else if (a == "-L" || a == "--line") showLine = true;
        else if (a == "--is-valid") isValid = true;
        else if (a == "-p" || a == "--current-process") curProc = true;
        else if (a == "-b" || a == "--current-buffer" || a == "-j" || a == "--current-job") {}
        else if ((a == "-f" || a == "--function") && i + 1 < argv.size()) funcAction = argv[++i];
        else if (a == "--") { for (size_t k = i + 1; k < argv.size(); k++) texts.push_back(argv[k]); break; }
        else if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
            for (size_t k = 1; k < a.size(); k++) {
                if (a[k] == 'r') replace = true;
                else if (a[k] == 'i') insert = true;
                else if (a[k] == 'a') append = true;
                else if (a[k] == 'c') cutAtCur = true;
                else if (a[k] == 't') curToken = true;
                else if (a[k] == 'C') showCur = true;
                else if (a[k] == 'o') tokenize = true;
                else if (a[k] == 'x') { tokenize = true; tokensExpanded = true; }
                else if (a[k] == 'L') showLine = true;
                else if (a[k] == 'p') curProc = true;
            }
        } else if (!a.empty() && a[0] == '-') {} // ignore unknown long flags permissively
        else texts.push_back(a);
    }

    if (isValid) {
        // Return 0 if buffer quotes/parens/brackets are balanced, 2 if incomplete, 1 on mismatch.
        bool inS = false, inD = false; int par = 0;
        for (size_t k = 0; k < buf.size(); k++) {
            char ch = buf[k];
            if (ch == '\\' && !inS && k + 1 < buf.size()) { k++; continue; }
            if (ch == '\'' && !inD) inS = !inS;
            else if (ch == '"' && !inS) inD = !inD;
            else if (!inS && !inD) { if (ch == '(') par++; else if (ch == ')') { if (--par < 0) return 1; } }
        }
        return (inS || inD || par != 0) ? 2 : 0;
    }
    if (showLine) {
        size_t ln = 1;
        for (size_t k = 0; k < std::min(cur, buf.size()); k++) if (buf[k] == '\n') ln++;
        std::cout << ln << "\n";
        return 0;
    }
    if (!funcAction.empty()) {
        if (g_liveCtx) runBuiltinWidget(funcAction, *g_liveCtx);
        return 0;
    }
    if (showCur) {
        if (!texts.empty()) {
            long nc = std::strtol(texts[0].c_str(), nullptr, 10);
            if (nc < 0) nc = 0;
            cur = std::min((size_t)nc, buf.size());
            state.vars["CURSOR"] = std::to_string(cur);
            if (g_liveCtx) g_liveCtx->needsRedraw = true;
        } else {
            std::cout << cur << "\n";
        }
        return 0;
    }
    if (!texts.empty() || replace) {
        std::string joined;
        for (size_t k = 0; k < texts.size(); k++) { if (k) joined += " "; joined += texts[k]; }
        if (insert) {
            buf.insert(std::min(cur, buf.size()), joined);
            cur += joined.size();
        } else if (append) {
            buf += joined;
            cur = buf.size();
        } else {
            buf = joined;
            cur = buf.size();
        }
        state.vars["BUFFER"] = buf;
        state.vars["CURSOR"] = std::to_string(cur);
        if (g_liveCtx) g_liveCtx->needsRedraw = true;
        return 0;
    }
    std::string view = cutAtCur ? buf.substr(0, std::min(cur, buf.size())) : buf;
    if (curProc) {
        // Trim to current pipeline/semicolon segment around cursor
        size_t sep = view.find_last_of(";|&");
        if (sep != std::string::npos) view = view.substr(sep + 1);
    }
    if (tokenize) {
        std::vector<std::string> toks;
        std::string curT; bool inS = false, inD = false, has = false;
        for (size_t k = 0; k < view.size(); k++) {
            char ch = view[k];
            if (ch == '\\' && !inS && k + 1 < view.size()) { curT += view[++k]; has = true; continue; }
            if (ch == '\'' && !inD) { inS = !inS; has = true; continue; }
            if (ch == '"' && !inS) { inD = !inD; has = true; continue; }
            if (!inS && !inD && std::isspace((unsigned char)ch)) {
                if (has) { toks.push_back(curT); curT.clear(); has = false; }
                continue;
            }
            curT += ch; has = true;
        }
        if (has) toks.push_back(curT);
        for (auto& t : toks) {
            if (tokensExpanded) t = expandWord(t, state);
            std::cout << t << "\n";
        }
        return 0;
    }
    if (curToken) {
        size_t pos = std::min(cur, view.size());
        size_t st = pos;
        while (st > 0 && !std::isspace((unsigned char)view[st - 1])) st--;
        size_t en = pos;
        while (en < view.size() && !std::isspace((unsigned char)view[en])) en++;
        std::cout << view.substr(st, en - st) << "\n";
    } else {
        std::cout << view << "\n";
    }
    return 0;
}

} // namespace arkedit

// ============================================================================
//  arkchrome — Custom Chrome Pills Registry
// ============================================================================
namespace arkchrome {
namespace {
std::vector<CustomPill> g_pills;
} // namespace

void addPill(const std::string& slot, const std::string& id, const std::string& textOrFn,
             const std::string& colorSpec, bool dynamic) {
    removePill(id);
    CustomPill p;
    p.id = id;
    p.slot = slot;
    p.colorAnsi = parseColorAnsi(colorSpec);
    if (dynamic) p.fn = textOrFn;
    else p.text = textOrFn;
    g_pills.push_back(std::move(p));
}

bool setPillText(const std::string& id, const std::string& text) {
    for (auto& p : g_pills) {
        if (p.id == id) { p.text = text; return true; }
    }
    return false;
}

bool removePill(const std::string& id) {
    auto it = std::remove_if(g_pills.begin(), g_pills.end(), [&](const CustomPill& p) { return p.id == id; });
    if (it == g_pills.end()) return false;
    g_pills.erase(it, g_pills.end());
    return true;
}

std::vector<CustomPill> pillsForSlot(const std::string& slot) {
    std::vector<CustomPill> out;
    for (const auto& p : g_pills) {
        if (p.slot == slot && !p.text.empty()) out.push_back(p);
    }
    return out;
}

void refreshPills(ShellState& state) {
    for (auto& p : g_pills) {
        if (p.fn.empty()) continue;
        std::string out = captureCommandOutput(p.fn, state);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        p.text = out;
    }
}

int b_ark_chrome(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2 || argv[1] == "list") {
        for (const auto& p : g_pills) {
            std::cout << p.slot << "  " << p.id << "  "
                      << (p.fn.empty() ? ("text='" + p.text + "'") : ("fn='" + p.fn + "' -> '" + p.text + "'"))
                      << "\n";
        }
        return 0;
    }
    const std::string& sub = argv[1];
    if (sub == "add" && argv.size() >= 5) {
        // ark-chrome add <top|bottom-left|bottom-right> <id> <text-or-cmd> [--fn] [--color=cyan]
        std::string slot = argv[2], id = argv[3], body = argv[4], color = "cyan";
        bool dyn = false;
        for (size_t i = 5; i < argv.size(); i++) {
            if (argv[i] == "--fn" || argv[i] == "--dynamic") dyn = true;
            else if (argv[i].rfind("--color=", 0) == 0) color = argv[i].substr(8);
            else if (argv[i] == "--color" && i + 1 < argv.size()) color = argv[++i];
            else color = argv[i];
        }
        addPill(slot, id, body, color, dyn);
        if (dyn) refreshPills(state);
        return 0;
    }
    if (sub == "set" && argv.size() >= 4) {
        return setPillText(argv[2], argv[3]) ? 0 : 1;
    }
    if ((sub == "remove" || sub == "rm") && argv.size() >= 3) {
        return removePill(argv[2]) ? 0 : 1;
    }
    if (sub == "refresh") {
        refreshPills(state);
        return 0;
    }
    std::cerr << "usage: ark-chrome <add|set|remove|list|refresh> ...\n";
    return 2;
}

} // namespace arkchrome
