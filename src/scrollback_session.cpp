#include "scrollback_session.h"
#include "compat.h"
#include "input.h"
#include "platform.h"
#include "scrollback.h"
#include "vtmodel.h"
#include "jobs.h"
#include "chrome.h"   // arkScrollDebug
#include "win_compat.h"
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <csignal>
#include <cerrno>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#ifndef _WIN32
#include <poll.h>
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
#endif

namespace scrollback {

namespace {

std::unique_ptr<scrollback::Scrollback> g_ring;
bool g_scrolled = false;   // true while viewing history (offset > 0)
bool g_liveUncaptured = false; // true after a direct uncaptured child wrote to the live screen
bool g_leftAltScreen = false;  // true after a relayed child entered the alternate screen
int g_top = 2, g_bottom = 23, g_height = 22, g_cols = 80;
int g_promptLines = 1;     // rows reserved for the active prompt (e.g. 2 for 2-line prompts)
ScrollBarRenderFn g_scrollBarRenderer;

constexpr const char* kMouseEnableSeq  = "\x1b[?1000h\x1b[?1002h\x1b[?1006h";
constexpr size_t      kMouseEnableLen  = 24;
constexpr const char* kMouseDisableSeq = "\x1b[?1000l\x1b[?1002l\x1b[?1006l";
constexpr size_t      kMouseDisableLen = 24;

// Interactive mouse selection state (1-based screen coordinates within g_top..g_bottom)
struct MouseSel {
    bool active = false;
    bool dragging = false;
    int anchorRow = 0, anchorCol = 0;
    int curRow = 0, curCol = 0;
    int paintedTop = 0, paintedBot = 0; // last highlighted screen row bounds
    std::string selectedText;
    // Double/triple-click detection
    std::chrono::steady_clock::time_point lastClickTime{};
    int lastClickRow = -1, lastClickCol = -1;
    int clickCount = 0;
    int liveAnchorCurRow = 0; // true terminal cursor row captured via DSR at live mouse-down
};
MouseSel g_sel;

std::string base64Encode(const std::string& in) {
    static constexpr char kTab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < in.size()) {
        unsigned v = ((unsigned char)in[i] << 16) |
                     ((unsigned char)in[i + 1] << 8) |
                     (unsigned char)in[i + 2];
        out += kTab[(v >> 18) & 63];
        out += kTab[(v >> 12) & 63];
        out += kTab[(v >> 6) & 63];
        out += kTab[v & 63];
        i += 3;
    }
    if (i < in.size()) {
        unsigned v = (unsigned char)in[i] << 16;
        if (i + 1 < in.size()) v |= (unsigned char)in[i + 1] << 8;
        out += kTab[(v >> 18) & 63];
        out += kTab[(v >> 12) & 63];
        out += (i + 1 < in.size()) ? kTab[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

void emitOsc52Clipboard(const std::string& txt) {
    if (txt.empty() || txt.size() > 65536) return;
    std::string seq = "\x1b]52;c;" + base64Encode(txt) + "\x07";
    (void)!write(STDOUT_FILENO, seq.data(), seq.size());
}

bool writeOsClipboard(const std::string& txt) {
    if (txt.empty()) return false;
#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, txt.data(), (int)txt.size(), nullptr, 0);
    if (wlen <= 0) return false;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (size_t)(wlen + 1) * sizeof(wchar_t));
    if (!hMem) return false;
    wchar_t* dst = static_cast<wchar_t*>(GlobalLock(hMem));
    if (!dst) { GlobalFree(hMem); return false; }
    MultiByteToWideChar(CP_UTF8, 0, txt.data(), (int)txt.size(), dst, wlen);
    dst[wlen] = L'\0';
    GlobalUnlock(hMem);
    if (!OpenClipboard(nullptr)) { GlobalFree(hMem); if (getenv("SSH_CONNECTION")) emitOsc52Clipboard(txt); return false; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        CloseClipboard();
        GlobalFree(hMem);
        if (getenv("SSH_CONNECTION")) emitOsc52Clipboard(txt);
        return false;
    }
    CloseClipboard();
    if (getenv("SSH_CONNECTION")) emitOsc52Clipboard(txt);
    return true;
#elif defined(__APPLE__)
    bool ok = false;
    if (FILE* fp = popen("pbcopy 2>/dev/null", "w")) {
        size_t wr = fwrite(txt.data(), 1, txt.size(), fp);
        ok = (pclose(fp) == 0 && wr == txt.size());
    }
    if (!ok || getenv("SSH_CONNECTION")) emitOsc52Clipboard(txt);
    return ok || getenv("SSH_CONNECTION") != nullptr;
#else
    bool ok = false;
    const char* cmd = getenv("WAYLAND_DISPLAY")
        ? "wl-copy 2>/dev/null"
        : "xclip -selection clipboard 2>/dev/null || xsel --clipboard --input 2>/dev/null";
    if (FILE* fp = popen(cmd, "w")) {
        size_t wr = fwrite(txt.data(), 1, txt.size(), fp);
        ok = (pclose(fp) == 0 && wr == txt.size());
    }
    if (!ok || getenv("SSH_CONNECTION")) emitOsc52Clipboard(txt);
    return true;
#endif
}

struct StyledCell {
    std::string utf8;
    int width = 1; // 1 normal, 2 wide-head, 0 wide-trail
    std::string sgr;
};

int cellCpWidth(uint32_t cp) {
    if (cp == 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) ||
        (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) ||
        (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xFE20 && cp <= 0xFE2F))
        return 0;
    if (cp == 0x26A1 || cp == 0x2705 || cp == 0x274C || cp == 0x23F1 ||
        (cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF))
        return 2;
    return 1;
}

std::vector<StyledCell> parseRowCells(const std::string& line) {
    std::vector<StyledCell> cells;
    cells.reserve((size_t)g_cols);
    std::string curSgr;
    size_t i = 0;
    while (i < line.size()) {
        unsigned char b = (unsigned char)line[i];
        if (b == 0x1b && i + 1 < line.size()) {
            char nx = line[i + 1];
            if (nx == '[') {
                size_t j = i + 2;
                while (j < line.size() && ((unsigned char)line[j] < 0x40 || (unsigned char)line[j] > 0x7E)) j++;
                if (j < line.size()) {
                    if (line[j] == 'm') {
                        std::string seq = line.substr(i, j - i + 1);
                        if (seq == "\x1b[0m" || seq == "\x1b[m") curSgr.clear();
                        else curSgr += seq;
                    }
                    i = j + 1;
                    continue;
                }
            } else if (nx == ']') {
                size_t j = i + 2;
                while (j < line.size()) {
                    if (line[j] == '\x07') { j++; break; }
                    if (line[j] == '\x1b' && j + 1 < line.size() && line[j + 1] == '\\') { j += 2; break; }
                    j++;
                }
                i = j;
                continue;
            }
            i += 2;
            continue;
        }
        size_t len = 1;
        uint32_t cp = b;
        if ((b & 0xE0) == 0xC0 && i + 1 < line.size()) {
            len = 2;
            cp = ((uint32_t)(b & 0x1F) << 6) | (uint32_t)((unsigned char)line[i + 1] & 0x3F);
        } else if ((b & 0xF0) == 0xE0 && i + 2 < line.size()) {
            len = 3;
            cp = ((uint32_t)(b & 0x0F) << 12) |
                 ((uint32_t)((unsigned char)line[i + 1] & 0x3F) << 6) |
                 (uint32_t)((unsigned char)line[i + 2] & 0x3F);
        } else if ((b & 0xF8) == 0xF0 && i + 3 < line.size()) {
            len = 4;
            cp = ((uint32_t)(b & 0x07) << 18) |
                 ((uint32_t)((unsigned char)line[i + 1] & 0x3F) << 12) |
                 ((uint32_t)((unsigned char)line[i + 2] & 0x3F) << 6) |
                 (uint32_t)((unsigned char)line[i + 3] & 0x3F);
        }
        std::string ch = line.substr(i, len);
        i += len;
        int w = cellCpWidth(cp);
        if (w == 0) {
            if (!cells.empty()) cells.back().utf8 += ch;
            continue;
        }
        cells.push_back(StyledCell{std::move(ch), w, curSgr});
        if (w == 2) cells.push_back(StyledCell{"", 0, curSgr});
    }
    return cells;
}

bool isWordChar(const std::string& ch) {
    if (ch.empty()) return false;
    if (ch.size() > 1) return true; // non-ASCII glyph/letter
    unsigned char c = (unsigned char)ch[0];
    return std::isalnum(c) || c == '_' || c == '-' || c == '.' ||
           c == '/' || c == '\\' || c == ':' || c == '~' || c == '@' || c == '+';
}

std::string renderHighlightedRow(const std::string& line, int selC1, int selC2) {
    if (selC1 <= 0 || selC2 < selC1) return line + "\x1b[0m";
    auto cells = parseRowCells(line);
    int n = (int)cells.size();
    int endCol = std::min(selC2, g_cols);
    int limit = std::max(n, std::min(endCol, g_cols));
    std::string out;
    out.reserve(line.size() + 64);
    bool inSel = false;
    std::string activeSgr;
    for (int col = 1; col <= limit; col++) {
        bool wantSel = (col >= selC1 && col <= endCol);
        const StyledCell* c = (col <= n) ? &cells[(size_t)(col - 1)] : nullptr;
        if (c && c->width == 0) continue; // trailing half of wide char
        if (wantSel && !inSel) {
            out += "\x1b[0;48;2;54;74;130;38;2;255;255;255m";
            inSel = true;
            activeSgr.clear();
        } else if (!wantSel && inSel) {
            out += "\x1b[0m";
            inSel = false;
            activeSgr.clear();
        }
        if (!inSel && c && c->sgr != activeSgr) {
            out += "\x1b[0m";
            out += c->sgr;
            activeSgr = c->sgr;
        }
        if (c) out += c->utf8;
        else if (inSel) out += ' ';
    }
    out += "\x1b[0m";
    return out;
}

std::string extractRowSlice(const std::string& line, int selC1, int selC2) {
    if (selC1 <= 0 || selC2 < selC1) return "";
    auto cells = parseRowCells(line);
    int n = (int)cells.size();
    int c1 = std::max(1, selC1);
    int c2 = std::min(n, selC2);
    if (c1 > c2) return "";
    std::string out;
    for (int col = c1; col <= c2; col++) {
        const auto& c = cells[(size_t)(col - 1)];
        if (c.width == 0) continue;
        out += c.utf8;
    }
    if (selC2 >= n) {
        while (!out.empty() && out.back() == ' ') out.pop_back();
    }
    return out;
}

std::vector<std::string> snapshotBandRows(const std::vector<std::string>& livePromptRows, int& outSelectableBottom) {
    std::vector<std::string> band((size_t)g_height);
    if (!g_ring) {
        outSelectableBottom = g_bottom;
        return band;
    }
    if (!g_ring->atLive()) {
        auto vis = g_ring->visibleRows();
        int contentH = (g_height > 1) ? g_height - 1 : g_height;
        for (int i = 0; i < contentH && i < (int)vis.size(); i++) band[(size_t)i] = vis[(size_t)i];
        outSelectableBottom = g_top + contentH - 1;
        return band;
    }
    int reserve = std::max(1, g_promptLines);
    int maxContent = g_height > reserve ? g_height - reserve : 1;
    int phys = g_ring->physicalRows();
    if (g_sel.liveAnchorCurRow >= g_top && g_sel.liveAnchorCurRow <= g_bottom) {
        int pLines = (int)livePromptRows.size();
        int promptTop = std::max(g_top, g_sel.liveAnchorCurRow - std::max(0, pLines - 1));
        int aboveSlots = promptTop - g_top;
        int take = std::min(phys, aboveSlots);
        if (take > 0) {
            g_ring->setViewport(g_cols, take);
            auto tail = g_ring->visibleRows();
            g_ring->setViewport(g_cols, g_height);
            int dstBase = aboveSlots - take;
            for (int i = 0; i < take && i < (int)tail.size() && dstBase + i < g_height; i++) {
                band[(size_t)(dstBase + i)] = tail[(size_t)i];
            }
        }
        int pBase = promptTop - g_top;
        for (size_t k = 0; k < livePromptRows.size() && pBase + (int)k < g_height; k++) {
            band[(size_t)(pBase + (int)k)] = livePromptRows[k];
        }
        outSelectableBottom = g_bottom;
        return band;
    }
    int contentRows = std::min(phys, maxContent);
    if (contentRows > 0) {
        g_ring->setViewport(g_cols, contentRows);
        auto tail = g_ring->visibleRows();
        g_ring->setViewport(g_cols, g_height);
        for (int i = 0; i < contentRows && i < (int)tail.size(); i++) band[(size_t)i] = tail[(size_t)i];
    }
    for (size_t k = 0; k < livePromptRows.size() && contentRows + (int)k < g_height; k++) {
        band[(size_t)(contentRows + (int)k)] = livePromptRows[k];
    }
    outSelectableBottom = g_bottom;
    return band;
}

void repaintSelectionRows(const std::vector<std::string>& livePromptRows, int r1, int c1, int r2, int c2, bool drawSel) {
    int selBot = g_bottom;
    auto band = snapshotBandRows(livePromptRows, selBot);
    int lo = drawSel ? r1 : g_sel.paintedTop;
    int hi = drawSel ? r2 : g_sel.paintedBot;
    if (g_sel.paintedTop > 0) {
        lo = (lo > 0) ? std::min(lo, g_sel.paintedTop) : g_sel.paintedTop;
        hi = std::max(hi, g_sel.paintedBot);
    }
    if (lo <= 0 || hi <= 0) return;
    lo = std::max(lo, g_top);
    hi = std::min(hi, selBot);

    std::string out = "\x1b[?2026h\0337";
    for (int r = lo; r <= hi; r++) {
        int idx = r - g_top;
        if (idx < 0 || idx >= (int)band.size()) continue;
        out += "\x1b[" + std::to_string(r) + ";1H\x1b[2K";
        if (drawSel && r >= r1 && r <= r2) {
            int sc1 = (r == r1) ? c1 : 1;
            int sc2 = (r == r2) ? c2 : g_cols;
            out += renderHighlightedRow(band[(size_t)idx], sc1, sc2);
        } else {
            out += band[(size_t)idx];
            out += "\x1b[0m";
        }
    }
    out += "\0338\x1b[?2026l";
    (void)!write(STDOUT_FILENO, out.data(), out.size());
    if (drawSel) {
        g_sel.paintedTop = r1;
        g_sel.paintedBot = r2;
    } else {
        g_sel.paintedTop = 0;
        g_sel.paintedBot = 0;
    }
    // Refresh custom scroll-mode bar too if scrolled so selection/copied badge updates live
    if (g_ring && !g_ring->atLive() && g_scrollBarRenderer) {
        int fullRows = g_bottom + 1, fullCols = g_cols;
        platform::terminalSize(fullRows, fullCols);
        std::string customBar = g_scrollBarRenderer(
            g_cols, fullRows, g_ring->pendingBelow() + 1, g_ring->physicalRows(),
            g_ring->pendingBelow(), drawSel && !g_sel.selectedText.empty());
        if (!customBar.empty()) {
            std::string barOut = "\x1b[?2026h\0337\x1b[" + std::to_string(g_bottom) + ";1H\x1b[2K" +
                                 customBar + "\x1b[0m\0338\x1b[?2026l";
            (void)!write(STDOUT_FILENO, barOut.data(), barOut.size());
        }
    }
}

std::string buildSelectedPlainText(const std::vector<std::string>& livePromptRows, int r1, int c1, int r2, int c2) {
    int selBot = g_bottom;
    auto band = snapshotBandRows(livePromptRows, selBot);
    r1 = std::max(r1, g_top);
    r2 = std::min(r2, selBot);
    std::string text;
    for (int r = r1; r <= r2; r++) {
        int idx = r - g_top;
        if (idx < 0 || idx >= (int)band.size()) continue;
        int sc1 = (r == r1) ? c1 : 1;
        int sc2 = (r == r2) ? c2 : g_cols;
        if (r > r1) text += '\n';
        text += extractRowSlice(band[(size_t)idx], sc1, sc2);
    }
    return text;
}

// True for the entire lifetime of a captured foreground child (see relay()).
// While a child owns the terminal, ark must NOT (re-)enable its OWN SGR mouse
// reporting or fire DSR queries into the child's stream -- doing so leaks
// "<b;x;yM" mouse reports / cursor-position replies as literal text into a
// full-screen/alt-screen child (visible as garbage on resize). The next prompt's
// init() re-enables ark's mouse. Read by onResize()/init() below.
std::atomic<bool> g_captureActive{false};

bool measure() {
    int rows = 0, cols = 0;
    if (!platform::terminalSize(rows, cols) || rows <= 0) return false;
    g_cols = cols;
    // Region sits between the pinned bars: top bar row 1 (unless ARK_CHROME_TOP
    // says otherwise), bottom bar row N. When chrome is off, use full terminal.
    const char* chEnv = getenv("ARK_CHROME");
    bool chromeOff = (chEnv && std::strcmp(chEnv, "0") == 0) || arkcompat::fullCustomEnabled();
    if (chromeOff) {
        g_top = 1;
        g_bottom = rows;
    } else {
        const char* topEnv = getenv("ARK_CHROME_TOP");
        bool topPinned = !(topEnv && std::strcmp(topEnv, "pinned") != 0);
        g_top = topPinned ? 2 : 1;
        g_bottom = rows - 1;
    }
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
        int pending = g_ring->pendingBelow() + 1;
        std::string customBar;
        if (g_scrollBarRenderer) {
            int fullRows = g_bottom + 1, fullCols = g_cols;
            platform::terminalSize(fullRows, fullCols);
            customBar = g_scrollBarRenderer(
                g_cols, fullRows, pending, g_ring->physicalRows(),
                g_ring->pendingBelow(), g_sel.active && !g_sel.selectedText.empty());
        }
        if (!customBar.empty()) {
            out += customBar;
            out += "\x1b[0m";
        } else {
            out += "\x1b[7m \xe2\x96\xbc " + std::to_string(pending) + " below \x1b[0m";
        }
    }
    out += "\x1b[?2026l";
    (void)!write(STDOUT_FILENO, out.data(), out.size());
}

} // namespace

