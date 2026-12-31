#include "nucapture.h"
#include "input.h"
#include "platform.h"
#include "scrollback_session.h"
#include "value.h"
#include "jobs.h"   // BlockSigchld -- the global SIGCHLD handler must not reap our child
#include "win_compat.h"
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>   // openpty (BSD/macOS)
#else
#include <pty.h>    // openpty (glibc/Linux)
#endif
#endif

namespace nucapture {
namespace {

void termSize(int& rows, int& cols) {
    if (!platform::terminalSize(rows, cols) || rows <= 0) { rows = 24; cols = 80; }
}

void writeAll(int fd, const char* p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
        off += (size_t)w;
    }
}

#ifndef _WIN32
// Propagate a terminal resize to the captured child. The 1Hz idle ticker
// (SIGALRM) and SIGWINCH both interrupt this loop's select()/read() with EINTR
// (both handlers run without SA_RESTART); on any such wakeup we compare the live
// terminal size against the last size pushed to the child and, on a real change,
// resize the child's PTY and poke it with SIGWINCH so it re-renders. The child is
// a session/group leader (setsid), so kill(-pid, ...) reaches it. Returns true if
// a resize was actually applied.
bool propagateResize(int master, pid_t pid, struct winsize& last) {
    struct winsize cur{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &cur) != 0 || cur.ws_row == 0) return false;
    if (cur.ws_row == last.ws_row && cur.ws_col == last.ws_col) return false;
    last = cur;
    ioctl(master, TIOCSWINSZ, &cur);
    kill(-pid, SIGWINCH);
    return true;
}
#endif

// First non-whitespace byte of s, or 0 if s is empty/all whitespace so far.
char firstNonWs(const std::string& s) {
    for (char c : s) { if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue; return c; }
    return 0;
}

} // namespace

bool enabled() {
    const char* v = getenv("ARK_NU_MODE");
    return v && std::string(v) == "1";
}

bool isInteractiveCommand(const std::string& name) {
    std::string b = name;
    auto sl = b.find_last_of("/\\");
    if (sl != std::string::npos) b = b.substr(sl + 1);
#ifdef _WIN32
    for (char& c : b) c = (char)std::tolower((unsigned char)c);
    if (b.size() > 4 && b.compare(b.size() - 4, 4, ".exe") == 0) b.resize(b.size() - 4);
#endif
    // Editors, pagers, full-screen TUIs, REPLs, long-lived streamers -- anything
    // that owns the terminal or runs indefinitely. These keep the plain spawn
    // path (real tty + working Ctrl-Z), and would never emit a JSON doc anyway.
    static const std::set<std::string> kInteractive = {
        // Nested shells & sub-terminals: MUST own the full terminal directly so
        // they never get trapped inside a (rows-2) scrollback PTY/ConPTY.
        "ark","sh","bash","zsh","fish","dash","ash","ksh","mksh","csh","tcsh",
        "pwsh","powershell","cmd","nu","nushell","elvish","xonsh","osh","ysh",
        "wsl","busybox","git-bash","mintty",
        // Editors
        "vim","vi","nvim","view","nano","pico","emacs","ne","micro","kak","helix","hx","edit",
        // NOTE: pagers (less/more/most/man/info/bat) are deliberately NOT here
        // when owned scrollback is on: they go through relay() so a failing
        // pager's plain error line is captured, while a succeeding pager's
        // alt-screen entry immediately drops DECSTBM + resizes PTY to full rows.
        "top","htop","btop","btop++","btm","bottom","glances","nvtop","bandwhich",
        "bpytop","bashtop","zenith","gotop","vtop","ctop","iftop","iotop","nethogs","mtr",
        "procs","trippy","watch","tail","journalctl",
        "ssh","sftp","ftp","tmux","screen","byobu","zellij","mosh","telnet","nc","ncat",
        "lazygit","lazydocker","lazykube","lazysql","tig","gitui","gitu","jjui",
        "ranger","vifm","nnn","lf","mc","ncdu","fzf","sk","yazi","broot","superfile","spf",
        "k9s","kdash","oxker","dive","atuin","aerc","atac","posting","harlequin","serpl","scooter",
        "navi","television","tv","fx","jless","visidata","vd","sc-im","calcurse","vit",
        "spotify_player","ncmpcpp","cmus","cava","cmatrix","gum","glow","vhs",
        "mutt","neomutt","w3m","lynx","links","irssi","weechat","newsboat",
        "ping","python","python3","bpython","ptpython","node","deno","bun","irb","pry","ipython",
        "lua","elixir","psql","pgcli","mysql","mycli","sqlite3","litecli","duckdb","usql",
        "redis-cli","mongo","mongosh","bc","gdb","lldb","R","radian","julia","ghci","iex","clj",
        // Interactive CLI / TUI tools & credential prompts
        "opencode","aider","viddy","hwatch","lnav","termshark","gdu","dua","diskonaut",
        "ncspot","s-tui","sudo","doas","su","gsudo","runas",
    };
    return kInteractive.count(b) > 0;
}

