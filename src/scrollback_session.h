#pragma once
#include <functional>
#include <string>
#include <vector>

class JobTable;

// Session-level owned scrollback ("mini-tmux"). Off unless ARK_SCROLLBACK=1.
// Ark keeps a session-lifetime ring of COMPLETED output lines; wheel/Shift+PgUp
// at the prompt scrolls back through it with the pinned bars in place. The live
// prompt / editing line is still drawn directly by readLine -- the ring holds
// only finished lines (see docs/superpowers/specs/2026-07-31-ark-session-mux-design.md).
namespace scrollback {

// True when the session mux is active (ARK_SCROLLBACK=1, interactive tty).
bool enabled();

// True when the session ring currently has recorded content that can be
// repainted after a resize or full-screen child exit.
bool hasContent();

// Initialize / re-measure the session ring's viewport from the current terminal
// size. Safe to call repeatedly (e.g. on SIGWINCH). No-op when disabled.
void init();

// Feed raw terminal output (bytes ark itself writes via std::cout -- builtin
// output, tables, banners) into the ring through a persistent line model, so
// builtin commands' output is scrollable too. Splits into logical lines on '\n'
// and pushes each. Safe to call with partial chunks. No-op when disabled OR when
// capture is off (see setCapturing).
void recordOutput(const char* data, size_t n);

// Gate for recordOutput(). std::cout carries BOTH command output (builtins --
// which we want in the ring) AND readLine's prompt/line-editing redraws (cursor
// moves like "\x1b[<n>C", ghost text, reprints -- which we must NOT capture, or
// they duplicate the prompt and leak escape fragments like "30C" into the ring).
// main() sets this true only while a command actually executes.
void setCapturing(bool on);

// Record a completed output line into the scrollback ring. Does NOT print --
// the caller has already displayed it live (this just remembers it for
// scroll-back). `text` is one logical line (may contain SGR), no trailing '\n'.
// Returns the line's absolute sequence number (for recolorLine), or -1 if the
// mux is disabled / nothing was recorded.
long record(const std::string& text);

// Drop all owned-scrollback history (the `clear` builtin). After this, scrolling
// back reveals nothing -- matching a real `clear` that also wipes scrollback.
void clearRing();

// Mark that an uncaptured command wrote directly to the live terminal screen
// outside g_ring, so live-screen click-drag selection never overwrites those rows.
void markLiveUncaptured();

// Returns true once if the most recent relayed foreground command entered the
// alternate screen (e.g. a full-screen TUI like neo/less/htop), so main.cpp can
// guard against TUIs whose exit sequence homes the primary cursor onto prior rows.
bool consumeLeftAltScreen();

// Recolor an already-recorded line in place (e.g. redraw a failed command's
// prompt line with a red arrow + exit code). `seq` is a value returned by
// record(). The ring is always updated (so scroll-back shows the change). When
// at live, the line is ALSO repainted on screen at its true current row, which
// is derived from `execRow` (the cursor's real row just after the command, from
// DSR) plus the ring's physical geometry -- so it lands correctly no matter how
// far the band auto-scrolled, including when the failed command sat at the very
// bottom. Pass execRowOk=false if the DSR query failed (then ring-only). No-op
// if disabled or the line has scrolled out of the ring/band.
void recolorLine(long seq, const std::string& text, int execRow, int execCol, bool execRowOk, int promptRow);

// Scroll the viewport by `delta` physical rows (delta<0 = older). Enters scroll
// mode and repaints the region from the ring. No-op when disabled.
void scrollBy(int delta);

// Scroll WITHOUT repainting; returns true if the view moved. Pair with
// paintCurrent() to coalesce a fast wheel burst into a single repaint (apply
// every notch, paint once when input drains) so scrolling can't lag behind.
bool scrollByNoPaint(int delta);
void paintCurrent();

// True when the viewport is pinned to the live bottom (not scrolled up).
bool atLive();

// Snap back to the live bottom and repaint the live prompt area. Call when any
// non-scroll key arrives while scrolled up. No-op when disabled or already live.
void snapToLive();

// Number of physical rows a Shift+PgUp/PgDn should move (region height).
int pageRows();

// Tell the scrollback renderer how many rows the active prompt occupies (e.g.
// 2 for a two-line prompt) so paintLiveTail() and scroll guards
// reserve enough space for the full prompt instead of clipping its top line.
void setPromptLines(int n);

// Optional plugin hook (ABI v1.4+) to replace the scroll-mode indicator row
// ("▼ N below") at the bottom of the scrolled region. Return empty string to
// fall back to Ark's built-in indicator.
using ScrollBarRenderFn = std::function<std::string(
    int cols, int rows, int pendingBelow, int totalRows, int scrolledRows, bool hasSelection)>;
void setScrollBarRenderer(ScrollBarRenderFn fn);

// True while an interactive mouse text selection is highlighted on screen.
bool hasSelection();

// Clear any active mouse selection highlight and repaint the affected rows.
void clearSelection(const std::vector<std::string>& livePromptRows = {});

// Copy the currently highlighted selection to the OS clipboard (+ OSC 52).
bool copySelection();

// Read UTF-8 text from the OS clipboard (used for right-click paste when mouse
// reporting is active).
std::string readClipboardText();

// Handle SGR mouse button/drag/release events for click-drag text selection,
// double-click word select, triple-click line select, and auto-copy on release.
// Returns true if the event was handled.
bool handleMouse(int btn, int col, int row, bool release,
                 const std::vector<std::string>& livePromptRows,
                 bool& outNeedRedrawPrompt);

// Handle a terminal resize: re-measure the region from the new size, re-wrap the
// ring, and repaint the current view (the scrolled-up window if scrolled, else
// the live tail) so the output survives a SIGWINCH instead of being cleared away
// by the chrome's full-screen resize repaint. No-op when disabled.
void onResize();

// Run a foreground command on a session-owned PTY: display its output live AND
// record it into the scrollback ring so it survives scroll-back after the
// command ends. Returns the child exit status (WEXITSTATUS / 128+sig), or -1 if
// the mux couldn't start it (caller falls back to the normal spawn path). A
// Ctrl-Z'd command becomes a Stopped JobTable job (returns 128+SIGTSTP).
int runForeground(const std::vector<std::string>& argv, JobTable& jobs);

// Same as runForeground, but the captured child runs `body` (in-process shell
// logic -- e.g. a whole pipeline via runPipeline) instead of execvp'ing an argv.
// `body`'s return value becomes the child's exit status. This is how anything
// that isn't a single external command (pipelines, and by extension every
// builtin/function/alias stage inside them) gets its output into the ring; it is
// general by construction -- no per-command knowledge. Inside the child,
// ARK_SCROLLBACK is forced to 0 so nested commands run straight on the PTY and
// flow through THIS relay once, never a nested one. `cmdline` labels a Ctrl-Z'd
// job. Returns -1 if the mux couldn't start (caller falls back to running `body`
// directly).
int runForegroundBody(const std::function<int()>& body, const std::string& cmdline, JobTable& jobs);

// True if `jobId` is a suspended mux job (its PTY is held for resume()).
bool isSuspendedJob(int jobId);

// Resume a suspended mux job in the foreground (SIGCONT + re-attach its PTY).
// Returns its exit status, 128+SIGTSTP if it stops again, or -1 if unknown.
int resume(JobTable& jobs, int jobId);

}