bool enabled() {
    // Full-custom mode always disables Ark's owned scrollback / mouse hijack.
    if (arkcompat::fullCustomEnabled()) return false;
    // Default ON (opt out with ARK_SCROLLBACK=0). Off when chrome is off (unless
    // explicitly forced via ARK_SCROLLBACK=1), in automation, or non-TTY.
    const char* v = getenv("ARK_SCROLLBACK");
    if (v && std::strcmp(v, "0") == 0) return false;
    const char* ch = getenv("ARK_CHROME");
    if (ch && std::strcmp(ch, "0") == 0 && !(v && std::strcmp(v, "1") == 0)) return false;
    const char* dt = getenv("ARK_DEFAULT_TERMINAL");
    if (dt && std::strcmp(dt, "1") == 0) return false;
    if (getenv("CI")) return false;
    return platform::isTerminalFd(STDOUT_FILENO) && platform::isTerminalFd(STDIN_FILENO);
}

bool hasContent() {
    return enabled() && g_ring && g_ring->physicalRows() > 0;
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
        (void)!write(STDOUT_FILENO, kMouseEnableSeq, kMouseEnableLen);
}

long record(const std::string& text) {
    if (!enabled() || !g_ring) return -1;
    g_ring->push(scrollback::LogicalLine{text});
    return (long)g_ring->pushed() - 1;
}

