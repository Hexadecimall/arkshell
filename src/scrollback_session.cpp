#include "scrollback_session.h"
#include "scrollback.h"
#include "vtmodel.h"
#include "jobs.h"
#include "chrome.h"   // arkScrollDebug
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <csignal>
#include <cerrno>
#include <atomic>
#include <memory>
#include <vector>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#ifdef __APPLE__
#include <util.h>      // openpty() on macOS/BSD
#else
#include <pty.h>       // openpty() on Linux (glibc)
#endif

namespace scrollback {

namespace {

std::unique_ptr<scrollback::Scrollback> g_ring;
bool g_scrolled = false;   // true while viewing history (offset > 0)
int g_top = 2, g_bottom = 23, g_height = 22, g_cols = 80;

// True for the entire lifetime of a captured foreground child (see relay()).
// While a child owns the terminal, ark must NOT (re-)enable its OWN SGR mouse
// reporting or fire DSR queries into the child's stream -- doing so leaks
// "<b;x;yM" mouse reports / cursor-position replies as literal text into a
// full-screen/alt-screen child (visible as garbage on resize). The next prompt's
// init() re-enables ark's mouse. Read by onResize()/init() below.
std::atomic<bool> g_captureActive{false};

bool measure() {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) < 0 || ws.ws_row == 0) return false;
    int rows = ws.ws_row;
    g_cols = ws.ws_col;
    // Region sits between the pinned bars: top bar row 1 (unless ARK_CHROME_TOP
    // says otherwise), bottom bar row N.
    const char* topEnv = getenv("ARK_CHROME_TOP");
    bool topPinned = !(topEnv && std::strcmp(topEnv, "pinned") != 0);
    g_top = topPinned ? 2 : 1;
    g_bottom = rows - 1;
    g_height = g_bottom - g_top + 1;
    if (g_height < 1) g_height = 1;
    return true;
}

int ringCap() {
    const char* v = getenv("ARK_SCROLLBACK_LINES");
    if (v) { int n = atoi(v); if (n > 100) return n; }
    return 10000;
}

// Paint the viewport (history window) into the region rows, plus a hint on the
// last region row while scrolled up.
void paintRegion() {
    if (!g_ring) return;
    bool scrolled = !g_ring->atLive();
    // While scrolled, reserve the LAST region row for the "N below" hint. We do
    // NOT shrink the ring's viewport to do it: the viewport height also drives
    // maxOffset (how far up you can scroll), so shrinking it here while scrollBy
    // clamps against the FULL height desynced the two -- the reachable top landed
    // one row short, permanently clipping the OLDEST line (a command's own prompt
    // line, e.g. "ls /usr/bin/"). Instead keep the full-height window and simply
    // paint one fewer content row, dropping the NEWEST row of the window (it's
    // below the fold anyway, counted in "N below") to make room for the hint.
    auto rows = g_ring->visibleRows();                         // g_height rows
    int contentH = (scrolled && g_height > 1) ? g_height - 1 : g_height;
    std::string out = "\x1b[?2026h";      // synchronized update
    for (int i = 0; i < contentH; i++) {
        out += "\x1b[" + std::to_string(g_top + i) + ";1H\x1b[2K";
        out += rows[(size_t)i];
        out += "\x1b[0m";   // reset SGR at row end so a line's colour can't bleed
                            // into the next (the ring drops trailing resets, so
                            // e.g. a blue `tree` dir tinted the file lines below it)
    }
    if (scrolled) {
        out += "\x1b[" + std::to_string(g_bottom) + ";1H\x1b[2K";   // clear the reserved row
        out += "\x1b[7m \xe2\x96\xbc " + std::to_string(g_ring->pendingBelow() + 1) + " below \x1b[0m";
    }
    out += "\x1b[?2026l";
    (void)!write(STDOUT_FILENO, out.data(), out.size());
}

} // namespace