bool needsFullScreenDirectly(const std::string& name) {
    if (isInteractiveCommand(name)) return true;
    std::string b = name;
    auto sl = b.find_last_of("/\\");
    if (sl != std::string::npos) b = b.substr(sl + 1);
#ifdef _WIN32
    for (char& c : b) c = (char)std::tolower((unsigned char)c);
    if (b.size() > 4 && b.compare(b.size() - 4, 4, ".exe") == 0) b.resize(b.size() - 4);
#endif
    static const std::set<std::string> kPagers = {
        "less","more","most","man","info","pinfo","bat","moar","ov","delta",
    };
    return kPagers.count(b) > 0;
}

int run(const std::vector<std::string>& argv, char** env) {
    (void)env; // the child inherits ark's environ across fork(), like posix_spawnp
    if (argv.empty()) return -1;

#ifdef _WIN32
    int rows = 24, cols = 80;
    termSize(rows, cols);
    platform::Pty* pty = platform::ptyOpen(argv, rows, cols);
    if (!pty) return -1;

    void* savedRaw = platform::enterRawMode();
    (void)!write(STDOUT_FILENO, "\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l", 32);

    enum { DECIDING, JSON, PASS } mode = DECIDING;
    std::string buf;
    bool altSeen = false;
    const size_t kCap = 16u * 1024u * 1024u;
    char rb[16384];
    int lastR = rows, lastC = cols;
    int exitStatus = 0;

    auto handleChunk = [&](const char* data, size_t k) {
        if (mode == PASS) { writeAll(STDOUT_FILENO, data, k); return; }
        std::string chunk(data, k);
        if (!altSeen && (chunk.find("\x1b[?1049h") != std::string::npos ||
                         chunk.find("\x1b[?1047h") != std::string::npos ||
                         chunk.find("\x1b[?47h") != std::string::npos)) {
            altSeen = true;
            writeAll(STDOUT_FILENO, "\x1b[r", 3);
            if (!buf.empty()) writeAll(STDOUT_FILENO, buf.data(), buf.size());
            writeAll(STDOUT_FILENO, data, k);
            buf.clear();
            mode = PASS;
            return;
        }
        buf.append(data, k);
        if (mode == DECIDING) {
            char c = firstNonWs(buf);
            if (c == 0 && buf.size() < 65536) return;
            if (c == '{' || c == '[') mode = JSON;
            else { mode = PASS; writeAll(STDOUT_FILENO, buf.data(), buf.size()); buf.clear(); return; }
        }
        if (mode == JSON && buf.size() > kCap) {
            mode = PASS;
            writeAll(STDOUT_FILENO, buf.data(), buf.size());
            buf.clear();
        }
    };

    for (;;) {
        int curR = 0, curC = 0;
        if (platform::terminalSize(curR, curC) && (curR != lastR || curC != lastC)) {
            lastR = curR; lastC = curC;
            platform::ptyResize(pty, curR, curC);
        }
        if (platform::ptyPollReadable(pty, 20)) {
            long k = platform::ptyRead(pty, rb, sizeof(rb));
            if (k > 0) { handleChunk(rb, (size_t)k); continue; }
            if (k <= 0) break;
        }
        while (arkinput::available(0)) {
            char ch = 0;
            if (arkinput::readRawTimed(ch, 0) == 1) platform::ptyWrite(pty, &ch, 1);
            else break;
        }
        if (platform::ptyTryWait(pty, exitStatus)) {
            while (platform::ptyPollReadable(pty, 10)) {
                long k = platform::ptyRead(pty, rb, sizeof(rb));
                if (k <= 0) break;
                handleChunk(rb, (size_t)k);
            }
            break;
        }
    }

    platform::leaveRawMode(savedRaw);
    if (scrollback::enabled()) (void)!write(STDOUT_FILENO, "\x1b[?1000h\x1b[?1002h\x1b[?1006h", 24);

    if (mode == JSON) {
        std::string j;
        j.reserve(buf.size());
        for (char c : buf) if (c != '\r') j += c;
        Value v;
        if (fromJson(j, v)) {
            std::string out = renderText(v);
            writeAll(STDOUT_FILENO, out.data(), out.size());
            if (out.empty() || out.back() != '\n') { const char nl = '\n'; writeAll(STDOUT_FILENO, &nl, 1); }
        } else {
            writeAll(STDOUT_FILENO, buf.data(), buf.size());
        }
    } else if (mode == DECIDING && !buf.empty()) {
        writeAll(STDOUT_FILENO, buf.data(), buf.size());
    }

    platform::ptyWait(pty, exitStatus);
    platform::ptyClose(pty);
    return exitStatus;
#else
    int master = -1, slave = -1;
    if (openpty(&master, &slave, nullptr, nullptr, nullptr) != 0) return -1;

    int rows, cols;
    termSize(rows, cols);
    struct winsize ws{};
    ws.ws_row = (unsigned short)rows;
    ws.ws_col = (unsigned short)cols;
    ioctl(slave, TIOCSWINSZ, &ws);

    // The global SIGCHLD handler reaps ANY child (waitpid(-1, WNOHANG|...)). Without
    // this guard it reaped our PTY child before the waitpid() below, which then
    // returned ECHILD leaving status == 0 -- so under ARK_NU_MODE every command
    // reported SUCCESS: `false` looked true, and every `&&` / `if cmd` broke.
    // Every other foreground wait path in ark takes this same guard.
    BlockSigchld sigchldGuard;

    pid_t pid = fork();
    if (pid < 0) { close(master); close(slave); return -1; }
    if (pid == 0) {
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        close(master);
        for (int s : {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU}) signal(s, SIG_DFL);
        std::vector<char*> c;
        for (auto& a : argv) c.push_back(const_cast<char*>(a.c_str()));
        c.push_back(nullptr);
        execvp(c[0], c.data());
        _exit(127);
    }

    close(slave);

    // Real terminal -> raw, so keystrokes pass through to the child unchanged
    // (the child's PTY runs its own line discipline).
    struct termios saved;
    bool haveSaved = tcgetattr(STDIN_FILENO, &saved) == 0;
    if (haveSaved) {
        struct termios raw = saved;
        cfmakeraw(&raw);
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }

    // Turn OFF ark's own SGR mouse reporting for the WHOLE lifetime of the child
    // (mirrors the captured relay path). ark enables ?1000h/?1006h at the prompt
    // to drive scroll-back; while a foreground child runs, ark isn't reading its
    // input, so any wheel/move/click emits "<b;x;yM" reports that leak into the
    // child -- an Ink-style MAIN-screen TUI (which never emits ?1049h, so the
    // alt-screen handoff below never fires) sees them as garbage. Re-enabled on
    // exit so the wheel still scrolls ark's scroll-back at the next prompt.
    (void)!write(STDOUT_FILENO, "\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l", 32);

    // Output policy: DECIDING until we see the first non-whitespace byte; if it
    // is '{' or '[' we buffer the whole stream as a JSON candidate, otherwise we
    // flush what we have and stream the rest verbatim (PASS). An alt-screen TUI
    // is detected and switched to PASS (with the scroll region dropped).
    enum { DECIDING, JSON, PASS } mode = DECIDING;
    std::string buf;
    bool altSeen = false;
    const size_t kCap = 16u * 1024u * 1024u; // give up buffering past this
    char rb[65536];
    struct winsize lastWs{};
    lastWs.ws_row = (unsigned short)rows;
    lastWs.ws_col = (unsigned short)cols;

    for (;;) {
        propagateResize(master, pid, lastWs);
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds);
        FD_SET(master, &fds);
        int maxfd = master > STDIN_FILENO ? master : STDIN_FILENO;
        struct timeval tv{0, 200000}; // 200ms: poll child state so a stop can't hang us
        int rv = select(maxfd + 1, &fds, nullptr, nullptr, &tv);
        if (rv < 0) { if (errno == EINTR) continue; break; }
        if (rv == 0) {
            // Ctrl-Z relayed to the child stops it; we can't suspend a captured
            // command, so resume it rather than deadlock the select loop.
            int st;
            pid_t r = waitpid(pid, &st, WNOHANG | WUNTRACED);
            if (r == pid && WIFSTOPPED(st)) kill(pid, SIGCONT);
            continue;
        }
        if (FD_ISSET(STDIN_FILENO, &fds)) {
            ssize_t k = read(STDIN_FILENO, rb, sizeof rb);
            if (k > 0) writeAll(master, rb, (size_t)k);
        }
        if (FD_ISSET(master, &fds)) {
            ssize_t k = read(master, rb, sizeof rb);
            // ark's 1Hz idle ticker (SIGALRM, installed without SA_RESTART) and
            // SIGWINCH both interrupt this read. Treating EINTR as EOF abandoned a
            // LIVE child: we'd close(master), then block forever in waitpid() while
            // the child blocked writing to a PTY nobody was reading -- an unkillable
            // hung shell. Only a real 0/error is end-of-child.
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break; // child closed the PTY -> it's exiting
            if (mode == PASS) { writeAll(STDOUT_FILENO, rb, (size_t)k); continue; }

            std::string chunk(rb, (size_t)k);
            if (!altSeen && (chunk.find("\x1b[?1049h") != std::string::npos ||
                             chunk.find("\x1b[?1047h") != std::string::npos ||
                             chunk.find("\x1b[?47h") != std::string::npos)) {
                // Full-screen TUI: give it the whole screen and stop capturing.
                altSeen = true;
                const char* reset = "\x1b[r";
                writeAll(STDOUT_FILENO, reset, 3);
                if (!buf.empty()) writeAll(STDOUT_FILENO, buf.data(), buf.size());
                writeAll(STDOUT_FILENO, rb, (size_t)k);
                buf.clear();
                mode = PASS;
                continue;
            }
            buf.append(rb, (size_t)k);
            if (mode == DECIDING) {
                char c = firstNonWs(buf);
                if (c == 0 && buf.size() < 65536) continue; // only whitespace so far -- wait
                if (c == '{' || c == '[') mode = JSON;
                else { mode = PASS; writeAll(STDOUT_FILENO, buf.data(), buf.size()); buf.clear(); continue; }
            }
            if (mode == JSON && buf.size() > kCap) { // too big to hold -- give up, stream it
                mode = PASS;
                writeAll(STDOUT_FILENO, buf.data(), buf.size());
                buf.clear();
            }
        }
    }

    if (haveSaved) tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    // Child is gone; restore ark's own SGR mouse reporting ONLY when owned
    // scrollback is actually enabled (never leak mouse reporting when off).
    if (scrollback::enabled())
        (void)!write(STDOUT_FILENO, "\x1b[?1000h\x1b[?1002h\x1b[?1006h", 24);

    // Flush whatever we were holding.
    if (mode == JSON) {
        std::string j;
        j.reserve(buf.size());
        for (char c : buf) if (c != '\r') j += c; // strip the PTY's ONLCR carriage returns
        Value v;
        if (fromJson(j, v)) {
            std::string out = renderText(v);
            writeAll(STDOUT_FILENO, out.data(), out.size());
            if (out.empty() || out.back() != '\n') { const char nl = '\n'; writeAll(STDOUT_FILENO, &nl, 1); }
        } else {
            writeAll(STDOUT_FILENO, buf.data(), buf.size()); // looked like JSON, wasn't -- show raw
        }
    } else if (mode == DECIDING && !buf.empty()) {
        writeAll(STDOUT_FILENO, buf.data(), buf.size()); // only whitespace / tiny output
    }

    close(master);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
#endif
}

} // namespace nucapture