void clearRing() {
    g_sel = MouseSel{};
    g_liveUncaptured = false;
    if (!g_ring) return;
    g_ring->clear();
}

void markLiveUncaptured() {
    g_liveUncaptured = true;
    g_sel.active = false;
    g_sel.dragging = false;
    g_sel.paintedTop = 0;
    g_sel.paintedBot = 0;
    g_sel.selectedText.clear();
}

bool consumeLeftAltScreen() {
    bool v = g_leftAltScreen;
    g_leftAltScreen = false;
    return v;
}

namespace {
// Persistent line model for ark's OWN std::cout stream (builtin output, tables,
// banners). Separate from the per-command runForeground VtModel.
std::unique_ptr<scrollback::VtModel> g_outVt;
bool g_capturing = false;   // true only while a command executes (see setCapturing)
}

void setCapturing(bool on) {
    g_capturing = on;
    // Reset the output VtModel when capture turns off so a partial line
    // (e.g. `echo -n foo`) cannot bleed into the next command's captured line.
    if (!on && g_outVt) g_outVt.reset();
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
    g_liveUncaptured = false;
    int reserve = std::max(1, g_promptLines);
    int maxContent = g_height > reserve ? g_height - reserve : 1;   // reserve rows for the active prompt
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
    for (int r = promptRow; r <= g_bottom; r++)
        out += "\x1b[" + std::to_string(r) + ";1H\x1b[2K";
    out += "\x1b[" + std::to_string(promptRow) + ";1H";   // park cursor at prompt row
    out += "\x1b[?2026l";
    (void)!write(STDOUT_FILENO, out.data(), out.size());
}

void recolorLine(long seq, const std::string& text, int execRow, int execCol, bool execRowOk, int promptRow) {
    if (!enabled() || !g_ring || seq < 0) return;
    if (!g_ring->replaceSeq((size_t)seq, scrollback::LogicalLine{text})) return;
    if (!g_ring->atLive()) { paintRegion(); return; }   // scrolled away: repaint the history window

    // If an uncaptured command wrote directly to the tty outside g_ring, we
    // cannot know how many lines it scrolled the band — leave the live screen
    // alone rather than risk painting a failed prompt on top of command output.
    // The ring entry above is still updated for scroll-back.
    if (g_liveUncaptured) return;

    int firstRow = 0, count = 0;
    if (!g_ring->physicalRangeOfSeq((size_t)seq, firstRow, count)) return;
    int phys = g_ring->physicalRows();

    // Everything up to this point is captured in the ring (including silent
    // failures like `false` where `firstRow == phys - 1`), so execRow (from
    // DSR) maps directly to the ring's live BOTTOM:
    //     screenRow = execRow - physicalRows() + firstRowOfSeq
    // Lines scrolled off the top yield screenRow < g_top and are skipped cleanly.
    if (!execRowOk) return;
    int screenRow = execRow - phys + firstRow;
    if (execCol > 1) screenRow += 1;
    (void)promptRow;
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
    // Never overwrite uncaptured live output on screen with a stale ring snapshot!
    if (g_liveUncaptured && g_ring->atLive()) return false;
    // Inert only when EVERYTHING fits in the live tail (which reserves the bottom
    // row for the prompt, so it shows g_height-1 ring rows). As soon as content
    // exceeds that -- even by one line, e.g. a couple of short commands -- the
    // wheel scrolls. (canScroll() alone compares against the full height and so
    // stayed inert for the one row hidden behind the prompt reservation.)
    int reserve = std::max(1, g_promptLines);
    int liveVisible = g_height > reserve ? g_height - reserve : 1;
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
    g_sel.active = false;
    g_sel.dragging = false;
    g_sel.paintedTop = 0;
    g_sel.paintedBot = 0;
    g_sel.selectedText.clear();
    g_ring->snapToLive();
    g_scrolled = false;
    paintLiveTail();   // preserve the recent output; caller redraws the prompt
}

int pageRows() {
    return g_height > 0 ? g_height : 1;
}

void setPromptLines(int n) {
    g_promptLines = std::max(1, std::min(n, 8));
}

void setScrollBarRenderer(ScrollBarRenderFn fn) {
    g_scrollBarRenderer = std::move(fn);
}

bool hasSelection() {
    return g_sel.active && !g_sel.selectedText.empty();
}