bool enabled() {
    // Default ON (opt out with ARK_SCROLLBACK=0). Off in automation
    // (ARK_DEFAULT_TERMINAL / CI) and when either stream isn't a real terminal.
    const char* v = getenv("ARK_SCROLLBACK");
    if (v && std::strcmp(v, "0") == 0) return false;
    // Value check, not presence: main.cpp treats ARK_DEFAULT_TERMINAL as a
    // boolean ("1" = stock-shell look) everywhere else. Testing mere presence
    // meant an explicit `--default-terminal=0` -- set precisely to KEEP the
    // chrome -- silently disabled the ring for every command instead.
    const char* dt = getenv("ARK_DEFAULT_TERMINAL");
    if (dt && std::strcmp(dt, "1") == 0) return false;
    if (getenv("CI")) return false;
    return isatty(STDOUT_FILENO) && isatty(STDIN_FILENO);
}

void init() {
    if (!enabled()) return;
    if (!measure()) return;
    if (!g_ring) g_ring = std::make_unique<scrollback::Scrollback>((size_t)ringCap());
    g_ring->setViewport(g_cols, g_height);
    // (Re)enable SGR mouse reporting so the wheel drives scroll-back -- re-asserted
    // every init because chrome's per-command cleanup would otherwise clear it.
    // Shift+drag still does native copy (terminal honors the Shift override).
    // NEVER while a captured child owns the terminal: its own mouse reporting is
    // in charge and ark's reports would leak into it as text.
    if (!g_captureActive.load(std::memory_order_relaxed))
        (void)!write(STDOUT_FILENO, "\x1b[?1000h\x1b[?1006h", 16);
}

long record(const std::string& text) {
    if (!enabled() || !g_ring) return -1;
    g_ring->push(scrollback::LogicalLine{text});
    return (long)g_ring->pushed() - 1;
}

void clearRing() {
    if (!g_ring) return;
    g_ring->clear();
}

namespace {
// Persistent line model for ark's OWN std::cout stream (builtin output, tables,
// banners). Separate from the per-command runForeground VtModel.
std::unique_ptr<scrollback::VtModel> g_outVt;
bool g_capturing = false;   // true only while a command executes (see setCapturing)
}

void setCapturing(bool on) {
    g_capturing = on;
    // Drop any half-formed line when capture turns off, so a command that didn't
    // end on a newline can't bleed into the next thing recorded.
    if (!on && g_outVt) g_outVt->takeCompleted();
}

void recordOutput(const char* data, size_t n) {
    if (!enabled() || !g_ring || !g_capturing || n == 0) return;
    if (!g_outVt) g_outVt = std::make_unique<scrollback::VtModel>(g_cols);
    g_outVt->feed(data, n);
    for (auto& l : g_outVt->takeCompleted()) g_ring->push(l);
}

// Return to the live bottom while PRESERVING the recent output: paint the ring's
// tail into the region (reserving the last row for the prompt) and leave the
// cursor on that last row for the caller's redraw. Without this, scrolling back
// down cleared the region and lost everything that was on screen.
void paintLiveTail() {
    if (!g_ring) return;
    int maxContent = g_height > 1 ? g_height - 1 : 1;   // reserve one row for the prompt
    // Show the tail of the ring, but only as many rows as there actually is
    // content -- so the PROMPT sits right after the last line, not pinned to the
    // bottom of the screen. On a fresh/short screen (empty ring) the prompt stays
    // at the top like a normal shell, instead of being flung to the bottom.
    int phys = g_ring->physicalRows();
    int contentRows = phys < maxContent ? phys : maxContent;
    if (contentRows < 0) contentRows = 0;
    std::string out = "\x1b[?2026h";
    if (contentRows > 0) {
        g_ring->setViewport(g_cols, contentRows);
        auto rows = g_ring->visibleRows();
        for (int i = 0; i < contentRows; i++)
            out += "\x1b[" + std::to_string(g_top + i) + ";1H\x1b[2K" + rows[(size_t)i] + "\x1b[0m";
        g_ring->setViewport(g_cols, g_height);     // restore full viewport
    }
    int promptRow = g_top + contentRows;           // right after the last content line
    if (promptRow > g_bottom) promptRow = g_bottom;
    out += "\x1b[" + std::to_string(promptRow) + ";1H\x1b[2K";   // clear + park cursor there
    out += "\x1b[?2026l";
    (void)!write(STDOUT_FILENO, out.data(), out.size());
}

