#include "input.h"
#include "platform.h"
#include <atomic>
#include <cerrno>
#include <deque>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>
#else
#include <sys/select.h>
#include <unistd.h>
#endif

namespace {
// A single process-wide FIFO of pending input bytes. Not thread-safe by design:
// all interactive input is read from the main thread (the REPL / line editor and
// the chrome reassert both run there), so no locking is needed.
std::deque<unsigned char> g_fifo;
std::atomic<bool> g_inputResized{false};
#ifdef _WIN32
std::deque<unsigned char> g_rawPending;
#endif

#ifdef _WIN32
bool isConsoleHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    return GetConsoleMode(h, &mode) != 0;
}

bool isPureModifierVk(WORD vk) {
    switch (vk) {
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
        case VK_MENU: case VK_LMENU: case VK_RMENU:
        case VK_CAPITAL: case VK_NUMLOCK: case VK_SCROLL:
        case VK_LWIN: case VK_RWIN: case VK_APPS:
            return true;
        default:
            return false;
    }
}

// Inspect the console input queue, discarding non-producing records (key-ups,
// bare modifier keys, focus/menu events, resize records). Translates Win32
// MOUSE_EVENT records (wheel/click/drag in ConHost) into standard SGR mouse
// sequences in g_fifo so scrollback & selection work across ConPTY and ConHost.
// Returns:
//   2  if synthetic bytes were pushed directly into g_fifo (do not call ReadFile)
//   1  if real readable input is ready for ReadFile
//   0  if no readable input is ready yet
//  -2  if a WINDOW_BUFFER_SIZE_EVENT arrived (caller should treat as EINTR)
int drainNonInputConsoleEvents(HANDLE hIn, bool translateMouse) {
    static bool s_winLeftDown = false;
    static bool s_winRightDown = false;
    DWORD cmode = 0;
    bool vtIn = GetConsoleMode(hIn, &cmode) && (cmode & ENABLE_VIRTUAL_TERMINAL_INPUT);
    auto pushSgrMouse = [&](int btn, int col, int row, char fin) {
        char seq[48];
        int n = std::snprintf(seq, sizeof(seq), "\x1b[<%d;%d;%d%c", btn, col, row, fin);
        for (int i = 0; i < n; i++) g_fifo.push_back((unsigned char)seq[i]);
    };
    for (;;) {
        DWORD nEv = 0;
        if (!GetNumberOfConsoleInputEvents(hIn, &nEv) || nEv == 0) return 0;
        INPUT_RECORD rec{};
        DWORD got = 0;
        if (!PeekConsoleInputW(hIn, &rec, 1, &got) || got == 0) return 0;
        if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            ReadConsoleInputW(hIn, &rec, 1, &got);
            g_inputResized.store(true, std::memory_order_relaxed);
            return -2;
        }
        if (rec.EventType == MOUSE_EVENT) {
            ReadConsoleInputW(hIn, &rec, 1, &got);
            if (!translateMouse) continue;
            const MOUSE_EVENT_RECORD& me = rec.Event.MouseEvent;
            int col = (int)me.dwMousePosition.X + 1;
            int row = (int)me.dwMousePosition.Y + 1;
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
            CONSOLE_SCREEN_BUFFER_INFO csbi{};
            if (hOut && hOut != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hOut, &csbi)) {
                col = (int)(me.dwMousePosition.X - csbi.srWindow.Left) + 1;
                row = (int)(me.dwMousePosition.Y - csbi.srWindow.Top) + 1;
            }
            if (col < 1) col = 1;
            if (row < 1) row = 1;
            if (me.dwEventFlags & MOUSE_WHEELED) {
                short delta = (short)HIWORD(me.dwButtonState);
                pushSgrMouse(delta > 0 ? 64 : 65, col, row, 'M');
                return 2;
            }
            bool leftDown = (me.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
            bool rightDown = (me.dwButtonState & RIGHTMOST_BUTTON_PRESSED) != 0;
            if (leftDown && !s_winLeftDown) {
                s_winLeftDown = true;
                pushSgrMouse(0, col, row, 'M');
                return 2;
            }
            if (leftDown && s_winLeftDown && (me.dwEventFlags & MOUSE_MOVED)) {
                pushSgrMouse(32, col, row, 'M');
                return 2;
            }
            if (!leftDown && s_winLeftDown) {
                s_winLeftDown = false;
                pushSgrMouse(0, col, row, 'm');
                return 2;
            }
            if (rightDown && !s_winRightDown) {
                s_winRightDown = true;
                pushSgrMouse(2, col, row, 'M');
                return 2;
            }
            if (!rightDown && s_winRightDown) {
                s_winRightDown = false;
                pushSgrMouse(2, col, row, 'm');
                return 2;
            }
            continue;
        }
        if (rec.EventType == KEY_EVENT) {
            const KEY_EVENT_RECORD& ke = rec.Event.KeyEvent;
            // With ENABLE_VIRTUAL_TERMINAL_INPUT, every real keystroke (including
            // arrows/function keys/Escape/UTF-8) produces UnicodeChar != 0; zero-char
            // synthetic key records emit 0 bytes to ReadFile and would stall it.
            if (ke.bKeyDown && (ke.uChar.UnicodeChar != 0 || (!vtIn && !isPureModifierVk(ke.wVirtualKeyCode)))) {
                return 1;
            }
        }
        // Discard key-up, bare modifier, focus, or menu record.
        ReadConsoleInputW(hIn, &rec, 1, &got);
    }
}