void clearSelection(const std::vector<std::string>& livePromptRows) {
    bool hadPainted = (g_sel.paintedTop > 0 && g_sel.paintedBot >= g_sel.paintedTop);
    g_sel.active = false;
    g_sel.dragging = false;
    g_sel.selectedText.clear();
    if (hadPainted && enabled() && g_ring) {
        repaintSelectionRows(livePromptRows, 0, 0, 0, 0, /*drawSel=*/false);
    } else {
        g_sel.paintedTop = 0;
        g_sel.paintedBot = 0;
    }
}

bool copySelection() {
    if (!g_sel.active || g_sel.selectedText.empty()) return false;
    return writeOsClipboard(g_sel.selectedText);
}

std::string readClipboardText() {
#if defined(_WIN32)
    if (!OpenClipboard(nullptr)) return "";
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (!hData) { CloseClipboard(); return ""; }
    const wchar_t* wtxt = static_cast<const wchar_t*>(GlobalLock(hData));
    std::string out;
    if (wtxt) {
        int u8len = WideCharToMultiByte(CP_UTF8, 0, wtxt, -1, nullptr, 0, nullptr, nullptr);
        if (u8len > 1) {
            out.resize((size_t)(u8len - 1));
            WideCharToMultiByte(CP_UTF8, 0, wtxt, -1, out.data(), u8len - 1, nullptr, nullptr);
        }
        GlobalUnlock(hData);
    }
    CloseClipboard();
    return out;
#else
#if defined(__APPLE__)
    const char* cmd = "pbpaste 2>/dev/null";
#else
    const char* cmd = getenv("WAYLAND_DISPLAY")
        ? "wl-paste -n 2>/dev/null"
        : "xclip -selection clipboard -o 2>/dev/null || xsel --clipboard --output 2>/dev/null";
#endif
    FILE* fp = popen(cmd, "r");
    if (!fp) return "";
    std::string out;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        out.append(buf, n);
        if (out.size() >= 65536) break;
    }
    pclose(fp);
    return out;
#endif
}

bool handleMouse(int btn, int col, int row, bool release,
                 const std::vector<std::string>& livePromptRows,
                 bool& outNeedRedrawPrompt) {
    outNeedRedrawPrompt = false;
    if (!enabled() || !g_ring) return false;
    // Never paint g_ring over live screen rows after an uncaptured command
    // wrote directly to the terminal -- doing so would erase its output!
    if (g_liveUncaptured && g_ring->atLive()) return false;
    int selBot = (!g_ring->atLive() && g_height > 1) ? (g_bottom - 1) : g_bottom;
    int c = std::max(1, std::min(col, g_cols));
    int r = std::max(g_top, std::min(row, selBot));

    bool isMotion = (btn & 32) != 0;
    int baseBtn = btn & 3;

    // Left press
    if (!release && !isMotion && baseBtn == 0 && btn < 64) {
        if (row < g_top || row > selBot) {
            clearSelection(livePromptRows);
            return true;
        }
        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_sel.lastClickTime).count();
        if (ms <= 420 && r == g_sel.lastClickRow && std::abs(c - g_sel.lastClickCol) <= 1) {
            g_sel.clickCount = (g_sel.clickCount % 3) + 1;
        } else {
            g_sel.clickCount = 1;
        }
        g_sel.lastClickTime = now;
        g_sel.lastClickRow = r;
        g_sel.lastClickCol = c;

        if (g_sel.clickCount == 1) {
            clearSelection(livePromptRows);
            g_sel.dragging = true;
            g_sel.active = false;
            g_sel.anchorRow = r;
            g_sel.anchorCol = c;
            g_sel.curRow = r;
            g_sel.curCol = c;
            if (g_ring->atLive()) {
                int qr = 0, qc = 0;
                g_sel.liveAnchorCurRow = queryCursorPos(qr, qc) ? qr : 0;
            } else {
                g_sel.liveAnchorCurRow = 0;
            }
            return true;
        }

        // Double-click = word, triple-click = full row
        if (g_ring->atLive()) {
            if (g_sel.liveAnchorCurRow == 0) {
                int qr = 0, qc = 0;
                g_sel.liveAnchorCurRow = queryCursorPos(qr, qc) ? qr : 0;
            }
            if (g_sel.liveAnchorCurRow == 0) return true;
        }
        int dummyBot = selBot;
        auto band = snapshotBandRows(livePromptRows, dummyBot);
        int idx = r - g_top;
        if (idx < 0 || idx >= (int)band.size()) return true;
        auto cells = parseRowCells(band[(size_t)idx]);
        int n = (int)cells.size();
        int c1 = 1, c2 = std::max(1, n);
        if (g_sel.clickCount == 2 && n > 0) {
            int pos = std::min(c, n) - 1;
            if (pos >= 0 && cells[(size_t)pos].width == 0 && pos > 0) pos--;
            bool wantWord = isWordChar(cells[(size_t)pos].utf8);
            int l = pos, rr = pos;
            while (l > 0) {
                int p = l - 1;
                if (cells[(size_t)p].width == 0 && p > 0) p--;
                if (isWordChar(cells[(size_t)p].utf8) != wantWord) break;
                l = p;
            }
            while (rr + 1 < n) {
                int nx = rr + 1;
                if (cells[(size_t)nx].width == 0) { rr = nx; continue; }
                if (isWordChar(cells[(size_t)nx].utf8) != wantWord) break;
                rr = nx;
            }
            c1 = l + 1;
            c2 = rr + 1;
        }
        g_sel.anchorRow = r; g_sel.anchorCol = c1;
        g_sel.curRow = r;    g_sel.curCol = c2;
        g_sel.active = true;
        g_sel.dragging = false;
        g_sel.selectedText = buildSelectedPlainText(livePromptRows, r, c1, r, c2);
        repaintSelectionRows(livePromptRows, r, c1, r, c2, /*drawSel=*/true);
        if (!g_sel.selectedText.empty()) writeOsClipboard(g_sel.selectedText);
        return true;
    }

    // Left drag
    if (!release && isMotion && baseBtn == 0 && g_sel.dragging) {
        if (g_ring->atLive() && g_sel.liveAnchorCurRow == 0) return true;
        if (row < g_top && scrollByNoPaint(+1)) {
            paintCurrent();
            g_sel.paintedTop = 0; g_sel.paintedBot = 0;
            g_sel.anchorRow = std::min(selBot, g_sel.anchorRow + 1);
            r = g_top;
        } else if (row > selBot && !g_ring->atLive() && scrollByNoPaint(-1)) {
            paintCurrent();
            g_sel.paintedTop = 0; g_sel.paintedBot = 0;
            if (g_ring->atLive()) outNeedRedrawPrompt = true;
            g_sel.anchorRow = std::max(g_top, g_sel.anchorRow - 1);
            r = selBot;
        }
        g_sel.curRow = r;
        g_sel.curCol = c;
        if (g_sel.curRow != g_sel.anchorRow || g_sel.curCol != g_sel.anchorCol) {
            g_sel.active = true;
            int r1 = g_sel.anchorRow, c1 = g_sel.anchorCol;
            int r2 = g_sel.curRow, c2 = g_sel.curCol;
            if (r1 > r2 || (r1 == r2 && c1 > c2)) { std::swap(r1, r2); std::swap(c1, c2); }
            g_sel.selectedText = buildSelectedPlainText(livePromptRows, r1, c1, r2, c2);
            repaintSelectionRows(livePromptRows, r1, c1, r2, c2, /*drawSel=*/true);
        }
        return true;
    }

    // Left release
    if (release && baseBtn == 0) {
        if (g_sel.dragging) {
            g_sel.dragging = false;
            if (g_sel.active && !g_sel.selectedText.empty()) {
                writeOsClipboard(g_sel.selectedText);
            }
        }
        return true;
    }

    return false;
}

