#include "chrome.h"
#include "hooks.h"
#include "input.h"
#include "platform.h"
#include "scrollback_session.h"
#include "version.h"
#include "win_compat.h"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/utsname.h> // uname() -- POSIX, used by the banner on every platform
#include <unistd.h>
#endif

// Platform layer: hardware-stats and system-info gathering are inherently
// OS-specific. macOS uses Mach + sysctl; Linux reads /proc + sysinfo;
// Windows uses Win32 GetSystemTimes, GlobalMemoryStatusEx, and Registry.
#if defined(__APPLE__)
#include <mach/host_info.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/vm_statistics.h>
#include <sys/sysctl.h>
#include <IOKit/IOKitLib.h>            // GPU utilization via IOAccelerator (no root)
#include <CoreFoundation/CoreFoundation.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// GPU danger threshold (utilization %). At/above WARN the bar's GPU segment goes
// yellow; at/above DANGER it goes red and the prompt arrow turns into ⚡.
static constexpr double GPU_WARN = 70.0;
static constexpr double GPU_DANGER = 90.0;
static double g_lastGpuPercent = -1.0;   // set by getHwStats(), read by chromeGpuDanger()

static ChromeBarRenderer g_topBarRenderer;
static ChromeBarRenderer g_bottomBarRenderer;
static ChromeBannerRenderer g_bannerRenderer;
static std::function<void()> g_repaintCallback;

void chromeSetTopBarRenderer(ChromeBarRenderer fn) { g_topBarRenderer = std::move(fn); }
void chromeSetBottomBarRenderer(ChromeBarRenderer fn) { g_bottomBarRenderer = std::move(fn); }
void chromeSetBannerRenderer(ChromeBannerRenderer fn) { g_bannerRenderer = std::move(fn); }
void chromeSetRepaintCallback(std::function<void()> fn) { g_repaintCallback = std::move(fn); }
void chromeTriggerRepaint() { if (g_repaintCallback) g_repaintCallback(); }

bool chromeGpuDanger() { return g_lastGpuPercent >= GPU_DANGER; }

#if defined(__APPLE__)
// Read GPU "Device Utilization %" from the IOAccelerator IORegistry entry --
// same source as `powerstat`, no root, no subprocess. Returns -1 if unavailable.
static double sampleGpuPercent() {
    io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!acc) return -1.0;
    double pct = -1.0;
    CFMutableDictionaryRef props = nullptr;
    if (IORegistryEntryCreateCFProperties(acc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
        CFDictionaryRef ps = (CFDictionaryRef)CFDictionaryGetValue(props, CFSTR("PerformanceStatistics"));
        if (ps) {
            CFNumberRef n = (CFNumberRef)CFDictionaryGetValue(ps, CFSTR("Device Utilization %"));
            long long v = -1;
            if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberLongLongType, &v);
            if (v >= 0) pct = (double)v;
        }
        CFRelease(props);
    }
    IOObjectRelease(acc);
    return pct;
}
#endif

// Read a whole (small, /proc-style) file into a string. "" on failure.
[[maybe_unused]] static std::string readWholeFile(const char* path) {
    std::ifstream in(path);
    if (!in) return "";
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Host-wide CPU utilization since the last call, as a delta between two
// cumulative-since-boot samples (so it needs two points in time -- hence the
// function-static previous sample; the first call reports 0). macOS reads Mach
// tick counters; Linux reads /proc/stat's aggregate "cpu" line.
static double sampleCpuPercent() {
#if defined(__APPLE__)
    static host_cpu_load_info_data_t prev{};
    static bool havePrev = false;
    host_cpu_load_info_data_t cur;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&cur, &count) != KERN_SUCCESS)
        return 0.0;
    double pct = 0.0;
    if (havePrev) {
        uint64_t userD = cur.cpu_ticks[CPU_STATE_USER] - prev.cpu_ticks[CPU_STATE_USER];
        uint64_t sysD = cur.cpu_ticks[CPU_STATE_SYSTEM] - prev.cpu_ticks[CPU_STATE_SYSTEM];
        uint64_t niceD = cur.cpu_ticks[CPU_STATE_NICE] - prev.cpu_ticks[CPU_STATE_NICE];
        uint64_t idleD = cur.cpu_ticks[CPU_STATE_IDLE] - prev.cpu_ticks[CPU_STATE_IDLE];
        uint64_t totalD = userD + sysD + niceD + idleD;
        if (totalD > 0) pct = 100.0 * (double)(userD + sysD + niceD) / (double)totalD;
    }
    prev = cur;
    havePrev = true;
    return pct;
#elif defined(__linux__)
    // /proc/stat: "cpu  user nice system idle iowait irq softirq steal ...".
    static uint64_t prevIdle = 0, prevTotal = 0;
    static bool havePrev = false;
    std::string stat = readWholeFile("/proc/stat");
    if (stat.compare(0, 4, "cpu ") != 0 && stat.compare(0, 3, "cpu") != 0) return 0.0;
    std::istringstream is(stat.substr(0, stat.find('\n')));
    std::string label; is >> label;
    uint64_t v[8] = {0}, total = 0;
    int nread = 0;
    for (int i = 0; i < 8 && (is >> v[i]); i++) nread = i + 1;
    for (int i = 0; i < nread; i++) total += v[i];
    uint64_t idle = (nread > 3) ? v[3] + (nread > 4 ? v[4] : 0) : 0; // idle + iowait
    double pct = 0.0;
    if (havePrev && total > prevTotal) {
        uint64_t dTotal = total - prevTotal, dIdle = idle - prevIdle;
        pct = 100.0 * (double)(dTotal - dIdle) / (double)dTotal;
    }
    prevIdle = idle; prevTotal = total; havePrev = true;
    return pct;
#elif defined(_WIN32)
    static uint64_t prevIdle = 0, prevKernel = 0, prevUser = 0;
    static bool havePrev = false;
    FILETIME ftIdle{}, ftKernel{}, ftUser{};
    if (!GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) return 0.0;
    auto toU64 = [](const FILETIME& ft) -> uint64_t {
        return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    };
    uint64_t idle = toU64(ftIdle), kern = toU64(ftKernel), user = toU64(ftUser);
    double pct = 0.0;
    if (havePrev) {
        uint64_t dIdle = idle - prevIdle;
        uint64_t dKern = kern - prevKernel;
        uint64_t dUser = user - prevUser;
        uint64_t dTotal = dKern + dUser; // Win32 kernel time includes idle time
        if (dTotal > 0 && dTotal >= dIdle)
            pct = 100.0 * (double)(dTotal - dIdle) / (double)dTotal;
    }
    prevIdle = idle; prevKernel = kern; prevUser = user; havePrev = true;
    return pct;
#else
    return 0.0;
#endif
}

HwStats getHwStats() {
    HwStats hw;

#ifndef _WIN32
    double loadavg[3] = {0.0, 0.0, 0.0};
    if (getloadavg(loadavg, 3) != -1) hw.load1 = loadavg[0]; // POSIX on both
#endif

    hw.cpuPercent = sampleCpuPercent();

#if defined(__APPLE__)
    uint64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0) == 0)
        hw.memTotalGB = (double)memsize / (1024.0 * 1024.0 * 1024.0);

    vm_statistics64_data_t vmstat;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vmstat, &count) == KERN_SUCCESS) {
        uint64_t usedPages = vmstat.active_count + vmstat.wire_count + vmstat.compressor_page_count;
        double pageSize = (double)getpagesize();
        hw.memUsedGB = (usedPages * pageSize) / (1024.0 * 1024.0 * 1024.0);
    }
#elif defined(__linux__)
    // /proc/meminfo gives MemTotal + MemAvailable (kB); used = total - avail,
    // which matches what `free -h` reports as "used+buffers/cache pressure".
    std::string mi = readWholeFile("/proc/meminfo");
    auto kb = [&](const char* key) -> double {
        size_t p = mi.find(key);
        if (p == std::string::npos) return 0;
        return strtod(mi.c_str() + p + strlen(key), nullptr); // value is in kB
    };
    double totalKb = kb("MemTotal:"), availKb = kb("MemAvailable:");
    hw.memTotalGB = totalKb / (1024.0 * 1024.0);
    hw.memUsedGB = (totalKb - availKb) / (1024.0 * 1024.0);
#elif defined(_WIN32)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
        hw.memTotalGB = (double)ms.ullTotalPhys / kGiB;
        hw.memUsedGB  = (double)(ms.ullTotalPhys - ms.ullAvailPhys) / kGiB;
    }
#endif

#if defined(__APPLE__)
    hw.gpuPercent = sampleGpuPercent();
#endif
    g_lastGpuPercent = hw.gpuPercent;
    return hw;
}

// Cache for findGitBranch(). This walk does a blocking stat() at EVERY level from
// cwd up to "/", and it runs from the idle ticker -- i.e. roughly once a second,
// forever, while you just sit at the prompt doing nothing. On a healthy local disk
// that's free; on a network mount or a removable volume it is a steady stream of
// filesystem calls at a device that may not be able to answer, and if the volume
// wedges the stat() blocks in uninterruptible I/O and takes the whole shell down
// with it (observed: cwd on an external volume that got unplugged).
//
// The branch can only change as the result of a COMMAND, so idle repaints have no
// reason to look at the disk at all. Cache the answer and let exec invalidate it.
// (A checkout performed in ANOTHER window won't be picked up until the next
// command here -- an acceptable trade for making the idle path do zero I/O.)
static std::string gitBranchCache;
static std::string gitBranchCacheCwd;
static bool       gitBranchCacheValid = false;