void recolorLine(long seq, const std::string& text, int execRow, int execCol, bool execRowOk, int promptRow) {
    if (!enabled() || !g_ring || seq < 0) return;
    if (!g_ring->replaceSeq((size_t)seq, scrollback::LogicalLine{text})) return;
    if (!g_ring->atLive()) { paintRegion(); return; }   // scrolled away: repaint the history window

    int firstRow = 0, count = 0;
    if (!g_ring->physicalRangeOfSeq((size_t)seq, firstRow, count)) return;
    int phys = g_ring->physicalRows();

    // Find the failed line's TRUE current screen row. Two cases:
    int screenRow;
    if (firstRow < phys - 1) {
        // (a) OUTPUT FOLLOWED this line INTO THE RING -- a captured external
        // command, or an ark-printed error like command-not-found (std::cerr is
        // teed into the ring). execRow (the cursor's real post-command row, from
        // DSR) maps to the ring's live BOTTOM, and the failed line sits a fixed
        // number of physical rows above it:
        //     screenRow = execRow - physicalRows() + firstRowOfSeq
        // The right-hand terms are absolute ring indices, so lines scrolled off
        // the top cancel -- correct at ANY scroll position, including the bottom.
        if (!execRowOk) return;
        screenRow = execRow - phys + firstRow;
        // execRow anchors on the cursor being one row BELOW the last output (the
        // normal case: output ended with a newline). When the command's last byte
        // was NOT a newline (e.g. `std::cerr << "Error"` with no '\n'), the cursor
        // sits ON the last output row instead -- one higher -- so the ring is one
        // shorter relative to the cursor and screenRow must shift down by one.
        // execCol > 1 means the cursor is mid-line => no trailing newline.
        if (execCol > 1) screenRow += 1;
    } else {
        // (b) This line is the ring's LAST line -- the command's output went
        // straight to the tty and was NOT captured (an interactive/pager command
        // like `man`). We can't measure how far its output scrolled the band, so
        // trust the saved promptRow, and ONLY when nothing scrolled (the cursor
        // stayed above the bottom margin). If it scrolled off at the very bottom,
        // leave the screen alone -- the ring still carries the badge for
        // scroll-back. This is the one residual case; fixing it fully would need
        // capturing pager output.
        if (!execRowOk || promptRow < g_top || execRow >= g_bottom) return;
        screenRow = promptRow;
    }
    if (screenRow < g_top || screenRow > g_bottom) return;

    auto wrapped = scrollback::wrapLine(text, g_cols);   // the line's own physical rows
    std::string out = "\x1b[?2026h\0337";                // sync update + save cursor (DECSC)
    bool any = false;
    for (int k = 0; k < count && k < (int)wrapped.size(); k++) {
        int r = screenRow + k;
        if (r < g_top || r > g_bottom) continue;         // that row is off the band
        out += "\x1b[" + std::to_string(r) + ";1H\x1b[2K" + wrapped[(size_t)k];
        any = true;
    }
    out += "\0338\x1b[?2026l";                           // restore cursor (DECRC) + end sync
    if (any) (void)!write(STDOUT_FILENO, out.data(), out.size());
}

// Update the scroll offset WITHOUT painting. Returns true if the view actually
// moved. Lets the caller coalesce a fast wheel BURST into one repaint: apply
// every queued notch cheaply, then paintCurrent() once when input drains --
// otherwise a full band repaint per notch lags behind a fast flick and ark
// keeps scrolling after the fingers stop.
bool scrollByNoPaint(int delta) {
    if (!enabled() || !g_ring) return false;
    // Inert only when EVERYTHING fits in the live tail (which reserves the bottom
    // row for the prompt, so it shows g_height-1 ring rows). As soon as content
    // exceeds that -- even by one line, e.g. a couple of short commands -- the
    // wheel scrolls. (canScroll() alone compares against the full height and so
    // stayed inert for the one row hidden behind the prompt reservation.)
    int liveVisible = g_height > 1 ? g_height - 1 : 1;
    if (g_ring->atLive() && g_ring->physicalRows() <= liveVisible) return false;
    // delta > 0 means "scroll toward older" (wheel up); Scrollback::scrollLines
    // uses the opposite sign convention, so negate.
    g_ring->scrollLines(-delta);
    g_scrolled = !g_ring->atLive();
    return true;
}

// Paint whatever the current scroll state is (live tail, or the history window).
void paintCurrent() {
    if (!enabled() || !g_ring) return;
    if (g_ring->atLive()) paintLiveTail();  // back at live: preserve the recent
                                            // output, caller redraws prompt at bottom
    else paintRegion();
}

