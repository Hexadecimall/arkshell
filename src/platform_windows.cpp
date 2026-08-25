// platform_windows.cpp -- Win32 backend for platform.h.
//
// The ENTIRE file is gated on _WIN32, so on macOS/Linux it compiles to an empty
// translation unit (the wildcard Makefile picks it up harmlessly). It is NOT
// built or verified on the mac used for Phase 1 -- it is written as far as is
// reasonable so Phase 2+ has a real starting point, and to prove the platform.h
// interface can be satisfied by the Console/ConPTY APIs.
//
// PRIMARY TOOLCHAIN: mingw-w64 gcc, cross-compiling from macOS (the same route
// the rest of the toolbelt uses). mingw output can trip a Windows Defender
// false-positive; the mitigation is to build RELEASE, strip the binary, and
// code-sign it -- not to switch away from mingw. Nothing here has been run.
//
// Known unfinished pieces are marked TODO(win). This is intentionally a Phase-1
// skeleton, not a working binary.
#ifdef _WIN32

#include "platform.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>
#include <vector>

namespace platform {

// ------------------------------------------------------------------ helpers
// Map the C runtime fd numbers ark passes (0/1/2) to Windows HANDLEs.
static HANDLE fdToHandle(int fd) {
    return reinterpret_cast<HANDLE>(_get_osfhandle(fd));
}

// Join an argv vector into a single Windows command line with minimal quoting
// (wraps any arg containing whitespace/quotes in double quotes, escaping inner
// quotes and trailing backslashes per the CommandLineToArgvW rules).
static std::string buildCommandLine(const std::vector<std::string>& argv) {
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) out += ' ';
        const std::string& a = argv[i];
        bool needQuote = a.empty() || a.find_first_of(" \t\"") != std::string::npos;
        if (!needQuote) { out += a; continue; }
        out += '"';
        size_t backslashes = 0;
        for (char c : a) {
            if (c == '\\') { backslashes++; out += c; continue; }
            if (c == '"') { out.append(backslashes + 1, '\\'); backslashes = 0; }
            else backslashes = 0;
            out += c;
        }
        out.append(backslashes, '\\'); // double trailing backslashes before closing quote
        out += '"';
    }
    return out;
}

// ------------------------------------------------------------------ terminal
bool terminalSize(int& rows, int& cols) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (h == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(h, &info)) return false;
    cols = info.srWindow.Right - info.srWindow.Left + 1;
    rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    return rows > 0 && cols > 0;
}

int terminalWidth(int fallback) {
    int r = 0, c = 0;
    return terminalSize(r, c) ? c : fallback;
}

// ------------------------------------------------------------------ raw mode
struct SavedMode { HANDLE in, out; DWORD inMode, outMode; };

void* enterRawMode() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD inMode = 0, outMode = 0;
    if (!GetConsoleMode(in, &inMode) || !GetConsoleMode(out, &outMode)) return nullptr;

    DWORD rawIn = inMode;
    rawIn &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    rawIn |= ENABLE_VIRTUAL_TERMINAL_INPUT;

    DWORD rawOut = outMode;
    rawOut |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;   // interpret ark's ANSI escapes
    rawOut |= DISABLE_NEWLINE_AUTO_RETURN;

    if (!SetConsoleMode(in, rawIn) || !SetConsoleMode(out, rawOut)) return nullptr;
    return new SavedMode{ in, out, inMode, outMode };
}

void leaveRawMode(void* saved) {
    if (!saved) return;
    SavedMode* s = static_cast<SavedMode*>(saved);
    SetConsoleMode(s->in, s->inMode);
    SetConsoleMode(s->out, s->outMode);
    delete s;
}

// ------------------------------------------------- spawn an external program
int spawnWait(const std::vector<std::string>& argv,
              const std::vector<SpawnRedirect>& redirs,
              int& exitStatus) {
    if (argv.empty()) return ERROR_INVALID_PARAMETER;

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    // Default to the real std handles, then override per redirect.
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
    for (auto& r : redirs) {
        HANDLE h = fdToHandle(r.hostFd);
        if (r.childFd == 0) si.hStdInput = h;
        else if (r.childFd == 1) si.hStdOutput = h;
        else if (r.childFd == 2) si.hStdError = h;
    }

    std::string cmdline = buildCommandLine(argv);
    std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
    mutableCmd.push_back('\0');

    PROCESS_INFORMATION pi{};
    // TODO(win): PATH + .exe resolution -- CreateProcess with a null application
    // name does search PATH but does not auto-append .exe for all forms; a
    // proper resolver (like the POSIX commandExists) should run first.
    BOOL ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr,
                             /*bInheritHandles=*/TRUE, 0, nullptr, nullptr, &si, &pi);
    if (!ok) return (int)GetLastError();

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    exitStatus = (int)code;
    return 0;
}