// Wait up to timeoutMs for stdin input. Returns:
//   1  input ready
//   0  timeout
//  -1  EOF / broken pipe / error
//  -2  console resize wakeup (EINTR equivalent)
int waitWinStdin(int timeoutMs, bool translateMouse = true) {
    HANDLE hIn = (HANDLE)_get_osfhandle(0);
    if (hIn == INVALID_HANDLE_VALUE) hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (!hIn || hIn == INVALID_HANDLE_VALUE) return -1;

    if (isConsoleHandle(hIn)) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs);
        for (;;) {
            int st = drainNonInputConsoleEvents(hIn, translateMouse);
            if (st != 0) return st;
            DWORD waitMs = 0;
            if (timeoutMs < 0) {
                waitMs = INFINITE;
            } else {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - std::chrono::steady_clock::now()).count();
                if (rem <= 0) return 0;
                waitMs = (DWORD)rem;
            }
            DWORD wr = WaitForSingleObject(hIn, waitMs);
            if (wr == WAIT_TIMEOUT) return 0;
            if (wr != WAIT_OBJECT_0) return -1;
        }
    }

    DWORD ftype = GetFileType(hIn);
    if (ftype == FILE_TYPE_PIPE) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs);
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(hIn, nullptr, 0, nullptr, &avail, nullptr)) {
                return 1; // let read() observe EOF (0) cleanly
            }
            if (avail > 0) return 1;
            if (timeoutMs == 0) return 0;
            if (timeoutMs > 0) {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - std::chrono::steady_clock::now()).count();
                if (rem <= 0) return 0;
                Sleep(rem > 5 ? 5 : (DWORD)rem);
            } else {
                Sleep(5);
            }
        }
    }
    return 1; // regular file or char device
}

// Read one or more raw bytes into g_fifo from Windows stdin.
// Returns 1 if at least one byte was read, 0 on EOF, -1 on error/EINTR.
long readWinBytesIntoFifo(bool retryEINTR) {
    HANDLE hIn = (HANDLE)_get_osfhandle(0);
    if (hIn == INVALID_HANDLE_VALUE) hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (!hIn || hIn == INVALID_HANDLE_VALUE) return 0;

    if (isConsoleHandle(hIn)) {
        int baseCtrlC = platform::ctrlCCount();
        for (;;) {
            int st = waitWinStdin(retryEINTR ? 100 : 250);
            if (platform::ctrlCCount() != baseCtrlC) {
                g_fifo.push_back((unsigned char)0x03);
                return 1;
            }
            if (st == 2 || !g_fifo.empty()) return 1;
            if (st == 0 || st == -2) {
                if (retryEINTR) continue;
                errno = EINTR;
                return -1;
            }
            if (st < 0) return -1;
            char buf[256];
            DWORD got = 0;
            if (!ReadFile(hIn, buf, sizeof(buf), &got, nullptr)) {
                DWORD err = GetLastError();
                if (platform::ctrlCCount() != baseCtrlC) {
                    g_fifo.push_back((unsigned char)0x03);
                    return 1;
                }
                if (err == ERROR_OPERATION_ABORTED) {
                    if (retryEINTR) continue;
                    errno = EINTR;
                    return -1;
                }
                return 0;
            }
            if (got == 0) continue;
            for (DWORD i = 0; i < got; i++) g_fifo.push_back((unsigned char)buf[i]);
            return 1;
        }
    }

    char c = 0;
    int n = _read(0, &c, 1);
    if (n == 1) {
        g_fifo.push_back((unsigned char)c);
        return 1;
    }
    return (long)n;
}
#else
int selectReadable(int timeoutMs) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    struct timeval tv;
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    return select(STDIN_FILENO + 1, &fds, nullptr, nullptr, &tv);
}
#endif
} // namespace