void onResize() {
    if (!enabled() || !g_ring) return;
    g_sel.active = false;
    g_sel.dragging = false;
    g_sel.paintedTop = 0;
    g_sel.paintedBot = 0;
    g_sel.selectedText.clear();
    if (!measure()) return;
    g_ring->setViewport(g_cols, g_height);
    // Re-assert mouse reporting (a resize repaint may have reset terminal state)
    // and restore whatever the user was looking at. NOT while a captured child
    // owns the terminal -- re-enabling ark's mouse under a full-screen/alt-screen
    // child leaks "<b;x;yM" reports into it as text on resize.
    if (!g_captureActive.load(std::memory_order_relaxed))
        (void)!write(STDOUT_FILENO, kMouseEnableSeq, kMouseEnableLen);
    if (g_ring->atLive()) paintLiveTail();
    else paintRegion();
}

namespace {

#ifndef _WIN32
struct SuspendedJob { int id; pid_t pid; int master; };
std::vector<SuspendedJob> g_suspended;   // suspended jobs, keyed by JobTable id

void eraseSuspendedJob(int id) {
    for (size_t i = 0; i < g_suspended.size(); i++)
        if (g_suspended[i].id == id) { g_suspended.erase(g_suspended.begin() + i); return; }
}
#endif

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
// Strip any stray in-flight SGR mouse reports (`\x1b[<btn;col;rowM` / `m`) from
// stdin before forwarding to a non-mouse child (e.g. momentum trackpad scroll
// ticks arriving right as `cargo build` starts). Never called when the child
// entered alt-screen or enabled its own mouse tracking.
std::string stripStraySgrMouse(const char* data, size_t len) {
    std::string out;
    out.reserve(len);
    size_t i = 0;
    while (i < len) {
        if (data[i] == '\x1b' && i + 2 < len && data[i + 1] == '[' && data[i + 2] == '<') {
            size_t j = i + 3;
            while (j < len && ((data[j] >= '0' && data[j] <= '9') || data[j] == ';')) j++;
            if (j < len && (data[j] == 'M' || data[j] == 'm')) {
                i = j + 1;
                continue;
            }
        }
        out += data[i++];
    }
    return out;
}

bool chunkEnablesMouse(const char* data, size_t len) {
    if (!data || len < 7) return false;
    std::string s(data, len);
    return s.find("\x1b[?1000h") != std::string::npos ||
           s.find("\x1b[?1002h") != std::string::npos ||
           s.find("\x1b[?1003h") != std::string::npos ||
           s.find("\x1b[?1006h") != std::string::npos;
}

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
                    if (j + 1 >= sz) break;                                      // ESC at buffer end: split ST, carry
                    end = j; break;                                              // aborted string before next ESC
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
#ifndef _WIN32
// True when a chunk clears the entire display AND positions/hides cursor or
// enables mouse tracking — the signature of a main-screen full-screen TUI
// (apps that draw across all rows without entering ?1049h alt-screen).
bool looksLikeMainScreenTui(const char* data, size_t len) {
    if (!data || len < 4) return false;
    std::string s(data, len);
    bool fullClear = s.find("\x1b[2J") != std::string::npos ||
                     s.find("\x1b[H\x1b[J") != std::string::npos ||
                     s.find("\x1b[H\x1b[0J") != std::string::npos ||
                     s.find("\x1b[1;1H\x1b[J") != std::string::npos ||
                     s.find("\x1b[1;1H\x1b[0J") != std::string::npos;
    if (!fullClear) return false;
    return s.find("\x1b[H") != std::string::npos ||
           s.find("\x1b[1;1H") != std::string::npos ||
           s.find("\x1b[?25l") != std::string::npos ||
           s.find("\x1b[?1000h") != std::string::npos ||
           s.find("\x1b[?1002h") != std::string::npos ||
           s.find("\x1b[?1003h") != std::string::npos;
}

void resizeChildPty(int master, pid_t pid, bool /*fullScreen*/, const struct winsize& termWs) {
    struct winsize cws = termWs;
    if (cws.ws_row == 0 || cws.ws_col == 0) {
        int r = 0, c = 0;
        if (platform::terminalSize(r, c) && r > 0 && c > 0) {
            cws.ws_row = (unsigned short)r;
            cws.ws_col = (unsigned short)c;
        }
    }
    if (cws.ws_row > 0 && cws.ws_col > 0) {
        ioctl(master, TIOCSWINSZ, &cws);
        kill(-pid, SIGWINCH);
    }
}

bool propagateResize(int master, pid_t pid, bool alt, struct winsize& last) {
    struct winsize cur{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &cur) < 0 || cur.ws_row == 0) return false;
    if (cur.ws_row == last.ws_row && cur.ws_col == last.ws_col) return false;
    last = cur;
    measure();
    if (g_ring) g_ring->setViewport(g_cols, g_height);
    resizeChildPty(master, pid, alt, cur);
    if (!alt) {
        std::string re = "\0337\x1b[" + std::to_string(g_top) + ";" +
                         std::to_string(g_bottom) + "r\0338";
        (void)!write(STDOUT_FILENO, re.data(), re.size());
    }
    arkScrollDebug("relay: RESIZE -> child pty %dx%d, band=%d;%d, alt=%d",
                   alt ? (int)cur.ws_col : g_cols,
                   alt ? (int)cur.ws_row : g_height,
                   g_top, g_bottom, (int)alt);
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
    (void)!write(STDOUT_FILENO, kMouseDisableSeq, kMouseDisableLen);
    // A captured child owns the terminal (and the mouse) for its whole lifetime:
    // block ark from re-enabling its own mouse reporting or firing DSR under it.
    g_captureActive.store(true, std::memory_order_relaxed);
    scrollback::VtModel vt(g_cols);
    bool alt = false, childMouse = false, stopped = false, childExited = false, stdinEof = false, sawCtrlC = false;
    int status = 0;
    char buf[8192];
    std::string escCarry;   // partial escape sequence split across a read() (see clampScrollRegion)
    struct winsize lastWs{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &lastWs);