// --------------------------------------------------------------- pseudo-tty
// ConPTY: CreatePseudoConsole gives an HPCON plus two anonymous pipes -- ark
// writes child-input to `toChild`, reads child-output from `fromChild`.
struct Pty {
    HPCON  hpc      = nullptr;
    HANDLE toChild  = nullptr;   // write end ark uses
    HANDLE fromChild= nullptr;   // read end ark uses
    HANDLE childOut = nullptr;   // pipe ends handed to the console (kept to close)
    HANDLE childIn  = nullptr;
    PROCESS_INFORMATION pi{};
    int    rows = 0, cols = 0;
};

Pty* ptyOpen(const std::vector<std::string>& argv, int rows, int cols) {
    if (argv.empty()) return nullptr;

    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, nullptr, 0)) return nullptr;
    if (!CreatePipe(&outRead, &outWrite, nullptr, 0)) { CloseHandle(inRead); CloseHandle(inWrite); return nullptr; }

    HPCON hpc = nullptr;
    COORD size{ (SHORT)cols, (SHORT)rows };
    HRESULT hr = CreatePseudoConsole(size, inRead, outWrite, 0, &hpc);
    if (FAILED(hr)) {
        CloseHandle(inRead); CloseHandle(inWrite);
        CloseHandle(outRead); CloseHandle(outWrite);
        return nullptr;
    }

    // Build the PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE_ATTRIBUTE attribute list.
    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof(si);
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    bool ok = si.lpAttributeList &&
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize) &&
        UpdateProcThreadAttribute(si.lpAttributeList, 0,
            PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr);

    PROCESS_INFORMATION pi{};
    if (ok) {
        std::string cmdline = buildCommandLine(argv);
        std::vector<char> mutableCmd(cmdline.begin(), cmdline.end());
        mutableCmd.push_back('\0');
        ok = CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr,
                            /*bInheritHandles=*/FALSE, EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, nullptr, &si.StartupInfo, &pi);
    }

    if (si.lpAttributeList) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    }
    // The console now owns inRead/outWrite; close our copies of those ends.
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (!ok) {
        ClosePseudoConsole(hpc);
        CloseHandle(inWrite); CloseHandle(outRead);
        return nullptr;
    }

    Pty* p = new Pty();
    p->hpc = hpc;
    p->toChild = inWrite;
    p->fromChild = outRead;
    p->pi = pi;
    p->rows = rows; p->cols = cols;
    return p;
}

long ptyRead(Pty* p, char* buf, unsigned long n) {
    if (!p) return -1;
    DWORD got = 0;
    if (!ReadFile(p->fromChild, buf, (DWORD)n, &got, nullptr)) {
        return (GetLastError() == ERROR_BROKEN_PIPE) ? 0 : -1;  // pipe closed == EOF
    }
    return (long)got;
}

long ptyWrite(Pty* p, const char* buf, unsigned long n) {
    if (!p) return -1;
    DWORD wrote = 0;
    if (!WriteFile(p->toChild, buf, (DWORD)n, &wrote, nullptr)) return -1;
    return (long)wrote;
}

void ptyResize(Pty* p, int rows, int cols) {
    if (!p) return;
    COORD size{ (SHORT)cols, (SHORT)rows };
    ResizePseudoConsole(p->hpc, size);
    p->rows = rows; p->cols = cols;
}

int ptyWait(Pty* p, int& exitStatus) {
    if (!p) return ERROR_INVALID_PARAMETER;
    WaitForSingleObject(p->pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(p->pi.hProcess, &code);
    exitStatus = (int)code;
    return 0;
}

void ptyClose(Pty* p) {
    if (!p) return;
    if (p->pi.hThread)  CloseHandle(p->pi.hThread);
    if (p->pi.hProcess) CloseHandle(p->pi.hProcess);
    if (p->hpc)       ClosePseudoConsole(p->hpc);   // signals the child, closes its pipe ends
    if (p->toChild)   CloseHandle(p->toChild);
    if (p->fromChild) CloseHandle(p->fromChild);
    delete p;
}

} // namespace platform

#endif // _WIN32