void scrollBy(int delta) {
    if (scrollByNoPaint(delta)) paintCurrent();
}

bool atLive() {
    if (!enabled() || !g_ring) return true;
    return g_ring->atLive();
}

void snapToLive() {
    if (!enabled() || !g_ring) return;
    if (g_ring->atLive() && !g_scrolled) return;
    g_ring->snapToLive();
    g_scrolled = false;
    paintLiveTail();   // preserve the recent output; caller redraws the prompt
}

int pageRows() {
    return g_height > 0 ? g_height : 1;
}

void onResize() {
    if (!enabled() || !g_ring) return;
    if (!measure()) return;
    g_ring->setViewport(g_cols, g_height);
    // Re-assert mouse reporting (a resize repaint may have reset terminal state)
    // and restore whatever the user was looking at. NOT while a captured child
    // owns the terminal -- re-enabling ark's mouse under a full-screen/alt-screen
    // child leaks "<b;x;yM" reports into it as text on resize.
    if (!g_captureActive.load(std::memory_order_relaxed))
        (void)!write(STDOUT_FILENO, "\x1b[?1000h\x1b[?1006h", 16);
    if (g_ring->atLive()) paintLiveTail();
    else paintRegion();
}

namespace {

struct SuspendedJob { int id; pid_t pid; int master; };
std::vector<SuspendedJob> g_suspended;   // suspended jobs, keyed by JobTable id

void eraseSuspendedJob(int id) {
    for (size_t i = 0; i < g_suspended.size(); i++)
        if (g_suspended[i].id == id) { g_suspended.erase(g_suspended.begin() + i); return; }
}

// Rewrite a child's raw output so its DECSTBM scroll-region changes can never
// widen the REAL terminal's region past the pinned-bar band. The child runs on
// its own PTY sized to the band height, but its bytes are streamed verbatim to
// the real terminal -- so a child that emits `ESC [ r` (full-region reset) or
// `ESC [ t;b r` re-margins the real screen, and its very next line feeds scroll
// the WHOLE screen, dragging the pinned top bar (row 1) out of place and the
// bottom bar (row N) off-screen. Reacting AFTER writing the chunk is too late
// when the reset and the scrolling newlines arrive in the SAME read() (a program
// that buffers `ESC[r` together with its output) -- the scroll has already
// happened. So instead, every DECSTBM in the stream is rewritten IN PLACE to our
// own band (`top..bottom`) before the bytes ever reach the terminal, preserving
// byte order so a same-chunk reset-then-scroll can never escape the band.
//
// A minimal escape parser is needed to avoid mistaking a literal 'r' inside an
// OSC/DCS string (or CSI parameters) for a DECSTBM final byte. `carry` holds an
// escape sequence that was split across a read() boundary so it can be completed
// on the next chunk; the caller must flush any trailing carry when the child
// exits (a dangling partial escape is written as-is).
std::string clampScrollRegion(const char* data, size_t n, std::string& carry,
                              int top, int bottom) {
    std::string in;
    in.reserve(carry.size() + n);
    in.append(carry);
    in.append(data, n);
    carry.clear();

    const std::string region = "\0337\x1b[" + std::to_string(top) + ";" +
                               std::to_string(bottom) + "r\0338";
    std::string out;
    out.reserve(in.size() + 16);

    size_t i = 0, sz = in.size();
    while (i < sz) {
        unsigned char c = (unsigned char)in[i];
        if (c != 0x1b) { out += in[i]; i++; continue; }
        // We are at an ESC. Determine the escape kind; if the sequence is not yet
        // complete within this buffer, stash it in `carry` and stop.
        if (i + 1 >= sz) { carry.assign(in, i, std::string::npos); break; }
        unsigned char c1 = (unsigned char)in[i + 1];
        if (c1 == '[') {
            // CSI: ESC [ (params/intermediates 0x20-0x3f)* final(0x40-0x7e)
            size_t j = i + 2;
            while (j < sz && (unsigned char)in[j] >= 0x20 && (unsigned char)in[j] <= 0x3f) j++;
            if (j >= sz) { carry.assign(in, i, std::string::npos); break; } // final not seen yet
            unsigned char fin = (unsigned char)in[j];
            if (fin == 'r') { out += region; arkScrollDebug("clamp: child DECSTBM rewritten to band"); }  // clamp to our band
            else out.append(in, i, j - i + 1);             // any other CSI: verbatim
            i = j + 1;
            continue;
        }
        if (c1 == ']' || c1 == 'P' || c1 == 'X' || c1 == '^' || c1 == '_') {
            // String sequence (OSC/DCS/SOS/PM/APC): copy through the BEL or ST
            // (ESC \) terminator without interpreting its body (which may contain
            // a literal 'r'). If the terminator hasn't arrived yet, carry the
            // whole thing to the next chunk.
            size_t j = i + 2;
            size_t end = std::string::npos;
            for (; j < sz; j++) {
                unsigned char b = (unsigned char)in[j];
                if (b == 0x07) { end = j + 1; break; }                        // BEL
                if (b == 0x1b) {
                    if (j + 1 < sz && in[j + 1] == '\\') { end = j + 2; break; } // ST
                    break; // bare ESC at/near buffer end: treat as split, carry below
                }
            }
            if (end == std::string::npos) { carry.assign(in, i, std::string::npos); break; }
            out.append(in, i, end - i);
            i = end;
            continue;
        }
        // Two-byte escape (ESC 7, ESC 8, ESC M, ESC c, ...): copy both bytes.
        out += in[i];
        out += in[i + 1];
        i += 2;
    }
    return out;
}

// Propagate a terminal resize to a running captured child. Called from the relay
// loop whenever the real terminal's size MIGHT have changed (on EINTR -- the
// line-editor's SIGWINCH handler runs WITHOUT SA_RESTART, so select()/read()
// return EINTR on resize -- and once per idle poll as a cheap backstop). Compares
// the live TIOCGWINSZ against the last-applied size; on a real change it:
//   1. re-measures ark's own band geometry (g_top/g_bottom/g_height/g_cols),
//   2. resizes the child's PTY to the new band and pokes it with SIGWINCH so it
//      re-renders at the new size (the child is a session/group leader via
//      setsid(), so kill(-pid, ...) reaches it), and
//   3. for a NON-alt child, re-asserts the pinned-bar scroll region to the new
//      band (bracketed in DECSC/DECRC because \x1b[...r homes the cursor on some
//      terminals). Alt-screen children own the display; their region was dropped
//      on entry, so it is left alone.
// It deliberately does NOT touch ark's own SGR mouse reporting -- a captured
// child owns the mouse for its whole lifetime (see g_captureActive).
bool propagateResize(int master, pid_t pid, bool alt, struct winsize& last) {
    struct winsize cur{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &cur) < 0 || cur.ws_row == 0) return false;
    if (cur.ws_row == last.ws_row && cur.ws_col == last.ws_col) return false;
    last = cur;
    measure();
    if (g_ring) g_ring->setViewport(g_cols, g_height);
    struct winsize cws{};
    cws.ws_col = (unsigned short)g_cols;
    cws.ws_row = (unsigned short)g_height;   // child runs inside ark's pinned band
    ioctl(master, TIOCSWINSZ, &cws);
    kill(-pid, SIGWINCH);
    if (!alt) {
        std::string re = "\0337\x1b[" + std::to_string(g_top) + ";" +
                         std::to_string(g_bottom) + "r\0338";
        (void)!write(STDOUT_FILENO, re.data(), re.size());
    }
    arkScrollDebug("relay: RESIZE -> child pty %dx%d, band=%d;%d, alt=%d",
                   g_cols, g_height, g_top, g_bottom, (int)alt);
    return true;
}

