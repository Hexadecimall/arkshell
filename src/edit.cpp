#include "edit.h"
#include "compat.h"
#include "completer.h"
#include "hooks.h"
#include "platform.h"
#include "scrollback_session.h"
#include "chrome.h"
#include "complete.h"
#include "arkfeatures.h"
#include "exec.h"
#include "highlight.h"
#include "input.h"
#include "nvim_mode.h"
#include "plugins.h"
#include "pwsh_compat.h"
#include "win_compat.h"
#include <regex>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <iostream>
#include <thread>
#ifndef _WIN32
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>
#endif

// Current terminal width in columns (fallback 80 if unknown). Read fresh each
// redraw so a resize is handled without restarting the line. Routed through the
// platform layer (POSIX ioctl / Windows GetConsoleScreenBufferInfo).
static int terminalCols() {
    return platform::terminalWidth(80);
}

// The termios/console-mode mechanics now live in platform::enterRawMode /
// leaveRawMode (see platform.h). The IEXTEN/IXON reasoning that used to be here
// is preserved in the POSIX backend's enterRawMode().
RawMode::RawMode() { saved = platform::enterRawMode(); }
RawMode::~RawMode() { platform::leaveRawMode(saved); }

static std::atomic<bool> g_tick{false};
static std::atomic<bool> g_winch{false};
static bool g_readLineCancelled = false;
static bool g_readLineCancelledByCtrlC = false;
static std::string g_readLineCancelledText;
static std::string g_readLineLastPrompt;

bool readLineWasCancelled() { return g_readLineCancelled; }
bool readLineCancelledByCtrlC() { return g_readLineCancelledByCtrlC; }
std::string readLineCancelledText() { return g_readLineCancelledText; }
std::string readLineLastPrompt() { return g_readLineLastPrompt; }

static void installResizeHandlerOnce() {
#ifndef _WIN32
    static std::atomic<bool> installed{false};
    if (installed.exchange(true)) return;
    struct sigaction sw;
    std::memset(&sw, 0, sizeof(sw));
    sw.sa_handler = [](int) {
        g_tick.store(true, std::memory_order_relaxed);
        g_winch.store(true, std::memory_order_relaxed);
    };
    sigemptyset(&sw.sa_mask);
    sw.sa_flags = 0;
    sigaction(SIGWINCH, &sw, nullptr);
#endif
}

void installIdleTicker() {
#ifdef _WIN32
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    std::thread([]() {
        int lastR = 0, lastC = 0;
        platform::terminalSize(lastR, lastC);
        int tenths = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            int r = 0, c = 0;
            if (platform::terminalSize(r, c) && (r != lastR || c != lastC)) {
                lastR = r; lastC = c;
                g_tick.store(true, std::memory_order_relaxed);
                g_winch.store(true, std::memory_order_relaxed);
                tenths = 0;
                continue;
            }
            if (++tenths >= 10) {
                tenths = 0;
                g_tick.store(true, std::memory_order_relaxed);
            }
        }
    }).detach();
#else
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = [](int) { g_tick.store(true, std::memory_order_relaxed); };
    sigemptyset(&sa.sa_mask);
    // Deliberately NOT SA_RESTART: this must interrupt a blocking read() so
    // the loop below gets a chance to check the flag even while sitting idle
    // waiting for the next keystroke.
    sa.sa_flags = 0;
    sigaction(SIGALRM, &sa, nullptr);

    installResizeHandlerOnce();

    struct itimerval timer;
    timer.it_value.tv_sec = 1;
    timer.it_value.tv_usec = 0;
    timer.it_interval.tv_sec = 1;
    timer.it_interval.tv_usec = 0;
    setitimer(ITIMER_REAL, &timer, nullptr);
#endif
}

// Reads exactly one byte, transparently retrying on EINTR (SIGALRM/SIGWINCH
// landing mid-syscall). Used for every raw read in this file so a
// badly-timed signal can never truncate a multi-byte escape sequence --
// the outer loop in readLine() is what checks g_tick, once per full
// keystroke/action, not here.
// Routed through the shared FIFO (arkinput) so the chrome's DSR cursor query and
// this editor never steal each other's bytes -- see input.h.
static ssize_t readByte(char& out) {
    return (ssize_t)arkinput::readByte(out, /*retryEINTR=*/true);
}

// True if a byte is already available (or arrives within `timeoutMs`) on
// stdin. A real escape SEQUENCE (arrow keys etc.) arrives as a fast burst --
// the terminal constructs and sends the whole multi-byte sequence for one
// physical keypress essentially at once -- while a standalone Escape key
// press sends JUST the 0x1B byte, with nothing following. Used to
// distinguish the two instead of blocking forever waiting for continuation
// bytes that, for a standalone Escape, will never arrive on their own (real
// bug found live: pressing bare Escape hung ark's line editor indefinitely).
static bool byteAvailableSoon(int timeoutMs) {
    return arkinput::available(timeoutMs);
}

// Move cursor left past any whitespace then the whole preceding word --
// matches readline's backward-word (Alt+B / Alt+Left / Meta-b).
static void moveWordBackward(const std::string& buf, size_t& cursor) {
    while (cursor > 0 && std::isspace((unsigned char)buf[cursor - 1])) cursor--;
    while (cursor > 0 && !std::isspace((unsigned char)buf[cursor - 1])) cursor--;
}

// Move cursor right past the current word then any following whitespace --
// matches readline's forward-word (Alt+F / Alt+Right / Meta-f).
static void moveWordForward(const std::string& buf, size_t& cursor) {
    while (cursor < buf.size() && std::isspace((unsigned char)buf[cursor])) cursor++;
    while (cursor < buf.size() && !std::isspace((unsigned char)buf[cursor])) cursor++;
}

// The index (into history.lines()) of the position Ctrl-W should erase back
// to -- same traversal as moveWordBackward, but as a query rather than a
// mutation, since the kill needs both the target position AND the erased
// text (saved for Ctrl-Y).
static size_t wordBackwardIndex(const std::string& buf, size_t cursor) {
    size_t i = cursor;
    while (i > 0 && std::isspace((unsigned char)buf[i - 1])) i--;
    while (i > 0 && !std::isspace((unsigned char)buf[i - 1])) i--;
    return i;
}