    auto processMasterChunk = [&](const char* data, size_t len) {
        if (chunkEnablesMouse(data, len)) childMouse = true;
        scrollback::VtEvent ev = vt.feed(data, len);
        bool enteringAlt = (ev == scrollback::VtEvent::EnterAltScreen && !alt);
        bool enteringFull = (!alt && !enteringAlt && looksLikeMainScreenTui(data, len));
        if (enteringAlt || enteringFull) {
            alt = true;
            if (enteringAlt) g_leftAltScreen = true;
            escCarry.clear();
            // Drop DECSTBM BEFORE forwarding the child's full-screen bytes so:
            //  (a) the alt-screen / full-screen buffer owns the full 1..rows viewport,
            //  (b) ESC[1;rows r + ESC[r explicitly resets margins on every terminal
            //      before the TUI's first frame, and
            //  (c) both pinned bar rows (1 and rows) are wiped cleanly.
            // CRITICAL for enteringAlt: wrap in DECSC/DECRC (\0337 ... \0338) so
            // wiping the bar rows NEVER clobbers the primary cursor to (1,1) right
            // before the child's \x1b[?1049h saves it! Otherwise \x1b[?1049l on exit
            // yanks the cursor back to row 1/2 and overwrites the banner & old prompt.
            struct winsize cur{};
            if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &cur) == 0 && cur.ws_row > 0) lastWs = cur;
            int tr = (int)lastWs.ws_row, tc = (int)lastWs.ws_col;
            if (tr <= 0) platform::terminalSize(tr, tc);
            std::string handoff = kMouseDisableSeq;
            if (tr > 1) {
                if (enteringAlt) {
                    handoff += "\0337\x1b[1;" + std::to_string(tr) + "r\x1b[r"
                               "\x1b[1;1H\x1b[2K\x1b[" + std::to_string(tr) + ";1H\x1b[2K\0338";
                } else {
                    handoff += "\x1b[1;" + std::to_string(tr) + "r\x1b[r"
                               "\x1b[1;1H\x1b[2K\x1b[" + std::to_string(tr) + ";1H\x1b[2K\x1b[1;1H";
                }
            } else {
                handoff += enteringAlt ? "\0337\x1b[r\0338" : "\x1b[r";
            }
            (void)!write(STDOUT_FILENO, handoff.data(), handoff.size());
            resizeChildPty(master, pid, /*fullScreen=*/true, lastWs);
            arkScrollDebug("relay: ENTER full-screen (alt=%d) -> region dropped, pty=%dx%d",
                           (int)enteringAlt, (int)lastWs.ws_col, (int)lastWs.ws_row);
        }
        if (alt) {
            (void)!write(STDOUT_FILENO, data, len);
        } else {
            std::string outChunk = clampScrollRegion(data, len, escCarry, g_top, g_bottom);
            if (!outChunk.empty()) (void)!write(STDOUT_FILENO, outChunk.data(), outChunk.size());
            for (auto& l : vt.takeCompleted()) g_ring->push(l);
        }
        if (ev == scrollback::VtEvent::LeaveAltScreen && alt) {
            alt = false;
            std::string re = "\0337\x1b[" + std::to_string(g_top) + ";" +
                             std::to_string(g_bottom) + "r\0338";
            (void)!write(STDOUT_FILENO, re.data(), re.size());
            arkScrollDebug("relay: LEAVE alt-screen -> region re-asserted to %d;%d", g_top, g_bottom);
        }
    };

    for (;;) {
        propagateResize(master, pid, alt, lastWs);
        if (!childExited) {
            int wst = 0;
            pid_t wr = waitpid(pid, &wst, WNOHANG | WUNTRACED);
            if (wr == pid && WIFSTOPPED(wst)) { stopped = true; break; }
            if (wr == pid && (WIFEXITED(wst) || WIFSIGNALED(wst))) {
                status = WIFEXITED(wst) ? WEXITSTATUS(wst) : 128 + WTERMSIG(wst);
                childExited = true;
            }
        }
        if (childExited) {
            // Drain any remaining bytes buffered in the PTY master before exiting.
            struct pollfd mp{master, POLLIN, 0};
            if (poll(&mp, 1, 0) > 0 && (mp.revents & POLLIN)) {
                ssize_t n = read(master, buf, sizeof buf);
                if (n > 0) { processMasterChunk(buf, (size_t)n); continue; }
            }
            break;
        }
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        pfds[nfds++] = {master, POLLIN, 0};
        if (!stdinEof) pfds[nfds++] = {STDIN_FILENO, POLLIN, 0};
        int rv = poll(pfds, nfds, 100);
        if (rv < 0) { if (errno == EINTR) continue; break; }
        if (rv == 0) continue;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(master, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                int wst = 0;
                pid_t wr = -1;
                while ((wr = waitpid(pid, &wst, WUNTRACED)) < 0 && errno == EINTR) {}
                if (wr == pid) {
                    if (WIFSTOPPED(wst)) stopped = true;
                    else status = WIFEXITED(wst) ? WEXITSTATUS(wst) : 128 + WTERMSIG(wst);
                }
                break;
            }
            processMasterChunk(buf, (size_t)n);
        }
        if (nfds > 1 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { stdinEof = true; continue; }
            bool ctrlZ = false, ctrlC = false;
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == 0x1a) ctrlZ = true;
                if (buf[i] == 0x03) ctrlC = true;
            }
            if (ctrlC && !alt) {
                sawCtrlC = true;
                kill(-pid, SIGINT);
            }
            if (ctrlZ) {
                kill(-pid, SIGTERM);
                static const char kCancelMsg[] = "\r\n\x1b[2m[cancelled -- suspend not supported yet]\x1b[0m\r\n";
                (void)!write(STDOUT_FILENO, kCancelMsg, sizeof(kCancelMsg) - 1);
                continue;
            }
            if (!alt && !childMouse) {
                std::string filtered = stripStraySgrMouse(buf, (size_t)n);
                if (!filtered.empty()) (void)!write(master, filtered.data(), filtered.size());
            } else {
                (void)!write(master, buf, (size_t)n);
            }
        }
    }

    // Flush any escape sequence left dangling at the child's final read() as-is
    // (an unterminated escape is harmless; withholding it would drop bytes).
    if (!alt && !escCarry.empty()) (void)!write(STDOUT_FILENO, escCarry.data(), escCarry.size());
    std::string tail = vt.partial();
    if (!alt && !tail.empty()) {
        g_ring->push(scrollback::LogicalLine{tail});
        if (sawCtrlC || status == 130) (void)!write(STDOUT_FILENO, "\r\n", 2);
    }
    if (!alt) g_liveUncaptured = false;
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
        static const char kStoppedMsg[] = "\r\n\x1b[2m[stopped]\x1b[0m\r\n";
        (void)!write(STDOUT_FILENO, kStoppedMsg, sizeof(kStoppedMsg) - 1);
        return STOPPED;
    }
    // Exited: clean up any job record and the PTY.
    if (jobId >= 0) { jobs.remove(jobId); eraseSuspendedJob(jobId); }
    close(master);
    return status;
}
#endif

} // namespace