// Drive the PTY relay for an already-running child. jobId < 0 = a fresh command;
// >= 0 = resuming an existing job. Displays output live + records it, forwards
// stdin. Returns the exit status, or STOPPED (128+SIGTSTP) if the child was
// Ctrl-Z'd -- in which case a Stopped JobTable job is registered/kept and the
// PTY master is preserved so resume() can pick it back up.
constexpr int STOPPED = 128 + SIGTSTP;

int relay(pid_t pid, int master, JobTable& jobs, int jobId, const std::string& cmdline) {
    struct termios orig{}, raw{};
    tcgetattr(STDIN_FILENO, &orig);
    raw = orig; cfmakeraw(&raw);
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);

    arkScrollDebug("relay: START cmd='%s'  band=%d;%d cols=%d", cmdline.c_str(), g_top, g_bottom, g_cols);
    // Turn OFF ark's own SGR mouse reporting for the WHOLE duration of the child.
    // It exists only to drive scroll-back at the PROMPT; while a foreground
    // command runs, ark isn't reading input, so any wheel/move/click just emits
    // "<b;x;yM" reports that leak into the child's stdin AND print as raw text
    // (e.g. moving the mouse during a long `make`/script dumped "^[[<0;6;19M" into
    // the line). The next prompt's init() re-enables it. Alt-screen children get
    // the same treatment via the EnterAltScreen path below.
    (void)!write(STDOUT_FILENO, "\x1b[?1000l\x1b[?1006l", 16);
    // A captured child owns the terminal (and the mouse) for its whole lifetime:
    // block ark from re-enabling its own mouse reporting or firing DSR under it.
    g_captureActive.store(true, std::memory_order_relaxed);
    scrollback::VtModel vt(g_cols);
    bool alt = false, stopped = false;
    int status = 0;
    char buf[8192];
    std::string escCarry;   // partial escape sequence split across a read() (see clampScrollRegion)
    // Last terminal size pushed to the child, so a SIGWINCH-driven EINTR can tell
    // a real resize from a spurious wakeup (SIGALRM idle ticker also interrupts).
    struct winsize lastWs{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &lastWs);

    for (;;) {
        propagateResize(master, pid, alt, lastWs);
        int wst;
        pid_t wr = waitpid(pid, &wst, WNOHANG | WUNTRACED);
        if (wr == pid && WIFSTOPPED(wst)) { stopped = true; break; }
        if (wr == pid && (WIFEXITED(wst) || WIFSIGNALED(wst))) {
            status = WIFEXITED(wst) ? WEXITSTATUS(wst) : 128 + WTERMSIG(wst); break;
        }
        fd_set fds; FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds); FD_SET(master, &fds);
        int mx = master > STDIN_FILENO ? master : STDIN_FILENO;
        struct timeval tv{0, 100000};
        int rv = select(mx + 1, &fds, nullptr, nullptr, &tv);
        if (rv < 0) { if (errno == EINTR) continue; break; }
        if (rv == 0) continue;
        if (FD_ISSET(master, &fds)) {
            ssize_t n = read(master, buf, sizeof buf);
            // ark's 1Hz idle ticker (SIGALRM) and SIGWINCH are installed WITHOUT
            // SA_RESTART, so either interrupts this read mid-command. Treating that
            // EINTR as EOF abandons a LIVE child and then blocks forever in the
            // waitpid() below while the child blocks writing to a PTY nobody
            // drains -- an unkillable hang. On Linux the idle ticker reliably
            // interrupts here, so EVERY longer command hung; retry instead.
            if (n < 0 && errno == EINTR) continue;
            // End-of-child: read()==0 is the normal EOF (macOS); on Linux a master
            // read returns -1/EIO once every slave fd is gone. Either way the child
            // has closed the PTY and is exiting -- reap it (EINTR-retry so a signal
            // can't wedge the final wait) and stop.
            if (n <= 0) {
                while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) {}
                status = WIFEXITED(wst) ? WEXITSTATUS(wst) : 128 + WTERMSIG(wst); break;
            }
            scrollback::VtEvent ev = vt.feed(buf, (size_t)n);
            bool entering = (ev == scrollback::VtEvent::EnterAltScreen && !alt);
            if (entering) {
                alt = true;
                // The child is taking the alt screen (a pager/editor): drop any
                // half-parsed DECSTBM rewrite state; the alt buffer is its own.
                escCarry.clear();
                arkScrollDebug("relay: ENTER alt-screen -> region dropped to full");
            }
            if (alt) {
                // Alt-screen apps own the whole display; pass their bytes through
                // untouched (they manage their own scroll region).
                (void)!write(STDOUT_FILENO, buf, (size_t)n);
            } else {
                // OVERLAY GUARD (proactive): rewrite every DECSTBM in the child's
                // output to OUR band (g_top..g_bottom) BEFORE it reaches the
                // terminal, so a full-region reset can never scroll the pinned
                // bars -- even when the reset and the scrolling newlines land in
                // the same read() chunk. clampScrollRegion holds any escape split
                // across a chunk boundary in escCarry for the next iteration.
                std::string outChunk = clampScrollRegion(buf, (size_t)n, escCarry, g_top, g_bottom);
                if (!outChunk.empty()) (void)!write(STDOUT_FILENO, outChunk.data(), outChunk.size());
                for (auto& l : vt.takeCompleted()) g_ring->push(l);
            }
            if (entering) {
                // Configure the alt screen NOW -- AFTER the child's ?1049h has been
                // forwarded above. ?1049h saves the MAIN screen's cursor+margins;
                // if we reset the region (\x1b[r, which HOMES the cursor on Ghostty)
                // BEFORE that save, the home is what gets saved, and the child's
                // ?1049l on quit restores the cursor to (1,1) -- the next prompt
                // then redraws from the top of the screen (the "jumped to the
                // startup banner" bug). Doing it here resets the region + homes on
                // the ALT buffer (harmless -- the pager repaints it) and leaves the
                // saved main-screen cursor pristine.
                // Also hand the mouse to the TUI: turn OFF ark's own SGR mouse
                // reporting so its click/wheel reports don't collide with the
                // child's (otherwise vim/htop/less see "<b;x;yM" garbage and ark's
                // reports leak as text). Re-enabled on leave.
                (void)!write(STDOUT_FILENO, "\x1b[r\x1b[?1000l\x1b[?1006l", 19);
            }
            if (ev == scrollback::VtEvent::LeaveAltScreen && alt) {
                alt = false;
                // The pager/editor is done with the alt screen. RE-ASSERT ark's
                // band -- otherwise the region stays full-screen (dropped on
                // entry) and the child's remaining output, or the next command,
                // scrolls the whole screen and drags the pinned bars into the
                // flow (the `git log`-via-less leak). Bracketed DECSC/DECRC
                // because \x1b[...r homes the cursor on Ghostty.
                std::string re = "\0337\x1b[" + std::to_string(g_top) + ";" +
                                 std::to_string(g_bottom) + "r\0338";
                // Do NOT re-enable ark's own mouse reporting here: the child is
                // still running and owns the terminal (and the mouse). Turning
                // ark's SGR mouse back on now leaks "<b;x;yM" reports into the
                // child as text. The next prompt's init() restores ark's mouse.
                (void)!write(STDOUT_FILENO, re.data(), re.size());
                arkScrollDebug("relay: LEAVE alt-screen -> region re-asserted to %d;%d", g_top, g_bottom);
            }
        }
        if (FD_ISSET(STDIN_FILENO, &fds)) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
            if (n <= 0) break;
            // The child is a session leader in an orphaned process group, so a
            // stop signal (Ctrl-Z) is discarded by the kernel -- true suspend
            // needs a per-command supervisor process (a follow-up). For now
            // Ctrl-Z cancels the command instead of silently doing nothing.
            bool ctrlZ = false, ctrlC = false;
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == 0x1a) ctrlZ = true;
                if (buf[i] == 0x03) ctrlC = true;
            }
            // Ctrl-C: send SIGINT straight to the child's process GROUP, don't just
            // forward the 0x03 byte. If the child put its pty into raw mode (ISIG
            // off -- .NET/dotnet does this) or is wedged not reading stdin, the raw
            // byte does nothing and the command can't be interrupted ("dotnet
            // freezes, can't Ctrl-C"). A group SIGINT always reaches it. The byte is
            // still forwarded so apps that convert it themselves also see it.
            if (ctrlC) kill(-pid, SIGINT);
            if (ctrlZ) {
                kill(-pid, SIGTERM);
                (void)!write(STDOUT_FILENO, "\r\n\x1b[2m[cancelled -- suspend not supported yet]\x1b[0m\r\n", 49);
                continue;
            }
            (void)!write(master, buf, (size_t)n);
        }
    }

    // Flush any escape sequence left dangling at the child's final read() as-is
    // (an unterminated escape is harmless; withholding it would drop bytes).
    if (!alt && !escCarry.empty()) (void)!write(STDOUT_FILENO, escCarry.data(), escCarry.size());
    std::string tail = vt.partial();
    if (!alt && !tail.empty()) g_ring->push(scrollback::LogicalLine{tail});
    tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    // The child no longer owns the terminal; ark may reassert its own mouse again
    // (the next prompt's init() does so).
    g_captureActive.store(false, std::memory_order_relaxed);

    if (stopped) {
        // Register (fresh) or keep (resumed) a Stopped job; keep the PTY open.
        if (jobId < 0) {
            int id = jobs.add(pid, {pid}, cmdline);
            if (Job* j = jobs.find(id)) j->state = Job::State::Stopped;
            g_suspended.push_back({id, pid, master});
        } else if (Job* j = jobs.find(jobId)) {
            j->state = Job::State::Stopped;
        }
        (void)!write(STDOUT_FILENO, "\r\n\x1b[2m[stopped]\x1b[0m\r\n", 22);
        return STOPPED;
    }
    // Exited: clean up any job record and the PTY.
    if (jobId >= 0) { jobs.remove(jobId); eraseSuspendedJob(jobId); }
    close(master);
    return status;
}

} // namespace