std::optional<std::string> readLine(const std::string& prompt, History& history,
                                     const std::function<void()>& onIdleTick,
                                     const std::function<bool(const std::string&)>& isValidCommand,
                                     const std::function<void()>& onJobsPanel,
                                     ShellState* state,
                                     const std::string& rightPromptInit,
                                     const std::function<std::pair<std::string, std::string>()>& rebuildPrompt) {
    g_readLineCancelled = false;
    g_readLineCancelledByCtrlC = false;
    g_readLineCancelledText.clear();
    g_readLineLastPrompt = prompt;
    RawMode raw;
    struct BracketedPasteGuard {
        bool active = false;
        explicit BracketedPasteGuard(bool enable) : active(enable) {
            if (active) { std::cout << "\x1b[?2004h" << std::flush; }
        }
        void pause() { if (active) { std::cout << "\x1b[?2004l" << std::flush; } }
        void resume() { if (active) { std::cout << "\x1b[?2004h" << std::flush; } }
        ~BracketedPasteGuard() { if (active) { std::cout << "\x1b[?2004l" << std::flush; } }
    } pasteGuard(isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) && isatty(STDERR_FILENO));
    std::string rightPrompt = rightPromptInit;
    int jobsKeyByte = -1;
    if (const char* jk = getenv("ARK_JOBS_KEY")) { int v = atoi(jk); if (v >= 0 && v < 32) jobsKeyByte = v; }
    std::string buf;
    size_t cursor = 0;
    int histIndex = (int)history.lines().size();
    std::string pendingLine;
    std::string killBuffer;

    static std::string s_nvimYankReg;
    arknvim::Engine nvim;
    nvim.yankReg = s_nvimYankReg;
    bool nvimInsertUndoArmed = false;
    auto nvimActive = [&]() -> bool { return arknvim::isNvimEditModeEnabled(state); };
    struct CursorShapeGuard {
        bool touched = false;
        arknvim::Engine* eng = nullptr;
        std::string* yankOut = nullptr;
        void apply(const char* seq) {
            if (!seq || !*seq) return;
            std::cout << seq << std::flush;
            touched = true;
        }
        ~CursorShapeGuard() {
            if (eng && yankOut) *yankOut = eng->yankReg;
            if (touched) std::cout << "\x1b[0 q" << std::flush;
        }
    } cursorShape{false, &nvim, &s_nvimYankReg};
    auto syncNvimModeUi = [&]() {
        if (!nvimActive()) return;
        if (state) state->vars["ARK_NVIM_MODE"] = nvim.modeName();
        if (isatty(STDERR_FILENO) && isatty(STDOUT_FILENO) && pasteGuard.active) cursorShape.apply(nvim.cursorShapeSeq());
    };
    if (nvimActive()) {
        if (state) state->vars["ARK_NVIM_MODE"] = "INSERT";
        if (pasteGuard.active) cursorShape.apply(nvim.cursorShapeSeq());
    }

    std::string prefixSearchAnchor;
    int prefixSearchCursor = -1;
    arkedit::LiveEditorContext liveCtx{&buf, &cursor, &killBuffer, state, false, false, false, false, false, "",
        [&](bool backward) {
            const auto& lines = history.lines();
            if (lines.empty()) return;
            // Prefix = text before cursor (when starting a fresh search)
            if (prefixSearchCursor < 0 || prefixSearchCursor != histIndex) {
                prefixSearchAnchor = buf.substr(0, cursor);
                if (histIndex == (int)lines.size()) pendingLine = buf;
            }
            const std::string& pfx = prefixSearchAnchor;
            if (backward) {
                for (int k = histIndex - 1; k >= 0; k--) {
                    if (pfx.empty() || lines[(size_t)k].rfind(pfx, 0) == 0) {
                        histIndex = k;
                        prefixSearchCursor = k;
                        buf = lines[(size_t)k];
                        cursor = pfx.empty() ? buf.size() : std::min(pfx.size(), buf.size());
                        return;
                    }
                }
            } else {
                for (int k = histIndex + 1; k < (int)lines.size(); k++) {
                    if (pfx.empty() || lines[(size_t)k].rfind(pfx, 0) == 0) {
                        histIndex = k;
                        prefixSearchCursor = k;
                        buf = lines[(size_t)k];
                        cursor = pfx.empty() ? buf.size() : std::min(pfx.size(), buf.size());
                        return;
                    }
                }
                histIndex = (int)lines.size();
                prefixSearchCursor = -1;
                buf = pendingLine;
                cursor = std::min(pfx.size(), buf.size());
            }
        },
        [&](bool prev) {
            const auto& lines = history.lines();
            if (prev) {
                if (histIndex > 0) {
                    if (histIndex == (int)lines.size()) pendingLine = buf;
                    histIndex--;
                    buf = lines[(size_t)histIndex];
                    cursor = buf.size();
                }
            } else {
                if (histIndex < (int)lines.size()) {
                    histIndex++;
                    buf = (histIndex == (int)lines.size()) ? pendingLine : lines[(size_t)histIndex];
                    cursor = buf.size();
                }
            }
        }};
    struct LiveCtxGuard {
        arkedit::LiveEditorContext* prev;
        explicit LiveCtxGuard(arkedit::LiveEditorContext* c) : prev(arkedit::liveContext()) { arkedit::setLiveContext(c); }
        ~LiveCtxGuard() { arkedit::setLiveContext(prev); }
    } liveCtxGuard(&liveCtx);
    // Live-autocorrect (ARK_LIVE_AUTOCORRECT=1) state: when the command word is
    // a confident typo and you press space, it's fixed in place. justCorrected is
    // true only for the ONE keystroke after a fix, so a single backspace then
    // undoes it (restoring your typo) and acSuppressed keeps us from re-fixing
    // that same word -- until you edit it and type a fresh one.
    bool justCorrected = false;
    size_t acEnd = 0;              // cursor position right after a just-applied fix
    std::string acOriginal;       // the typo, for one-backspace undo
    std::string acSuppressed;     // a word you rejected; don't auto-fix it again

    // Double-tab-to-list: when a Tab produces many candidates, the first Tab
    // shows "N completions -- Tab again to list" instead of dumping them all;
    // a second, consecutive Tab actually lists them. Any other key retracts it.
    bool tabListArmed = false;
    std::string tabHint;   // transient completion hint shown after the buffer

    // Context-Aware Autosuggestions: prefer history entries that were run in
    // THIS directory. Captured once at readLine entry (cwd can't change mid-
    // line without a command running).
    std::string curCwd;
    { char cb[4096]; if (getcwd(cb, sizeof(cb))) curCwd = cb; }

    // Split multi-line prompts (e.g. Starship/Pure/custom 2-line prompts) into
    // `promptLead` (printed once before editing) and `promptTail` (the active
    // editing line that participates in redraw and cursor-column math).
    std::string promptLead, promptTail = prompt;
    if (size_t nl = prompt.rfind('\n'); nl != std::string::npos) {
        std::string rawLead = prompt.substr(0, nl + 1);
        for (size_t k = 0; k < rawLead.size(); k++) {
            if (rawLead[k] == '\n' && (k == 0 || rawLead[k - 1] != '\r')) promptLead += "\r\n";
            else promptLead += rawLead[k];
        }
        promptTail = prompt.substr(nl + 1);
    }

    // Display width of a string: skip ANSI CSI & OSC escape sequences (0 columns)
    // and count UTF-8 code points (1 column each).
    auto dispWidth = [](const std::string& s) -> int {
        int w = 0;
        for (size_t i = 0; i < s.size();) {
            if (s[i] == '\x1b') {
                i++;
                if (i < s.size() && s[i] == '[') { // CSI: ESC [ ... <final @-~>
                    i++;
                    while (i < s.size() && !(s[i] >= '@' && s[i] <= '~')) i++;
                    if (i < s.size()) i++;
                } else if (i < s.size() && s[i] == ']') { // OSC: ESC ] ... (BEL | ESC \)
                    i++;
                    while (i < s.size()) {
                        if (s[i] == '\x07') { i++; break; }
                        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '\\') { i += 2; break; }
                        i++;
                    }
                } else if (i < s.size()) {
                    i++;
                }
                continue;
            }
            if (((unsigned char)s[i] & 0xC0) != 0x80) w++; // count non-continuation bytes
            i++;
        }
        return w;
    };
    auto utf8Prev = [](const std::string& s, size_t pos) -> size_t {
        if (pos == 0) return 0;
        size_t p = pos - 1;
        while (p > 0 && (((unsigned char)s[p] & 0xC0) == 0x80)) p--;
        return p;
    };
    auto utf8Next = [](const std::string& s, size_t pos) -> size_t {
        if (pos >= s.size()) return s.size();
        size_t p = pos + 1;
        while (p < s.size() && (((unsigned char)s[p] & 0xC0) == 0x80)) p++;
        return p;
    };
    auto utf8TruncCols = [](const std::string& s, int maxCols) -> std::string {
        if (maxCols <= 0) return "";
        int colsSeen = 0;
        size_t i = 0;
        while (i < s.size()) {
            size_t next = i + 1;
            while (next < s.size() && (((unsigned char)s[next] & 0xC0) == 0x80)) next++;
            if (colsSeen + 1 > maxCols) break;
            colsSeen++;
            i = next;
        }
        return s.substr(0, i);
    };
    int plen = dispWidth(promptTail);    // active prompt line width
    int rplen = dispWidth(rightPrompt);  // optional right-aligned RPROMPT width
    auto syncScrollPromptLines = [&]() {
        if (!scrollback::enabled()) return;
        int leadN = 0;
        for (char ch : promptLead) if (ch == '\n') leadN++;
        scrollback::setPromptLines(1 + leadN);
    };
    syncScrollPromptLines();

    // When an interactive Readline plugin (like a custom line editor) redirects
    // FD 2 or FD 1 away from the TTY to silence built-in Readline rendering while
    // it draws directly to a saved TTY FD, honor that mute cleanly.
    auto rlMuted = []() -> bool { return !isatty(STDERR_FILENO) || !isatty(STDOUT_FILENO); };

    if (!rlMuted()) {
        std::string initOut = promptLead + promptTail;
        if (rplen > 0) {
            int cols = terminalCols();
            int rcol = cols - rplen - 1;
            if (rcol > plen + 1) {
                initOut += "\r\x1b[" + std::to_string(rcol) + "C" + rightPrompt + "\x1b[0m\r";
                if (plen > 0) initOut += "\x1b[" + std::to_string(plen) + "C";
            }
        }
        std::cout << initOut << std::flush;
    }

    // fish-style autosuggestion: the tail of the most recent history entry
    // that starts with the current buffer, shown as dimmed ghost text after
    // the cursor and accepted with Right-arrow / Ctrl-F / End. Empty if the
    // buffer is empty or nothing in history extends it. Context-aware: a match
    // from the CURRENT directory wins over an equally-recent match elsewhere.
    auto currentSuggestion = [&]() -> std::string {
        if (buf.empty()) return "";
        if (const char* g = getenv("ARK_GHOST_TEXT"); g && std::string(g) == "0") return ""; // config toggle
        const auto& lines = history.lines();
        const auto& cwds = history.cwds();
        std::string fallback; // best match regardless of directory
        for (int i = (int)lines.size() - 1; i >= 0; i--) {
            if (lines[i].size() > buf.size() && lines[i].compare(0, buf.size(), buf) == 0) {
                // A same-directory hit is returned immediately (most recent
                // wins); otherwise remember the first (most recent) hit as the
                // fallback and keep scanning for a cwd-local one.
                if (i < (int)cwds.size() && !cwds[i].empty() && cwds[i] == curCwd)
                    return lines[i].substr(buf.size());
                if (fallback.empty()) fallback = lines[i].substr(buf.size());
            }
        }
        if (!liveCtx.postDisplay.empty()) return liveCtx.postDisplay;
        if (!fallback.empty()) return fallback;
        // Pluggable ghost-text providers (plugins / local AI completion worker).
        if (state) {
            std::string prov = arkedit::queryGhostProviders(buf, cursor, *state);
            if (!prov.empty()) return prov;
        }
        // Extract active command segment tokens (after last | ; && ||) for
        // man-page / --help / PowerShell-cmdlet flag & subcommand ghost text.
        auto extractActiveCmd = [&]() -> std::pair<std::string, std::vector<std::string>> {
            size_t segStart = 0;
            bool inS = false, inD = false;
            for (size_t i = 0; i < cursor && i < buf.size(); i++) {
                char c = buf[i];
                if (c == '\\' && !inS && i + 1 < cursor) { i++; continue; }
                if (c == '\'' && !inD) inS = !inS;
                else if (c == '"' && !inS) inD = !inD;
                else if (!inS && !inD) {
                    if (c == ';' || c == '\n') segStart = i + 1;
                    else if (c == '|' || c == '&') segStart = i + 1;
                }
            }
            std::vector<std::string> toks;
            size_t p = segStart;
            while (p < cursor) {
                while (p < cursor && (buf[p] == ' ' || buf[p] == '\t')) p++;
                if (p >= cursor) break;
                size_t st = p;
                bool qs = false, qd = false;
                while (p < cursor) {
                    char c = buf[p];
                    if (c == '\\' && !qs && p + 1 < cursor) { p += 2; continue; }
                    if (c == '\'' && !qd) qs = !qs;
                    else if (c == '"' && !qs) qd = !qd;
                    else if (!qs && !qd && (c == ' ' || c == '\t')) break;
                    p++;
                }
                toks.push_back(buf.substr(st, p - st));
            }
            // Strip leading VAR=val env assignments
            size_t firstIdx = 0;
            while (firstIdx < toks.size()) {
                const auto& t = toks[firstIdx];
                size_t eq = t.find('=');
                if (eq != std::string::npos && eq > 0 && t[0] != '-' &&
                    t.find('/') == std::string::npos && t.find('\\') == std::string::npos) {
                    firstIdx++;
                } else break;
            }
            if (firstIdx >= toks.size()) return {"", {}};
            std::vector<std::string> out(toks.begin() + (ptrdiff_t)firstIdx, toks.end());
            return {out[0], std::move(out)};
        };

        auto [wordStart, word] = wordUnderCursor(buf, cursor);
        bool cmdPos = isCommandPosition(buf, wordStart);

        // Background-warm man/--help flag cache as soon as the user finishes typing
        // a command (and optional subcommand) followed by whitespace, so typing `-`
        // renders ghost-text flag suggestions instantaneously with zero lag.
        if (!cmdPos && cursor > 0 && (buf[cursor - 1] == ' ' || buf[cursor - 1] == '\t')) {
            auto [cmdName, cwords] = extractActiveCmd();
            if (!cmdName.empty() && (!isValidCommand || isValidCommand(cmdName))) {
                std::string subcmd;
                if (cwords.size() >= 2 && !cwords[1].empty() && cwords[1][0] != '-') subcmd = cwords[1];
                warmupManFlagsAsync(cmdName, subcmd);
            }
        }

        // Live man-page / --help / PowerShell-cmdlet / programmable flag ghost text!
        // Fires once at least one flag character follows `-`/`--` (so bare `-` / `--`
        // + Tab still lists every flag while `--co`, `-rec`, `git commit --am`,
        // `ark-plugin new foo --rust-` render dim ghost text immediately).
        const char* mpOff = getenv("ARK_MANPAGE_COMPLETE");
        bool manOn = !(mpOff && std::string(mpOff) == "0");
        size_t dashLen = 0;
        while (dashLen < word.size() && word[dashLen] == '-') dashLen++;
        if (!cmdPos && dashLen > 0 && dashLen < word.size()) {
            auto [cmdName, cwords] = extractActiveCmd();
            if (!cmdName.empty() && (!isValidCommand || isValidCommand(cmdName))) {
                std::string subcmd;
                if (cwords.size() >= 3 && !cwords[1].empty() && cwords[1][0] != '-') subcmd = cwords[1];
                bool icase = arkcompat::pwshEnabled() &&
                             (arkpwsh::isNativeCmdlet(cmdName) || arkpwsh::looksLikeCmdletOrDotNet(cmdName));
                std::string bestFlag;
                auto considerFlag = [&](const std::string& cand) {
                    if (cand.size() <= word.size()) return;
                    bool match = true;
                    if (icase) {
                        for (size_t k = 0; k < word.size(); k++) {
                            if (std::tolower((unsigned char)cand[k]) != std::tolower((unsigned char)word[k])) {
                                match = false; break;
                            }
                        }
                    } else {
                        match = (cand.compare(0, word.size(), word) == 0);
                    }
                    if (!match) return;
                    if (bestFlag.empty() || cand.size() < bestFlag.size() ||
                        (cand.size() == bestFlag.size() && cand < bestFlag)) {
                        bestFlag = cand;
                    }
                };
                if (manOn) {
                    for (const auto& mf : manPageFlagsWithDesc(cmdName, word, subcmd)) {
                        considerFlag(mf.flag);
                    }
                }
                if (bestFlag.empty() && state && !cwords.empty()) {
                    bool sf = false;
                    auto compItems = arkcomplete::completeCommandArgs(
                        cmdName, cwords, cwords.size() - 1, word, *state, sf);
                    for (const auto& ci : compItems) considerFlag(ci.text);
                }
                if (!bestFlag.empty()) return bestFlag.substr(word.size());
            }
        }

        // No history or flag match -> fall back to programmable subcommand or
        // filesystem/command completion when there's a unique extending candidate
        // (ghost text is an append; ambiguous or cross-dir replacements stay Tab's job).
        if (word.size() >= 2) {
            if (!cmdPos && state) {
                auto [cmdName, cwords] = extractActiveCmd();
                if (!cmdName.empty() && !cwords.empty()) {
                    bool sf = false;
                    auto compItems = arkcomplete::completeCommandArgs(
                        cmdName, cwords, cwords.size() - 1, word, *state, sf);
                    std::string only;
                    int extending = 0;
                    for (const auto& ci : compItems) {
                        if (ci.text.size() > word.size() && ci.text.compare(0, word.size(), word) == 0) {
                            only = ci.text;
                            extending++;
                        }
                    }
                    if (extending == 1) return only.substr(word.size());
                }
            }
            auto cands = cmdPos ? completeCommand(word) : completePath(word);
            std::string only;
            int extending = 0;
            for (const auto& c : cands) {
                if (c.size() > word.size() && c.compare(0, word.size(), word) == 0) { only = c; extending++; }
            }
            if (extending == 1) return only.substr(word.size());
        }
        return "";
    };

    int initCols = terminalCols();
    if (initCols < 1) initCols = 80;
    int lastRows = (plen > 0) ? ((plen + initCols - 1) / initCols) : 1;
    if (plen > 0 && plen % initCols == 0) lastRows++;
    int lastCurRow = (plen > 0) ? (plen / initCols) : 0;
    bool lastHadGhost = false;           // whether the previous render drew ghost/tabHint text

    // Multi-line-aware refresh (linenoise-style).
    auto redraw = [&](bool suppressGhost = false) {
        if (rlMuted()) return;
        int cols = terminalCols();
        const char* hl = getenv("ARK_SYNTAX_HIGHLIGHT");
        bool highlight = !(hl && std::string(hl) == "0");
        const char* vv = getenv("ARK_VALIDATE");
        bool validate = isValidCommand && !(vv && std::string(vv) == "0");
        if (cols < 1) cols = 80;
        std::vector<std::string> segs;
        { size_t st = 0; for (size_t i = 0; i <= buf.size(); ++i)
            if (i == buf.size() || buf[i] == '\n') { segs.push_back(buf.substr(st, i - st)); st = i + 1; } }
        int nseg = (int)segs.size();

        bool showSug = !suppressGhost && cursor == buf.size() && (!nvimActive() || nvim.mode == arknvim::Mode::Insert);
        std::string sug = showSug ? currentSuggestion() : "";
        if (!suppressGhost && !tabHint.empty()) sug = tabHint;   // transient "Tab again to list" hint
        std::vector<std::string> gseg;
        if (!sug.empty()) { size_t st = 0; for (size_t i = 0; i <= sug.size(); ++i)
            if (i == sug.size() || sug[i] == '\n') { gseg.push_back(sug.substr(st, i - st)); st = i + 1; } }
        int ng = (int)gseg.size();
        int lastBufPrefix = (nseg == 1) ? plen : 0;
        int lastBufW = dispWidth(segs.back());
        // Anti-balloon: cap a SINGLE-line ghost UTF-8 safely so it can't wrap the
        // cursor's row or overwrite RPROMPT (when there is still room before RPROMPT).
        if (ng == 1) {
            int rcol = (rplen > 0 && nseg == 1) ? (cols - rplen - 1) : -1;
            int endCol = lastBufPrefix + lastBufW;
            int room = cols - (endCol % cols) - 1;
            if (rcol > endCol + 1) room = std::min(room, rcol - endCol - 1);
            if (room < 1) { gseg.clear(); ng = 0; }
            else if (dispWidth(gseg[0]) > room) gseg[0] = utf8TruncCols(gseg[0], room);
        }
        int glen0 = ng > 0 ? dispWidth(gseg[0]) : 0;     // ghost width ON the cursor's line

        auto ceilRows = [&](int t){ int r = (t + cols - 1) / cols; return r < 1 ? 1 : r; };
        int rows = 0, curRow = 0, curCol = 0;
        size_t acc = 0;                                  // byte offset of segment start
        for (int i = 0; i < nseg; i++) {
            int prefix = (i == 0) ? plen : 0;
            int extra = (i == nseg - 1) ? glen0 : 0;     // ghost first line joins here
            int t = prefix + dispWidth(segs[i]) + extra;
            if (cursor >= acc && cursor <= acc + segs[i].size()) {
                int c = prefix + dispWidth(segs[i].substr(0, cursor - acc));
                curRow = rows + c / cols;
                curCol = c % cols;
            }
            rows += ceilRows(t);
            acc += segs[i].size() + 1;                    // +1 for the consumed '\n'
        }
        int lastVisualTotal = lastBufPrefix + lastBufW + glen0; // last buf line + ghost head
        for (int j = 1; j < ng; j++) { rows += ceilRows(dispWidth(gseg[j])); lastVisualTotal = dispWidth(gseg[j]); }
        bool wrapPending = lastVisualTotal > 0 && lastVisualTotal % cols == 0;
        if (wrapPending) rows++;

        std::string out;
        // 1. Go to the last row of the OLD render, then clear each row upward.
        int down = lastRows - 1 - lastCurRow;
        if (down > 0) out += "\x1b[" + std::to_string(down) + "B";
        for (int j = 0; j < lastRows - 1; j++) out += "\r\x1b[K\x1b[1A";
        out += "\r\x1b[K";
        // 2. Reprint prompt + each buf segment (continuation lines at col 0 via
        //    \r\n) + the ghost (dim; first line inline, rest on their own lines).
        out += promptTail;
        size_t visLo = 0, visHi = 0;
        bool hasVis = nvimActive() && nvim.visualRange(buf, cursor, visLo, visHi);
        size_t segOffset = 0;
        for (int i = 0; i < nseg; i++) {
            if (i > 0) out += "\r\n";
            size_t segStart = segOffset;
            size_t segEnd = segStart + segs[i].size();
            segOffset = segEnd + 1;
            if (hasVis && visHi >= segStart && visLo < segEnd) {
                size_t hlStart = (visLo > segStart) ? (visLo - segStart) : 0;
                size_t hlEndExcl = (visHi < segEnd) ? utf8Next(segs[i], visHi - segStart) : segs[i].size();
                if (hlStart > 0) out += segs[i].substr(0, hlStart);
                out += "\x1b[48;2;54;74;130;38;2;255;255;255m";
                out += segs[i].substr(hlStart, hlEndExcl - hlStart);
                out += "\x1b[0m";
                if (hlEndExcl < segs[i].size()) out += segs[i].substr(hlEndExcl);
            } else {
                out += !highlight ? segs[i]
                     : validate ? highlightLineValidated(segs[i], isValidCommand)
                                : highlightLine(segs[i]);
            }
        }
        if (ng > 0 && (!nvimActive() || nvim.mode == arknvim::Mode::Insert)) {
            out += "\x1b[38;2;86;95;137m";
            out += gseg[0];
            for (int j = 1; j < ng; j++) out += "\r\n" + gseg[j];
            out += "\x1b[0m";
        }
        // Keep RPROMPT (and Neovim mode badge when in Normal/Visual/Replace) visible on single-line rows.
        std::string badge = nvimActive() ? nvim.statusBadge() : "";
        std::string effRight = badge.empty() ? rightPrompt
                             : (rightPrompt.empty() ? badge : (badge + " " + rightPrompt));
        int effRplen = dispWidth(effRight);
        if (effRplen > 0 && nseg == 1 && rows == 1) {
            int rcol = cols - effRplen - 1;
            if (rcol > plen + dispWidth(segs[0]) + glen0 + 1) {
                out += "\r\x1b[" + std::to_string(rcol) + "C" + effRight + "\x1b[0m";
            }
        }
        if (wrapPending) out += "\n\r";                  // resolve the pending wrap NOW
        // 3. Reposition the cursor (now at the end of the render) back to its spot.
        int endRow = rows - 1; if (endRow < 0) endRow = 0;
        if (endRow - curRow > 0) out += "\x1b[" + std::to_string(endRow - curRow) + "A";
        out += "\r";
        if (curCol > 0) out += "\x1b[" + std::to_string(curCol) + "C";

        std::cout << out << std::flush;
        lastRows = rows;
        lastCurRow = curRow;
        lastHadGhost = (ng > 0);
    };

    // Park the cursor at the TRUE end of the input, handling both wrapped lines
    // and embedded '\n' multiline buffers.
    auto gotoEndOfInput = [&]() {
        int cols = terminalCols();
        if (cols < 1) cols = 80;
        auto ceilRows = [&](int t){ int r = (t + cols - 1) / cols; return r < 1 ? 1 : r; };
        int rows = 0, curRow = 0, endRow = 0, endCol = 0;
        size_t st = 0;
        int segIdx = 0;
        for (size_t i = 0; i <= buf.size(); ++i) {
            if (i == buf.size() || buf[i] == '\n') {
                std::string seg = buf.substr(st, i - st);
                int prefix = (segIdx == 0) ? plen : 0;
                int segW = prefix + dispWidth(seg);
                if (cursor >= st && cursor <= i) {
                    int c = prefix + dispWidth(buf.substr(st, cursor - st));
                    curRow = rows + c / cols;
                }
                endRow = rows + segW / cols;
                endCol = segW % cols;
                rows += ceilRows(segW);
                st = i + 1;
                segIdx++;
            }
        }
        if (endRow - curRow > 0) std::cout << "\x1b[" << (endRow - curRow) << "B";
        std::cout << "\r";
        if (endCol > 0) std::cout << "\x1b[" << endCol << "C";
    };

    auto endLine = [&]() {
        if (lastHadGhost) redraw(/*suppressGhost=*/true);
        gotoEndOfInput();
        // Only clear to EOL when no RPROMPT was drawn (ghost already wiped above);
        // preserves RPROMPT on submitted lines (standard Zsh behavior).
        std::cout << (rplen > 0 ? "\n" : "\x1b[K\n") << std::flush;
        cursor = buf.size();
    };

    auto doClearScreen = [&]() {
        scrollback::clearRing();
        std::cout << "\x1b[r\x1b[2J\x1b[1;1H" << std::flush;
        if (onIdleTick) {
            chromeRequestForceReseed();
            onIdleTick();
        }
        if (!promptLead.empty()) std::cout << promptLead << std::flush;
        lastRows = 1;
        lastCurRow = 0;
        lastHadGhost = false;
        redraw();
    };

    auto redrawFullPrompt = [&]() {
        if (!promptLead.empty()) std::cout << promptLead << std::flush;
        lastRows = 1;
        lastCurRow = 0;
        lastHadGhost = false;
        redraw();
    };

    auto buildLivePromptRows = [&]() -> std::vector<std::string> {
        std::vector<std::string> rows;
        if (!promptLead.empty()) {
            size_t ls = 0;
            while (ls < promptLead.size()) {
                size_t nl = promptLead.find('\n', ls);
                std::string seg = (nl == std::string::npos)
                    ? promptLead.substr(ls)
                    : promptLead.substr(ls, nl - ls);
                if (!seg.empty() && seg.back() == '\r') seg.pop_back();
                rows.push_back(std::move(seg));
                if (nl == std::string::npos) break;
                ls = nl + 1;
            }
        }
        const char* hl = getenv("ARK_SYNTAX_HIGHLIGHT");
        bool highlight = !(hl && std::string(hl) == "0");
        const char* vv = getenv("ARK_VALIDATE");
        bool validate = isValidCommand && !(vv && std::string(vv) == "0");
        size_t pos = 0;
        bool firstSeg = true;
        while (pos <= buf.size()) {
            size_t nl = buf.find('\n', pos);
            std::string seg = (nl == std::string::npos) ? buf.substr(pos) : buf.substr(pos, nl - pos);
            std::string colored = !highlight ? seg
                : validate ? highlightLineValidated(seg, isValidCommand)
                           : highlightLine(seg);
            if (firstSeg) {
                rows.push_back(promptTail + colored);
                firstSeg = false;
            } else {
                rows.push_back(std::move(colored));
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        return rows;
    };

    auto snapLiveIfScrolled = [&]() {
        if (scrollback::enabled() && !scrollback::atLive()) {
            scrollback::snapToLive();
            redrawFullPrompt();
        }
    };

    // Ensure terminal resize signals interrupt readLine() even when chrome is
    // disabled (ARK_CHROME=0 or ARK_FULL_CUSTOM=1).
    installResizeHandlerOnce();

    bool scrollPending = false;   // a wheel burst updated the scroll offset but
                                  // hasn't been painted yet -- see the drain below
    // Budget to prevent infinite recursion from self-referential Readline macros;
    // reset whenever a byte arrives directly from the terminal fd.
    int macroSteps = 0;
    for (;;) {
        // Coalesced-scroll drain: a fast wheel flick queues many notches; we
        // apply each cheaply (scrollByNoPaint) and paint ONLY here, once the
        // input has actually drained (no byte immediately waiting). Painting per
        // notch instead lagged behind the flick, so ark kept scrolling after the
        // fingers stopped. One repaint for the whole burst keeps it snappy.
        if (scrollPending && !byteAvailableSoon(0)) {
            scrollPending = false;
            scrollback::paintCurrent();
            if (scrollback::atLive()) redrawFullPrompt();
        }
        bool osResized = arkinput::consumeResized() || g_winch.exchange(false, std::memory_order_relaxed);
        bool tickFired = g_tick.exchange(false, std::memory_order_relaxed) || osResized;
        // Checked once per full keystroke/action (not just on a select()
        // timeout) so a continuous typing burst or a terminal paste -- where
        // read() keeps returning data immediately and never actually blocks
        // -- can't starve the tick indefinitely; it fires within one
        // keystroke of the SIGALRM/SIGWINCH/WINDOW_BUFFER_SIZE_EVENT that set it.
        if (onIdleTick && tickFired) {
            bool muxScrolled = scrollback::enabled() && !scrollback::atLive();
            onIdleTick();
            // If that tick's chrome repaint was a resize-driven full screen
            // clear, replay scrollback and reprint prompt+buffer cleanly.
            if (chromeConsumeResizeRepaint()) {
                scrollback::onResize();
                if (!promptLead.empty()) std::cout << promptLead << std::flush;
                lastRows = 1;
                lastCurRow = 0;
                lastHadGhost = false;
                redraw();
            } else if (chromeConsumeResizeInPlace() || osResized) {
                // Chrome repainted in-place (preserving visible output); redraw
                // the active prompt/line for the new terminal width.
                redraw();
            }
            // While scrolled back in the mux, the bars stay live ("come along for
            // the ride") but chrome just repainted over the history region --
            // restore the scrolled view underneath the fresh bars.
            else if (muxScrolled) scrollback::scrollBy(0);
        } else if (osResized) {
            // Chrome disabled / full-custom mode: still adapt the prompt/line on resize.
            redraw();
        }

        // Poll live ZLE async FD watchers (`zle -F fd fn`) alongside stdin so
        // slow async prompt helpers repaint cleanly mid-keystroke without blocking input.
        if (state && !arkinput::hasBuffered()) {
            auto watched = arkedit::asyncWatchedFds();
            if (!watched.empty()) {
                std::vector<struct pollfd> pfds;
                pfds.reserve(watched.size() + 1);
                pfds.push_back({STDIN_FILENO, POLLIN, 0});
                for (int wfd : watched) pfds.push_back({wfd, POLLIN | POLLHUP, 0});
#ifdef _WIN32
                int pr = ::poll(pfds.data(), (nfds_t)pfds.size(), 250);
#else
                int pr = ::poll(pfds.data(), (nfds_t)pfds.size(), -1);
#endif
                if (pr < 0 && errno == EINTR) continue;
                bool handledAsync = false;
                if (pr > 0) {
                    for (size_t wi = 1; wi < pfds.size(); wi++) {
                        short ev = pfds[wi].revents;
                        if (!ev) continue;
                        handledAsync = true;
                        if (ev & POLLNVAL) {
                            arkedit::removeAsyncFdWatcher(pfds[wi].fd);
                            continue;
                        }
                        std::string errStr = (ev & POLLERR) ? "err"
                                           : ((ev & POLLHUP) && !(ev & POLLIN) ? "hup" : "");
                        liveCtx.resetPrompt = false;
                        liveCtx.needsRedraw = false;
                        arkedit::dispatchAsyncFdWatcher(pfds[wi].fd, errStr, liveCtx);
                        if (liveCtx.resetPrompt && rebuildPrompt) {
                            auto [newP, newRP] = rebuildPrompt();
                            std::string newLead, newTail = newP;
                            if (size_t nl = newP.rfind('\n'); nl != std::string::npos) {
                                std::string rawL = newP.substr(0, nl + 1);
                                for (size_t k = 0; k < rawL.size(); k++) {
                                    if (rawL[k] == '\n' && (k == 0 || rawL[k - 1] != '\r')) newLead += "\r\n";
                                    else newLead += rawL[k];
                                }
                                newTail = newP.substr(nl + 1);
                            }
                            promptLead = std::move(newLead);
                            promptTail = std::move(newTail);
                            rightPrompt = std::move(newRP);
                            plen = dispWidth(promptTail);
                            rplen = dispWidth(rightPrompt);
                            redraw();
                        } else if (liveCtx.needsRedraw) {
                            redraw();
                        }
                    }
                    if (handledAsync && !(pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                }
            }
        }

        char c;
        // retryEINTR=false here, deliberately: the auto-retry would swallow the
        // SIGALRM interruption before this loop ever sees it, so while genuinely
        // idle (blocked in read(), no bytes arriving) the tick would never fire.
        // Letting EINTR propagate back to the top of the loop is where the tick
        // actually gets checked before retrying. (arkinput drains any FIFO'd
        // bytes -- e.g. paste handed back by the DSR reader -- before touching
        // the fd, so pushed-back input is never lost to a tick.)
        bool fromFifo = arkinput::hasBuffered();
        ssize_t n = (ssize_t)arkinput::readByte(c, /*retryEINTR=*/false);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return std::nullopt; // EOF/error
        if (!fromFifo) macroSteps = 0;

        // Clear any active mouse selection highlight on non-escape keyboard input
        // (except Ctrl+C, which copies the active selection without cancelling!).
        if (c != '\x1b' && c != 3 && scrollback::enabled() && scrollback::hasSelection()) {
            scrollback::clearSelection(buildLivePromptRows());
        }

        // A just-applied live-autocorrect is undoable for exactly ONE keystroke.
        bool justCorrectedNow = justCorrected;
        justCorrected = false;

        // Any key other than Tab retracts a pending "Tab again to list" hint and
        // redraws so the full prompt comes back.
        if (c != 9) {
            tabListArmed = false;
            if (!tabHint.empty()) { tabHint.clear(); redraw(); }
        }

        // Raw-byte jobs-panel trigger (ARK_JOBS_KEY) for terminals without
        // distinct Ctrl+Shift+J reporting.
        if (onJobsPanel && jobsKeyByte >= 0 && (unsigned char)c == (unsigned char)jobsKeyByte) {
            onJobsPanel();
            redraw();
            continue;
        }

        // Fish-style live abbreviation expansion on Space or Enter
        // (supports command/anywhere positions, --regex, --set-cursor, and --function).
        auto maybeExpandAbbr = [&]() {
            if (!state || !arkcompat::fishEnabled() || state->abbrs.empty()) return;
            auto [ws, w] = wordUnderCursor(buf, cursor);
            if (w.empty()) return;
            bool atCmd = isCommandPosition(buf, ws);
            std::string repl;
            std::string cursorMark;
            bool matched = false;
            if (auto fit = state->fishAbbrs.find(w); fit != state->fishAbbrs.end()) {
                const auto& fa = fit->second;
                if (fa.regexPat.empty() && (atCmd || fa.position == "anywhere")) {
                    matched = true;
                    cursorMark = fa.setCursor;
                    repl = fa.funcName.empty() ? fa.expansion : captureCommandOutput(fa.funcName + " " + w, *state);
                }
            } else if (auto it = state->abbrs.find(w); it != state->abbrs.end() && atCmd) {
                matched = true;
                repl = it->second;
            }
            if (!matched) {
                for (const auto& [k, fa] : state->fishAbbrs) {
                    if (fa.regexPat.empty()) continue;
                    if (!atCmd && fa.position != "anywhere") continue;
                    try {
                        std::regex re(fa.regexPat);
                        if (std::regex_match(w, re)) {
                            matched = true;
                            cursorMark = fa.setCursor;
                            repl = fa.funcName.empty() ? fa.expansion : captureCommandOutput(fa.funcName + " " + w, *state);
                            break;
                        }
                    } catch (...) {}
                }
            }
            if (!matched) return;
            while (!repl.empty() && (repl.back() == '\n' || repl.back() == '\r')) repl.pop_back();
            size_t newCur = ws + repl.size();
            if (!cursorMark.empty()) {
                size_t mp = repl.find(cursorMark);
                if (mp != std::string::npos) {
                    repl.erase(mp, cursorMark.size());
                    newCur = ws + mp;
                }
            }
            buf.replace(ws, w.size(), repl);
            cursor = newCur;
        };

        auto runKeyBinding = [&](const arkedit::KeyBinding& kb, bool& returned, std::optional<std::string>& retVal) {
            // GNU Readline macro (`bind '"\e[":"\xC0\x9B["'`): push the expanded
            // macro bytes onto the front of the input stream so subsequent keys
            // (including `bind -x` hooks) process them in exact order.
            if (kb.isMacro) {
                if (macroSteps < 1024) {
                    std::string seq = arkedit::parseKeySpec(kb.action);
                    if (!seq.empty()) {
                        macroSteps++;
                        arkinput::pushFront(seq.data(), seq.size());
                    }
                }
                return;
            }
            liveCtx.needsRedraw = false; liveCtx.clearScreen = false;
            liveCtx.acceptLine = false; liveCtx.cancelLine = false;
            liveCtx.resetPrompt = false;
            bool toggleRaw = kb.isShellCmd && !rlMuted();
            if (toggleRaw && raw.saved) {
                pasteGuard.pause();
                platform::leaveRawMode(raw.saved);
                raw.saved = nullptr;
            }
            arkedit::invokeBinding(kb, liveCtx);
            if (toggleRaw && !raw.saved) {
                raw.saved = platform::enterRawMode();
                pasteGuard.resume();
            }
            if (liveCtx.cancelLine) {
                g_readLineCancelled = true;
                if (lastHadGhost) redraw(true);
                gotoEndOfInput();
                std::cout << "\x1b[K\n" << std::flush;
                returned = true;
                retVal = std::string();
                return;
            }
            if (liveCtx.acceptLine) {
                endLine();
                returned = true;
                retVal = buf;
                return;
            }
            if (liveCtx.clearScreen) {
                if (!rlMuted()) doClearScreen();
            } else if (liveCtx.resetPrompt && rebuildPrompt && !rlMuted()) {
                int oldLeadLines = 0;
                for (char ch : promptLead) if (ch == '\n') oldLeadLines++;
                int up = lastCurRow + oldLeadLines;
                if (up > 0) std::cout << "\x1b[" << up << "A";
                std::cout << "\r\x1b[J" << std::flush;
                auto [newP, newRP] = rebuildPrompt();
                std::string newLead, newTail = newP;
                if (size_t nl = newP.rfind('\n'); nl != std::string::npos) {
                    std::string rawL = newP.substr(0, nl + 1);
                    for (size_t k = 0; k < rawL.size(); k++) {
                        if (rawL[k] == '\n' && (k == 0 || rawL[k - 1] != '\r')) newLead += "\r\n";
                        else newLead += rawL[k];
                    }
                    newTail = newP.substr(nl + 1);
                }
                promptLead = std::move(newLead);
                promptTail = std::move(newTail);
                g_readLineLastPrompt = newP;
                rightPrompt = std::move(newRP);
                plen = dispWidth(promptTail);
                rplen = dispWidth(rightPrompt);
                syncScrollPromptLines();
                if (!promptLead.empty()) std::cout << promptLead << std::flush;
                lastRows = 1;
                lastCurRow = 0;
                lastHadGhost = false;
                redraw();
            } else if (liveCtx.needsRedraw && !rlMuted()) {
                redraw();
            }
        };

        auto openExternalEditor = [&]() {
            snapLiveIfScrolled();
            bool hadRaw = (raw.saved != nullptr);
            if (hadRaw) {
                pasteGuard.pause();
                platform::leaveRawMode(raw.saved);
                raw.saved = nullptr;
            }
            if (cursorShape.touched) std::cout << "\x1b[0 q" << std::flush;
            auto edited = arknvim::editBufferInExternalEditor(buf);
            if (hadRaw) {
                raw.saved = platform::enterRawMode();
                pasteGuard.resume();
            }
            if (edited) {
                if (nvimActive()) nvim.pushUndo(buf, cursor);
                buf = *edited;
                cursor = buf.size();
            }
            syncNvimModeUi();
            redraw();
        };

        // Ctrl-X Ctrl-E: edit current command line in $VISUAL / $EDITOR / nvim (Emacs & Neovim modes)
        if (c == 24 && (!nvimActive() || nvim.mode == arknvim::Mode::Insert || nvim.mode == arknvim::Mode::Normal)) {
            if (byteAvailableSoon(400)) {
                char c2 = 0;
                if (readByte(c2) > 0 && (c2 == 5 || c2 == 'e' || c2 == 'E')) {
                    openExternalEditor();
                    continue;
                }
            }
        }

        // Neovim modal editing dispatch when in Normal / Visual / V-Line / Replace mode
        bool triggerFuzzySearchFromNvim = false;
        if (nvimActive() && nvim.mode != arknvim::Mode::Insert && c != '\x1b') {
            snapLiveIfScrolled();
            bool dirty = false;
            arknvim::Action act = nvim.handleKey(c, buf, cursor, dirty);
            syncNvimModeUi();
            if (act == arknvim::Action::AcceptLine) {
                maybeExpandAbbr(); endLine(); return buf;
            }
            if (act == arknvim::Action::OpenEditor) {
                openExternalEditor();
                continue;
            }
            if (act == arknvim::Action::OpenSearch) {
                triggerFuzzySearchFromNvim = true;
            } else if (act == arknvim::Action::HistPrev) {
                if (histIndex > 0) {
                    if (histIndex == (int)history.lines().size()) pendingLine = buf;
                    histIndex--;
                    buf = history.lines()[(size_t)histIndex];
                    cursor = buf.empty() ? 0 : utf8Prev(buf, buf.size());
                    redraw();
                }
                continue;
            } else if (act == arknvim::Action::HistNext) {
                if (histIndex < (int)history.lines().size()) {
                    histIndex++;
                    buf = (histIndex == (int)history.lines().size()) ? pendingLine : history.lines()[(size_t)histIndex];
                    cursor = buf.empty() ? 0 : utf8Prev(buf, buf.size());
                    redraw();
                }
                continue;
            } else if (act == arknvim::Action::HistFirst) {
                if (!history.lines().empty()) {
                    if (histIndex == (int)history.lines().size()) pendingLine = buf;
                    histIndex = 0;
                    buf = history.lines()[0];
                    cursor = 0;
                    redraw();
                }
                continue;
            } else if (act == arknvim::Action::HistLast) {
                histIndex = (int)history.lines().size();
                buf = pendingLine;
                cursor = buf.empty() ? 0 : utf8Prev(buf, buf.size());
                redraw();
                continue;
            } else if (act == arknvim::Action::CancelLine) {
                c = 3; // fall through to standard Ctrl-C handler
            } else {
                if (nvim.mode == arknvim::Mode::Insert) nvimInsertUndoArmed = false;
                if (dirty) redraw();
                continue;
            }
        }

        // Check user/plugin single-byte keybindings (`bind`/`bindkey`) before defaults.
        // `bind -x` shell bindings take priority even for Enter/Tab/Ctrl-C/Ctrl-D
        // (matching GNU Readline, used by full-featured Bash line editors).
        if (!triggerFuzzySearchFromNvim && state && c != '\x1b') {
            if (auto kb = arkedit::lookupKeyBinding(std::string(1, c))) {
                bool restricted = (c == '\r' || c == '\n' || c == 3 || c == 9 || (c == 4 && buf.empty()));
                if (!restricted || kb->isShellCmd) {
                    bool ret = false; std::optional<std::string> rv;
                    runKeyBinding(*kb, ret, rv);
                    if (ret) return rv;
                    continue;
                }
            }
        }

        if (c == '\r' || c == '\n') {
            if (c == '\r' && arkinput::available(0)) {
                char nextC = 0;
                if (arkinput::readByte(nextC, /*retryEINTR=*/true) > 0 && nextC != '\n') {
                    arkinput::pushFront(&nextC, 1);
                }
            }
            snapLiveIfScrolled(); maybeExpandAbbr(); endLine(); return buf;
        }
        if (c == 3) {
            if (scrollback::enabled() && !scrollback::atLive()) {
                if (scrollback::hasSelection()) scrollback::copySelection();
                scrollback::clearSelection(buildLivePromptRows());
                snapLiveIfScrolled();
                continue;
            }
            if (scrollback::enabled() && scrollback::hasSelection()) {
                scrollback::clearSelection(buildLivePromptRows());
            }
            g_readLineCancelled = true;
            g_readLineCancelledByCtrlC = true;
            g_readLineCancelledText = buf;
            snapLiveIfScrolled();
            // Ctrl-C at the prompt: leave the typed text on screen, show "^C",
            // drop to a fresh prompt, and DISCARD the line (return empty so the
            // REPL loop re-prompts, running nothing).
            gotoEndOfInput(); // same wrapped-row walk as endLine()
            const char* mode = getenv("ARK_CTRLC");
            bool append = mode && std::string(mode) == "append";
            std::cout << "\x1b[K" << (append ? "^C\r\n" : "\r\n^C\r\n") << std::flush;
            return std::string();
        }
        if (c == 4) { // Ctrl-D: EOF on an EMPTY line, else delete-char-forward (like bash)
            snapLiveIfScrolled();
            if (buf.empty()) { endLine(); return std::nullopt; }
            if (cursor < buf.size()) { size_t nx = utf8Next(buf, cursor); buf.erase(cursor, nx - cursor); redraw(); }
            continue;
        }
        if (c == 12) { snapLiveIfScrolled(); doClearScreen(); continue; } // Ctrl-L: clear screen + redraw prompt
        if (c == 127 || c == 8) { // Backspace
            snapLiveIfScrolled();
            // Undo a just-applied live-autocorrect: one backspace right after a
            // fix restores your original typo and stops re-fixing that word.
            if (justCorrectedNow && cursor == acEnd && !acOriginal.empty()) {
                buf = acOriginal + buf.substr(acEnd);
                cursor = acOriginal.size();
                acSuppressed = acOriginal;
                redraw();
                continue;
            }
            if (cursor > 0) { size_t pr = utf8Prev(buf, cursor); buf.erase(pr, cursor - pr); cursor = pr; redraw(); }
            continue;
        }
        if (c == 1) { snapLiveIfScrolled(); cursor = 0; redraw(); continue; }            // Ctrl-A: start of line
        if (c == 5) { snapLiveIfScrolled(); cursor = buf.size(); redraw(); continue; }   // Ctrl-E: end of line
        if (c == 6) { // Ctrl-F: forward one char, or accept the autosuggestion at end of line
            snapLiveIfScrolled();
            if (cursor < buf.size()) { cursor = utf8Next(buf, cursor); redraw(); }
            else { std::string s = currentSuggestion(); if (!s.empty()) { buf += s; cursor = buf.size(); redraw(); } }
            continue;
        }
        if (c == 11) { // Ctrl-K: kill to end of line
            snapLiveIfScrolled();
            killBuffer = buf.substr(cursor);
            buf.erase(cursor);
            redraw();
            continue;
        }
        if (c == 21) { // Ctrl-U: kill to start of line
            snapLiveIfScrolled();
            killBuffer = buf.substr(0, cursor);
            buf.erase(0, cursor);
            cursor = 0;
            redraw();
            continue;
        }
        if (c == 23) { // Ctrl-W: kill the word before the cursor
            snapLiveIfScrolled();
            size_t start = wordBackwardIndex(buf, cursor);
            killBuffer = buf.substr(start, cursor - start);
            buf.erase(start, cursor - start);
            cursor = start;
            redraw();
            continue;
        }
        if (c == 25) { // Ctrl-Y: yank (paste) the last killed text
            snapLiveIfScrolled();
            if (!killBuffer.empty()) {
                buf.insert(cursor, killBuffer);
                cursor += killBuffer.size();
                redraw();
            }
            continue;
        }
        if (c == 18 || triggerFuzzySearchFromNvim) { // Ctrl-R or Normal-mode `/`/`?`: interactive fuzzy reverse-i-search (floating rounded box)
            snapLiveIfScrolled();
            std::string savedBuf = buf;
            size_t savedCursor = cursor;
            // Pre-seed query if the user typed a short single-line prefix before pressing Ctrl-R
            std::string query = (buf.find('\n') == std::string::npos && buf.size() <= 48) ? buf : "";

            // Build deduplicated history list (most recent first)
            struct HistCand {
                std::string text;
                std::string oneLine;
                bool sameCwd = false;
            };
            std::vector<HistCand> allItems;
            {
                const auto& hlines = history.lines();
                const auto& hcwds = history.cwds();
                std::unordered_set<std::string> seen;
                allItems.reserve(hlines.size());
                for (int i = (int)hlines.size() - 1; i >= 0; i--) {
                    const std::string& rawL = hlines[(size_t)i];
                    if (rawL.empty() || !seen.insert(rawL).second) continue;
                    std::string flat;
                    flat.reserve(rawL.size());
                    for (char ch : rawL) {
                        if (ch == '\n' || ch == '\r') flat += " ↵ ";
                        else if (ch == '\t') flat += ' ';
                        else if ((unsigned char)ch >= 32) flat += ch;
                    }
                    bool local = (i < (int)hcwds.size() && !hcwds[(size_t)i].empty() && hcwds[(size_t)i] == curCwd);
                    allItems.push_back(HistCand{rawL, std::move(flat), local});
                }
            }

            struct FuzzyHit {
                double score = 0.0;
                size_t itemIdx = 0;
                std::vector<size_t> pos;
            };

            auto isBoundary = [](char ch) {
                return ch == '/' || ch == '\\' || ch == '.' || ch == '_' || ch == '-' || ch == ' ';
            };

            auto fuzzyMatch = [&](const std::string& q, const std::string& text, bool sameCwd,
                                  double& outScore, std::vector<size_t>& outPos) -> bool {
                outPos.clear();
                outScore = sameCwd ? 15.0 : 0.0;
                if (q.empty()) return true;
                std::string lowT = text;
                for (char& ch : lowT) ch = (char)std::tolower((unsigned char)ch);
                std::vector<std::string> terms;
                {
                    size_t p = 0;
                    while (p < q.size()) {
                        while (p < q.size() && q[p] == ' ') p++;
                        if (p >= q.size()) break;
                        size_t s = p;
                        while (p < q.size() && q[p] != ' ') p++;
                        std::string t = q.substr(s, p - s);
                        for (char& ch : t) ch = (char)std::tolower((unsigned char)ch);
                        terms.push_back(std::move(t));
                    }
                }
                if (terms.empty()) return true;
                for (const auto& term : terms) {
                    size_t idx = lowT.find(term);
                    if (idx != std::string::npos) {
                        double bonus = 100.0 - (double)idx * 0.2;
                        if (idx == 0 || isBoundary(lowT[idx - 1])) bonus += 40.0;
                        outScore += bonus + (double)term.size() * 8.0;
                        for (size_t k = idx; k < idx + term.size(); k++) outPos.push_back(k);
                        continue;
                    }
                    size_t ti = 0;
                    std::vector<size_t> subPos;
                    double sc = 0.0;
                    int prev = -2;
                    for (char ch : term) {
                        size_t found = lowT.find(ch, ti);
                        if (found == std::string::npos) return false;
                        if ((int)found == prev + 1) sc += 12.0;
                        else if (found == 0 || isBoundary(lowT[found - 1])) sc += 8.0;
                        else sc += 1.0;
                        subPos.push_back(found);
                        prev = (int)found;
                        ti = found + 1;
                    }
                    outScore += sc - (double)text.size() * 0.05;
                    outPos.insert(outPos.end(), subPos.begin(), subPos.end());
                }
                std::sort(outPos.begin(), outPos.end());
                outPos.erase(std::unique(outPos.begin(), outPos.end()), outPos.end());
                return true;
            };

            auto copyClipboard = [](const std::string& txt) -> bool {
#if defined(__APPLE__)
                FILE* fp = popen("pbcopy 2>/dev/null", "w");
#elif defined(_WIN32)
                FILE* fp = _popen("clip.exe", "w");
#else
                FILE* fp = popen("wl-copy 2>/dev/null || xclip -selection clipboard 2>/dev/null", "w");
#endif
                if (!fp) return false;
                size_t wr = fwrite(txt.data(), 1, txt.size(), fp);
#ifdef _WIN32
                int rc = _pclose(fp);
#else
                int rc = pclose(fp);
#endif
                return wr == txt.size() && rc == 0;
            };

            auto repeatStr = [](const char* s, int n) {
                std::string r;
                if (n > 0) { r.reserve((size_t)n * std::strlen(s)); for (int i = 0; i < n; i++) r += s; }
                return r;
            };

            auto highlightRow = [&](const std::string& text, const std::vector<size_t>& pos,
                                    bool selected, int maxCols) -> std::string {
                static constexpr const char* kBgSel  = "\x1b[48;2;36;40;59m";
                static constexpr const char* kFgSel  = "\x1b[38;2;255;255;255m";
                static constexpr const char* kFgNorm = "\x1b[38;2;192;202;245m";
                static constexpr const char* kHlSel  = "\x1b[1;38;2;115;218;202m";
                static constexpr const char* kHlNorm = "\x1b[1;38;2;125;207;255m";
                const char* base = selected ? kFgSel : kFgNorm;
                const char* hl   = selected ? kHlSel : kHlNorm;

                std::string out;
                if (selected) out += kBgSel;
                out += base;

                int visW = 0;
                size_t posIdx = 0;
                bool truncated = false;
                for (size_t i = 0; i < text.size(); ) {
                    size_t nx = utf8Next(text, i);
                    std::string ch = text.substr(i, nx - i);
                    int cw = std::max(1, dispWidth(ch));
                    if (visW + cw > maxCols) {
                        truncated = true;
                        break;
                    }
                    while (posIdx < pos.size() && pos[posIdx] < i) posIdx++;
                    bool isMatch = (posIdx < pos.size() && pos[posIdx] >= i && pos[posIdx] < nx);
                    if (isMatch) {
                        out += hl; out += ch; out += "\x1b[22m";
                        if (selected) out += kBgSel;
                        out += base;
                    } else {
                        out += ch;
                    }
                    visW += cw;
                    i = nx;
                }
                if (truncated && maxCols >= 1) {
                    // Append ellipsis if space allows
                    if (visW < maxCols) { out += "\xe2\x80\xa6"; visW += 1; }
                }
                if (visW < maxCols) out.append((size_t)(maxCols - visW), ' ');
                out += "\x1b[0m";
                return out;
            };

            size_t sel = 0;
            int drawnLines = 0;
            std::vector<FuzzyHit> hits;

            auto refilter = [&]() {
                hits.clear();
                for (size_t i = 0; i < allItems.size(); i++) {
                    double sc = 0.0;
                    std::vector<size_t> pos;
                    if (fuzzyMatch(query, allItems[i].oneLine, allItems[i].sameCwd, sc, pos)) {
                        hits.push_back(FuzzyHit{sc, i, std::move(pos)});
                    }
                }
                if (!query.empty()) {
                    std::stable_sort(hits.begin(), hits.end(), [](const FuzzyHit& a, const FuzzyHit& b) {
                        if (a.score != b.score) return a.score > b.score;
                        return a.itemIdx < b.itemIdx;
                    });
                }
                if (hits.empty()) sel = 0;
                else if (sel >= hits.size()) sel = hits.size() - 1;
            };

            auto eraseBox = [&]() {
                if (drawnLines > 0) {
                    std::cout << "\x1b[" << drawnLines << "A\r\x1b[J";
                    drawnLines = 0;
                }
                std::cout << "\x1b[?25h" << std::flush;
            };

            // Move cleanly below the current prompt line before painting the floating picker
            if (lastHadGhost) redraw(/*suppressGhost=*/true);
            gotoEndOfInput();
            std::cout << "\r\n\x1b[?25l" << std::flush;

            auto drawBox = [&]() {
                int tRows = 24, tCols = 80;
                platform::terminalSize(tRows, tCols);
                int boxW = std::max(34, std::min(tCols - 2, 108));
                int innerW = boxW - 4;
                int vis = std::max(4, std::min(12, tRows - 9));
                size_t start = (sel >= (size_t)vis) ? (sel - (size_t)vis + 1) : 0;

                static constexpr const char* kDim   = "\x1b[38;2;86;95;137m";
                static constexpr const char* kCyan  = "\x1b[38;2;125;207;255m";
                static constexpr const char* kTeal  = "\x1b[1;38;2;115;218;202m";
                static constexpr const char* kWhite = "\x1b[38;2;255;255;255m";
                static constexpr const char* kMuted = "\x1b[38;2;115;122;162m";
                static constexpr const char* kR     = "\x1b[0m";

                std::string frame = "\x1b[?2026h";
                if (drawnLines > 0) frame += "\x1b[" + std::to_string(drawnLines) + "A\r\x1b[J";

                std::string header = "History │ Enter: insert │ Ctrl+G: run │ Ctrl+Y: copy";
                if (dispWidth(header) > innerW - 2) header = "History │ Enter: insert │ Ctrl+Y: copy";
                if (dispWidth(header) > innerW - 2) header = "History";
                int hdrDash = std::max(1, boxW - 5 - dispWidth(header));
                frame += std::string(kDim) + "╭─ " + kCyan + header + kDim + " " + repeatStr("─", hdrDash) + "╮" + kR + "\r\n";

                std::string cnt = std::to_string(hits.size()) + "/" + std::to_string(allItems.size());
                int qAvail = std::max(4, innerW - 3 - (int)cnt.size() - 1);
                std::string qDisp = query;
                while (dispWidth(qDisp) > qAvail && !qDisp.empty()) {
                    qDisp.erase(0, utf8Next(qDisp, 0));
                }
                int qPad = std::max(1, innerW - 3 - dispWidth(qDisp) - (int)cnt.size());
                frame += std::string(kDim) + "│" + kR + " " + kTeal + "❯ " + kR + kWhite + qDisp
                       + kCyan + "▏" + kR + std::string((size_t)qPad, ' ') + kMuted + cnt + kR
                       + " " + kDim + "│" + kR + "\r\n";

                frame += std::string(kDim) + "├" + repeatStr("─", boxW - 2) + "┤" + kR + "\r\n";

                for (int r = 0; r < vis; r++) {
                    size_t idx = start + (size_t)r;
                    if (idx < hits.size()) {
                        bool isSel = (idx == sel);
                        const auto& hit = hits[idx];
                        std::string ptr = isSel ? (std::string(kCyan) + "▶" + kR) : " ";
                        std::string row = highlightRow(allItems[hit.itemIdx].oneLine, hit.pos, isSel, innerW - 2);
                        frame += std::string(kDim) + "│" + kR + " " + ptr + " " + row + " " + kDim + "│" + kR + "\r\n";
                    } else {
                        frame += std::string(kDim) + "│" + std::string((size_t)(boxW - 2), ' ') + "│" + kR + "\r\n";
                    }
                }
                frame += std::string(kDim) + "╰" + repeatStr("─", boxW - 2) + "╯" + kR + "\r\n";
                frame += "\x1b[?2026l";
                drawnLines = 3 + vis + 1;
                std::cout << frame << std::flush;
            };

            refilter();
            drawBox();

            bool accepted = false;
            bool runIt = false;
            bool copied = false;
            std::string chosenText;

            for (;;) {
                char sc;
                ssize_t sn = (ssize_t)arkinput::readByte(sc, /*retryEINTR=*/true);
                if (sn < 0 && errno == EINTR) continue;
                if (sn <= 0) break;

                if (sc == 3) break; // Ctrl-C: cancel
                if (sc == 18 || sc == 14) { // Ctrl-R / Ctrl-N: next match
                    if (!hits.empty()) sel = (sel + 1) % hits.size();
                    drawBox();
                    continue;
                }
                if (sc == 16) { // Ctrl-P: previous match
                    if (!hits.empty()) sel = (sel + hits.size() - 1) % hits.size();
                    drawBox();
                    continue;
                }
                if (sc == 21) { // Ctrl-U: clear query
                    query.clear(); sel = 0; refilter(); drawBox();
                    continue;
                }
                if (sc == 23) { // Ctrl-W: delete last query word
                    while (!query.empty() && query.back() == ' ') query.pop_back();
                    while (!query.empty() && query.back() != ' ') query.pop_back();
                    sel = 0; refilter(); drawBox();
                    continue;
                }
                if (sc == 25) { // Ctrl-Y: copy match to clipboard
                    if (!hits.empty()) {
                        chosenText = allItems[hits[sel].itemIdx].text;
                        copied = copyClipboard(chosenText);
                    }
                    break;
                }
                if (sc == 7 || sc == 15) { // Ctrl-G / Ctrl-O: accept & execute immediately
                    if (!hits.empty()) {
                        chosenText = allItems[hits[sel].itemIdx].text;
                        accepted = true;
                        runIt = true;
                    }
                    break;
                }
                if (sc == '\r' || sc == '\n' || sc == 9) { // Enter / Tab: insert into live line
                    if (!hits.empty()) {
                        chosenText = allItems[hits[sel].itemIdx].text;
                        accepted = true;
                    }
                    break;
                }
                if (sc == 127 || sc == 8) { // Backspace
                    if (!query.empty()) {
                        size_t pr = utf8Prev(query, query.size());
                        query.erase(pr);
                        sel = 0; refilter(); drawBox();
                    }
                    continue;
                }
                if (sc == '\x1b') {
                    if (!byteAvailableSoon(50)) break; // Standalone Esc: cancel
                    char b2 = 0;
                    if (readByte(b2) <= 0) break;
                    if (b2 == '[' || b2 == 'O') {
                        std::string ps;
                        char fin = 0;
                        if (b2 == 'O') {
                            readByte(fin);
                        } else {
                            for (int g = 0; g < 32; g++) {
                                char nb = 0;
                                if (readByte(nb) <= 0) break;
                                if ((unsigned char)nb >= 0x40 && (unsigned char)nb <= 0x7E) { fin = nb; break; }
                                ps += nb;
                            }
                        }
                        if (fin == 'A') { // Up
                            if (!hits.empty()) sel = (sel + hits.size() - 1) % hits.size();
                            drawBox();
                            continue;
                        }
                        if (fin == 'B') { // Down
                            if (!hits.empty()) sel = (sel + 1) % hits.size();
                            drawBox();
                            continue;
                        }
                        if (fin == '~' && ps == "5") { // PgUp
                            sel = sel > 10 ? sel - 10 : 0;
                            drawBox();
                            continue;
                        }
                        if (fin == '~' && ps == "6") { // PgDn
                            if (!hits.empty()) sel = std::min(hits.size() - 1, sel + 10);
                            drawBox();
                            continue;
                        }
                        if (fin == 'C' && !hits.empty()) { // Right arrow: insert match
                            chosenText = allItems[hits[sel].itemIdx].text;
                            accepted = true;
                            break;
                        }
                    }
                    continue;
                }
                if ((unsigned char)sc >= 32) {
                    query += sc;
                    if (((unsigned char)sc & 0x80) != 0) {
                        int need = ((sc & 0xE0) == 0xC0) ? 1 : ((sc & 0xF0) == 0xE0) ? 2 : 3;
                        for (int k = 0; k < need; k++) {
                            char nb = 0;
                            if (byteAvailableSoon(10) && readByte(nb) > 0) query += nb;
                        }
                    }
                    sel = 0; refilter(); drawBox();
                    continue;
                }
            }

            // Erase the floating box and return cursor up to the prompt line
            eraseBox();
            std::cout << "\x1b[1A\r" << std::flush;
            lastCurRow = lastRows - 1;

            if (accepted) {
                buf = chosenText;
                cursor = buf.size();
                if (runIt) { redraw(/*suppressGhost=*/true); endLine(); return buf; }
                redraw();
                continue;
            }
            buf = savedBuf;
            cursor = savedCursor;
            if (copied) liveCtx.postDisplay = "  \x1b[38;2;158;206;106m[copied to clipboard]\x1b[0m";
            redraw();
            liveCtx.postDisplay.clear();
            continue;
        }
        if (c == 9) { // Tab
            snapLiveIfScrolled();
            // If a ghost autosuggestion is showing (cursor at end of line),
            // Tab ACCEPTS it -- so you never need to reach for Right-arrow.
            // Only when there's no suggestion does Tab fall through to normal
            // completion of the word under the cursor.
            if (cursor == buf.size()) {
                std::string s = currentSuggestion();
                if (!s.empty()) {
                    buf += s;
                    cursor = buf.size();
                    // If accepting the ghost completed a directory path, append
                    // the trailing '/' too -- otherwise a ghost-accepted folder
                    // (e.g. "cd Down" -> "Downloads") lands without the slash the
                    // real Tab-completion path would have added.
                    auto [gws, gword] = wordUnderCursor(buf, cursor);
                    (void)gws;
                    std::string glk = unquoteWord(gword);
                    if (!glk.empty() && glk.back() != '/' && glk.back() != '\\' && isDirectory(glk)) {
                        buf += (glk.find('\\') != std::string::npos ? '\\' : '/');
                        cursor = buf.size();
                    }
                    redraw();
                    continue;
                }
            }
            auto [wordStart, word] = wordUnderCursor(buf, cursor);
            bool cmdPos = isCommandPosition(buf, wordStart);
            // Look up the UNQUOTED text: the user may already be inside quotes
            // from a previous completion (`ls 'My Doc`), and the filesystem
            // knows the name without them.
            std::string lookup = unquoteWord(word);
            // A command-position word that LOOKS like a path is completed as a
            // path, not as a command name. `/usr/local/b`, `./build`, `~/bin/x`
            // are all invocations by path, and searching $PATH/builtins for them
            // can never match -- so Tab did nothing at all there, while the same
            // word after `ls ` completed fine. Matches bash, which switches to
            // filename completion as soon as the word contains a '/'.
            bool pathLike = lookup.find('/') != std::string::npos ||
                            lookup.find('\\') != std::string::npos ||
                            (lookup.size() >= 2 && std::isalpha((unsigned char)lookup[0]) && lookup[1] == ':') ||
                            (!lookup.empty() && (lookup[0] == '~' || lookup[0] == '.'));
            bool asPath = !cmdPos || pathLike;
            // If the word was opened with a quote, completions stay in that
            // style -- replacing the whole word (quote included) with an
            // unquoted completion is what silently ate the user's quote.
            char openQ = (!word.empty() && (word[0] == '\'' || word[0] == '"')) ? word[0] : '\0';
            std::vector<std::string> candidates;
            std::unordered_map<std::string, std::string> descMap;
            bool suppressFiles = false;

            // Programmable per-command completions (native `complete`, `.fish` parser,
            // lazy Bash COMPREPLY & Zsh compadd bridges).
            // Slice the CURRENT simple command `[cmdStart, cursor)` so pipelines (`a | git che<Tab>`)
            // and mid-line cursor edits complete the right command & token index.
            size_t cmdStart = 0;
            {
                bool inS = false, inD = false;
                for (size_t k = 0; k < cursor && k < buf.size(); k++) {
                    char kc = buf[k];
                    if (kc == '\\' && !inS && k + 1 < cursor) { k++; continue; }
                    if (kc == '\'' && !inD) inS = !inS;
                    else if (kc == '"' && !inS) inD = !inD;
                    else if (!inS && !inD && (kc == '|' || kc == ';' || kc == '&' || kc == '(' || kc == '\n'))
                        cmdStart = k + 1;
                }
            }
            std::string curCmdFirstWord;
            if (!cmdPos && state) {
                std::vector<std::string> cwords;
                size_t wi = cmdStart;
                while (wi < cursor && wi < buf.size()) {
                    while (wi < cursor && (buf[wi] == ' ' || buf[wi] == '\t')) wi++;
                    if (wi >= cursor) break;
                    size_t ws = wi;
                    bool inS = false, inD = false;
                    while (wi < cursor) {
                        char wc = buf[wi];
                        if (wc == '\\' && !inS && wi + 1 < cursor) { wi += 2; continue; }
                        if (wc == '\'' && !inD) inS = !inS;
                        else if (wc == '"' && !inS) inD = !inD;
                        else if ((wc == ' ' || wc == '\t') && !inS && !inD) break;
                        wi++;
                    }
                    cwords.push_back(unquoteWord(buf.substr(ws, wi - ws)));
                }
                if (word.empty()) cwords.push_back("");
                if (!cwords.empty()) {
                    curCmdFirstWord = cwords[0];
                    size_t curIdx = cwords.size() - 1;
                    auto compItems = arkcomplete::completeCommandArgs(
                        cwords[0], cwords, curIdx, lookup, *state, suppressFiles);
                    for (auto& ci : compItems) {
                        candidates.push_back(ci.text);
                        if (!ci.desc.empty()) descMap[ci.text] = ci.desc;
                    }
                }
            }

            // Direct man-page / --help / PowerShell-cmdlet flag fallback (also covers
            // sessions without ShellState or when programmable completers found nothing).
            // Must run BEFORE completePath / completeFromIndex so random filenames never
            // drown out flag completions!
            const char* mpOff = getenv("ARK_MANPAGE_COMPLETE");
            if (candidates.empty() && !cmdPos && !lookup.empty() && lookup[0] == '-' &&
                !(mpOff && std::string(mpOff) == "0")) {
                std::string firstWord = curCmdFirstWord;
                if (firstWord.empty()) {
                    size_t p = cmdStart;
                    while (p < buf.size() && (buf[p] == ' ' || buf[p] == '\t')) p++;
                    size_t e = buf.find_first_of(" \t", p);
                    firstWord = (e == std::string::npos) ? buf.substr(p) : buf.substr(p, e - p);
                }
                for (auto& mf : manPageFlagsWithDesc(firstWord, lookup)) {
                    candidates.push_back(mf.flag);
                    if (!mf.desc.empty()) descMap[mf.flag] = mf.desc;
                }
                if (!candidates.empty()) suppressFiles = true;
            }
            if (!candidates.empty() && !cmdPos && !lookup.empty() && lookup[0] == '-') {
                asPath = false;
            }
            if (candidates.empty() && !suppressFiles) {
                candidates = asPath ? completePath(lookup) : completeCommand(lookup);
            }
            if ((candidates.empty() && !suppressFiles) || cmdPos) {
                for (auto& hit : completeFromIndex(word, cmdPos)) candidates.push_back(hit);
            }
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
            // Two spellings of the SAME file are one candidate. The filesystem
            // index answers with absolute paths, so `~/Desk` came back as both
            // "~/Desktop" and "/Users/you/Desktop" -- textually distinct, so the
            // unique-match test below failed and the trailing '/' never got
            // appended. Collapse by what the paths actually resolve to.
            if (asPath && candidates.size() > 1) {
                std::vector<std::string> uniq;
                std::vector<std::string> seenReal;
                for (const std::string& cand : candidates) {
                    char rp[PATH_MAX];
                    std::string key;
                    if (realpath(expandHome(cand).c_str(), rp)) key = rp;
                    else key = cand;                       // unresolvable: keep as-is
                    if (std::find(seenReal.begin(), seenReal.end(), key) != seenReal.end()) continue;
                    seenReal.push_back(key);
                    // Prefer the spelling closest to what was typed, so a
                    // completion of "~/Desk" stays "~/Desktop" rather than
                    // expanding to the absolute path under the user's cursor.
                    uniq.push_back(cand);
                }
                candidates.swap(uniq);
            }
            if (candidates.empty()) { continue; }

            std::string prefix = longestCommonPrefix(candidates);
            bool changed = false;
            // Compare against the UNQUOTED text -- `prefix` is a bare filesystem
            // name, so measuring it against the still-quoted `word` would think
            // nothing grew (or grew by the width of the quotes).
            if (prefix.size() > lookup.size()) {
                // Re-quote if the completed path needs it (spaces, metacharacters).
                std::string ins = !asPath ? prefix
                                  : openQ ? quoteCompletionAs(prefix, openQ)
                                          : quoteCompletion(prefix);
                buf.replace(wordStart, word.size(), ins);
                // For a still-ambiguous prefix, park the cursor INSIDE the closing
                // quote so continued typing stays within the quoted word.
                bool quoted = ins.size() >= 2 && (ins.back() == '\'' || ins.back() == '"');
                size_t afterIns = wordStart + ins.size();
                cursor = afterIns - ((quoted && candidates.size() > 1) ? 1 : 0);
                // Erase a pre-existing duplicate closing quote sitting AFTER `ins`
                // (never the closing quote `ins` itself just inserted!).
                if (quoted && afterIns < buf.size() && buf[afterIns] == ins.back())
                    buf.erase(afterIns, 1);
                changed = true;
            }
            // Append the separator on a UNIQUE match -- '/' for a directory so the
            // next Tab descends straight into it, ' ' otherwise. This deliberately
            // runs even when the word did NOT grow (prefix == word): typing a
            // directory name out in full and pressing Tab used to do nothing at
            // all, because the whole separator step sat inside the "it grew"
            // branch. Only for a single candidate -- with several, "src" among
            // {src, src2} is a real directory but slashing it would lock out src2.
            if (candidates.size() == 1 && !prefix.empty() && prefix.back() != '/' && prefix.back() != '\\') {
                char sep = (asPath && isDirectory(prefix))
                               ? (prefix.find('\\') != std::string::npos ? '\\' : '/')
                               : ' ';
                size_t at = cursor;
                // A directory's separator belongs INSIDE the closing quote --
                // 'My Docs/' rather than 'My Docs'/ -- so the path stays one
                // tidy quoted token as you keep descending.
                if ((sep == '/' || sep == '\\') && at > 0 && (buf[at - 1] == '\'' || buf[at - 1] == '"')) at--;
                if (at >= buf.size() || buf[at] != sep) {
                    buf.insert(at, 1, sep);
                    cursor++;
                    changed = true;
                }
            }
            if (changed) {
                redraw();
            } else if (candidates.size() > 1) {
                const char* menuOff = getenv("ARK_TAB_MENU");
                bool useMenu = !(menuOff && std::string(menuOff) == "0") &&
                               isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
                if (!useMenu) {
                    const char* thrEnv = getenv("ARK_TAB_LIST_THRESHOLD");
                    size_t threshold = 15;
                    if (thrEnv) { int t = atoi(thrEnv); if (t > 0) threshold = (size_t)t; }
                    if (candidates.size() > threshold && !tabListArmed) {
                        tabListArmed = true;
                        tabHint = "  " + std::to_string(candidates.size()) +
                                  " completions -- Tab again to list";
                        redraw();
                        continue;
                    }
                    tabListArmed = false;
                    tabHint.clear();
                    if (lastHadGhost) redraw(/*suppressGhost=*/true);
                    gotoEndOfInput();
                    std::cout << "\x1b[K\n";
                    if (!descMap.empty()) {
                        size_t maxW = 0;
                        for (const auto& cand : candidates) maxW = std::max(maxW, cand.size());
                        for (const auto& cand : candidates) {
                            std::cout << "  \x1b[38;2;122;162;247m" << cand << "\x1b[0m";
                            auto dit = descMap.find(cand);
                            if (dit != descMap.end() && !dit->second.empty()) {
                                std::cout << std::string(maxW - cand.size() + 3, ' ')
                                          << "\x1b[38;2;86;95;137m" << dit->second << "\x1b[0m";
                            }
                            std::cout << "\n";
                        }
                    } else {
                        for (size_t i = 0; i < candidates.size(); i++) {
                            std::cout << candidates[i];
                            if (i + 1 < candidates.size()) std::cout << "  ";
                        }
                        std::cout << "\n";
                    }
                    redrawFullPrompt();
                    continue;
                }

                // ── Interactive inline Tab-completion menu (ABI v1.5 customizable) ──
                tabListArmed = false;
                tabHint.clear();
                std::vector<arkplugins::CompletionMenuEntry> allEntries;
                allEntries.reserve(candidates.size());
                bool hasDescs = !descMap.empty();
                for (const auto& cand : candidates) {
                    arkplugins::CompletionMenuEntry e;
                    e.text = cand;
                    if (auto dit = descMap.find(cand); dit != descMap.end()) e.desc = dit->second;
                    e.isDir = asPath && isDirectory(cand);
                    e.isExec = cmdPos && !e.isDir;
                    allEntries.push_back(std::move(e));
                }

                std::string menuFilter;
                std::vector<arkplugins::CompletionMenuEntry> curItems = allEntries;
                int sel = 0;
                int scrollRow = 0;
                int drawnLines = 0;
                int curGridCols = 1;
                int curVisRows = 6;

                auto computeLayout = [&](int& tRows, int& tCols, int& maxMenuLines, int& visRows, int& gridCols) {
                    tRows = 24; tCols = 80;
                    platform::terminalSize(tRows, tCols);
                    maxMenuLines = std::max(5, std::min(12, tRows - 6));
                    visRows = std::max(2, maxMenuLines - 2);
                    if (hasDescs) {
                        gridCols = 1;
                    } else {
                        int maxItemW = 10;
                        for (const auto& it : curItems) {
                            int w = dispWidth(it.text) + (it.isDir ? 1 : 0);
                            if (w > maxItemW) maxItemW = w;
                        }
                        maxItemW = std::min(maxItemW, 34);
                        int innerW = std::max(20, std::min(tCols - 2, 116) - 4);
                        gridCols = std::max(1, std::min(5, innerW / (maxItemW + 5)));
                    }
                    curGridCols = gridCols;
                    curVisRows = visRows;
                };

                auto clampScroll = [&]() {
                    int n = (int)curItems.size();
                    if (n == 0) { sel = 0; scrollRow = 0; return; }
                    if (sel < 0) sel = 0;
                    if (sel >= n) sel = n - 1;
                    int selRow = sel / std::max(1, curGridCols);
                    if (selRow < scrollRow) scrollRow = selRow;
                    if (selRow >= scrollRow + curVisRows) scrollRow = selRow - curVisRows + 1;
                    int totalRows = (n + std::max(1, curGridCols) - 1) / std::max(1, curGridCols);
                    int maxScroll = std::max(0, totalRows - curVisRows);
                    if (scrollRow > maxScroll) scrollRow = maxScroll;
                    if (scrollRow < 0) scrollRow = 0;
                };

                auto refilterMenu = [&]() {
                    curItems.clear();
                    if (menuFilter.empty()) {
                        curItems = allEntries;
                    } else {
                        std::string lowQ = menuFilter;
                        for (char& ch : lowQ) ch = (char)std::tolower((unsigned char)ch);
                        std::vector<arkplugins::CompletionMenuEntry> pfxHits, subHits;
                        for (const auto& it : allEntries) {
                            std::string lowT = it.text;
                            for (char& ch : lowT) ch = (char)std::tolower((unsigned char)ch);
                            std::string lowD = it.desc;
                            for (char& ch : lowD) ch = (char)std::tolower((unsigned char)ch);
                            if (lowT.rfind(lowQ, 0) == 0) pfxHits.push_back(it);
                            else if (lowT.find(lowQ) != std::string::npos || lowD.find(lowQ) != std::string::npos)
                                subHits.push_back(it);
                        }
                        curItems.reserve(pfxHits.size() + subHits.size());
                        for (auto& x : pfxHits) curItems.push_back(std::move(x));
                        for (auto& x : subHits) curItems.push_back(std::move(x));
                    }
                    sel = 0;
                    scrollRow = 0;
                };

                auto repeatStrM = [](const char* s, int n) {
                    std::string r;
                    if (n > 0) { r.reserve((size_t)n * std::strlen(s)); for (int i = 0; i < n; i++) r += s; }
                    return r;
                };

                auto truncDisp = [&](const std::string& s, int maxW) -> std::string {
                    if (maxW <= 0) return "";
                    if (dispWidth(s) <= maxW) return s;
                    std::string out;
                    int w = 0;
                    for (size_t i = 0; i < s.size(); ) {
                        size_t nx = utf8Next(s, i);
                        std::string ch = s.substr(i, nx - i);
                        int cw = std::max(1, dispWidth(ch));
                        if (w + cw > maxW - 1) break;
                        out += ch; w += cw; i = nx;
                    }
                    if (maxW >= 1) out += "\xe2\x80\xa6";
                    return out;
                };

                auto eraseMenu = [&]() {
                    if (drawnLines > 0) {
                        std::cout << "\x1b[" << drawnLines << "A\r\x1b[J";
                        drawnLines = 0;
                    }
                    std::cout << "\x1b[1A\x1b[?25h" << std::flush;
                };

                if (lastHadGhost) redraw(/*suppressGhost=*/true);
                gotoEndOfInput();
                std::cout << "\r\n\x1b[?25l" << std::flush;

                auto drawMenu = [&]() {
                    int tRows = 24, tCols = 80, maxMenuLines = 10, visRows = 8, gridCols = 1;
                    computeLayout(tRows, tCols, maxMenuLines, visRows, gridCols);
                    clampScroll();

                    std::string frame = "\x1b[?2026h";
                    if (drawnLines > 0) frame += "\x1b[" + std::to_string(drawnLines) + "A\r\x1b[J";

                    int renderedLines = 0;
                    std::string pluginBody;
                    if (arkplugins::hasCompletionMenuRenderer()) {
                        pluginBody = arkplugins::renderCompletionMenu(
                            tCols, tRows, maxMenuLines, curItems, sel, scrollRow,
                            menuFilter, lookup, cmdPos, hasDescs, gridCols, renderedLines);
                    }
                    if (!pluginBody.empty() && renderedLines > 0) {
                        // Normalize bare '\n' to '\r\n' for raw-mode terminal output
                        std::string norm;
                        norm.reserve(pluginBody.size() + 32);
                        for (size_t k = 0; k < pluginBody.size(); k++) {
                            if (pluginBody[k] == '\n' && (k == 0 || pluginBody[k - 1] != '\r')) norm += "\r\n";
                            else norm += pluginBody[k];
                        }
                        if (norm.size() < 2 || norm.substr(norm.size() - 2) != "\r\n") norm += "\r\n";
                        frame += norm;
                        drawnLines = renderedLines;
                    } else {
                        // Built-in rounded TokyoNight interactive completion menu
                        int boxW = std::max(36, std::min(tCols - 2, 116));
                        int innerW = boxW - 4;
                        int totalRows = curItems.empty() ? 1 : ((int)curItems.size() + gridCols - 1) / gridCols;
                        int showRows = std::min(visRows, std::max(1, totalRows));

                        static constexpr const char* kDim   = "\x1b[38;2;86;95;137m";
                        static constexpr const char* kCyan  = "\x1b[1;38;2;125;207;255m";
                        static constexpr const char* kBlue  = "\x1b[38;2;122;162;247m";
                        static constexpr const char* kGreen = "\x1b[38;2;158;206;106m";
                        static constexpr const char* kYel   = "\x1b[38;2;224;175;104m";
                        static constexpr const char* kText  = "\x1b[38;2;192;202;245m";
                        static constexpr const char* kBgSel = "\x1b[48;2;36;40;59m\x1b[1;38;2;255;255;255m";
                        static constexpr const char* kR     = "\x1b[0m";

                        std::string title = "Completions";
                        if (!curItems.empty()) {
                            title += " (" + std::to_string(sel + 1) + "/" + std::to_string(curItems.size()) + ")";
                        } else {
                            title += " (0)";
                        }
                        if (!menuFilter.empty()) title += " · filter: " + menuFilter;
                        title = truncDisp(title, std::max(10, innerW - 2));
                        int hdrDash = std::max(1, boxW - 5 - dispWidth(title));
                        frame += std::string(kDim) + "╭─ " + kCyan + title + kR + kDim + " "
                               + repeatStrM("─", hdrDash) + "╮" + kR + "\r\n";

                        if (curItems.empty()) {
                            std::string msg = "No matches for '" + menuFilter + "' (Backspace to widen)";
                            msg = truncDisp(msg, innerW);
                            int pad = std::max(0, innerW - dispWidth(msg));
                            frame += std::string(kDim) + "│ " + msg + std::string((size_t)pad, ' ') + " │" + kR + "\r\n";
                        } else if (hasDescs || gridCols <= 1) {
                            int maxNameW = 8;
                            for (const auto& it : curItems) {
                                int w = dispWidth(it.text) + (it.isDir ? 1 : 0);
                                if (w > maxNameW) maxNameW = w;
                            }
                            int nameColW = std::min(maxNameW + 2, std::max(14, innerW / 2));
                            int descColW = std::max(0, innerW - nameColW - 4);
                            for (int r = 0; r < showRows; r++) {
                                int idx = scrollRow + r;
                                if (idx < (int)curItems.size()) {
                                    const auto& it = curItems[(size_t)idx];
                                    bool isSel = (idx == sel);
                                    std::string nm = it.text + (it.isDir ? "/" : "");
                                    nm = truncDisp(nm, nameColW);
                                    int nmPad = std::max(0, nameColW - dispWidth(nm));
                                    std::string ds = (descColW > 2) ? truncDisp(it.desc, descColW) : "";
                                    int dsPad = std::max(0, descColW - dispWidth(ds));
                                    const char* itemCol = it.isDir ? kBlue
                                                        : (!it.text.empty() && it.text[0] == '-') ? kYel
                                                        : it.isExec ? kGreen : kText;
                                    frame += std::string(kDim) + "│ " + kR;
                                    if (isSel) {
                                        frame += std::string(kBgSel) + "▶ " + nm + std::string((size_t)nmPad, ' ');
                                        if (descColW > 0) frame += "  " + ds + std::string((size_t)dsPad, ' ');
                                        frame += kR;
                                    } else {
                                        frame += std::string("  ") + itemCol + nm + kR + std::string((size_t)nmPad, ' ');
                                        if (descColW > 0) frame += std::string("  ") + kDim + ds + kR + std::string((size_t)dsPad, ' ');
                                    }
                                    frame += std::string(" ") + kDim + "│" + kR + "\r\n";
                                }
                            }
                        } else {
                            int cellW = std::max(10, innerW / gridCols);
                            for (int r = 0; r < showRows; r++) {
                                int rowIdx = scrollRow + r;
                                frame += std::string(kDim) + "│ " + kR;
                                int usedW = 0;
                                for (int cc = 0; cc < gridCols; cc++) {
                                    int idx = rowIdx * gridCols + cc;
                                    if (idx < (int)curItems.size()) {
                                        const auto& it = curItems[(size_t)idx];
                                        bool isSel = (idx == sel);
                                        std::string nm = it.text + (it.isDir ? "/" : "");
                                        nm = truncDisp(nm, std::max(4, cellW - 3));
                                        int pad = std::max(0, cellW - 2 - dispWidth(nm));
                                        const char* itemCol = it.isDir ? kBlue
                                                            : (!it.text.empty() && it.text[0] == '-') ? kYel
                                                            : it.isExec ? kGreen : kText;
                                        if (isSel) {
                                            frame += std::string(kBgSel) + "▶ " + nm + std::string((size_t)pad, ' ') + kR;
                                        } else {
                                            frame += std::string("  ") + itemCol + nm + kR + std::string((size_t)pad, ' ');
                                        }
                                        usedW += cellW;
                                    } else {
                                        frame += std::string((size_t)cellW, ' ');
                                        usedW += cellW;
                                    }
                                }
                                if (usedW < innerW) frame += std::string((size_t)(innerW - usedW), ' ');
                                frame += std::string(" ") + kDim + "│" + kR + "\r\n";
                            }
                        }

                        std::string ftr = "Tab/↑↓ move · type filter · Enter accept · Esc close";
                        if (dispWidth(ftr) > innerW - 2) ftr = "Tab/↑↓ · Enter · Esc";
                        int ftrDash = std::max(1, boxW - 5 - dispWidth(ftr));
                        frame += std::string(kDim) + "╰─ " + ftr + " " + repeatStrM("─", ftrDash) + "╯" + kR + "\r\n";
                        drawnLines = showRows + 2;
                    }
                    frame += "\x1b[?2026l";
                    std::cout << frame << std::flush;
                };

                drawMenu();

                bool acceptedMenu = false;
                std::string chosenItem;
                bool chosenIsDir = false;

                for (;;) {
                    char mc;
                    ssize_t mn = (ssize_t)arkinput::readByte(mc, /*retryEINTR=*/true);
                    if (mn < 0 && errno == EINTR) continue;
                    if (mn <= 0) break;

                    if (mc == 3 || mc == 7) break; // Ctrl-C / Ctrl-G: cancel
                    if (mc == '\r' || mc == '\n') {
                        if (!curItems.empty()) {
                            chosenItem = curItems[(size_t)sel].text;
                            chosenIsDir = curItems[(size_t)sel].isDir;
                            acceptedMenu = true;
                        }
                        break;
                    }
                    if (mc == '\t' || mc == 14) { // Tab / Ctrl-N: next
                        if (!curItems.empty()) sel = (sel + 1) % (int)curItems.size();
                        drawMenu();
                        continue;
                    }
                    if (mc == 16) { // Ctrl-P: previous
                        if (!curItems.empty()) sel = (sel + (int)curItems.size() - 1) % (int)curItems.size();
                        drawMenu();
                        continue;
                    }
                    if (mc == ' ' && menuFilter.empty() && !curItems.empty()) {
                        chosenItem = curItems[(size_t)sel].text;
                        chosenIsDir = curItems[(size_t)sel].isDir;
                        acceptedMenu = true;
                        break;
                    }
                    if (mc == 127 || mc == 8) { // Backspace
                        if (menuFilter.empty()) break;
                        size_t pr = utf8Prev(menuFilter, menuFilter.size());
                        menuFilter.erase(pr);
                        refilterMenu();
                        drawMenu();
                        continue;
                    }
                    if (mc == '\x1b') {
                        if (!byteAvailableSoon(35)) break; // standalone Esc: cancel
                        char f1 = 0;
                        if (readByte(f1) <= 0) break;
                        if (f1 == '[' || f1 == 'O') {
                            std::string mp;
                            char mf = 0;
                            if (f1 == 'O') {
                                if (readByte(mf) <= 0) continue;
                            } else {
                                while (readByte(mf) > 0) {
                                    if (mf >= 0x40 && mf <= 0x7E) break;
                                    mp += mf;
                                }
                            }
                            int n = (int)curItems.size();
                            if (n > 0) {
                                if (mf == 'Z') { // Shift-Tab
                                    sel = (sel + n - 1) % n;
                                } else if (mf == 'B') { // Down
                                    sel = (sel + curGridCols < n) ? (sel + curGridCols) : (sel % std::max(1, curGridCols));
                                } else if (mf == 'A') { // Up
                                    if (sel >= curGridCols) sel -= curGridCols;
                                    else {
                                        int col = sel % std::max(1, curGridCols);
                                        int lastRow = (n - 1) / std::max(1, curGridCols);
                                        int candIdx = lastRow * curGridCols + col;
                                        sel = (candIdx < n) ? candIdx : (n - 1);
                                    }
                                } else if (mf == 'C') { // Right
                                    if (curGridCols > 1) sel = (sel + 1) % n;
                                    else {
                                        chosenItem = curItems[(size_t)sel].text;
                                        chosenIsDir = curItems[(size_t)sel].isDir;
                                        acceptedMenu = true;
                                        break;
                                    }
                                } else if (mf == 'D') { // Left
                                    if (curGridCols > 1) sel = (sel + n - 1) % n;
                                } else if (mf == '~' && mp == "5") { // PgUp
                                    sel = std::max(0, sel - curVisRows * std::max(1, curGridCols));
                                } else if (mf == '~' && mp == "6") { // PgDn
                                    sel = std::min(n - 1, sel + curVisRows * std::max(1, curGridCols));
                                }
                                drawMenu();
                            }
                        }
                        continue;
                    }
                    if ((unsigned char)mc >= 32) {
                        menuFilter += mc;
                        refilterMenu();
                        drawMenu();
                        continue;
                    }
                }

                eraseMenu();
                if (acceptedMenu && !chosenItem.empty()) {
                    std::string ins = !asPath ? chosenItem
                                      : openQ ? quoteCompletionAs(chosenItem, openQ)
                                              : quoteCompletion(chosenItem);
                    buf.replace(wordStart, word.size(), ins);
                    size_t afterIns = wordStart + ins.size();
                    bool quoted = ins.size() >= 2 && (ins.back() == '\'' || ins.back() == '"');
                    if (quoted && afterIns < buf.size() && buf[afterIns] == ins.back())
                        buf.erase(afterIns, 1);
                    cursor = afterIns;
                    if (!chosenItem.empty() && chosenItem.back() != '/' && chosenItem.back() != '\\') {
                        char sep = chosenIsDir
                                       ? (chosenItem.find('\\') != std::string::npos ? '\\' : '/')
                                       : ' ';
                        size_t at = cursor;
                        if ((sep == '/' || sep == '\\') && at > 0 && (buf[at - 1] == '\'' || buf[at - 1] == '"')) at--;
                        if (at >= buf.size() || buf[at] != sep) {
                            buf.insert(at, 1, sep);
                            cursor++;
                        }
                    }
                }
                redraw();
            }
            continue;
        }
        if (c == '\x1b') { // escape sequence (arrow keys, Alt+word-jumps) OR
                            // a standalone Escape key press
            if (!byteAvailableSoon(50)) {
                if (nvimActive()) {
                    if (nvim.mode == arknvim::Mode::Insert) {
                        nvim.enterNormal(buf, cursor);
                        nvimInsertUndoArmed = false;
                        syncNvimModeUi();
                        redraw(/*suppressGhost=*/true);
                    } else {
                        bool dirty = false;
                        nvim.handleKey('\x1b', buf, cursor, dirty);
                        syncNvimModeUi();
                        if (dirty) redraw(/*suppressGhost=*/true);
                    }
                    continue;
                }
                if (state) {
                    if (auto kb = arkedit::lookupKeyBinding(std::string(1, '\x1b'))) {
                        bool ret = false; std::optional<std::string> rv;
                        runKeyBinding(*kb, ret, rv);
                        if (ret) return rv;
                        continue;
                    }
                }
                // Standalone Escape: cancel the line cleanly (no ^C printed).
                g_readLineCancelled = true;
                g_readLineCancelledByCtrlC = false;
                g_readLineCancelledText = buf;
                if (lastHadGhost) redraw(/*suppressGhost=*/true);
                gotoEndOfInput();
                std::cout << "\x1b[K\n" << std::flush;
                return std::string();
            }
            char first;
            if (readByte(first) <= 0) continue;

            // Check two-byte Escape bindings FIRST — including Readline prefix
            // macros on `\e[` and `\eO` (e.g. `bind '"\e[":"\xC0\x9B["'`).
            // When no prefix binding exists for `\e[` / `\eO`, we fall through
            // to CSI / SS3 parsing below.
            if (state) {
                std::string escSeq = std::string("\x1b") + first;
                if (auto kb = arkedit::lookupKeyBinding(escSeq)) {
                    bool ret = false; std::optional<std::string> rv;
                    runKeyBinding(*kb, ret, rv);
                    if (ret) return rv;
                    continue;
                }
            }
            if (first == 'b') { moveWordBackward(buf, cursor); redraw(); continue; }
            if (first == 'f') { moveWordForward(buf, cursor); redraw(); continue; }

            std::string params;
            char final = 0;
            bool sgrMouse = false;

            // SS3 (application cursor keys, DECCKM): ESC O <final>. When a TUI
            // child (a pager, dotnet, vim...) enables application-cursor-keys mode
            // with ESC[?1h and exits without restoring it, the terminal sends
            // arrows as ESC O A/B/C/D instead of the normal CSI ESC [ A. Without
            // handling this, ESC O was discarded and the trailing letter was typed
            // into the line as literal text -- pressing arrows printed "ACDBAABCC".
            // There are no parameters in SS3, so read the single final byte and
            // fall through to the same dispatch as the CSI arrows below.
            if (first == 'O') {
                char b;
                if (readByte(b) <= 0) continue;
                final = b;
            } else if (first == '[') {
                // CSI sequence: ESC [ <params...> <final-letter>. The previous
                // version assumed every sequence was exactly 3 bytes total (ESC
                // [ X) -- true for a plain arrow key, but NOT for anything with
                // modifier parameters like Alt+Right's xterm form ESC[1;3C. That
                // fixed-length assumption meant reading a byte too few for a
                // longer sequence, treating whatever came next (unrelated,
                // possibly the user's very next real keystroke) as if it were
                // part of this one. Read until a letter (or ~) terminates it.
                for (;;) {
                    char b;
                    if (readByte(b) <= 0) break;
                    // SGR mouse report: ESC [ < btn ; col ; row (M|m). The '<' can only
                    // appear as the FIRST parameter byte, and only for a mouse report.
                    // It has to be recognized here because such a report easily exceeds
                    // the 8-byte sanity guard below ("<35;70;15" is 9) -- which is the
                    // bug that produced garbage input: the guard aborted mid-sequence,
                    // leaving the tail (digits and the terminating 'M') unconsumed, so
                    // it fell through and got typed into the line as literal text. Runs
                    // of "M3M5M7M..." in the history file are exactly that.
                    if (params.empty() && b == '<') { sgrMouse = true; params += b; continue; }
                    // Standard ECMA-48 CSI final byte range is 0x40 ('@') .. 0x7E ('~'),
                    // which covers letters, '~', and '_' (Windows Terminal win32-input-mode).
                    if ((unsigned char)b >= 0x40 && (unsigned char)b <= 0x7E) { final = b; break; }
                    params += b;
                    if (params.size() > 48u) break; // guard vs a malformed/runaway sequence
                }
            } else {
                continue; // unrecognized 2-byte escape, discard
            }

            // Bracketed paste (DECSET ?2004h): ESC [ 200 ~ <pasted bytes> ESC [ 201 ~
            // Capture the entire pasted payload (including multi-line commands) as one
            // edit buffer insertion instead of executing only the first line.
            if (first == '[' && final == '~' && params == "200") {
                snapLiveIfScrolled();
                std::string pasted;
                static constexpr char kEndSeq[] = "\x1b[201~";
                static constexpr size_t kEndLen = 6;
                size_t matchPos = 0;
                static constexpr size_t kMaxPasteBytes = 1024 * 1024;
                while (pasted.size() < kMaxPasteBytes) {
                    char pc = 0;
                    if (readByte(pc) <= 0) break;
                    if (pc == kEndSeq[matchPos]) {
                        matchPos++;
                        if (matchPos == kEndLen) break;
                        continue;
                    }
                    if (matchPos > 0) {
                        pasted.append(kEndSeq, matchPos);
                        matchPos = 0;
                        if (pc == kEndSeq[0]) { matchPos = 1; continue; }
                    }
                    pasted += pc;
                }
                std::string norm;
                norm.reserve(pasted.size());
                for (size_t pi = 0; pi < pasted.size(); pi++) {
                    unsigned char uc = (unsigned char)pasted[pi];
                    if (uc == '\r') {
                        if (pi + 1 < pasted.size() && pasted[pi + 1] == '\n') pi++;
                        norm += '\n';
                    } else if (uc == '\n' || uc == '\t' || (uc >= 0x20 && uc != 0x7f)) {
                        norm += (char)uc;
                    }
                }
                while (!norm.empty() && norm.back() == '\n') norm.pop_back();
                if (!norm.empty()) {
                    buf.insert(cursor, norm);
                    cursor += norm.size();
                    redraw();
                }
                continue;
            }

            // Windows Terminal / ConPTY win32-input-mode: ESC [ Vk ; Sc ; Uc ; Kd ; Cs ; Rc _
            // Ignore key-ups and zero events completely (never leak raw params into the line),
            // and decode real key-downs cleanly into normal UTF-8 / VT input.
            if (final == '_') {
                int vals[6] = {0, 0, 0, 0, 0, 1};
                int field = 0;
                bool hasVal = false;
                int cur = 0;
                for (size_t i = 0; i <= params.size() && field < 6; i++) {
                    char ch = (i < params.size()) ? params[i] : ';';
                    if (ch >= '0' && ch <= '9') {
                        cur = cur * 10 + (ch - '0');
                        hasVal = true;
                    } else if (ch == ';') {
                        if (hasVal) vals[field] = cur;
                        field++;
                        cur = 0;
                        hasVal = false;
                    }
                }
                int vk = vals[0], uc = vals[2], kd = vals[3], rc = vals[5] > 0 ? vals[5] : 1;
                if (rc > 32) rc = 32;
                if (kd != 0) {
                    std::string decoded;
                    if (uc > 0 && uc <= 0x10FFFF) {
                        if (uc < 0x80) decoded += (char)uc;
                        else if (uc < 0x800) {
                            decoded += (char)(0xC0 | (uc >> 6));
                            decoded += (char)(0x80 | (uc & 0x3F));
                        } else if (uc < 0x10000) {
                            decoded += (char)(0xE0 | (uc >> 12));
                            decoded += (char)(0x80 | ((uc >> 6) & 0x3F));
                            decoded += (char)(0x80 | (uc & 0x3F));
                        } else {
                            decoded += (char)(0xF0 | (uc >> 18));
                            decoded += (char)(0x80 | ((uc >> 12) & 0x3F));
                            decoded += (char)(0x80 | ((uc >> 6) & 0x3F));
                            decoded += (char)(0x80 | (uc & 0x3F));
                        }
                    } else {
                        switch (vk) {
                            case 0x25: decoded = "\x1b[D"; break; // Left
                            case 0x26: decoded = "\x1b[A"; break; // Up
                            case 0x27: decoded = "\x1b[C"; break; // Right
                            case 0x28: decoded = "\x1b[B"; break; // Down
                            case 0x24: decoded = "\x1b[H"; break; // Home
                            case 0x23: decoded = "\x1b[F"; break; // End
                            case 0x2E: decoded = "\x1b[3~"; break; // Delete
                            default: break;
                        }
                    }
                    if (!decoded.empty()) {
                        std::string rep;
                        rep.reserve(decoded.size() * (size_t)rc);
                        for (int k = 0; k < rc; k++) rep += decoded;
                        arkinput::pushFront(rep.data(), rep.size());
                    }
                }
                continue;
            }

            // ark never enables mouse reporting, so any report we see is fallout
            // from a child that turned it on and died without restoring it (see
            // chrome.h's disableMouseReporting). Discard rather than type it.
            if (sgrMouse) {
                // Session mux: SGR mouse report "<btn;col;row" with final 'M' (press/drag/wheel)
                // or 'm' (release). Handles wheel scroll, click-drag text selection + auto-copy,
                // double/triple-click selection, and right-click paste.
                if (scrollback::enabled()) {
                    int btn = 0, mcol = 1, mrow = 1;
                    if (sscanf(params.c_str() + 1, "%d;%d;%d", &btn, &mcol, &mrow) >= 1) {
                        bool isRelease = (final == 'm');
                        int step = 3;
                        if (const char* s = getenv("ARK_SCROLL_STEP")) { int v = atoi(s); if (v >= 1) step = v; }
                        int wheelBase = btn & ~28; // ignore Shift/Alt/Ctrl modifier bits on scroll wheel
                        if (!isRelease && wheelBase == 64) {
                            if (scrollback::hasSelection()) scrollback::clearSelection(buildLivePromptRows());
                            if (scrollback::scrollByNoPaint(+step)) scrollPending = true;
                            continue;
                        }
                        if (!isRelease && wheelBase == 65) {
                            if (scrollback::hasSelection()) scrollback::clearSelection(buildLivePromptRows());
                            if (scrollback::scrollByNoPaint(-step)) scrollPending = true;
                            continue;
                        }
                        if (wheelBase == 66 || wheelBase == 67) continue; // horizontal scroll: ignore cleanly
                        // Right-click release: paste from clipboard (matches Windows Terminal / Sodium UX)
                        if (isRelease && (btn & 3) == 2 && (btn & 32) == 0 && btn < 64) {
                            std::string clip = scrollback::readClipboardText();
                            if (!clip.empty()) {
                                snapLiveIfScrolled();
                                if (scrollback::hasSelection()) scrollback::clearSelection(buildLivePromptRows());
                                std::string norm;
                                norm.reserve(clip.size());
                                for (size_t pi = 0; pi < clip.size(); pi++) {
                                    unsigned char uc = (unsigned char)clip[pi];
                                    if (uc == '\r') {
                                        if (pi + 1 < clip.size() && clip[pi + 1] == '\n') pi++;
                                        norm += '\n';
                                    } else if (uc == '\n' || uc == '\t' || (uc >= 0x20 && uc != 0x7f)) {
                                        norm += (char)uc;
                                    }
                                }
                                while (!norm.empty() && norm.back() == '\n') norm.pop_back();
                                if (!norm.empty()) {
                                    buf.insert(cursor, norm);
                                    cursor += norm.size();
                                    redraw();
                                }
                            }
                            continue;
                        }
                        bool needPrompt = false;
                        if (scrollback::handleMouse(btn, mcol, mrow, isRelease, buildLivePromptRows(), needPrompt)) {
                            if (needPrompt) redrawFullPrompt();
                            continue;
                        }
                    }
                }
                continue;                              // otherwise discard the report
            }
            // Session mux: Shift+PgUp / Shift+PgDn page through the scrollback.
            if (scrollback::enabled()) {
                // Page up/down through scrollback -- plain PageUp/PageDown ("5"/"6")
                // AND the Shift variants ("5;2"/"6;2"), so it works whichever the
                // terminal sends.
                if (final == '~' && (params == "5" || params == "5;2")) {
                    if (scrollback::hasSelection()) scrollback::clearSelection(buildLivePromptRows());
                    scrollback::scrollBy(scrollback::pageRows());
                    if (scrollback::atLive()) redrawFullPrompt();
                    continue;
                }
                if (final == '~' && (params == "6" || params == "6;2")) {
                    if (scrollback::hasSelection()) scrollback::clearSelection(buildLivePromptRows());
                    scrollback::scrollBy(-scrollback::pageRows());
                    if (scrollback::atLive()) redrawFullPrompt();
                    continue;
                }
            }
            if (final == 'M' && params.empty()) {      // X10 form: 3 raw bytes follow
                char ignore;
                for (int i = 0; i < 3; i++) if (readByte(ignore) <= 0) break;
                continue;
            }

            // Ctrl+Shift+J opens the jobs panel. Terminals with enhanced-key
            // reporting (Kitty protocol / modifyOtherKeys -- Ghostty, iTerm2)
            // send it as CSI-u "ESC[106;6u" (base 'j') / "ESC[74;6u" ('J'), or
            // the xterm CSI-27 form "ESC[27;6;106~". Legacy terminals that fold
            // it to a bare Ctrl+J can't be distinguished here (that's LF); set
            // ARK_JOBS_KEY to a spare control byte for those.
            if (onJobsPanel &&
                ((final == 'u' && (params == "106;6" || params == "74;6")) ||
                 (final == '~' && (params == "27;6;106" || params == "27;6;74")))) {
                onJobsPanel();
                redraw();
                continue;
            }

            // Check user/Readline CSI / SS3 keybindings (e.g. `bind '"\e[A": history-search-backward'`,
            // `bind '"\e[1;5C": forward-word'`, `bind -x '"\e[...": fn'`) before built-in defaults!
            if (state && final != 0) {
                std::string fullSeq = std::string("\x1b") + first + params + final;
                auto kb = arkedit::lookupKeyBinding(fullSeq);
                if (!kb && first == 'O') kb = arkedit::lookupKeyBinding(std::string("\x1b[") + final);
                if (kb) {
                    snapLiveIfScrolled();
                    bool ret = false; std::optional<std::string> rv;
                    runKeyBinding(*kb, ret, rv);
                    if (ret) return rv;
                    continue;
                }
            }

            if (nvimActive() && nvim.mode != arknvim::Mode::Insert && params.empty() &&
                (final == 'A' || final == 'B' || final == 'C' || final == 'D')) {
                snapLiveIfScrolled();
                bool dirty = false;
                arknvim::Action act = nvim.handleArrow(final, buf, cursor, dirty);
                if (act == arknvim::Action::HistPrev && histIndex > 0) {
                    if (histIndex == (int)history.lines().size()) pendingLine = buf;
                    histIndex--;
                    buf = history.lines()[(size_t)histIndex];
                    cursor = buf.empty() ? 0 : utf8Prev(buf, buf.size());
                    redraw();
                } else if (act == arknvim::Action::HistNext && histIndex < (int)history.lines().size()) {
                    histIndex++;
                    buf = (histIndex == (int)history.lines().size()) ? pendingLine : history.lines()[(size_t)histIndex];
                    cursor = buf.empty() ? 0 : utf8Prev(buf, buf.size());
                    redraw();
                } else if (dirty) {
                    redraw();
                }
                continue;
            }

            if (final == 'C' && params.empty()) { // Right: forward char, or accept ONE WORD of the suggestion
                snapLiveIfScrolled();
                if (cursor < buf.size()) { cursor = utf8Next(buf, cursor); redraw(); }
                else {
                    std::string s = currentSuggestion();
                    if (!s.empty()) {
                        size_t adv = 0;
                        if (s.find('/') != std::string::npos) {
                            // PATH suggestion: accept just the next path SEGMENT,
                            // stopping at the next '/', so `cd ~/Test/F` -> `Folder`
                            // -> `Folder/Poo` walks the tree one dir per press. A
                            // leading '/' (the boundary from the previous accept) is
                            // taken with this segment so it advances instead of
                            // stalling. Ctrl-F / Tab still accept the whole path.
                            size_t start = (s[0] == '/') ? 1 : 0;
                            size_t slash = s.find('/', start);
                            adv = (slash == std::string::npos) ? s.size() : slash;
                        } else {
                            // Non-path: accept just the next word (fish-style): skip
                            // leading spaces, take the word, include one trailing space.
                            while (adv < s.size() && s[adv] == ' ') adv++;
                            while (adv < s.size() && s[adv] != ' ') adv++;
                            if (adv < s.size() && s[adv] == ' ') adv++;
                        }
                        buf += s.substr(0, adv);
                        cursor = buf.size();
                        redraw();
                    }
                }
            }
            else if (final == 'D' && params.empty() && cursor > 0) { snapLiveIfScrolled(); cursor = utf8Prev(buf, cursor); redraw(); }
            else if (final == 'C' && (params == "1;3" || params == "1;5")) { snapLiveIfScrolled(); moveWordForward(buf, cursor); redraw(); }  // Alt/Ctrl+Right
            else if (final == 'D' && (params == "1;3" || params == "1;5")) { snapLiveIfScrolled(); moveWordBackward(buf, cursor); redraw(); } // Alt/Ctrl+Left
            else if (final == '~' && params == "3") { // Delete key
                snapLiveIfScrolled();
                if (cursor < buf.size()) { size_t nx = utf8Next(buf, cursor); buf.erase(cursor, nx - cursor); redraw(); }
            }
            else if (final == '~' && params == "3;5") { // Ctrl+Delete: kill-word
                snapLiveIfScrolled();
                size_t e = cursor;
                while (e < buf.size() && std::isspace((unsigned char)buf[e])) e++;
                while (e < buf.size() && !std::isspace((unsigned char)buf[e])) e++;
                killBuffer = buf.substr(cursor, e - cursor);
                buf.erase(cursor, e - cursor);
                redraw();
            }
            else if ((final == 'H' && params.empty()) || (final == '~' && (params == "1" || params == "7"))) { snapLiveIfScrolled(); cursor = 0; redraw(); }           // Home
            else if ((final == 'F' && params.empty()) || (final == '~' && (params == "4" || params == "8"))) { snapLiveIfScrolled(); cursor = buf.size(); redraw(); }  // End
            else if (final == 'A' && params.empty()) { // Up: older history
                snapLiveIfScrolled();
                if (histIndex > 0) {
                    // Leaving the editing line for history: stash what you typed
                    // so ↓ can bring it right back (readline behavior).
                    if (histIndex == (int)history.lines().size()) pendingLine = buf;
                    histIndex--;
                    buf = history.lines()[histIndex];
                    cursor = buf.size();
                    redraw();
                }
            } else if (final == 'B' && params.empty()) { // Down: newer history
                snapLiveIfScrolled();
                if (histIndex < (int)history.lines().size()) {
                    histIndex++;
                    // Back past the newest entry -> restore the stashed in-progress line.
                    buf = histIndex == (int)history.lines().size() ? pendingLine : history.lines()[histIndex];
                    cursor = buf.size();
                    redraw();
                }
            }
            continue;
        }
        if (c == ' ') maybeExpandAbbr();
        // Live autocorrect (ARK_LIVE_AUTOCORRECT=1): pressing space right after a
        // typo'd COMMAND word (no space in the buffer yet, at its end) fixes it in
        // place before the space is inserted. Only an unrejected word with a
        // confident single-edit fix; the space is added by the insert below and
        // sets up the one-backspace undo.
        if (c == ' ' && cursor == buf.size() && !buf.empty() && buf.find(' ') == std::string::npos) {
            // `isValidCommand` (when provided) knows aliases + functions + builtins
            // + $PATH, so a word defined ONLY as a config alias/function (e.g.
            // `teee`) is NOT treated as a typo and left alone. commandExists() alone
            // sees just $PATH, which made live-autocorrect "fix" your own aliases.
            bool typedIsValid = isValidCommand ? isValidCommand(buf) : commandExists(buf);
            // Only ever autocorrect something that LOOKS like a command name (starts
            // with a letter/digit/_/.//~). Otherwise a bare special char -- `$`, `#`
            // (a comment!), `[`, `!` -- got "corrected" to the nearest edit-distance-1
            // command (`[`), which is nonsense.
            unsigned char b0 = (unsigned char)buf[0];
            bool looksLikeCmd = std::isalnum(b0) || b0 == '_' || b0 == '.' || b0 == '/' || b0 == '~';
            if (const char* on = getenv("ARK_LIVE_AUTOCORRECT");
                on && std::string(on) == "1" && looksLikeCmd && buf != acSuppressed && !typedIsValid) {
                std::string fix = suggestCommand(buf);
                if (!fix.empty() && fix != buf && levenshtein(buf, fix) == 1 && commandExists(fix)) {
                    acOriginal = buf;
                    buf = fix;
                    cursor = buf.size();
                    justCorrected = true;
                    acEnd = cursor + 1; // just after the space about to be inserted
                }
            }
        }
        // Only insert printable ASCII (0x20-0x7e) or UTF-8 bytes (high bit set).
        // Any other unhandled control byte -- Ctrl-B (0x02), Ctrl-T, a stray
        // 0x7f, a leaked escape-sequence remnant -- is dropped instead of being
        // embedded as a raw control char into the command that then runs.
        if ((unsigned char)c >= 0x20 && (unsigned char)c != 0x7f) {
            // Typing while scrolled back in the session mux snaps to live first.
            snapLiveIfScrolled();
            if (nvimActive() && !nvimInsertUndoArmed) {
                nvim.pushUndo(buf, cursor);
                nvimInsertUndoArmed = true;
            }
            buf.insert(cursor, 1, c);
            cursor++;
            redraw();
        }
    }
}