void invalidateGitBranchCache() { gitBranchCacheValid = false; }

std::string findGitBranch(const std::string& cwd) {
    if (gitBranchCacheValid && gitBranchCacheCwd == cwd) return gitBranchCache;

    std::string result;
    std::string dir = cwd;
    for (;;) {
        std::string gitDir = dir + "/.git";
        struct stat st;
        if (stat(gitDir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            std::ifstream headFile(gitDir + "/HEAD");
            std::string headLine;
            if (headFile.is_open() && std::getline(headFile, headLine)) {
                const std::string prefix = "ref: refs/heads/";
                if (headLine.rfind(prefix, 0) == 0) result = headLine.substr(prefix.size());
                else result = headLine.size() >= 7 ? headLine.substr(0, 7) : headLine; // detached HEAD
            }
            break;
        }
        if (dir == "/" || dir.empty()) break;
#ifdef _WIN32
        if (dir.size() <= 3 && dir.size() >= 2 && dir[1] == ':') break;
#endif
        auto slash = dir.find_last_of("/\\");
        if (slash == std::string::npos) break;
        if (slash == 0) dir = "/";
#ifdef _WIN32
        else if (slash == 2 && dir[1] == ':') dir = dir.substr(0, 3);
#endif
        else dir = dir.substr(0, slash);
    }

    gitBranchCache = result;
    gitBranchCacheCwd = cwd;
    gitBranchCacheValid = true;
    return result;
}

static bool getTerminalSize(int& rows, int& cols) {
    return platform::terminalSize(rows, cols);
}

// Top-bar mode (ARK_CHROME_TOP):
//   "pinned" (DEFAULT) fixes the cwd+branch bar at row 1 (top-left, always
//     visible). Trades away native scrollback -- a scroll region that doesn't
//     start at row 1 can't feed the terminal's scrollback buffer.
//   "inline" prints the bar as a per-prompt header that scrolls with output, so
//     scrollback keeps working (main.cpp prints it; see topBar()).
//   "off" hides the top bar entirely (scrollback works; bottom bar only).
static bool chromeTopPinned() {
    const char* t = getenv("ARK_CHROME_TOP");
    if (!t) return true;                              // default: pinned
    std::string s = t;
    return s != "inline" && s != "off";              // anything unrecognized -> pinned
}
// The first scrollable row = the top margin of the scroll region. It's row 2
// only when a pinned top bar occupies row 1; otherwise row 1 is normal content.
static int chromeHomeRow() { return chromeTopPinned() ? 2 : 1; }

// Plain-chrome mode (ARK_PLAIN_CHROME=1): keep the pinned bars, but render them
// as flat one-color text -- no rounded LazyVim pills, no per-segment truecolor.
// The bars stay in the same rows; only their look changes (and the prompt goes
// plain, see buildPrompt). Chrome must be on for this to matter.
static bool plainChrome() {
    const char* p = getenv("ARK_PLAIN_CHROME");
    return p && std::string(p) == "1";
}

// $HOME abbreviated to ~ in `path` (for the plain bars/prompt).
static std::string tildeAbbrev(const std::string& path) {
    const char* h = getenv("HOME");
    if (h && *h) {
        std::string hs(h);
#ifdef _WIN32
        auto normWin = [](std::string s) {
            for (char& ch : s) {
                if (ch == '\\') ch = '/';
                else ch = (char)std::tolower((unsigned char)ch);
            }
            while (s.size() > 3 && s.back() == '/') s.pop_back();
            return s;
        };
        std::string np = normWin(path);
        std::string nh = normWin(hs);
        if (!nh.empty() && np.compare(0, nh.size(), nh) == 0 &&
            (np.size() == nh.size() || np[nh.size()] == '/'))
            return "~" + path.substr(nh.size());
#else
        if (path.compare(0, hs.size(), hs) == 0 && (path.size() == hs.size() || path[hs.size()] == '/'))
            return "~" + path.substr(hs.size());
#endif
    }
    return path;
}

// Opt-in diagnostic log (ARK_SCROLLBACK_DEBUG=<path>): append one line per event
// so an inconsistent, environment-specific bug can be traced from a real session
// instead of guessed at. No-op unless the env var is set. A monotonic counter
// stands in for a timestamp (Date/clock isn't needed to order events).
void arkScrollDebug(const char* fmt, ...) {
    const char* path = getenv("ARK_SCROLLBACK_DEBUG");
    if (!path || !*path) return;
    static int seq = 0;
    FILE* f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "[%04d] ", seq++);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static bool g_chromeRegionActive = false;

static void setScrollRegionForSize(int rows, int /*cols*/) {
    if (rows <= 2) return;
    arkScrollDebug("setScrollRegion  top=%d bottom=%d (rows=%d)", chromeHomeRow(), rows - 1, rows);
    printf("\x1b[%d;%dr", chromeHomeRow(), rows - 1);
    fflush(stdout);
    g_chromeRegionActive = true;
}

void setScrollRegion() {
    int rows, cols;
    if (!getTerminalSize(rows, cols) || rows <= 2) return;
    setScrollRegionForSize(rows, cols);
}

void disableMouseReporting() {
    // Same isatty() reasoning as releaseScrollRegionForChild(): never write
    // escape bytes into a pipe (command substitution captures them).
    if (!isatty(STDOUT_FILENO)) return;
    // All five tracking modes, oldest to newest -- a child could have enabled
    // any combination and we don't know which, so clear the lot. Disabling a
    // mode that was never on is a no-op on every terminal.
    //   1000 click  1002 drag  1003 any-motion  1006 SGR  1015 urxvt
    //   1004 focus events  9001 Windows Terminal win32-input-mode
    fputs("\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l\x1b[?1015l\x1b[?1004l\x1b[?9001l", stdout);
    fflush(stdout);
}

void releaseScrollRegionForChild() {
    // ONLY ever write to a real terminal. The caller checks tcgetpgrp() == our
    // pgid, but that answers "do we own the tty", NOT "is our stdout the tty".
    // Inside a command substitution `x=$(cmd)` the subshell keeps the shell's
    // pgid while stdout is a PIPE, so these escape bytes went straight into the
    // captured value: x became "\x1b7\x1b[r\x1b8hi", and `[ "$(uname)" = Darwin ]`
    // silently stopped matching. Same for `cmd > file` in a script. isatty() is
    // the question that actually needed asking.
    if (!isatty(STDOUT_FILENO)) return;
    // When chrome painted no bars (or full-custom mode is active) there's no
    // region to drop -- never emit DECSTBM \033[r unless we actually set one.
    const char* fc = getenv("ARK_FULL_CUSTOM");
    bool fullCustom = fc && (std::string(fc) == "1" || std::string(fc) == "true" || std::string(fc) == "on");
    if (fullCustom || !g_chromeRegionActive) return;
    if (const char* c = getenv("ARK_CHROME"); c && std::string(c) == "0") return;
    // Dropping the region un-pins the bottom bar (it's on the last row, which
    // the region used to protect). If we leave it there, the child's scrolling
    // output shoves it UP into the scrollback -- and every reassert repaints a
    // fresh one, so the history fills with ghost copies of the bar (the "it's
    // duplicating itself / that's not an overlay" bug). So ERASE the bar row as
    // part of releasing: the child gets a clean full screen, nothing scrolls
    // into history, and reassertChrome repaints exactly one bar afterwards.
    //   \0337  save cursor (DECSC)   -- octal \033 == ESC, kept as \0NN so the
    //   \033[r reset region (full)      trailing 7/8/H digits aren't swallowed
    //   \033[<rows>;1H \033[2K erase the (now-unpinned) bottom bar row
    //   \0338  restore cursor (DECRC) to where the prompt left off
    arkScrollDebug("releaseScrollRegionForChild  -> region DROPPED to full screen (bars unpinned)");
    g_chromeRegionActive = false;
    int rows, cols;
    if (getTerminalSize(rows, cols) && rows > 1) {
        if (chromeTopPinned())
            printf("\x1b[?2026h\0337\033[1;%dr\033[r\033[1;1H\033[2K\033[%d;1H\033[2K\0338\x1b[?2026l", rows, rows);
        else
            printf("\x1b[?2026h\0337\033[1;%dr\033[r\033[%d;1H\033[2K\0338\x1b[?2026l", rows, rows);
    } else {
        printf("\0337\033[r\0338");
    }
    fflush(stdout);
}

static std::string formatSession(double seconds) {
    int total = (int)seconds;
    int h = total / 3600, m = (total % 3600) / 60, s = total % 60;
    char buf[32];
    if (h > 0) snprintf(buf, sizeof(buf), "%dh%02dm", h, m);
    else if (m > 0) snprintf(buf, sizeof(buf), "%dm%02ds", m, s);
    else snprintf(buf, sizeof(buf), "%ds", s);
    return buf;
}

namespace {

// "Dark neon sign" palette, per feedback: less pink (purple's gone
// entirely), rounded edges, blue/green/black/red kept dark rather than
// blindingly bright. All chips now share ONE near-black fill (TokyoNight's
// own bg_dark, #16161e -- a real, slightly-lighter-than-editor-bg tone
// TokyoNight itself defines for status-line-style UI chrome, not a made-up
// value) -- the "black" -- with each chip's icon+text glowing in a distinct
// accent color instead of the chip itself being a bright color block. Blue,
// green and red are the EXACT hexes already established elsewhere in this
// codebase (blue matches highlight.cpp's Command color; green/red match
// main.cpp's prompt success/fail arrow) rather than a new arbitrary "neon"
// palette, so the whole shell still reads as one consistent theme.
constexpr const char* BG_CHIP = "\x1b[48;2;22;22;30m";  // TokyoNight bg_dark (#16161e)
constexpr const char* FG_CHIP = "\x1b[38;2;22;22;30m";  // same color, as foreground -- used to
                                                         // draw the rounded caps below
constexpr const char* FG_BLUE = "\x1b[38;2;122;162;247m";
constexpr const char* FG_GREEN = "\x1b[38;2;158;206;106m";
constexpr const char* FG_RED = "\x1b[38;2;247;118;142m";
constexpr const char* FG_INFO = "\x1b[38;2;192;202;245m"; // TokyoNight normal fg -- neutral
                                                           // text for the user/session chip,
                                                           // which doesn't need to "glow"
constexpr const char* RESET = "\x1b[0m";
constexpr const char* BG_DEFAULT = "\x1b[49m";

// FontAwesome-classic + Powerline codepoints -- the most universally-patched
// Nerd Font ranges (present even in minimal patched fonts), to minimize the
// risk of a missing glyph rendering as a tofu box.
constexpr const char* ICON_FOLDER = "\xef\x81\xbb"; // nf-fa-folder, CLOSED (U+F07B)
constexpr const char* ICON_BRANCH = "\xef\x84\xa6"; // nf-fa-code_fork, git-branch stand-in (U+F126)
constexpr const char* ICON_CLOCK = "\xef\x80\x97";  // nf-fa-clock_o (U+F017)
constexpr const char* ICON_USER = "\xef\x80\x87";   // nf-fa-user (U+F007)
constexpr const char* ICON_CPU = "\xef\x83\xa7";    // nf-fa-bolt (U+F0E7)
constexpr const char* ICON_SSH = "\xef\x88\xb3";    // nf-fa-server (U+F233) -- remote/SSH session
constexpr const char* FG_PURPLE = "\x1b[38;2;157;107;255m"; // Vape accent #9D6BFF
constexpr const char* ICON_GEAR = "\xef\x80\x93";   // nf-fa-gear (U+F013) -- running bg job
constexpr const char* ICON_PAUSE = "\xef\x81\x8c";  // nf-fa-pause (U+F04C) -- stopped job
// Rounded powerline dividers (as opposed to the hard-triangle E0B0/E0B2 used
// in the first pass) -- these render as a solid semicircle bump, giving each
// chip a pill/capsule shape instead of a sharp-cornered block.
constexpr const char* ROUND_LEFT_CAP = "\xee\x82\xb6";  // U+E0B6, opens a pill: "("
constexpr const char* ROUND_RIGHT_CAP = "\xee\x82\xb4"; // U+E0B4, closes a pill: ")"

// A rounded "pill": a BG_CHIP-filled capsule with a distinct fg accent color
// for its icon+text, opened/closed with the rounded caps above (drawn with
// fg=BG_CHIP's own color against the surrounding default background, which
// is what actually produces the rounded-bump shape). `visibleWidth` (the
// on-screen column count of `text`) is tracked separately from the ansi
// string's byte length, since `text` mixes 3-byte UTF-8 icon glyphs (1
// display column each) with ASCII and ANSI color codes (0 display columns).
struct Chip {
    std::string ansi;
    int width; // includes both rounded caps + the padding spaces inside them
};

// Decode one UTF-8 codepoint starting at s[i], advancing i.
uint32_t decodeUtf8(const std::string& s, size_t& i) {
    unsigned char b0 = (unsigned char)s[i++];
    if (b0 < 0x80) return b0;
    if ((b0 & 0xE0) == 0xC0 && i < s.size()) {
        uint32_t cp = (uint32_t)(b0 & 0x1F) << 6;
        cp |= (uint32_t)((unsigned char)s[i++] & 0x3F);
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && i + 1 < s.size()) {
        uint32_t cp = (uint32_t)(b0 & 0x0F) << 12;
        cp |= (uint32_t)((unsigned char)s[i++] & 0x3F) << 6;
        cp |= (uint32_t)((unsigned char)s[i++] & 0x3F);
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && i + 2 < s.size()) {
        uint32_t cp = (uint32_t)(b0 & 0x07) << 18;
        cp |= (uint32_t)((unsigned char)s[i++] & 0x3F) << 12;
        cp |= (uint32_t)((unsigned char)s[i++] & 0x3F) << 6;
        cp |= (uint32_t)((unsigned char)s[i++] & 0x3F);
        return cp;
    }
    return 0xFFFD;
}

int codepointCols(uint32_t cp) {
    if (cp == 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    // Combining marks, variation selectors, zero-width joiners.
    if ((cp >= 0x0300 && cp <= 0x036F) ||
        (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) ||
        (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xFE20 && cp <= 0xFE2F))
        return 0;
    // East Asian Wide / Fullwidth + common emoji (including ⚡ U+26A1).
    if (cp == 0x26A1 ||
        (cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2329 && cp <= 0x232A) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

// Truncate plain UTF-8 text on the RIGHT to at most maxCols display columns,
// appending "…" (1 col) when truncated.
std::string truncRightCols(const std::string& s, int maxCols) {
    if (maxCols <= 0) return "";
    if (chromeDisplayWidth(s) <= maxCols) return s;
    if (maxCols == 1) return "\xe2\x80\xa6"; // …
    int budget = maxCols - 1;
    std::string out;
    int used = 0;
    for (size_t i = 0; i < s.size(); ) {
        size_t start = i;
        uint32_t cp = decodeUtf8(s, i);
        int w = codepointCols(cp);
        if (used + w > budget) break;
        out.append(s, start, i - start);
        used += w;
    }
    out += "\xe2\x80\xa6";
    return out;
}

// Truncate plain UTF-8 text on the LEFT (keeping the tail, ideal for paths) to
// at most maxCols display columns, prefixing "…" (1 col) when truncated.
std::string truncLeftCols(const std::string& s, int maxCols) {
    if (maxCols <= 0) return "";
    if (chromeDisplayWidth(s) <= maxCols) return s;
    if (maxCols == 1) return "\xe2\x80\xa6";
    struct Span { size_t pos, len; int w; };
    std::vector<Span> spans;
    for (size_t i = 0; i < s.size(); ) {
        size_t start = i;
        uint32_t cp = decodeUtf8(s, i);
        spans.push_back({start, i - start, codepointCols(cp)});
    }
    int budget = maxCols - 1;
    int used = 0;
    size_t firstKeep = spans.size();
    for (size_t k = spans.size(); k > 0; k--) {
        if (used + spans[k - 1].w > budget) break;
        used += spans[k - 1].w;
        firstKeep = k - 1;
    }
    std::string out = "\xe2\x80\xa6";
    for (size_t k = firstKeep; k < spans.size(); k++)
        out.append(s, spans[k].pos, spans[k].len);
    return out;
}

Chip makePill(const char* accentFg, const std::string& text, int visibleWidth) {
    std::string s;
    s += BG_DEFAULT;
    s += FG_CHIP;
    s += ROUND_LEFT_CAP; // opening rounded cap, against the surrounding default bg
    s += BG_CHIP;
    s += accentFg;
    s += " " + text + " ";
    s += BG_DEFAULT;
    s += FG_CHIP;
    s += ROUND_RIGHT_CAP; // closing rounded cap
    s += RESET;
    return {s, visibleWidth + 4}; // +2 padding spaces, +2 rounded caps
}

} // namespace

int chromeDisplayWidth(const std::string& s) {
    int w = 0;
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x1b) {
            i++;
            if (i < s.size() && s[i] == '[') {
                i++;
                while (i < s.size() && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7E)) i++;
                if (i < s.size()) i++;
            } else if (i < s.size() && (s[i] == ']' || s[i] == 'P' || s[i] == 'X' || s[i] == '^' || s[i] == '_')) {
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
        uint32_t cp = decodeUtf8(s, i);
        w += codepointCols(cp);
    }
    return w;
}

// Job-count source, installed by main() so chrome can render the top-right
// jobs widget without depending on jobs.h. Fills running/stopped by reference.
static std::function<void(int&, int&)> g_jobCounter;
void chromeSetJobCounter(std::function<void(int&, int&)> fn) { g_jobCounter = std::move(fn); }

// Right-aligned top-bar jobs widget: "⚙ N  ⏸ M". Always shown (even at zero) so
// there's a persistent handle -- Ctrl+Shift+J opens the panel from here.
static Chip jobPill() {
    if (!g_jobCounter) return {"", 0};
    int running = 0, stopped = 0;
    g_jobCounter(running, stopped);
    // Gear + running count always; pause + stopped count only when nonzero.
    std::string rn = std::to_string(running);
    std::string text = std::string(ICON_GEAR) + " " + rn;
    int vis = 1 + 1 + (int)rn.size();
    if (stopped > 0) {
        std::string sn = std::to_string(stopped);
        text += "  " + std::string(ICON_PAUSE) + " " + sn;
        vis += 2 + 1 + 1 + (int)sn.size();
    }
    return makePill(FG_PURPLE, text, vis);
}

// Paint the jobs widget flush-right on row 1 using exact 1-based column
// positioning so its closing rounded cap lands on column `cols` with zero gap.
static void paintJobPill(int cols, const Chip& jobs) {
    if (jobs.width > 0 && jobs.width <= cols)
        printf("\x1b[1;%dH%s", cols - jobs.width + 1, jobs.ansi.c_str());
}

// True when ark is running inside an SSH session: sshd exports SSH_CONNECTION /
// SSH_TTY / SSH_CLIENT into the login environment. When ark is the shell you
// land in over SSH, everything it shows (user@host, cwd, CPU/mem, clock) is
// ALREADY the remote machine's -- it reads the box it runs on. This just lets
// the chrome flag the session as remote so it's obvious at a glance. The SSH
// client's IP (for the banner) is the first field of SSH_CONNECTION.
static bool inSshSession() {
    return getenv("SSH_CONNECTION") || getenv("SSH_TTY") || getenv("SSH_CLIENT");
}
static std::string sshClientIp() {
    const char* c = getenv("SSH_CONNECTION"); // "<clientip> <cport> <serverip> <sport>"
    if (!c) return "";
    std::string s = c;
    size_t sp = s.find(' ');
    return sp == std::string::npos ? s : s.substr(0, sp);
}

std::string chromeTopBarForWidth(const std::string& cwd, const std::string& gitBranch,
                                 int cols, int reservedRight) {
    if (cols < 1) cols = 80;
    int budget = cols - (reservedRight > 0 ? reservedRight : 0);
    if (budget < 1) return "";

    if (plainChrome()) {
        std::string plain = " " + tildeAbbrev(cwd);
        if (!gitBranch.empty()) plain += "  " + gitBranch;
        plain = truncRightCols(plain, budget);
        return std::string(FG_INFO) + plain + RESET;
    }

    constexpr int pillOverhead = 1 + 1 + 4; // icon + space + 2 inner spaces + 2 rounded caps
    if (budget <= pillOverhead) {
        return std::string(FG_BLUE) + truncLeftCols(tildeAbbrev(cwd), budget) + RESET;
    }

    // Reserve space for the git branch pill when both fit cleanly; shorten cwd
    // smoothly (tilde first, then left-ellipsis) instead of letting cwd push
    // the branch pill off or collide with the top-right jobs widget.
    std::string branchText = gitBranch;
    int branchVis = chromeDisplayWidth(branchText);
    bool showBranch = !branchText.empty();
    int branchFullW = showBranch ? (branchVis + pillOverhead) : 0;

    std::string dirText = cwd;
    int dirVis = chromeDisplayWidth(dirText);
    if (dirVis + pillOverhead + branchFullW > budget) {
        std::string abbrev = tildeAbbrev(cwd);
        if (chromeDisplayWidth(abbrev) < dirVis) {
            dirText = abbrev;
            dirVis = chromeDisplayWidth(dirText);
        }
    }

    if (showBranch) {
        constexpr int kMinDirChars = 8;
        if (budget - branchFullW >= pillOverhead + kMinDirChars) {
            int maxDirCols = budget - branchFullW - pillOverhead;
            if (dirVis > maxDirCols) {
                dirText = truncLeftCols(dirText, maxDirCols);
                dirVis = chromeDisplayWidth(dirText);
            }
        } else if (budget - (pillOverhead + kMinDirChars) >= pillOverhead + 4) {
            // Very narrow: keep both dir and truncated branch.
            int maxBranchCols = budget - (pillOverhead + kMinDirChars) - pillOverhead;
            branchText = truncRightCols(branchText, maxBranchCols);
            branchVis = chromeDisplayWidth(branchText);
            branchFullW = branchVis + pillOverhead;
            int maxDirCols = budget - branchFullW - pillOverhead;
            if (dirVis > maxDirCols) {
                dirText = truncLeftCols(dirText, maxDirCols);
                dirVis = chromeDisplayWidth(dirText);
            }
        } else {
            showBranch = false;
            branchFullW = 0;
        }
    }

    if (dirVis + pillOverhead > budget) {
        int room = budget - pillOverhead;
        dirText = truncLeftCols(dirText, room);
        dirVis = chromeDisplayWidth(dirText);
    }

    Chip dirPill = makePill(FG_BLUE, std::string(ICON_FOLDER) + " " + dirText, 1 + 1 + dirVis);
    std::string line = dirPill.ansi;
    int width = dirPill.width;
    if (showBranch && width + branchFullW <= budget) {
        Chip branchPill = makePill(FG_GREEN, std::string(ICON_BRANCH) + " " + branchText,
                                    1 + 1 + branchVis);
        line += branchPill.ansi;
        width += branchPill.width;
    }
    for (const auto& cp : arkchrome::pillsForSlot("top")) {
        int vis = chromeDisplayWidth(cp.text);
        if (width + vis + 4 <= budget) {
            Chip c = makePill(cp.colorAnsi.c_str(), cp.text, vis);
            line += c.ansi;
            width += c.width;
        }
    }
    return line;
}

std::string topBar(const std::string& cwd, const std::string& gitBranch) {
    int rows, cols;
    if (!getTerminalSize(rows, cols)) cols = 80;
    return chromeTopBarForWidth(cwd, gitBranch, cols, 0);
}

ChromeBarLayout chromeBottomBarLayout(const std::string& userHost, const std::string& sessionStr,
                                      const HwStats& hw, bool ssh, int cols) {
    ChromeBarLayout lay;
    if (cols < 1) return lay;

    auto makeLeftFull = [&](const std::string& uh, bool withSession) -> Chip {
        int uhW = chromeDisplayWidth(uh);
        if (withSession && !sessionStr.empty()) {
            int sesW = chromeDisplayWidth(sessionStr);
            std::string txt = std::string(ssh ? ICON_SSH : ICON_USER) + " " + uh +
                              "  " + ICON_CLOCK + " " + sessionStr;
            return makePill(ssh ? FG_GREEN : FG_INFO, txt, 1 + 1 + uhW + 2 + 1 + 1 + sesW);
        }
        std::string txt = std::string(ssh ? ICON_SSH : ICON_USER) + " " + uh;
        return makePill(ssh ? FG_GREEN : FG_INFO, txt, 1 + 1 + uhW);
    };

    char cpubuf[16], membuf[48];
    snprintf(cpubuf, sizeof(cpubuf), "%3.0f%%", hw.cpuPercent);
    snprintf(membuf, sizeof(membuf), "  mem %.1f/%.1fG", hw.memUsedGB, hw.memTotalGB);
    std::string gpuPlain, gpuColored;
    if (hw.gpuPercent >= 0) {
        char g[24]; snprintf(g, sizeof g, "gpu %.0f%%", hw.gpuPercent);
        if (hw.gpuPercent >= GPU_DANGER) {
            std::string body = std::string("\xe2\x9a\xa1 WARNING ") + g; // ⚡ WARNING gpu N%
            gpuColored = std::string("  ") + "\x1b[1;38;2;255;70;70m" + body + "\x1b[22m" + FG_RED;
            gpuPlain = std::string("  ") + "XX" + body.substr(3);
        } else {
            const char* col = hw.gpuPercent >= GPU_WARN ? "\x1b[38;2;224;175;104m" : FG_GREEN;
            gpuPlain = std::string("  ") + g;
            gpuColored = std::string("  ") + col + g + FG_RED;
        }
    }
    const char* rightAccent = (hw.gpuPercent >= GPU_DANGER) ? "\x1b[38;2;255;70;70m" : FG_RED;
    std::string rightTextFull = std::string(FG_BLUE) + ICON_CPU + FG_RED + " " + cpubuf + gpuColored + membuf;
    int rightVisFull = 1 + 1 + (int)std::strlen(cpubuf) + (int)gpuPlain.size() + (int)std::strlen(membuf);
    Chip rightPillFull = makePill(rightAccent, rightTextFull, rightVisFull);

    // Compact fallback right pill (CPU only) for very narrow windows so stats
    // stay visible instead of vanishing into a huge empty gap.
    std::string rightTextCompact = std::string(FG_BLUE) + ICON_CPU + FG_RED + " " + cpubuf;
    Chip rightPillCompact = makePill(rightAccent, rightTextCompact, 1 + 1 + (int)std::strlen(cpubuf));

    Chip leftPill = makeLeftFull(userHost, /*withSession=*/true);
    Chip rightPill = rightPillFull;

    // Smooth responsive scaling ladder: keep BOTH left & right flush-aligned
    // across all window sizes instead of snapping the entire right pill away.
    if (leftPill.width + 1 + rightPill.width > cols) {
        // Step 1: drop session timer from left pill.
        Chip noSes = makeLeftFull(userHost, false);
        if (noSes.width + 1 + rightPill.width <= cols) {
            leftPill = noSes;
        } else {
            // Step 2: try shortening user@host to user (or truncating user@host)
            // while keeping full right stats.
            std::string shortUh = userHost;
            size_t at = userHost.find('@');
            if (at != std::string::npos && at > 0) shortUh = userHost.substr(0, at);
            int availLeft = cols - rightPill.width - 1 - 6; // 6 = icon + space + 2 pad + 2 caps
            if (availLeft >= 4) {
                std::string fitUh = chromeDisplayWidth(shortUh) <= availLeft
                                        ? shortUh
                                        : truncRightCols(userHost, availLeft);
                leftPill = makeLeftFull(fitUh, false);
            } else if (cols >= rightPillCompact.width + 1 + 6 + 4) {
                // Step 3: compact right pill (CPU%) + compact left pill.
                rightPill = rightPillCompact;
                int availL2 = cols - rightPill.width - 1 - 6;
                std::string fitUh = chromeDisplayWidth(shortUh) <= availL2
                                        ? shortUh
                                        : truncRightCols(userHost, availL2);
                leftPill = makeLeftFull(fitUh, false);
            }
        }
    }

    std::string leftAnsi = leftPill.ansi;
    int leftTotalW = leftPill.width;
    if (leftTotalW + 1 + rightPill.width <= cols) {
        for (const auto& cp : arkchrome::pillsForSlot("bottom-left")) {
            int vis = chromeDisplayWidth(cp.text);
            if (leftTotalW + vis + 4 + 1 + rightPill.width <= cols) {
                Chip c = makePill(cp.colorAnsi.c_str(), cp.text, vis);
                leftAnsi += c.ansi;
                leftTotalW += c.width;
            }
        }
    }
    std::string rightAnsi;
    int rightTotalW = rightPill.width;
    if (leftTotalW + 1 + rightTotalW <= cols) {
        for (const auto& cp : arkchrome::pillsForSlot("bottom-right")) {
            int vis = chromeDisplayWidth(cp.text);
            if (leftTotalW + 1 + rightTotalW + vis + 4 <= cols) {
                Chip c = makePill(cp.colorAnsi.c_str(), cp.text, vis);
                rightAnsi += c.ansi;
                rightTotalW += c.width;
            }
        }
    }
    rightAnsi += rightPill.ansi;

    if (leftTotalW + 1 + rightTotalW <= cols) {
        lay.leftAnsi = std::move(leftAnsi);
        lay.leftWidth = leftTotalW;
        lay.rightAnsi = std::move(rightAnsi);
        lay.rightWidth = rightTotalW;
        lay.rightCol = cols - rightTotalW + 1;
    } else if (leftTotalW <= cols) {
        lay.leftAnsi = std::move(leftAnsi);
        lay.leftWidth = leftTotalW;
    } else if (rightPill.width <= cols) {
        lay.rightAnsi = rightPill.ansi;
        lay.rightWidth = rightPill.width;
        lay.rightCol = cols - rightPill.width + 1;
    } else {
        std::string shortText = truncRightCols(" " + userHost, cols);
        lay.leftAnsi = std::string(FG_INFO) + shortText + RESET;
        lay.leftWidth = chromeDisplayWidth(shortText);
    }
    return lay;
}

static void paintChromeForSize(int rows, int cols, const std::string& cwd,
                               const std::string& gitBranch, double sessionSeconds,
                               const HwStats& hw) {
    if (rows <= 2 || cols <= 0) return;

    char host[256] = {0};
    gethostname(host, sizeof(host) - 1);
    const char* user = getenv("USER");
    std::string userHost = std::string(user ? user : "user") + "@" + host;
    std::string sessionStr = formatSession(sessionSeconds);

    // Disable auto-wrap (DECAWM, ?7l) for the duration of bar painting so
    // writing up to exact column `cols` on row 1 and row `rows` NEVER triggers
    // pending-wrap scrolling on any terminal (macOS/Linux/Windows ConPTY) and
    // leaves ZERO gap at the right edge across every window width.
    fputs("\x1b[?7l", stdout);

    int runJobs = 0, stopJobs = 0;
    if (g_jobCounter) g_jobCounter(runJobs, stopJobs);
    bool ssh = inSshSession();

    std::string customTop;
    if (chromeTopPinned() && g_topBarRenderer) {
        customTop = g_topBarRenderer(cols, rows, cwd, gitBranch, runJobs, stopJobs, hw, sessionSeconds, ssh);
    }
    std::string customBot;
    if (g_bottomBarRenderer) {
        customBot = g_bottomBarRenderer(cols, rows, cwd, gitBranch, runJobs, stopJobs, hw, sessionSeconds, ssh);
    }

    if (plainChrome()) {
        char hb[80];
        snprintf(hb, sizeof(hb), "cpu %.0f%%  mem %.1f/%.1fG", hw.cpuPercent, hw.memUsedGB, hw.memTotalGB);
        std::string plainBot = truncRightCols(" " + userHost + "  " + sessionStr + "  " + hb, cols);
        std::string line = std::string(FG_INFO) + plainBot + RESET;
        if (chromeTopPinned()) {
            if (!customTop.empty()) {
                printf("\x1b[1;1H\x1b[2K%s\x1b[0m", customTop.c_str());
            } else {
                Chip jobs = jobPill();
                int resR = (jobs.width > 0 && jobs.width + 2 <= cols) ? (jobs.width + 1) : 0;
                printf("\x1b[1;1H\x1b[2K%s", chromeTopBarForWidth(cwd, gitBranch, cols, resR).c_str());
                if (resR > 0 || (jobs.width > 0 && jobs.width <= cols)) paintJobPill(cols, jobs);
            }
        }
        if (!customBot.empty()) {
            printf("\x1b[%d;1H\x1b[2K%s\x1b[0m", rows, customBot.c_str());
        } else {
            printf("\x1b[%d;1H\x1b[2K%s", rows, line.c_str());
        }
        fputs("\x1b[?7h", stdout);
        fflush(stdout);
        return;
    }

    if (chromeTopPinned()) {
        if (!customTop.empty()) {
            printf("\x1b[1;1H\x1b[2K%s\x1b[0m", customTop.c_str());
        } else {
            Chip jobs = jobPill();
            int resR = (jobs.width > 0 && jobs.width + 2 <= cols) ? (jobs.width + 1) : 0;
            std::string topLeft = chromeTopBarForWidth(cwd, gitBranch, cols, resR);
            printf("\x1b[1;1H\x1b[2K%s", topLeft.c_str());
            if (resR > 0) paintJobPill(cols, jobs);
        }
    }

    // Paint the bottom bar with absolute cursor positioning for the right-hand
    // stats pill so left-side glyph rendering can never shift the right edge
    // or create a 1-column gap at any window size.
    printf("\x1b[%d;1H\x1b[2K", rows);
    if (!customBot.empty()) {
        fputs(customBot.c_str(), stdout);
        fputs("\x1b[0m", stdout);
    } else {
        ChromeBarLayout bot = chromeBottomBarLayout(userHost, sessionStr, hw, ssh, cols);
        if (!bot.leftAnsi.empty()) fputs(bot.leftAnsi.c_str(), stdout);
        if (!bot.rightAnsi.empty() && bot.rightCol >= 1)
            printf("\x1b[%d;%dH%s", rows, bot.rightCol, bot.rightAnsi.c_str());
    }

    fputs("\x1b[?7h", stdout);
    fflush(stdout);
}

void paintChrome(const std::string& cwd, const std::string& gitBranch,
                  double sessionSeconds, const HwStats& hw) {
    int rows, cols;
    if (!getTerminalSize(rows, cols) || rows <= 2) return;
    paintChromeForSize(rows, cols, cwd, gitBranch, sessionSeconds, hw);
}

// ── Startup banner ("the zsh thing" + the ⚡ logo) ───────────────────────────
// A one-shot neofetch-style system panel printed once, right before the first
// prompt: an ASCII lightning bolt on the left (ark's mark) and everything we
// can cheaply learn about the machine on the right. All facts come from
// sysctl (no subprocess -- same latency discipline as getHwStats), so it adds
// no fork cost to startup. ARK_BANNER=0 turns it off from the config.
namespace {
#if defined(__APPLE__)
std::string sysctlStr(const char* name) {
    size_t len = 0;
    if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return "";
    std::string buf(len, '\0');
    if (sysctlbyname(name, buf.data(), &len, nullptr, 0) != 0) return "";
    while (!buf.empty() && buf.back() == '\0') buf.pop_back();
    return buf;
}
#endif

// Trim trailing whitespace/newlines (for /sys and /proc one-liners).
[[maybe_unused]] std::string rtrim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    return s;
}
#if defined(__linux__)
// Pull a value out of an /etc/os-release style KEY="value" / KEY=value line.
std::string osReleaseField(const std::string& text, const char* key) {
    size_t p = text.find(key);
    if (p == std::string::npos) return "";
    p += strlen(key);
    std::string v;
    for (; p < text.size() && text[p] != '\n'; p++) { if (text[p] == '"') continue; v += text[p]; }
    return v;
}
#endif

#ifdef _WIN32
std::string regReadStr(HKEY root, const char* subkey, const char* valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) return "";
    char buf[256] = {0};
    DWORD type = 0, sz = sizeof(buf) - 1;
    std::string out;
    if (RegQueryValueExA(hKey, valueName, nullptr, &type, (LPBYTE)buf, &sz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        out = rtrim(std::string(buf));
    }
    RegCloseKey(hKey);
    return out;
}

DWORD regReadDword(HKEY root, const char* subkey, const char* valueName, DWORD fallback = 0) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExA(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) return fallback;
    DWORD val = fallback, type = 0, sz = sizeof(val);
    if (RegQueryValueExA(hKey, valueName, nullptr, &type, (LPBYTE)&val, &sz) != ERROR_SUCCESS || type != REG_DWORD) {
        val = fallback;
    }
    RegCloseKey(hKey);
    return val;
}
#endif

// ── Banner system-info (per-platform; each returns display text, "" unknown) ─
std::string biOsName() {           // "macOS 26.3.1" / "Ubuntu 22.04.3 LTS" / "Windows 11 Pro 24H2"
#if defined(__APPLE__)
    return "macOS " + sysctlStr("kern.osproductversion");
#elif defined(__linux__)
    std::string os = readWholeFile("/etc/os-release");
    std::string pretty = osReleaseField(os, "PRETTY_NAME=");
    if (!pretty.empty()) return pretty;
    std::string n = osReleaseField(os, "NAME="), v = osReleaseField(os, "VERSION_ID=");
    return n.empty() ? "Linux" : n + (v.empty() ? "" : " " + v);
#elif defined(_WIN32)
    const char* kCV = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::string prod = regReadStr(HKEY_LOCAL_MACHINE, kCV, "ProductName");
    std::string disp = regReadStr(HKEY_LOCAL_MACHINE, kCV, "DisplayVersion");
    std::string bld  = regReadStr(HKEY_LOCAL_MACHINE, kCV, "CurrentBuildNumber");
    int buildNum = bld.empty() ? 0 : std::atoi(bld.c_str());
    if (buildNum >= 22000) {
        size_t pos = prod.find("Windows 10");
        if (pos != std::string::npos) prod.replace(pos, 10, "Windows 11");
    }
    if (prod.empty()) prod = (buildNum >= 22000) ? "Windows 11" : "Windows";
    if (!disp.empty()) prod += " " + disp;
    return prod;
#else
    return "";
#endif
}
std::string biKernel() {           // "Darwin 27.0.0" / "Linux 6.5.0" / "Windows NT 10.0.26300"
#ifdef _WIN32
    const char* kCV = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    DWORD maj = regReadDword(HKEY_LOCAL_MACHINE, kCV, "CurrentMajorVersionNumber", 10);
    DWORD min = regReadDword(HKEY_LOCAL_MACHINE, kCV, "CurrentMinorVersionNumber", 0);
    std::string bld = regReadStr(HKEY_LOCAL_MACHINE, kCV, "CurrentBuildNumber");
    std::string k = "Windows NT " + std::to_string(maj) + "." + std::to_string(min);
    if (!bld.empty()) k += "." + bld;
    return k;
#else
    struct utsname u;
    if (uname(&u) == 0) return std::string(u.sysname) + " " + u.release;
    return "";
#endif
}
std::string biModel() {
#if defined(__APPLE__)
    return sysctlStr("hw.model");
#elif defined(__linux__)
    std::string m = rtrim(readWholeFile("/sys/devices/virtual/dmi/id/product_name"));
    if (!m.empty()) return m;
    struct utsname u; return uname(&u) == 0 ? u.machine : "";
#elif defined(_WIN32)
    std::string m = regReadStr(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", "SystemProductName");
    if (!m.empty() && m != "System Product Name") return m;
    const char* arch = getenv("PROCESSOR_ARCHITECTURE");
    return arch ? arch : "x86_64";
#else
    return "";
#endif
}
std::string biCpu() {
#if defined(__APPLE__)
    std::string c = sysctlStr("machdep.cpu.brand_string");
    return c.empty() ? sysctlStr("hw.targettype") : c;
#elif defined(__linux__)
    std::string ci = readWholeFile("/proc/cpuinfo");
    size_t p = ci.find("model name");
    if (p == std::string::npos) p = ci.find("Model");           // ARM boards
    if (p == std::string::npos) return "";
    size_t colon = ci.find(':', p), nl = ci.find('\n', p);
    if (colon == std::string::npos || nl == std::string::npos || colon > nl) return "";
    return rtrim(ci.substr(colon + 1, nl - colon - 1)).erase(0, ci[colon + 1] == ' ' ? 1 : 0);
#elif defined(_WIN32)
    return regReadStr(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString");
#else
    return "";
#endif
}
long biCores() {
#ifdef _WIN32
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return (long)si.dwNumberOfProcessors;
#else
    return sysconf(_SC_NPROCESSORS_ONLN);
#endif
}

std::string formatUptime() {
    long up = -1;
#if defined(__APPLE__)
    struct timeval bt {};
    size_t len = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &len, nullptr, 0) == 0 && bt.tv_sec != 0)
        up = (long)(time(nullptr) - bt.tv_sec);
#elif defined(__linux__)
    std::string u = readWholeFile("/proc/uptime");     // "<seconds>.<frac> <idle>"
    if (!u.empty()) up = (long)strtod(u.c_str(), nullptr);
#elif defined(_WIN32)
    up = (long)(GetTickCount64() / 1000ULL);
#endif
    if (up < 0) return "";
    int d = up / 86400, h = (up % 86400) / 3600, m = (up % 3600) / 60;
    char buf[48];
    if (d > 0) snprintf(buf, sizeof(buf), "%dd %dh %dm", d, h, m);
    else if (h > 0) snprintf(buf, sizeof(buf), "%dh %dm", h, m);
    else snprintf(buf, sizeof(buf), "%dm", m);
    return buf;
}
} // namespace

// Resolve the banner accent color (ARK_BANNER_ACCENT): a named color or a raw
// 6-digit hex ("7aa2f7"). Falls back to ark's signature blue.
static std::string bannerAccent() {
    std::string a = getenv("ARK_BANNER_ACCENT") ? getenv("ARK_BANNER_ACCENT") : "";
    auto esc = [](int r, int g, int b) {
        char buf[32]; snprintf(buf, sizeof(buf), "\x1b[38;2;%d;%d;%dm", r, g, b); return std::string(buf);
    };
    if (a == "blue" || a.empty()) return esc(122, 162, 247);
    if (a == "green")  return esc(158, 206, 106);
    if (a == "red")    return esc(247, 118, 142);
    if (a == "purple") return esc(187, 154, 247);
    if (a == "pink")   return esc(255, 92, 205);
    if (a == "cyan")   return esc(125, 207, 255);
    if (a == "yellow") return esc(224, 175, 104);
    if (a == "orange") return esc(255, 158, 100);
    // Raw hex "rrggbb".
    if (a.size() == 6 && a.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
        int r = (int)strtol(a.substr(0, 2).c_str(), nullptr, 16);
        int g = (int)strtol(a.substr(2, 2).c_str(), nullptr, 16);
        int b = (int)strtol(a.substr(4, 2).c_str(), nullptr, 16);
        return esc(r, g, b);
    }
    return esc(122, 162, 247);
}

void printStartupBanner() {
    if (const char* b = getenv("ARK_BANNER"); b && std::string(b) == "0") return;

    if (g_bannerRenderer) {
        int r = 24, c = 80;
        getTerminalSize(r, c);
        if (g_bannerRenderer(c, r)) {
            fflush(stdout);
            return;
        }
    }

    char host[256] = {0};
    gethostname(host, sizeof(host) - 1);
    const char* user = getenv("USER");
    std::string userHost = std::string(user ? user : "user") + "@" + host;

    std::string osName = biOsName();   // full "macOS 26.3.1" / "Ubuntu 22.04"
    std::string kernel = biKernel();    // "Darwin 27.0.0" / "Linux 6.5.0"
    std::string model = biModel();
    std::string cpu = biCpu();
    long cores = biCores();
    HwStats hw = getHwStats();
    std::string up = formatUptime();

    char cpuLine[128];
    if (cores > 0) snprintf(cpuLine, sizeof(cpuLine), "%s (%ld)", cpu.c_str(), cores);
    else snprintf(cpuLine, sizeof(cpuLine), "%s", cpu.c_str());
    char memLine[96];
    snprintf(memLine, sizeof(memLine), "%.1f / %.1f GiB", hw.memUsedGB, hw.memTotalGB);

    std::string A = bannerAccent();               // logo accent (configurable)
    const char* G = FG_GREEN;
    const char* I = FG_INFO;
    const char* D = "\x1b[38;2;86;95;137m";       // comment gray (labels / subtitle)
    const char* R = RESET;

    // ── Logo (ARK_BANNER_LOGO = bolt | ark | none, default "bolt") ───────────
    // The default is a clean lightning bolt (ark's mark). "ark" is the block
    // wordmark (kept as an option), "none" shows no art.
    std::string logo = getenv("ARK_BANNER_LOGO") ? getenv("ARK_BANNER_LOGO") : "bolt";
    std::vector<std::string> art;
    if (logo == "ark") {
        // Block letters with ROUNDED corners (╭╮╰╯) -- legible and soft, the
        // LazyVim-dashboard look.
        art = {
            " █████╮ ██████╮ ██╮  ██╮",
            "██╭──██╮██╭──██╮██║ ██╭╯",
            "███████║██████╭╯█████╭╯ ",
            "██╭──██║██╭──██╮██╭─██╮ ",
            "██║  ██║██║  ██║██║  ██╮",
            "╰─╯  ╰─╯╰─╯  ╰─╯╰─╯  ╰─╯",
        };
    } else if (logo == "bolt") {
        // A bold, upright lightning bolt: top stroke slants down to the flash
        // bar, then a second stroke offset right slants down to the point. Wide
        // enough to read as a bolt, not a thin leaning stick.
        art = {
            "      ███",
            "     ███",
            "    ███",
            "   ████████",
            "       ███",
            "      ███",
            "     ███",
            "    ██",
        };
    } // "none" -> no art

    // No tagline by default; set ARK_BANNER_SUBTITLE to add one under the logo.
    std::string subtitle = getenv("ARK_BANNER_SUBTITLE") ? getenv("ARK_BANNER_SUBTITLE") : "";

    auto emitBannerLine = [](const std::string& line) {
        printf("%s\r\n", line.c_str());
        if (scrollback::enabled()) scrollback::record(line);
    };

    emitBannerLine("");
    for (const auto& line : art)
        emitBannerLine("  " + A + line + R);
    if (!subtitle.empty())
        emitBannerLine(std::string("  ") + D + subtitle + R);
    if (!art.empty() || !subtitle.empty()) emitBannerLine("");

    // ── Info fields (ARK_BANNER_INFO = comma list; default = all, in order) ──
    // Field keys: user, os, kernel, shell, host, cpu, mem, uptime.
    struct Field { const char* key; std::string label; std::string value; };
    std::vector<Field> all = {
        {"user",   "",       userHost},
        // Only non-empty in an SSH session, so it appears exactly when remote.
        {"ssh",    "SSH",    inSshSession() ? "remote session from " + sshClientIp() : ""},
        {"os",     "OS",     osName},
        {"kernel", "Kernel", kernel},
        {"shell",  "Shell",  "ark " ARK_VERSION},
        {"host",   "Host",   model},
        {"cpu",    "CPU",    cpuLine},
        {"mem",    "Mem",    memLine},
        {"uptime", "Uptime", up},
    };
    // Default omits "user" -- the bottom bar already shows user@host, so it'd be
    // redundant here. (ARK_BANNER_INFO can still ask for it explicitly.)
    std::string want = getenv("ARK_BANNER_INFO") ? getenv("ARK_BANNER_INFO")
                                                 : "ssh,os,kernel,shell,host,cpu,mem,uptime";
    auto wants = [&](const char* key) {
        if (want == "all") return true;
        std::string k = key;
        size_t pos = 0;
        while (pos <= want.size()) {
            size_t comma = want.find(',', pos);
            std::string seg = comma == std::string::npos ? want.substr(pos) : want.substr(pos, comma - pos);
            // trim spaces
            size_t a = seg.find_first_not_of(' '), b = seg.find_last_not_of(' ');
            if (a != std::string::npos) seg = seg.substr(a, b - a + 1);
            if (seg == k) return true;
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return false;
    };
    for (const auto& f : all) {
        if (!wants(f.key) || f.value.empty()) continue;
        if (f.label.empty()) {
            emitBannerLine(std::string("  ") + G + f.value + R); // user@host
        } else {
            char padLabel[16];
            snprintf(padLabel, sizeof(padLabel), "%-7s", f.label.c_str());
            emitBannerLine(std::string("  ") + D + padLabel + R + " " + I + f.value + R);
        }
    }
    emitBannerLine("");
    fflush(stdout);
}

// Queries the terminal's actual cursor row via DSR (\x1b[6n), reading the
// \x1b[<row>;<col>R response synchronously from stdin (only safe to call
// while stdin is already in raw mode -- see CursorPolicy::VerifyAndCorrect's
// caller, which holds a RawMode guard for the whole reassert). Returns -1 on
// any failure (terminal doesn't support DSR, response is malformed, or
// nothing arrives within ~200ms) -- callers should treat -1 as "unknown,
// leave the cursor alone" rather than guessing.
//
// This does read real bytes off stdin, so it's not entirely free of risk: a
// keystroke the user types in the same instant could in principle interleave
// with the response. In practice this window is a handful of milliseconds
// (terminals answer DSR essentially instantly, far faster than a human can
// type a next keystroke) -- the same tradeoff tools like fzf/tmux/zsh prompt
// frameworks already make when they query cursor position this way.
bool queryCursorPos(int& outRow, int& outCol) {
    // Some terminals (notably JetBrains' JediTerm, the IDE-embedded one) answer
    // DSR slowly and unreliably, and can leak the reply back as input -- which is
    // the on-screen garbage that made ark "feel weird / laggy / like a kid made
    // it" inside IntelliJ. When compat mode is on we never query; every caller
    // already has a graceful "couldn't read the cursor" path.
    if (const char* c = getenv("ARK_NO_DSR"); c && std::string(c) == "1") return false;
    struct RawPendingFlushGuard {
        ~RawPendingFlushGuard() { arkinput::flushRawPending(); }
    } rawFlushGuard;
    printf("\x1b[6n");
    fflush(stdout);

    // 60ms cap (was 200): a terminal answers DSR in well under 5ms, so a real
    // reply always arrives; if the terminal is momentarily busy or the reply is
    // lost we wait 60ms not 200 -- this runs after EVERY command, so a 200ms
    // stall there was a per-command "the shell feels slow." Overridable via
    // ARK_DSR_MS for slow remotes.
    long dsrMs = 60;
    if (const char* m = getenv("ARK_DSR_MS")) { long v = atol(m); if (v > 0) dsrMs = v; }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(dsrMs);

    // Strictly match the reply "ESC [ <digits> ; <digits> R". Any byte that
    // doesn't fit the grammar at its position is NOT part of the reply -- it's
    // the user's own input (a keystroke, or a paste that landed mid-query) -- so
    // it's handed back to the line editor via arkinput::enqueue() IN ORDER rather
    // than eaten. This is what stops a paste from losing its leading characters
    // and stops the reply from leaking onto the command line.
    enum State { WantEsc, WantBracket, WantRow, WantCol };
    State st = WantEsc;
    std::string pending, rowStr, colStr; // `pending` = bytes tentatively in the reply
    auto flushPending = [&]() { // reclassify the tentative reply bytes as user input
        if (!pending.empty()) arkinput::enqueue(pending.data(), pending.size());
        pending.clear(); rowStr.clear(); colStr.clear(); st = WantEsc;
    };

    for (;;) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            // Timed out. If we're mid-reply (pending looks like an "ESC[..."
            // prefix), it's almost certainly a slow/late DSR reply, NOT user
            // input -- DISCARD it so it never leaks onto the line. Only a stray
            // non-prefix byte would be worth handing back, and there is none here.
            return false;
        }
        char c;
        int rv = arkinput::readRawTimed(c, (int)remaining);
        if (rv == -2) return false; // timeout: discard any partial reply (see above)
        if (rv <= 0) { flushPending(); return false; } // EOF/error

        switch (st) {
            case WantEsc:
                if (c == '\x1b') { pending = c; st = WantBracket; }
                else arkinput::enqueue(&c, 1);           // plain user byte
                break;
            case WantBracket:
                if (c == '[') { pending += c; st = WantRow; }
                else if (c == '\x1b') { flushPending(); pending = c; st = WantBracket; }
                else { flushPending(); arkinput::enqueue(&c, 1); } // ESC then non-'[': user input
                break;
            case WantRow:
                if (isdigit((unsigned char)c)) { rowStr += c; pending += c; }
                else if (c == ';' && !rowStr.empty()) { pending += c; st = WantCol; }
                else if (c == '\x1b') { flushPending(); pending = c; st = WantBracket; }
                else { flushPending(); arkinput::enqueue(&c, 1); }
                break;
            case WantCol:
                if (isdigit((unsigned char)c)) { colStr += c; pending += c; }
                else if (c == 'R' && !colStr.empty()) {
                    outRow = std::atoi(rowStr.c_str());
                    outCol = std::atoi(colStr.c_str());
                    return true;
                }
                else if (c == '\x1b') { flushPending(); pending = c; st = WantBracket; }
                else { flushPending(); arkinput::enqueue(&c, 1); }
                break;
        }
    }
}