// Shared core of runForeground / runForegroundBody: fork a session-leader child
// that owns a fresh PTY (slave as its stdio), run `child` inside it, and relay
// the master into the ring. `child` must never return -- it execs or _exits.
static int spawnCaptured(const std::function<void()>& child, const std::string& cmdline, JobTable& jobs) {
    if (!enabled() || !g_ring) return -1;
    if (!measure()) return -1;

    int master, slave;
    struct winsize ws{}; ws.ws_row = (unsigned short)g_height; ws.ws_col = (unsigned short)g_cols;
    if (openpty(&master, &slave, nullptr, nullptr, &ws) < 0) return -1;

    // Block SIGCHLD for the command's lifetime so ark's GLOBAL SIGCHLD handler
    // (waitpid(-1, WNOHANG)) can't reap this PTY child before relay()'s own
    // waitpid does. Without this the handler wins the race, relay's waitpid
    // returns ECHILD with an UNINITIALIZED status word, and that garbage is
    // misread as "killed by signal" -> every captured command reported exit 129
    // (128+SIGHUP), making success look like failure (badge on every prompt,
    // failed-command recolor firing, output "thrown to the top"). nucapture's
    // capture path guards the same way.
    BlockSigchld sigchldGuard;

    pid_t pid = fork();
    if (pid < 0) { close(master); close(slave); return -1; }
    if (pid == 0) {
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, 0); dup2(slave, 1); dup2(slave, 2);
        if (slave > 2) close(slave);
        close(master);
        signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL); signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL); signal(SIGTTOU, SIG_DFL);
        // This child IS the captured PTY. Anything it runs (a pipeline's stages,
        // a function body, a nested command) must write straight to the slave so
        // it reaches the ring through the relay above exactly once. Turning the
        // mux off here stops runCommand/runPipeline inside the child from
        // opening a second PTY and relaying through a nested layer.
        setenv("ARK_SCROLLBACK", "0", 1);
        child();
        _exit(127);
    }
    close(slave);
    return relay(pid, master, jobs, /*jobId=*/-1, cmdline);
}

int runForeground(const std::vector<std::string>& argv, JobTable& jobs) {
    std::string cmdline;
    for (size_t i = 0; i < argv.size(); i++) { if (i) cmdline += ' '; cmdline += argv[i]; }
    return spawnCaptured([&argv] {
        std::vector<char*> cargv;
        for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
    }, cmdline, jobs);
}

int runForegroundBody(const std::function<int()>& body, const std::string& cmdline, JobTable& jobs) {
    // The child's status word is one byte; 128+sig values (e.g. 130) still fit.
    return spawnCaptured([&body] { _exit(body() & 0xff); }, cmdline, jobs);
}

bool isSuspendedJob(int jobId) {
    for (auto& j : g_suspended) if (j.id == jobId) return true;
    return false;
}

int resume(JobTable& jobs, int jobId) {
    SuspendedJob* mj = nullptr;
    for (auto& j : g_suspended) if (j.id == jobId) { mj = &j; break; }
    if (!mj) return -1;
    measure();
    if (Job* j = jobs.find(jobId)) j->state = Job::State::Running;
    kill(-mj->pid, SIGCONT);
    return relay(mj->pid, mj->master, jobs, jobId, "");
}

} // namespace scrollback