namespace arkinput {

void enqueue(const char* data, size_t n) {
    for (size_t i = 0; i < n; i++) g_fifo.push_back((unsigned char)data[i]);
}

void pushFront(const char* data, size_t n) {
    for (size_t i = n; i > 0; i--) g_fifo.push_front((unsigned char)data[i - 1]);
}

void flushRawPending() {
#ifdef _WIN32
    while (!g_rawPending.empty()) {
        g_fifo.push_back(g_rawPending.front());
        g_rawPending.pop_front();
    }
#endif
}

bool consumeResized() {
    return g_inputResized.exchange(false, std::memory_order_relaxed);
}

long readByte(char& out, bool retryEINTR) {
#ifdef _WIN32
    if (g_fifo.empty() && !g_rawPending.empty()) flushRawPending();
#endif
    if (!g_fifo.empty()) {
        out = (char)g_fifo.front();
        g_fifo.pop_front();
        return 1;
    }
#ifdef _WIN32
    long r = readWinBytesIntoFifo(retryEINTR);
    if (r > 0 && !g_fifo.empty()) {
        out = (char)g_fifo.front();
        g_fifo.pop_front();
        return 1;
    }
    return r;
#else
    for (;;) {
        ssize_t n = read(STDIN_FILENO, &out, 1);
        if (n < 0 && errno == EINTR && retryEINTR) continue;
        return (long)n;
    }
#endif
}

bool hasBuffered() {
#ifdef _WIN32
    if (!g_rawPending.empty()) return true;
#endif
    return !g_fifo.empty();
}

bool available(int timeoutMs) {
    if (!g_fifo.empty()) return true;
#ifdef _WIN32
    if (!g_rawPending.empty()) return true;
    int st = waitWinStdin(timeoutMs);
    return st > 0 || !g_fifo.empty();
#else
    for (;;) {
        int rv = selectReadable(timeoutMs);
        if (rv > 0) return true;
        if (rv == 0) return false;
        if (errno == EINTR) continue; // a tick/resize signal isn't an answer -- retry
        return false;
    }
#endif
}

int readRawTimed(char& out, int timeoutMs) {
#ifdef _WIN32
    HANDLE hIn = (HANDLE)_get_osfhandle(0);
    if (hIn == INVALID_HANDLE_VALUE) hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (!hIn || hIn == INVALID_HANDLE_VALUE) return -1;

    if (!g_rawPending.empty()) {
        out = (char)g_rawPending.front();
        g_rawPending.pop_front();
        return 1;
    }
    if (!g_fifo.empty()) {
        out = (char)g_fifo.front();
        g_fifo.pop_front();
        return 1;
    }
    int st = waitWinStdin(timeoutMs, /*translateMouse=*/false);
    if (st == 2) {
        if (!g_fifo.empty()) {
            out = (char)g_fifo.front();
            g_fifo.pop_front();
            return 1;
        }
        return -2;
    }
    if (st == 0 || st == -2) return -2; // timeout / resize
    if (st < 0) return -1;

    if (isConsoleHandle(hIn)) {
        char ch = 0;
        DWORD got = 0;
        if (!ReadFile(hIn, &ch, 1, &got, nullptr)) return -1;
        if (got == 0) return 0;
        out = ch;
        return 1;
    }
    int n = _read(0, &out, 1);
    return n == 1 ? 1 : (n == 0 ? 0 : -1);
#else
    for (;;) {
        int rv = selectReadable(timeoutMs);
        if (rv == 0) return -2; // timeout
        if (rv < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = read(STDIN_FILENO, &out, 1);
        if (n < 0 && errno == EINTR) continue;
        return n == 1 ? 1 : (n == 0 ? 0 : -1);
    }
#endif
}

} // namespace arkinput