#ifdef _WIN32
// Strip ConPTY host-sync escape sequences that should NEVER leak onto the outer
// Windows Terminal: ?9001h/l (win32-input-mode), ?1004h/l (focus events), and
// when not in alt-screen, ConPTY's boilerplate initial full-screen clear ESC[2J
// which would otherwise wipe Ark's pinned chrome bars.
// Translate Windows ConPTY non-alt-screen output into stream-relative lines so
// ConPTY's virtual-screen cursor positioning (\x1b[H, \x1b[1;1H, \x1b[row;colH,
// \x1b[row d) NEVER jumps onto Ark's pinned Row 1 (top bar) or Row N (bottom bar),
// AND so VtModel sees genuine \r\n line breaks for every line in scrollback.
static std::string normalizeWinConptyStream(const char* data, size_t len, bool inAlt,
                                            int& conptyRow, int& conptyCol, bool& pendingWrap,
                                            int maxRows, int cols,
                                            bool& sawFirstText, std::string& carry) {
    std::string raw;
    if (!carry.empty()) { raw.swap(carry); }
    raw.append(data, len);
    auto eraseAll = [&](const char* seq) {
        size_t slen = std::strlen(seq);
        size_t pos = 0;
        while ((pos = raw.find(seq, pos)) != std::string::npos) raw.erase(pos, slen);
    };
    eraseAll("\x1b[?9001h");
    eraseAll("\x1b[?9001l");
    eraseAll("\x1b[?1004h");
    eraseAll("\x1b[?1004l");
    if (inAlt) return raw;

    if (cols < 1) cols = 80;
    std::string out;
    out.reserve(raw.size() + 64);
    for (size_t i = 0; i < raw.size(); ) {
        if (raw[i] == '\x1b') {
            if (i + 1 >= raw.size()) { carry.assign(raw, i, raw.size() - i); break; }
            char nx = raw[i + 1];
            if (nx == '[') {
                size_t j = i + 2;
                while (j < raw.size() && ((unsigned char)raw[j] < 0x40 || (unsigned char)raw[j] > 0x7E)) j++;
                if (j >= raw.size()) {
                    // Partial CSI split across ReadFile chunks: hold for next chunk.
                    carry.assign(raw, i, raw.size() - i);
                    break;
                }
                char fin = raw[j];
                std::string params = raw.substr(i + 2, j - (i + 2));
                if (fin == 'J' && (params == "2" || params == "3")) {
                    // Drop ConPTY full-screen clears so pinned bars & prior scroll stay intact
                    i = j + 1;
                    continue;
                }
                if (fin == 'H' || fin == 'f') {
                    int row = 1, col = 1;
                    if (!params.empty()) {
                        size_t sc = params.find(';');
                        if (sc == std::string::npos) {
                            row = std::max(1, std::atoi(params.c_str()));
                        } else {
                            if (sc > 0) row = std::max(1, std::atoi(params.substr(0, sc).c_str()));
                            if (sc + 1 < params.size()) col = std::max(1, std::atoi(params.substr(sc + 1).c_str()));
                        }
                    }
                    if (!sawFirstText && row == 1) {
                        // ConPTY initial startup home ESC[H / ESC[1;1H -> stay at prompt line
                        conptyRow = 1;
                        conptyCol = col;
                        pendingWrap = false;
                        if (col > 1) out += "\x1b[" + std::to_string(col) + "G";
                        else out += '\r';
                    } else if (row > conptyRow) {
                        int nlCount = std::min(row - conptyRow, std::max(1, maxRows));
                        for (int k = 0; k < nlCount; k++) out += "\r\n";
                        if (col > 1) out += "\x1b[" + std::to_string(col) + "G";
                        conptyRow = row;
                        conptyCol = col;
                        pendingWrap = false;
                    } else if (row == conptyRow) {
                        if (col > 1) out += "\x1b[" + std::to_string(col) + "G";
                        else out += '\r';
                        conptyCol = col;
                        pendingWrap = false;
                    } else {
                        int up = conptyRow - row;
                        if (up <= 4) {
                            // Local progress-bar rewrite (e.g. cargo/npm status line)
                            out += "\x1b[" + std::to_string(up) + "A";
                            conptyRow = row;
                            conptyCol = col;
                            pendingWrap = false;
                            if (col > 1) out += "\x1b[" + std::to_string(col) + "G";
                            else out += '\r';
                        } else {
                            // ConPTY resynced back toward top of its virtual viewport during
                            // long scrolling output (e.g. cargo compiling hundreds of crates).
                            // Flush the current logical line with \r\n AND update conptyRow
                            // so subsequent rows emit \r\n and feed VtModel instead of
                            // collapsing every line onto a single overwritten row!
                            if (sawFirstText) out += "\r\n";
                            conptyRow = row;
                            conptyCol = col;
                            pendingWrap = false;
                            if (col > 1) out += "\x1b[" + std::to_string(col) + "G";
                        }
                    }
                    i = j + 1;
                    continue;
                }
                if (fin == 'd') {
                    int row = params.empty() ? 1 : std::max(1, std::atoi(params.c_str()));
                    if (row > conptyRow) {
                        int nlCount = std::min(row - conptyRow, std::max(1, maxRows));
                        for (int k = 0; k < nlCount; k++) out += "\r\n";
                        conptyRow = row;
                    } else if (row < conptyRow) {
                        int up = conptyRow - row;
                        if (up <= 4) {
                            out += "\x1b[" + std::to_string(up) + "A";
                        } else if (sawFirstText) {
                            out += "\r\n";
                        }
                        conptyRow = row;
                    }
                    i = j + 1;
                    continue;
                }
                if (fin == 'S') {
                    int cnt = params.empty() ? 1 : std::max(1, std::min(maxRows, std::atoi(params.c_str())));
                    for (int k = 0; k < cnt; k++) out += "\r\n";
                    conptyCol = 1;
                    i = j + 1;
                    continue;
                }
                if (fin == 'C') {
                    int step = params.empty() ? 1 : std::max(1, std::atoi(params.c_str()));
                    conptyCol = std::min(cols, conptyCol + step);
                    pendingWrap = false;
                } else if (fin == 'D') {
                    int step = params.empty() ? 1 : std::max(1, std::atoi(params.c_str()));
                    conptyCol = std::max(1, conptyCol - step);
                    pendingWrap = false;
                } else if (fin == 'G') {
                    int cpos = params.empty() ? 1 : std::max(1, std::atoi(params.c_str()));
                    conptyCol = std::min(cols, cpos);
                    pendingWrap = false;
                }
                out.append(raw, i, j - i + 1);
                i = j + 1;
                continue;
            }
            if (nx == ']' || nx == 'P' || nx == 'X' || nx == '^' || nx == '_') {
                size_t j = i + 2;
                bool closed = false;
                while (j < raw.size()) {
                    if (raw[j] == '\x07') { j++; closed = true; break; }
                    if (raw[j] == '\x1b' && j + 1 < raw.size() && raw[j + 1] == '\\') { j += 2; closed = true; break; }
                    j++;
                }
                if (!closed) {
                    if (raw.size() - i < 4096) { carry.assign(raw, i, raw.size() - i); break; }
                }
                out.append(raw, i, j - i);
                i = j;
                continue;
            }
            out.append(raw, i, 2);
            i += 2;
            continue;
        }
        unsigned char ch = (unsigned char)raw[i++];
        if (ch == '\n') {
            if (conptyRow < maxRows) conptyRow++;
            conptyCol = 1;
            pendingWrap = false;
        } else if (ch == '\r') {
            conptyCol = 1;
            pendingWrap = false;
        } else if (ch == '\b') {
            if (conptyCol > 1) conptyCol--;
            pendingWrap = false;
        } else if (ch >= 0x20 && !(ch >= 0x80 && ch <= 0xBF)) {
            sawFirstText = true;
            if (pendingWrap) {
                conptyCol = 1;
                if (conptyRow < maxRows) conptyRow++;
                pendingWrap = false;
            }
            if (conptyCol >= cols) {
                pendingWrap = true;
            } else {
                conptyCol++;
            }
        }
        out += (char)ch;
    }
    return out;
}