// Set once by reassertChrome() when it handles a terminal resize; consumed
// (and cleared) by chromeConsumeResizeRepaint() / chromeConsumeResizeInPlace().
static bool g_didResizeRepaint = false;
static bool g_didResizeInPlace = false;
static bool g_forceReseedNext = false;
bool chromeConsumeResizeRepaint() {
    bool v = g_didResizeRepaint;
    g_didResizeRepaint = false;
    return v;
}
bool chromeConsumeResizeInPlace() {
    bool v = g_didResizeInPlace;
    g_didResizeInPlace = false;
    return v;
}
void chromeRequestForceReseed() { g_forceReseedNext = true; }
bool chromeConsumeForceReseed() {
    bool v = g_forceReseedNext;
    g_forceReseedNext = false;
    return v;
}
int chromeHomeRowPublic() { return chromeHomeRow(); }

void reassertChrome(const std::string& cwd, const std::string& gitBranch,
                     double sessionSeconds, const HwStats& hw, CursorPolicy policy) {
    if (chromeConsumeForceReseed()) policy = CursorPolicy::ForceReseed;
    // Config toggle: ARK_CHROME=0 (or ARK_FULL_CUSTOM=1) disables all Ark chrome.
    // Only reset DECSTBM if WE actually set a scroll region earlier, and wrap in
    // DECSC/DECRC (\0337 ... \0338) so resetting the region NEVER homes the cursor
    // to (1,1) on top of a prompt!
    const char* fc = getenv("ARK_FULL_CUSTOM");
    bool fullCustom = fc && (std::string(fc) == "1" || std::string(fc) == "true" || std::string(fc) == "on");
    const char* c = getenv("ARK_CHROME");
    if (fullCustom || (c && std::string(c) == "0")) {
        if (g_chromeRegionActive) {
            int tr = 0, tc = 0;
            if (getTerminalSize(tr, tc) && tr > 1)
                printf("\0337\x1b[1;%dr\x1b[r\0338", tr);
            else
                printf("\0337\x1b[r\0338");
            fflush(stdout);
            g_chromeRegionActive = false;
        }
        return;
    }

    // Resize handling. A terminal resize REFLOWS the screen -- the terminal
    // moves the previously-visible content (including our pinned top/bottom
    // bars) to new rows, and WHERE they land depends on scrollback state we
    // can't observe: grow-with-scrollback shifts everything down and reveals
    // history at the top (stranding an old bar mid-screen), grow-without
    // pins content to the top and adds blank rows at the bottom (stranding a
    // DIFFERENT row). No fixed-row erase can chase a ghost the terminal
    // itself relocated -- which is exactly why the earlier single-row cleanup
    // fixed one resize direction but not the other. So on ANY geometry change
    // we do the standard SIGWINCH discipline every full-screen TUI uses:
    // clear the visible screen and repaint from scratch. \x1b[2J erases only
    // the display, never the scrollback, so scroll-up history is preserved;
    // the caller (readLine, via chromeConsumeResizeRepaint()) reprints its
    // prompt line afterward since the clear wiped it.
    int rows, cols;
    bool haveSize = getTerminalSize(rows, cols) && rows > 2;
    static int lastRows = 0, lastCols = 0;
    int prevRows = lastRows;
    bool resized = haveSize && lastRows != 0 && (rows != lastRows || cols != lastCols);
    if (haveSize) { lastRows = rows; lastCols = cols; }

    if (resized) {
        if (scrollback::hasContent()) {
            // Owned scrollback holds the full session output (including startup
            // banner), so a full clear + scrollback::onResize() cleanly reflows
            // everything to the new geometry with zero ghost bars and zero lost output.
            printf("\x1b[?2026h"); // begin synchronized update (no flicker)
            printf("\x1b[r");      // drop the scroll region so 2J clears everything
            printf("\x1b[2J");     // erase the whole visible screen -- ghosts and all
            setScrollRegionForSize(rows, cols);     // re-establish the top/bottom margins
            paintChromeForSize(rows, cols, cwd, gitBranch, sessionSeconds, hw);
            printf("\x1b[%d;1H", chromeHomeRow()); // fresh cursor home
            printf("\x1b[?2026l"); // end synchronized update
            fflush(stdout);
            g_didResizeRepaint = true;
            g_didResizeInPlace = false;
            return;
        }
        // Without owned scrollback content to replay (e.g. ARK_SCROLLBACK=0 or
        // right after `clear`), NEVER wipe the whole screen blank with \x1b[2J]:
        // erase only the old bottom bar row when the window grew taller, repaint
        // top/bottom bars at the new geometry, and keep the user's cursor & screen intact.
        printf("\x1b[?2026h");
        if (policy != CursorPolicy::ForceReseed) printf("\x1b" "7");
        printf("\x1b[r");
        if (prevRows > 1 && prevRows < rows) {
            printf("\x1b[%d;1H\x1b[2K", prevRows);
        }
        setScrollRegionForSize(rows, cols);
        paintChromeForSize(rows, cols, cwd, gitBranch, sessionSeconds, hw);
        if (policy == CursorPolicy::ForceReseed) {
            printf("\x1b[%d;1H\x1b[?25h", chromeHomeRow());
        } else {
            printf("\x1b" "8");
            if (policy == CursorPolicy::VerifyAndCorrect) printf("\x1b[?25h");
        }
        printf("\x1b[?2026l");
        fflush(stdout);
        if (policy != CursorPolicy::ForceReseed) {
            int curRow = -1, curCol = -1;
            if (queryCursorPos(curRow, curCol)) {
                if (curRow >= rows) {
                    printf("\x1b[%d;1H", rows - 1);
                    fflush(stdout);
                } else if (curRow < chromeHomeRow()) {
                    printf("\x1b[%d;1H", chromeHomeRow());
                    fflush(stdout);
                }
            }
        }
        g_didResizeRepaint = false;
        g_didResizeInPlace = true;
        return;
    }

    if (!haveSize) return;

    // Real bug found live: DECSTBM (sent by setScrollRegion()) has a
    // documented side effect -- it moves the cursor to absolute row 1, col 1
    // (since origin mode/DECOM is off by default). paintChrome() used to
    // save the cursor with DECSC *after* that jump already happened, so its
    // own DECRC restore just put the cursor back on row 1 every time --
    // exactly why typing appeared to land on top of the pinned top bar.
    // Also: DECSC/DECRC only hold ONE saved position (not a stack), so
    // nesting an outer save/restore around an inner one doesn't compose --
    // the inner save silently clobbers the outer one. Fixed by saving the
    // cursor ONCE, here, before setScrollRegion() runs, and restoring once
    // after paintChrome() -- paintChrome() itself no longer touches the
    // saved-cursor slot at all.
    printf("\x1b[?2026h"); // begin synchronized update
    if (policy != CursorPolicy::ForceReseed) {
        printf("\x1b" "7"); // DECSC: save the TRUE cursor position, before
                             // DECSTBM's cursor-reset side effect
    }
    setScrollRegionForSize(rows, cols);
    paintChromeForSize(rows, cols, cwd, gitBranch, sessionSeconds, hw);
    if (policy == CursorPolicy::ForceReseed) {
        printf("\x1b[%d;1H\x1b[?25h", chromeHomeRow()); // no valid prior position to
                                                       // protect (startup); row 2 if a
                                                       // pinned top bar owns row 1
    } else {
        printf("\x1b" "8"); // DECRC: restore to the TRUE original position
        if (policy == CursorPolicy::VerifyAndCorrect) printf("\x1b[?25h");
    }
    printf("\x1b[?2026l"); // end synchronized update
    fflush(stdout);

    if (policy == CursorPolicy::VerifyAndCorrect) {
        // A second bug found live: unconditionally forcing the cursor to
        // row 2 after EVERY command (this policy's first attempt) fixed
        // `clear` but broke the common case -- a normal multi-line
        // command's output should let the next prompt continue right where
        // it left off, not get yanked back to the top every time (looked
        // like text printing upward instead of down). The DECRC above
        // already restores to wherever the command actually left the
        // cursor, which is correct for ordinary commands; only verify and
        // correct if that turns out to be genuinely invalid (`clear`-family
        // commands home the cursor to (1,1) via their own \x1b[H).
        // The one terminal round-trip in the per-command path. It only powers
        // two corrections: (a) pulling the cursor off the pinned bottom bar
        // (rare -- the row-1..N-1 scroll region already keeps normal output out
        // of row N), and (b) the fresh-line when a command's output lacks a
        // trailing newline. Both are skipped when ARK_FRESHLINE=0, which also
        // skips the query entirely -- so a slow terminal can't make every
        // command pay a DSR stall.
        if (const char* f = getenv("ARK_FRESHLINE"); f && std::string(f) == "0") return;
        int rows, cols, row = -1, col = -1;
        bool got = getTerminalSize(rows, cols) && queryCursorPos(row, col);
        if (got && row >= rows) {
            // The child ran with the scroll region RELEASED (see
            // releaseScrollRegionForChild), so a long help message is free to
            // scroll all the way into the pinned bottom bar's row. Coming back,
            // the cursor sits on (or below) that bar.
            //
            // Simply pulling the cursor up one row -- what this used to do --
            // lands it on the LAST LINE OF REAL OUTPUT, which the prompt then
            // paints over: `yt-dlp --help` ended up rendering as
            // "15:48 ❯  documentation at https://..." with that final line
            // destroyed rather than merely crowded.
            //
            // Instead, scroll the region up by one so the output survives (it
            // moves up a line) and the prompt gets a genuinely blank line to
            // land on. Position at the region's bottom row first, because LF
            // only scrolls when the cursor is AT the bottom margin.
            printf("\x1b[%d;1H\n", rows - 1);
            fflush(stdout);
        } else if (got && row < chromeHomeRow()) {
            // `clear` homed the cursor to (1,1), which is ON the pinned top bar
            // (ARK_CHROME_TOP=pinned) -> push it down to the first scrollable row.
            printf("\x1b[%d;1H", chromeHomeRow());
            fflush(stdout);
        } else if (got && col > 1) {
            // Command output didn't end at column 1 (echo -n, a ^C mid-line) ->
            // one newline so the next prompt starts clean; nothing when it ended
            // cleanly, so a normal command never gains a spurious blank line.
            printf("\r\n");
            fflush(stdout);
        }
    }
}