int runForeground(const std::vector<std::string>& argv, JobTable& /*jobs*/) {
    if (!enabled() || !g_ring || argv.empty()) return -1;
    if (!measure()) return -1;
    // Open the child ConPTY at the FULL terminal dimensions (not g_height = rows-2):
    // line-oriented output is already constrained to g_top..g_bottom by the outer
    // DECSTBM + clampScrollRegion(), while ANY TUI (even unlisted or wrapped in a
    // .bat/.cmd/script) immediately sees 100% of the terminal height on frame 1!
    int fullRows = g_height, fullCols = g_cols;
    if (!platform::terminalSize(fullRows, fullCols) || fullRows <= 0) {
        fullRows = g_height; fullCols = g_cols;
    }
    platform::Pty* pty = platform::ptyOpen(argv, fullRows, fullCols);
    if (!pty) return -1;

    void* savedRaw = platform::enterRawMode();
    (void)!write(STDOUT_FILENO, kMouseDisableSeq, kMouseDisableLen);
    g_captureActive.store(true, std::memory_order_relaxed);

    scrollback::VtModel vt(g_cols);
    bool alt = false;
    bool childMouse = false;
    int status = 0;
    char buf[8192];
    std::string escCarry;
    int lastR = fullRows, lastC = fullCols;
    int baseCtrlC = platform::ctrlCCount();
    int ctrlCPresses = 0;
    auto firstCtrlCTime = std::chrono::steady_clock::now();
    bool killedByCtrlC = false;
    int conptyRow = 1;
    int conptyCol = 1;
    bool pendingWrap = false;
    bool sawFirstText = false;
    std::string winEscCarry;

    auto processChunk = [&](const char* data, size_t len) {
        if (chunkEnablesMouse(data, len)) childMouse = true;
        // Detect alt-screen / full-screen TUI transitions on the raw chunk first.
        std::string raw(data, len);
        bool enteringAlt = !alt && (raw.find("\x1b[?1049h") != std::string::npos ||
                                    raw.find("\x1b[?1047h") != std::string::npos ||
                                    raw.find("\x1b[?47h") != std::string::npos);
        bool enteringFull = false;
        if (!alt && !enteringAlt && len >= 6) {
            bool hasClear = raw.find("\x1b[2J") != std::string::npos ||
                            raw.find("\x1b[H\x1b[J") != std::string::npos ||
                            raw.find("\x1b[1;1H\x1b[J") != std::string::npos;
            bool hasMouse = raw.find("\x1b[?1000h") != std::string::npos ||
                            raw.find("\x1b[?1002h") != std::string::npos ||
                            raw.find("\x1b[?1003h") != std::string::npos;
            enteringFull = hasClear && hasMouse;
        }
        if (enteringAlt || enteringFull) {
            alt = true;
            if (enteringAlt) g_leftAltScreen = true;
            escCarry.clear();
            int fullR = lastR, fullC = lastC;
            platform::terminalSize(fullR, fullC);
            std::string handoff = kMouseDisableSeq;
            if (fullR > 1) {
                if (enteringAlt) {
                    handoff += "\0337\x1b[1;" + std::to_string(fullR) + "r\x1b[r"
                               "\x1b[1;1H\x1b[2K\x1b[" + std::to_string(fullR) + ";1H\x1b[2K\0338";
                } else {
                    handoff += "\x1b[1;" + std::to_string(fullR) + "r\x1b[r"
                               "\x1b[1;1H\x1b[2K\x1b[" + std::to_string(fullR) + ";1H\x1b[2K\x1b[1;1H";
                }
            } else {
                handoff += enteringAlt ? "\0337\x1b[r\0338" : "\x1b[r";
            }
            (void)!write(STDOUT_FILENO, handoff.data(), handoff.size());
            if (fullR > 0 && fullC > 0 && (fullR != lastR || fullC != lastC)) {
                lastR = fullR; lastC = fullC;
                platform::ptyResize(pty, fullR, fullC);
            }
        }
        std::string clean = normalizeWinConptyStream(data, len, alt, conptyRow, conptyCol, pendingWrap, lastR, lastC, sawFirstText, winEscCarry);
        scrollback::VtEvent ev = vt.feed(clean.data(), clean.size());
        if (alt) {
            if (!clean.empty()) (void)!write(STDOUT_FILENO, clean.data(), clean.size());
        } else {
            std::string outChunk = clampScrollRegion(clean.data(), clean.size(), escCarry, g_top, g_bottom);
            if (!outChunk.empty()) (void)!write(STDOUT_FILENO, outChunk.data(), outChunk.size());
            for (auto& l : vt.takeCompleted()) g_ring->push(l);
        }
        if (ev == scrollback::VtEvent::LeaveAltScreen && alt) {
            alt = false;
            conptyRow = 1;
            conptyCol = 1;
            pendingWrap = false;
            sawFirstText = false;
            winEscCarry.clear();
            std::string re = "\0337\x1b[" + std::to_string(g_top) + ";" +
                             std::to_string(g_bottom) + "r\0338";
            (void)!write(STDOUT_FILENO, re.data(), re.size());
        }
    };

    for (;;) {
        int curR = 0, curC = 0;
        if (platform::terminalSize(curR, curC) && (curR != lastR || curC != lastC)) {
            lastR = curR; lastC = curC;
            measure();
            if (g_ring) g_ring->setViewport(g_cols, g_height);
            platform::ptyResize(pty, curR, curC);
            if (!alt) {
                std::string re = "\0337\x1b[" + std::to_string(g_top) + ";" +
                                 std::to_string(g_bottom) + "r\0338";
                (void)!write(STDOUT_FILENO, re.data(), re.size());
            }
        }

        if (platform::ptyPollReadable(pty, 20)) {
            long n = platform::ptyRead(pty, buf, sizeof(buf));
            if (n > 0) {
                processChunk(buf, (size_t)n);
                continue;
            }
            if (n <= 0) break;
        }

        std::string winInBuf;
        while (arkinput::available(0)) {
            char ch = 0;
            if (arkinput::readRawTimed(ch, 0) == 1) {
                if (ch == 0x03) {
                    if (ctrlCPresses == 0) firstCtrlCTime = std::chrono::steady_clock::now();
                    ctrlCPresses++;
                    platform::ptyWrite(pty, &ch, 1);
                    if (!alt && ctrlCPresses >= 2) {
                        platform::ptyTerminate(pty, 130);
                        status = 130;
                        killedByCtrlC = true;
                        break;
                    }
                } else {
                    winInBuf += ch;
                }
            } else {
                break;
            }
        }
        if (!winInBuf.empty() && !killedByCtrlC) {
            if (!alt && !childMouse) {
                std::string filtered = stripStraySgrMouse(winInBuf.data(), winInBuf.size());
                if (!filtered.empty()) platform::ptyWrite(pty, filtered.data(), filtered.size());
            } else {
                platform::ptyWrite(pty, winInBuf.data(), winInBuf.size());
            }
        }
        if (killedByCtrlC) break;
        if (platform::ctrlCCount() != baseCtrlC) {
            baseCtrlC = platform::ctrlCCount();
            if (ctrlCPresses == 0) firstCtrlCTime = std::chrono::steady_clock::now();
            ctrlCPresses++;
            char etx = 0x03;
            platform::ptyWrite(pty, &etx, 1);
            if (!alt && ctrlCPresses >= 2) {
                platform::ptyTerminate(pty, 130);
                status = 130;
                killedByCtrlC = true;
                break;
            }
        }
        // Give non-TUI children a brief 350ms grace window after the first Ctrl-C
        // to exit cleanly on CTRL_C_EVENT; force-kill the process tree if they hang.
        if (!alt && ctrlCPresses >= 1) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - firstCtrlCTime).count();
            if (elapsed >= 350) {
                platform::ptyTerminate(pty, 130);
                status = 130;
                killedByCtrlC = true;
                break;
            }
        }

        if (platform::ptyTryWait(pty, status)) {
            while (platform::ptyPollReadable(pty, 10)) {
                long n = platform::ptyRead(pty, buf, sizeof(buf));
                if (n <= 0) break;
                processChunk(buf, (size_t)n);
            }
            break;
        }
    }

    if (!alt && !winEscCarry.empty()) (void)!write(STDOUT_FILENO, winEscCarry.data(), winEscCarry.size());
    if (!alt && !escCarry.empty()) (void)!write(STDOUT_FILENO, escCarry.data(), escCarry.size());
    std::string tail = vt.partial();
    if (!alt && !tail.empty()) {
        g_ring->push(scrollback::LogicalLine{tail});
        if (killedByCtrlC || ctrlCPresses > 0) (void)!write(STDOUT_FILENO, "\r\n", 2);
    } else if (!alt && killedByCtrlC) {
        g_ring->push(scrollback::LogicalLine{"^C"});
        (void)!write(STDOUT_FILENO, "^C\r\n", 4);
    }
    if (!alt) g_liveUncaptured = false;
    platform::leaveRawMode(savedRaw);
    platform::restoreTerminal();
    g_captureActive.store(false, std::memory_order_relaxed);

    if (!killedByCtrlC) platform::ptyWait(pty, status);
    else status = 130;
    platform::ptyClose(pty);
    return status;
}

int runForegroundBody(const std::function<int()>& /*body*/, const std::string& /*cmdline*/, JobTable& /*jobs*/) {
    return -1; // Windows falls through to direct runPipeline (no fork)
}

bool isSuspendedJob(int /*jobId*/) { return false; }

int resume(JobTable& /*jobs*/, int /*jobId*/) { return -1; }
#else
// Shared core of runForeground / runForegroundBody: fork a session-leader child
// that owns a fresh PTY (slave as its stdio), run `child` inside it, and relay
// the master into the ring. `child` must never return -- it execs or _exits.
static int spawnCaptured(const std::function<void()>& child, const std::string& cmdline, JobTable& jobs) {
    if (!enabled() || !g_ring) return -1;
    if (!measure()) return -1;

    int master, slave;
    // Open the child PTY at the FULL terminal height (not g_height = rows-2):
    // line-oriented output stays constrained to g_top..g_bottom via DECSTBM +
    // clampScrollRegion(), while any unlisted/wrapped TUI gets 100% full height
    // on frame 1 without waiting for a post-hoc SIGWINCH resize!
    int fullR = g_height, fullC = g_cols;
    if (!platform::terminalSize(fullR, fullC) || fullR <= 0) { fullR = g_height; fullC = g_cols; }
    struct winsize ws{}; ws.ws_row = (unsigned short)fullR; ws.ws_col = (unsigned short)fullC;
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
        signal(SIGTTIN, SIG_DFL); signal(SIGTTOU, SIG_DFL); signal(SIGCHLD, SIG_DFL);
        // Unblock SIGCHLD inherited from BlockSigchld so child tools (make, dotnet,
        // nested shells, subprocess waiters) receive SIGCHLD normally.
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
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
    BlockSigchld sigchldGuard;
    if (Job* j = jobs.find(jobId)) j->state = Job::State::Running;
    kill(-mj->pid, SIGCONT);
    return relay(mj->pid, mj->master, jobs, jobId, "");
}
#endif

} // namespace scrollback
