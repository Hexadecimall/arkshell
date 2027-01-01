#include "compat_builtins.h"
#include "builtins.h"
#include "compat.h"
#include "complete.h"
#include "completer.h"
#include "exec.h"
#include "expand.h"
#include "fish_compat.h"
#include "history.h"
#include "hooks.h"
#include "jobs.h"
#include "prompt_expand.h"
#include "chrome.h"
#include "platform.h"
#include "pwsh_compat.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace arkbuiltins {
namespace {

std::string searchPathExec(const std::string& name) {
    return platform::resolveExecutable(name);
}

std::vector<std::string> searchPathAllExec(const std::string& name) {
    std::vector<std::string> out;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        std::string hit = platform::resolveExecutable(name);
        if (!hit.empty()) out.push_back(hit);
        return out;
    }
    const char* path = getenv("PATH");
    std::string p = path ? path : "";
    char sep = platform::pathListSep();
    size_t i = 0;
    while (i <= p.size()) {
        size_t e = p.find(sep, i);
        std::string dir = (e == std::string::npos) ? p.substr(i) : p.substr(i, e - i);
        if (!dir.empty()) {
            std::string hit = platform::resolveExecutable(dir + "/" + name);
            if (!hit.empty() && std::find(out.begin(), out.end(), hit) == out.end())
                out.push_back(hit);
        }
        if (e == std::string::npos) break;
        i = e + 1;
    }
    return out;
}

std::string normOptName(const std::string& raw) {
    std::string out;
    for (char c : raw) {
        if (c == '_' || c == '-') continue;
        out += (char)std::tolower((unsigned char)c);
    }
    return out;
}

std::string unescapePrintf(const std::string& s, bool* stopC = nullptr) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char e = s[++i];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'a': out += '\a'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'v': out += '\v'; break;
                case 'e': case 'E': out += '\033'; break;
                case '\\': out += '\\'; break;
                case '"': out += '"'; break;
                case '\'': out += '\''; break;
                case 'c': if (stopC) *stopC = true; return out;
                case 'u': case 'U': {
                    int maxD = (e == 'u') ? 4 : 8;
                    unsigned int cp = 0; int cnt = 0;
                    while (cnt < maxD && i + 1 < s.size() && std::isxdigit((unsigned char)s[i + 1])) {
                        char ch = s[++i];
                        cp = cp * 16 + (unsigned int)(ch <= '9' ? ch - '0' : std::tolower((unsigned char)ch) - 'a' + 10);
                        cnt++;
                    }
                    if (cnt == 0) { out += '\\'; out += e; }
                    else if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                    else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                    break;
                }
                case 'x': {
                    int v = 0, cnt = 0;
                    while (cnt < 2 && i + 1 < s.size() && std::isxdigit((unsigned char)s[i + 1])) {
                        char c = s[++i];
                        v = v * 16 + (c <= '9' ? c - '0' : std::tolower((unsigned char)c) - 'a' + 10);
                        cnt++;
                    }
                    if (cnt > 0) out += (char)v; else out += "\\x";
                    break;
                }
                default:
                    if (e >= '0' && e <= '7') {
                        int v = e - '0', cnt = 1;
                        while (cnt < 3 && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7') {
                            v = v * 8 + (s[++i] - '0'); cnt++;
                        }
                        out += (char)v;
                    } else { out += '\\'; out += e; }
                    break;
            }
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string shellQuoteSingle(const std::string& s) {
    if (s.empty()) return "''";
    bool safe = true;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '_' || c == '/' || c == '.' || c == '-' || c == ':' || c == '@')) {
            safe = false; break;
        }
    }
    if (safe) return s;
    std::string out = "'";
    for (char c : s) { if (c == '\'') out += "'\\''"; else out += c; }
    out += "'";
    return out;
}

std::string normSigName(std::string s) {
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    if (s.rfind("SIG", 0) == 0 && s.size() > 3) s = s.substr(3);
    if (s == "0") return "EXIT";
    if (s == "1") return "HUP";
    if (s == "2") return "INT";
    if (s == "3") return "QUIT";
    if (s == "15") return "TERM";
    return s;
}

int parseSignalNum(std::string s) {
    if (!s.empty() && s[0] == '-') s = s.substr(1);
    if (!s.empty() && std::isdigit((unsigned char)s[0])) return std::atoi(s.c_str());
    std::string n = normSigName(s);
    if (n == "HUP") return SIGHUP;
    if (n == "INT") return SIGINT;
    if (n == "QUIT") return SIGQUIT;
    if (n == "KILL") return SIGKILL;
    if (n == "TERM") return SIGTERM;
    if (n == "STOP") return SIGSTOP;
    if (n == "TSTP") return SIGTSTP;
    if (n == "CONT") return SIGCONT;
    if (n == "USR1") return SIGUSR1;
    if (n == "USR2") return SIGUSR2;
    if (n == "ALRM") return SIGALRM;
    if (n == "PIPE") return SIGPIPE;
    return -1;
}

} // namespace

void saveLocalVar(const std::string& name, ShellState& state) {
    if (state.localScopes.empty()) return;
    auto& scope = state.localScopes.back();
    if (scope.find(name) != scope.end()) return;
    ShellState::SavedVar sv;
    if (auto it = state.vars.find(name); it != state.vars.end()) { sv.existed = true; sv.value = it->second; }
    if (const char* ev = getenv(name.c_str())) { sv.hadEnv = true; sv.envValue = ev; }
    if (auto it = state.arrays.find(name); it != state.arrays.end()) { sv.hadArray = true; sv.arrayVal = it->second; }
    if (auto it = state.assocArrays.find(name); it != state.assocArrays.end()) { sv.hadAssoc = true; sv.assocVal = it->second; }
    sv.wasExported = state.exportedVars.count(name) > 0;
    sv.wasReadonly = state.readonlyVars.count(name) > 0;
    sv.wasInteger = state.integerVars.count(name) > 0;
    sv.wasLower = state.lowerVars.count(name) > 0;
    sv.wasUpper = state.upperVars.count(name) > 0;
    sv.wasUnsetLocal = state.unsetLocalVars.count(name) > 0;
    sv.wasUnique = state.uniqueArrays.count(name) > 0;
    if (auto it = state.namerefs.find(name); it != state.namerefs.end()) { sv.hadNameref = true; sv.namerefVal = it->second; }
    scope[name] = std::move(sv);
}

int b_colon(const std::vector<std::string>&, ShellState&) { return 0; }
int b_true(const std::vector<std::string>&, ShellState&) { return 0; }
int b_false(const std::vector<std::string>&, ShellState&) { return 1; }

int b_eval(const std::vector<std::string>& argv, ShellState& state) {
    size_t start = 1;
    if (start < argv.size() && argv[start] == "--") start++;
    if (start >= argv.size()) return 0;
    std::string code = argv[start];
    for (size_t i = start + 1; i < argv.size(); i++) code += " " + argv[i];
    if (arkpwsh::shouldRunAsPwsh(code, state)) {
        return arkpwsh::execPwshSource(code, state);
    }
    auto fm = arkcompat::syntaxFishMode();
    if (fm == arkcompat::SyntaxMode::Always ||
        (fm == arkcompat::SyntaxMode::Auto && (state.fishMode || arkfish::looksLikeFishSyntax(code)))) {
        return arkfish::execFishSource(code, "eval", state);
    }
    return execSourceInState(code, state, /*retainAst=*/true);
}

int b_command(const std::vector<std::string>& argv, ShellState& state) {
    bool optV = false, optCapV = false, optQ = false, optS = false, optA = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "-v") optV = true;
        else if (f == "-V") optCapV = true;
        else if (f == "-p") {} // default PATH
        else if (arkcompat::fishEnabled() && (f == "-q" || f == "--query")) optQ = true;
        else if (arkcompat::fishEnabled() && (f == "-s" || f == "--search")) optS = true;
        else if (arkcompat::fishEnabled() && (f == "-a" || f == "--all")) optA = true;
        else if (arkcompat::fishEnabled() && f.size() >= 2 && f[1] != '-') {
            bool allF = true;
            for (size_t k = 1; k < f.size(); k++)
                if (f[k] != 'q' && f[k] != 's' && f[k] != 'a' && f[k] != 'v' && f[k] != 'V' && f[k] != 'p') { allF = false; break; }
            if (!allF) break;
            for (size_t k = 1; k < f.size(); k++) {
                if (f[k] == 'q') optQ = true;
                else if (f[k] == 's') optS = true;
                else if (f[k] == 'a') optA = true;
                else if (f[k] == 'v') optV = true;
                else if (f[k] == 'V') optCapV = true;
            }
        } else break;
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (i >= argv.size()) return (optQ || optS || optV || optCapV) ? 1 : 0;

    if (optQ || optS || optA) {
        int rc = 0;
        for (; i < argv.size(); i++) {
            const std::string& name = argv[i];
            if (optA) {
                auto all = searchPathAllExec(name);
                if (all.empty()) { rc = 1; continue; }
                if (!optQ) for (const auto& p : all) std::cout << p << "\n";
            } else {
                std::string p = searchPathExec(name);
                if (p.empty()) { rc = 1; continue; }
                if (!optQ) std::cout << p << "\n";
            }
        }
        return rc;
    }

    if (optV || optCapV) {
        int rc = 0;
        for (; i < argv.size(); i++) {
            const std::string& name = argv[i];
            if (state.aliases.count(name)) {
                if (optCapV) std::cout << name << " is aliased to `" << state.aliases.at(name) << "'\n";
                else std::cout << "alias " << name << "='" << state.aliases.at(name) << "'\n";
                continue;
            }
            if (state.functions.count(name) || state.autoloadFuncs.count(name)) {
                if (optCapV) std::cout << name << " is a function\n";
                else std::cout << name << "\n";
                continue;
            }
            if (builtinRegistry().count(name) && !state.disabledBuiltins.count(name)) {
                if (optCapV) std::cout << name << " is a shell builtin\n";
                else std::cout << name << "\n";
                continue;
            }
            std::string p = searchPathExec(name);
            if (!p.empty()) {
                if (optCapV) std::cout << name << " is " << p << "\n";
                else std::cout << p << "\n";
            } else {
                if (optCapV) std::cerr << "command: " << name << ": not found\n";
                rc = 1;
            }
        }
        return rc;
    }

    std::vector<std::string> sub(argv.begin() + i, argv.end());
    return execCommandBypass(sub, state, /*bypassFunctions=*/true, /*onlyBuiltin=*/false);
}

int b_builtin(const std::vector<std::string>& argv, ShellState& state) {
    bool optN = false, optQ = false;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        if (arkcompat::fishEnabled() && (argv[i] == "-n" || argv[i] == "--names")) { optN = true; i++; }
        else if (arkcompat::fishEnabled() && (argv[i] == "-q" || argv[i] == "--query")) { optQ = true; i++; }
        else break;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (optN) {
        std::vector<std::string> names;
        for (const auto& kv : builtinRegistry())
            if (!state.disabledBuiltins.count(kv.first)) names.push_back(kv.first);
        std::sort(names.begin(), names.end());
        for (const auto& n : names) std::cout << n << "\n";
        return 0;
    }
    if (optQ) {
        if (i >= argv.size()) return 1;
        for (; i < argv.size(); i++) {
            if (!builtinRegistry().count(argv[i]) || state.disabledBuiltins.count(argv[i])) return 1;
        }
        return 0;
    }
    if (i >= argv.size()) return 0;
    std::vector<std::string> sub(argv.begin() + i, argv.end());
    return execCommandBypass(sub, state, /*bypassFunctions=*/true, /*onlyBuiltin=*/true);
}

int b_shift(const std::vector<std::string>& argv, ShellState& state) {
    long n = 1;
    if (argv.size() >= 2) {
        char* end = nullptr;
        n = std::strtol(argv[1].c_str(), &end, 10);
        if (end == argv[1].c_str() || *end != '\0' || n < 0) {
            std::cerr << "shift: " << argv[1] << ": numeric argument required\n";
            return 1;
        }
    }
    if (state.argStack.empty()) return n == 0 ? 0 : 1;
    auto& args = state.argStack.back();
    if ((size_t)n > args.size()) return 1;
    args.erase(args.begin(), args.begin() + n);
    return 0;
}

int b_printf(const std::vector<std::string>& argv, ShellState& state) {
    size_t i = 1;
    std::string destVar;
    if (i + 1 < argv.size() && argv[i] == "-v") { destVar = argv[i + 1]; i += 2; }
    if (i < argv.size() && argv[i] == "--") i++;
    if (i >= argv.size()) return 2;

    std::string fmt = argv[i++];
    std::vector<std::string> args(argv.begin() + i, argv.end());
    size_t ai = 0;
    std::string out;
    bool stopped = false;

    do {
        size_t startAi = ai;
        for (size_t p = 0; p < fmt.size() && !stopped; p++) {
            if (fmt[p] == '\\' && p + 1 < fmt.size()) {
                bool sc = false;
                size_t len = 2;
                if (fmt[p + 1] == 'x') { while (len < 4 && p + len < fmt.size() && std::isxdigit((unsigned char)fmt[p + len])) len++; }
                else if (fmt[p + 1] == 'u') { while (len < 6 && p + len < fmt.size() && std::isxdigit((unsigned char)fmt[p + len])) len++; }
                else if (fmt[p + 1] == 'U') { while (len < 10 && p + len < fmt.size() && std::isxdigit((unsigned char)fmt[p + len])) len++; }
                else if (fmt[p + 1] >= '0' && fmt[p + 1] <= '7') { while (len < 4 && p + len < fmt.size() && fmt[p + len] >= '0' && fmt[p + len] <= '7') len++; }
                out += unescapePrintf(fmt.substr(p, len), &sc);
                p += len - 1;
                if (sc) stopped = true;
                continue;
            }
            if (fmt[p] != '%') { out += fmt[p]; continue; }
            if (p + 1 < fmt.size() && fmt[p + 1] == '%') { out += '%'; p++; continue; }

            // Parse flags, width, precision, specifier
            size_t specStart = p++;
            std::string flags;
            while (p < fmt.size() && std::strchr("-+ #0", fmt[p])) flags += fmt[p++];
            int width = -1, prec = -1;
            if (p < fmt.size() && fmt[p] == '*') {
                width = (ai < args.size()) ? std::atoi(args[ai++].c_str()) : 0; p++;
                if (width < 0) {
                    if (flags.find('-') == std::string::npos) flags += '-';
                    width = -width;
                }
            } else {
                size_t ws = p;
                while (p < fmt.size() && std::isdigit((unsigned char)fmt[p])) p++;
                if (p > ws) width = std::atoi(fmt.substr(ws, p - ws).c_str());
            }
            if (p < fmt.size() && fmt[p] == '.') {
                p++;
                if (p < fmt.size() && fmt[p] == '*') {
                    prec = (ai < args.size()) ? std::atoi(args[ai++].c_str()) : 0; p++;
                    if (prec < 0) prec = -1;
                } else {
                    size_t ps = p;
                    while (p < fmt.size() && std::isdigit((unsigned char)fmt[p])) p++;
                    prec = (p > ps) ? std::atoi(fmt.substr(ps, p - ps).c_str()) : 0;
                }
            }
            // Bash `%(strftime)T` time formatting specifier
            if (p < fmt.size() && fmt[p] == '(') {
                size_t closeP = fmt.find(")T", p + 1);
                if (closeP != std::string::npos) {
                    std::string tfmt = fmt.substr(p + 1, closeP - (p + 1));
                    if (tfmt.empty()) tfmt = "%X";
                    std::string targ = (ai < args.size()) ? args[ai++] : "-1";
                    long long ts = targ.empty() ? -1 : std::strtoll(targ.c_str(), nullptr, 10);
                    time_t ep = 0;
                    if (ts == -1) ep = std::time(nullptr);
                    else if (ts == -2) {
                        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                           std::chrono::steady_clock::now() - state.startTime).count();
                        ep = std::time(nullptr) - (time_t)elapsed;
                    } else ep = (time_t)ts;
                    struct tm tmb{};
                    localtime_r(&ep, &tmb);
                    char tbuf[256];
                    size_t tn = std::strftime(tbuf, sizeof(tbuf), tfmt.c_str(), &tmb);
                    std::string res(tbuf, tn);
                    if (width > 0 && (int)res.size() < width) {
                        bool left = flags.find('-') != std::string::npos;
                        std::string pad((size_t)(width - (int)res.size()), ' ');
                        res = left ? (res + pad) : (pad + res);
                    }
                    out += res;
                    p = closeP + 1;
                    continue;
                }
            }
            if (p >= fmt.size()) { out += fmt.substr(specStart); break; }
            char spec = fmt[p];
            std::string arg = (ai < args.size()) ? args[ai++] : "";

            auto padStr = [&](std::string val) {
                if (width > 0 && (int)val.size() < width) {
                    bool left = flags.find('-') != std::string::npos;
                    std::string pad((size_t)(width - (int)val.size()), ' ');
                    val = left ? (val + pad) : (pad + val);
                }
                return val;
            };

            if (spec == 's') {
                if (prec >= 0 && (size_t)prec < arg.size()) arg = arg.substr(0, (size_t)prec);
                out += padStr(arg);
            } else if (spec == 'q') {
                // Use ANSI-C $'...' when string contains control characters (like Bash printf %q).
                bool hasCtrl = false;
                for (unsigned char ch : arg) if (ch < 0x20 || ch == 0x7f) { hasCtrl = true; break; }
                if (hasCtrl) {
                    std::string q = "$'";
                    for (unsigned char ch : arg) {
                        if (ch == '\n') q += "\\n";
                        else if (ch == '\t') q += "\\t";
                        else if (ch == '\r') q += "\\r";
                        else if (ch == '\033') q += "\\E";
                        else if (ch == '\'') q += "\\'";
                        else if (ch == '\\') q += "\\\\";
                        else if (ch < 0x20 || ch == 0x7f) { char hx[8]; std::snprintf(hx, sizeof(hx), "\\x%02x", ch); q += hx; }
                        else q += (char)ch;
                    }
                    q += "'";
                    out += padStr(q);
                } else {
                    out += padStr(shellQuoteSingle(arg));
                }
            } else if (spec == 'b') {
                bool sc = false;
                std::string u = unescapePrintf(arg, &sc);
                out += padStr(u);
                if (sc) stopped = true;
            } else if (spec == 'c') {
                std::string c = arg.empty() ? std::string(1, '\0') : std::string(1, arg[0]);
                out += padStr(c);
            } else if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
                bool isUnsigned = (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o');
                std::string cleanFlags;
                for (char fc : flags) {
                    if (isUnsigned && (fc == '+' || fc == ' ')) continue;
                    cleanFlags += fc;
                }
                std::string cfmt = "%" + cleanFlags;
                if (width >= 0) cfmt += std::to_string(width);
                if (prec >= 0) cfmt += "." + std::to_string(prec);
                cfmt += "ll";
                cfmt += (spec == 'i' ? 'd' : spec);
                auto decodeCharArg = [](const std::string& a) -> unsigned long long {
                    // Decode UTF-8 codepoint after leading `'` or `"` (Bash `printf '%d' "'é"`).
                    const unsigned char* u = (const unsigned char*)a.data() + 1;
                    size_t rem = a.size() - 1;
                    if (rem == 0) return 0;
                    if (u[0] < 0x80) return u[0];
                    if ((u[0] & 0xE0) == 0xC0 && rem >= 2) return ((u[0] & 0x1F) << 6) | (u[1] & 0x3F);
                    if ((u[0] & 0xF0) == 0xE0 && rem >= 3) return ((u[0] & 0x0F) << 12) | ((u[1] & 0x3F) << 6) | (u[2] & 0x3F);
                    if ((u[0] & 0xF8) == 0xF0 && rem >= 4) return ((u[0] & 0x07) << 18) | ((u[1] & 0x3F) << 12) | ((u[2] & 0x3F) << 6) | (u[3] & 0x3F);
                    return u[0];
                };
                if (isUnsigned) {
                    unsigned long long uv = 0;
                    if (arg.size() >= 2 && (arg[0] == '\'' || arg[0] == '"')) uv = decodeCharArg(arg);
                    else if (!arg.empty()) uv = std::strtoull(arg.c_str(), nullptr, 0);
                    int need = std::snprintf(nullptr, 0, cfmt.c_str(), uv);
                    if (need > 0) {
                        std::string sbuf((size_t)need, '\0');
                        std::snprintf(sbuf.data(), (size_t)need + 1, cfmt.c_str(), uv);
                        out += sbuf;
                    }
                } else {
                    long long v = 0;
                    if (arg.size() >= 2 && (arg[0] == '\'' || arg[0] == '"')) v = (long long)decodeCharArg(arg);
                    else if (!arg.empty()) v = std::strtoll(arg.c_str(), nullptr, 0);
                    int need = std::snprintf(nullptr, 0, cfmt.c_str(), v);
                    if (need > 0) {
                        std::string sbuf((size_t)need, '\0');
                        std::snprintf(sbuf.data(), (size_t)need + 1, cfmt.c_str(), v);
                        out += sbuf;
                    }
                }
            } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
                double d = arg.empty() ? 0.0 : std::strtod(arg.c_str(), nullptr);
                std::string cfmt = "%" + flags;
                if (width >= 0) cfmt += std::to_string(width);
                if (prec >= 0) cfmt += "." + std::to_string(prec);
                cfmt += spec;
                int need = std::snprintf(nullptr, 0, cfmt.c_str(), d);
                if (need > 0) {
                    std::string sbuf((size_t)need, '\0');
                    std::snprintf(sbuf.data(), (size_t)need + 1, cfmt.c_str(), d);
                    out += sbuf;
                }
            } else {
                out += '%'; out += spec;
            }
        }
        if (ai == startAi) break; // format consumed no arguments -> don't loop
    } while (!stopped && ai < args.size());

    if (!destVar.empty()) {
        // Support `printf -v 'arr[idx]' ...` and `printf -v 'map[key]' ...`
        size_t lb = destVar.find('[');
        if (lb != std::string::npos && destVar.back() == ']') {
            std::string aname = resolveNameref(destVar.substr(0, lb), state);
            std::string key = destVar.substr(lb + 1, destVar.size() - lb - 2);
            if (state.readonlyVars.count(aname)) {
                std::cerr << "printf: " << aname << ": readonly variable\n";
                return 1;
            }
            if (state.assocArrays.count(aname)) {
                state.assocArrays[aname][key] = out;
                return 0;
            }
            long long idx = evalArithExpr(key, state);
            auto& arr = state.arrays[aname];
            if (state.zshIndexMode) {
                if (idx > 0) idx--;
                else if (idx < 0) idx = arr.maxKey() + 1 + idx;
            } else if (idx < 0) {
                idx = arr.resolveBashIndex(idx);
            }
            if (idx < 0) return 1;
            arr.set(idx, out);
            if (idx == 0) state.vars[aname] = out;
            return 0;
        }
        std::string target = resolveNameref(destVar, state);
        if (state.readonlyVars.count(target)) {
            std::cerr << "printf: " << target << ": readonly variable\n";
            return 1;
        }
        state.unsetLocalVars.erase(target);
        state.vars[target] = out;
        if (state.exportedVars.count(target) || getenv(target.c_str()))
            ::setenv(target.c_str(), out.c_str(), 1);
    } else {
        std::cout << out;
    }
    return 0;
}

int b_trap(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() == 1 || (argv.size() == 2 && argv[1] == "-p")) {
        for (const auto& [sig, cmd] : state.traps)
            std::cout << "trap -- '" << cmd << "' " << sig << "\n";
        return 0;
    }
    if (argv[1] == "-l") {
        std::cout << " 1) SIGHUP\t 2) SIGINT\t 3) SIGQUIT\t 4) SIGILL\t 5) SIGTRAP\n"
                  << " 6) SIGABRT\t 8) SIGFPE\t 9) SIGKILL\t10) SIGBUS\t11) SIGSEGV\n"
                  << "13) SIGPIPE\t14) SIGALRM\t15) SIGTERM\t17) SIGSTOP\t18) SIGTSTP\n"
                  << "19) SIGCONT\t20) SIGCHLD\t21) SIGTTIN\t22) SIGTTOU\t28) SIGWINCH\n"
                  << "30) SIGUSR1\t31) SIGUSR2\n";
        return 0;
    }
    if (argv[1] == "-p" || argv[1] == "-P") {
        bool actionOnly = (argv[1] == "-P");
        for (size_t i = 2; i < argv.size(); i++) {
            std::string s = normSigName(argv[i]);
            auto it = state.traps.find(s);
            if (it != state.traps.end()) {
                if (actionOnly) std::cout << it->second << "\n";
                else std::cout << "trap -- '" << it->second << "' " << s << "\n";
            }
        }
        return 0;
    }
    if (argv.size() == 2) {
        state.traps.erase(normSigName(argv[1]));
        return 0;
    }
    std::string action = argv[1];
    size_t start = 2;
    if (action == "--" && argv.size() >= 3) { action = argv[2]; start = 3; }
    for (size_t i = start; i < argv.size(); i++) {
        std::string sig = normSigName(argv[i]);
        if (action == "-") state.traps.erase(sig);
        else state.traps[sig] = action;
    }
    return 0;
}

int b_declare(const std::vector<std::string>& argv, ShellState& state) {
    bool isArr = false, isAssoc = false, isInt = false, isRo = false, isExp = false;
    bool clearInt = false, clearExp = false, clearRef = false, clearUnique = false;
    bool isGlobal = false, isLower = false, clearLower = false, isUpper = false, clearUpper = false, isRef = false;
    bool isPrint = false, isFuncs = false, isFuncNames = false;
    bool isUnique = false, isTie = false;
    bool inFunc = !state.localScopes.empty();

    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i] != "--") {
        bool enable = (argv[i][0] == '-');
        for (size_t k = 1; k < argv[i].size(); k++) {
            switch (argv[i][k]) {
                case 'a': isArr = enable; break;
                case 'A': isAssoc = enable; break;
                case 'i': if (enable) { isInt = true; clearInt = false; } else { isInt = false; clearInt = true; } break;
                case 'r': isRo = enable; break;
                case 'x': if (enable) { isExp = true; clearExp = false; } else { isExp = false; clearExp = true; } break;
                case 'g': isGlobal = enable; break;
                case 'l': if (enable) { isLower = true; clearLower = false; } else { isLower = false; clearLower = true; } break;
                case 'u': if (enable) { isUpper = true; clearUpper = false; } else { isUpper = false; clearUpper = true; } break;
                case 'n': if (enable) { isRef = true; clearRef = false; } else { isRef = false; clearRef = true; } break;
                case 'p': isPrint = enable; break;
                case 'f': isFuncs = enable; break;
                case 'F': isFuncNames = enable; break;
                case 'U': if (enable) { isUnique = true; clearUnique = false; } else { isUnique = false; clearUnique = true; } break;
                case 'T': isTie = enable; break;
                case 'H': break; // zsh hide-value flag
                default: break;
            }
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;

    // Zsh `typeset -T SCALAR[=val] array [sep]` — tie scalar and array!
    if (isTie && i + 1 < argv.size()) {
        std::string scSpec = argv[i];
        std::string arSpec = argv[i + 1];
        std::string sep = (i + 2 < argv.size() && !argv[i + 2].empty()) ? argv[i + 2] : ":";
        size_t scEq = scSpec.find('=');
        std::string scName = (scEq == std::string::npos) ? scSpec : scSpec.substr(0, scEq);
        size_t arEq = arSpec.find('=');
        std::string arName = (arEq == std::string::npos) ? arSpec : arSpec.substr(0, arEq);
        state.tiedScalars[scName] = {arName, sep};
        state.tiedArrays[arName] = {scName, sep};
        if (isUnique) state.uniqueArrays.insert(arName);
        if (isExp) state.exportedVars.insert(scName);
        if (scEq != std::string::npos) {
            state.vars[scName] = scSpec.substr(scEq + 1);
            if (isExp) ::setenv(scName.c_str(), state.vars[scName].c_str(), 1);
            syncTiedScalarToArray(scName, state);
        } else if (arEq != std::string::npos && arEq + 1 < arSpec.size() && arSpec[arEq + 1] == '\x1c') {
            state.arrays[arName] = parseSparseArrayLiteral(arSpec.substr(arEq + 2), state);
            syncTiedArrayToScalar(arName, state);
        } else if (state.vars.count(scName) || getenv(scName.c_str())) {
            syncTiedScalarToArray(scName, state);
        } else {
            syncTiedArrayToScalar(arName, state);
        }
        return 0;
    }

    if (isFuncNames || isFuncs) {
        if (i >= argv.size()) {
            std::vector<std::string> fns;
            for (const auto& kv : state.functions) fns.push_back(kv.first);
            std::sort(fns.begin(), fns.end());
            for (const auto& f : fns) {
                if (isFuncNames) std::cout << "declare -f " << f << "\n";
                else {
                    auto sit = state.funcSources.find(f);
                    std::cout << f << " () \n" << (sit != state.funcSources.end() && !sit->second.empty() ? sit->second : "{\n    :\n}") << "\n";
                }
            }
            return 0;
        }
        int rc = 0;
        for (; i < argv.size(); i++) {
            if (!state.functions.count(argv[i])) { rc = 1; continue; }
            if (isFuncNames) {
                std::cout << argv[i] << "\n";
            } else {
                auto sit = state.funcSources.find(argv[i]);
                std::cout << argv[i] << " () \n" << (sit != state.funcSources.end() && !sit->second.empty() ? sit->second : "{\n    :\n}") << "\n";
            }
        }
        return rc;
    }

    if (isPrint || i >= argv.size()) {
        auto escDecl = [](const std::string& s) {
            std::string out = "\"";
            for (char c : s) {
                if (c == '"' || c == '\\' || c == '$' || c == '`') out += '\\';
                out += c;
            }
            out += "\"";
            return out;
        };
        auto attrFlags = [&](const std::string& n, char kindFlag) {
            std::string fl;
            if (kindFlag) fl += kindFlag;
            if (state.integerVars.count(n)) fl += 'i';
            if (state.lowerVars.count(n)) fl += 'l';
            if (state.namerefs.count(n)) fl += 'n';
            if (state.readonlyVars.count(n)) fl += 'r';
            if (state.upperVars.count(n)) fl += 'u';
            if (state.exportedVars.count(n)) fl += 'x';
            return fl.empty() ? "--" : ("-" + fl);
        };
        auto printOne = [&](const std::string& n) -> bool {
            if (state.assocArrays.count(n)) {
                std::cout << "declare " << attrFlags(n, 'A') << " " << n << "=(";
                for (const auto& [k, v] : state.assocArrays.at(n))
                    std::cout << "[" << k << "]=" << escDecl(v) << " ";
                std::cout << ")\n";
                return true;
            }
            if (state.arrays.count(n)) {
                std::cout << "declare " << attrFlags(n, 'a') << " " << n << "=(";
                for (const auto& [idx, val] : state.arrays.at(n).elems)
                    std::cout << "[" << idx << "]=" << escDecl(val) << " ";
                std::cout << ")\n";
                return true;
            }
            if (state.namerefs.count(n)) {
                std::cout << "declare " << attrFlags(n, 0) << " " << n << "=" << escDecl(state.namerefs.at(n)) << "\n";
                return true;
            }
            if (state.vars.count(n)) {
                std::cout << "declare " << attrFlags(n, 0) << " " << n << "=" << escDecl(state.vars.at(n)) << "\n";
                return true;
            }
            return false;
        };
        if (i < argv.size()) {
            int rc = 0;
            for (; i < argv.size(); i++) if (!printOne(argv[i])) rc = 1;
            return rc;
        }
        for (const auto& kv : state.vars) {
            if (isRo && !state.readonlyVars.count(kv.first)) continue;
            if (isExp && !state.exportedVars.count(kv.first)) continue;
            if (isInt && !state.integerVars.count(kv.first)) continue;
            printOne(kv.first);
        }
        return 0;
    }

    int rc = 0;
    for (; i < argv.size(); i++) {
        const std::string& arg = argv[i];
        size_t eq = arg.find('=');
        bool append = (eq != std::string::npos && eq > 0 && arg[eq - 1] == '+');
        std::string name = (eq == std::string::npos) ? arg : arg.substr(0, append ? eq - 1 : eq);
        if (name.empty()) continue;

        if (inFunc && !isGlobal) saveLocalVar(name, state);
        if (state.readonlyVars.count(name) && eq != std::string::npos) {
            std::cerr << "declare: " << name << ": readonly variable\n";
            rc = 1;
            continue;
        }
        if (isInt) state.integerVars.insert(name);
        else if (clearInt) state.integerVars.erase(name);
        if (isLower) { state.lowerVars.insert(name); state.upperVars.erase(name); }
        else if (clearLower) state.lowerVars.erase(name);
        if (isUpper) { state.upperVars.insert(name); state.lowerVars.erase(name); }
        else if (clearUpper) state.upperVars.erase(name);
        if (clearRef) state.namerefs.erase(name);
        if (clearExp) { state.exportedVars.erase(name); ::unsetenv(name.c_str()); }
        if (clearUnique) state.uniqueArrays.erase(name);
        if (isUnique) {
            state.uniqueArrays.insert(name);
            if (name == "path" && !state.arrays.count("path")) syncTiedScalarToArray("PATH", state);
            dedupArrayIfUnique(name, state);
            syncTiedArrayToScalar(name, state);
        }
        if (isAssoc) { state.assocArrays[name]; state.arrays.erase(name); state.unsetLocalVars.erase(name); }
        else if (isArr) { state.arrays[name]; state.assocArrays.erase(name); state.unsetLocalVars.erase(name); }

        if (eq != std::string::npos) {
            state.unsetLocalVars.erase(name);
            std::string rhs = arg.substr(eq + 1);
            if (!rhs.empty() && rhs[0] == '\x1c') {
                std::string body = rhs.substr(1);
                if (isAssoc || state.assocArrays.count(name)) {
                    auto pairs = parseAssocLiteral(body, state);
                    if (!append) state.assocArrays[name].clear();
                    for (auto& [k, v] : pairs) state.assocArrays[name][k] = v;
                } else {
                    auto sa = parseSparseArrayLiteral(body, state);
                    if (!append) state.arrays[name] = std::move(sa);
                    else state.arrays[name].append(sa);
                    syncTiedArrayToScalar(name, state);
                    if (!state.arrays[name].empty()) state.vars[name] = state.arrays[name].firstVal();
                }
            } else {
                std::string val = rhs;
                if (isRef) {
                    state.namerefs[name] = val;
                } else {
                    if (isLower || state.lowerVars.count(name)) for (char& c : val) c = (char)std::tolower((unsigned char)c);
                    if (isUpper || state.upperVars.count(name)) for (char& c : val) c = (char)std::toupper((unsigned char)c);
                    if (isInt || state.integerVars.count(name)) {
                        long long rhsNum = evalArithExpr(val, state);
                        if (append) {
                            long long curNum = evalArithExpr(getScalarVar(name, state), state);
                            rhsNum = curNum + rhsNum;
                        }
                        val = std::to_string(rhsNum);
                    } else if (append) {
                        val = getScalarVar(name, state) + val;
                        if (isLower || state.lowerVars.count(name)) for (char& c : val) c = (char)std::tolower((unsigned char)c);
                        if (isUpper || state.upperVars.count(name)) for (char& c : val) c = (char)std::toupper((unsigned char)c);
                    }
                    state.arrays.erase(name);
                    state.assocArrays.erase(name);
                    state.vars[name] = val;
                    if (isExp || state.exportedVars.count(name)) {
                        state.exportedVars.insert(name);
                        ::setenv(name.c_str(), val.c_str(), 1);
                    }
                    syncTiedScalarToArray(name, state);
                }
            }
        } else {
            if (inFunc && !isGlobal && !isArr && !isAssoc && !isExp && !isRo) {
                state.vars.erase(name);
                state.arrays.erase(name);
                state.assocArrays.erase(name);
                ::unsetenv(name.c_str());
                state.unsetLocalVars.insert(name);
            }
            if (isExp) {
                state.exportedVars.insert(name);
                if (state.vars.count(name)) ::setenv(name.c_str(), state.vars[name].c_str(), 1);
            }
        }
        if (isRo) state.readonlyVars.insert(name);
    }
    return rc;
}

int b_readonly(const std::vector<std::string>& argv, ShellState& state) {
    std::vector<std::string> fwd{"declare", "-r", "-g"};
    fwd.insert(fwd.end(), argv.begin() + 1, argv.end());
    return b_declare(fwd, state);
}

int b_shopt(const std::vector<std::string>& argv, ShellState& state) {
    bool setFlag = false, unsetFlag = false, quiet = false, printForm = false, setOForm = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        for (size_t k = 1; k < argv[i].size(); k++) {
            if (argv[i][k] == 's') setFlag = true;
            else if (argv[i][k] == 'u') unsetFlag = true;
            else if (argv[i][k] == 'q') quiet = true;
            else if (argv[i][k] == 'p') printForm = true;
            else if (argv[i][k] == 'o') setOForm = true;
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;

    if (setOForm) {
        // `shopt -o` operates on `set -o` options
        auto getSetO = [&](const std::string& o, bool& val) -> bool {
            if (o == "allexport") { val = state.optAllexport; return true; }
            if (o == "braceexpand") { val = state.optBraceexpand; return true; }
            if (o == "emacs") { val = state.optEmacs; return true; }
            if (o == "errexit") { val = state.errexit; return true; }
            if (o == "errtrace") { val = state.optErrtrace; return true; }
            if (o == "functrace") { val = state.optFunctrace; return true; }
            if (o == "hashall") { val = state.optHashall; return true; }
            if (o == "history") { val = state.optHistory; return true; }
            if (o == "monitor") { val = state.optMonitor || state.inInteractive; return true; }
            if (o == "noclobber") { val = state.optNoclobber; return true; }
            if (o == "noglob") { val = state.optNoglob; return true; }
            if (o == "nounset") { val = state.nounset; return true; }
            if (o == "pipefail") { val = state.pipefail; return true; }
            if (o == "posix") { val = state.optPosix; return true; }
            if (o == "vi" || o == "nvim") { val = state.optVi; return true; }
            if (o == "xtrace") { val = state.xtrace; return true; }
            return false;
        };
        auto setSetO = [&](const std::string& o, bool v) -> bool {
            if (o == "allexport") state.optAllexport = v;
            else if (o == "braceexpand") state.optBraceexpand = v;
            else if (o == "emacs") { state.optEmacs = v; if (v) { state.optVi = false; state.shellOpts["keymap_vi"] = false; } }
            else if (o == "errexit") state.errexit = v;
            else if (o == "errtrace") state.optErrtrace = v;
            else if (o == "functrace") state.optFunctrace = v;
            else if (o == "hashall") state.optHashall = v;
            else if (o == "history") state.optHistory = v;
            else if (o == "monitor") state.optMonitor = v;
            else if (o == "noclobber") state.optNoclobber = v;
            else if (o == "noglob") state.optNoglob = v;
            else if (o == "nounset") state.nounset = v;
            else if (o == "pipefail") state.pipefail = v;
            else if (o == "posix") state.optPosix = v;
            else if (o == "vi" || o == "nvim") { state.optVi = v; state.shellOpts["keymap_vi"] = v; if (v) state.optEmacs = false; }
            else if (o == "xtrace") state.xtrace = v;
            else return false;
            return true;
        };
        static const std::vector<std::string> kSetOs = {
            "allexport","braceexpand","emacs","errexit","errtrace","functrace",
            "hashall","history","monitor","noclobber","noglob","nounset","nvim","pipefail","posix","vi","xtrace"
        };
        if (i >= argv.size()) {
            for (const auto& o : kSetOs) {
                bool v = false; getSetO(o, v);
                if (!quiet) {
                    if (printForm) std::cout << "set " << (v ? "-o " : "+o ") << o << "\n";
                    else std::cout << o << "\t" << (v ? "on" : "off") << "\n";
                }
            }
            return 0;
        }
        int rc = 0;
        for (; i < argv.size(); i++) {
            bool v = false;
            if (!getSetO(argv[i], v)) {
                if (!quiet) std::cerr << "shopt: " << argv[i] << ": invalid shell option name\n";
                rc = 1; continue;
            }
            if (setFlag) setSetO(argv[i], true);
            else if (unsetFlag) setSetO(argv[i], false);
            else {
                if (!quiet) {
                    if (printForm) std::cout << "set " << (v ? "-o " : "+o ") << argv[i] << "\n";
                    else std::cout << argv[i] << "\t" << (v ? "on" : "off") << "\n";
                }
                if (!v) rc = 1;
            }
        }
        return rc;
    }

    static const std::vector<std::pair<std::string, bool>> kBashShoptDefaults = {
        {"assoc_expand_once", false}, {"autocd", false}, {"cdable_vars", false}, {"cdspell", false},
        {"checkhash", false}, {"checkjobs", false}, {"checkwinsize", true}, {"cmdhist", true},
        {"compat31", false}, {"compat32", false}, {"compat40", false}, {"compat41", false},
        {"compat42", false}, {"compat43", false}, {"compat44", false}, {"complete_fullquote", true},
        {"direxpand", false}, {"dirspell", false}, {"dotglob", false}, {"execfail", false},
        {"expand_aliases", true}, {"extdebug", false}, {"extglob", false}, {"extquote", true},
        {"failglob", false}, {"force_fignore", true}, {"globasciiranges", true}, {"globskipdots", true},
        {"globstar", false}, {"gnu_errfmt", false}, {"histappend", false}, {"histreedit", false},
        {"histverify", false}, {"hostcomplete", true}, {"huponexit", false}, {"inherit_errexit", false},
        {"interactive_comments", true}, {"lastpipe", false}, {"lithist", false},
        {"localvar_inherit", false}, {"localvar_unset", false}, {"login_shell", false},
        {"mailwarn", false}, {"no_empty_cmd_completion", false}, {"nocaseglob", false},
        {"nocasematch", false}, {"noexpand_translation", false}, {"nullglob", false},
        {"patsub_replacement", true}, {"progcomp", true}, {"progcomp_alias", false},
        {"promptvars", true}, {"restricted_shell", false}, {"shift_verbose", false},
        {"sourcepath", true}, {"varredir_close", false}, {"xpg_echo", false}
    };
    auto findKnown = [&](const std::string& raw, bool& defVal) -> bool {
        std::string nm = normOptName(raw);
        for (const auto& [k, d] : kBashShoptDefaults) {
            if (normOptName(k) == nm) { defVal = d; return true; }
        }
        return false;
    };
    auto getShopt = [&](const std::string& raw, bool defVal) -> bool {
        std::string nm = normOptName(raw);
        auto it = state.shellOpts.find(nm);
        return it != state.shellOpts.end() ? it->second : defVal;
    };

    if (i >= argv.size()) {
        for (const auto& [k, d] : kBashShoptDefaults) {
            bool v = getShopt(k, d);
            if (setFlag && !v) continue;
            if (unsetFlag && v) continue;
            if (!quiet) {
                if (printForm) std::cout << "shopt " << (v ? "-s " : "-u ") << k << "\n";
                else std::cout << k << "\t" << (v ? "on" : "off") << "\n";
            }
        }
        return 0;
    }
    int rc = 0;
    for (; i < argv.size(); i++) {
        bool defVal = false;
        if (!findKnown(argv[i], defVal)) {
            if (!quiet) std::cerr << "shopt: " << argv[i] << ": invalid shell option name\n";
            rc = 1;
            continue;
        }
        std::string opt = normOptName(argv[i]);
        if (setFlag) state.shellOpts[opt] = true;
        else if (unsetFlag) state.shellOpts[opt] = false;
        else {
            bool on = getShopt(argv[i], defVal);
            if (!quiet) {
                if (printForm) std::cout << "shopt " << (on ? "-s " : "-u ") << argv[i] << "\n";
                else std::cout << argv[i] << "\t" << (on ? "on" : "off") << "\n";
            }
            if (!on) rc = 1;
        }
    }
    return rc;
}

int b_umask(const std::vector<std::string>& argv, ShellState&) {
    if (argv.size() == 1 || (argv.size() == 2 && argv[1] == "-p")) {
        mode_t cur = ::umask(0);
        ::umask(cur);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%04o", (unsigned)cur);
        if (argv.size() == 2) std::cout << "umask " << buf << "\n";
        else std::cout << buf << "\n";
        return 0;
    }
    char* end = nullptr;
    long m = std::strtol(argv[1].c_str(), &end, 8);
    if (end != argv[1].c_str() && *end == '\0' && m >= 0 && m <= 0777) {
        ::umask((mode_t)m);
        return 0;
    }
    return 1;
}

int b_getopts(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 3) { std::cerr << "getopts: usage: getopts optstring name [args...]\n"; return 2; }
    const std::string& optspec = argv[1];
    const std::string& varName = argv[2];
    bool silent = (!optspec.empty() && optspec[0] == ':');

    std::vector<std::string> params;
    if (argv.size() > 3) params.assign(argv.begin() + 3, argv.end());
    else if (!state.argStack.empty()) params = state.argStack.back();

    long optind = 1;
    if (auto it = state.vars.find("OPTIND"); it != state.vars.end() && !it->second.empty())
        optind = std::max(1L, std::strtol(it->second.c_str(), nullptr, 10));
    size_t& charPos = state.getoptsCharPos;
    long& lastOptind = state.getoptsLastOptind;
    if (optind != lastOptind || charPos < 1) charPos = 1;
    lastOptind = optind;

    if ((size_t)optind > params.size()) {
        state.vars[varName] = "?";
        state.vars.erase("OPTARG");
        charPos = 1;
        return 1;
    }
    const std::string& cur = params[(size_t)optind - 1];
    if (cur.size() < 2 || cur[0] != '-' || cur == "--") {
        if (cur == "--") { state.vars["OPTIND"] = std::to_string(optind + 1); lastOptind = optind + 1; }
        state.vars[varName] = "?";
        state.vars.erase("OPTARG");
        charPos = 1;
        return 1;
    }
    if (charPos >= cur.size()) charPos = 1;
    char opt = cur[charPos];
    size_t specPos = optspec.find(opt, silent ? 1 : 0);
    if (specPos == std::string::npos || opt == ':') {
        if (silent) { state.vars[varName] = "?"; state.vars["OPTARG"] = std::string(1, opt); }
        else { std::cerr << "getopts: illegal option -- " << opt << "\n"; state.vars[varName] = "?"; state.vars.erase("OPTARG"); }
        if (charPos + 1 < cur.size()) charPos++;
        else { charPos = 1; state.vars["OPTIND"] = std::to_string(optind + 1); lastOptind = optind + 1; }
        return 0;
    }
    bool needsArg = (specPos + 1 < optspec.size() && optspec[specPos + 1] == ':');
    state.vars[varName] = std::string(1, opt);
    if (needsArg) {
        if (charPos + 1 < cur.size()) {
            state.vars["OPTARG"] = cur.substr(charPos + 1);
            charPos = 1;
            state.vars["OPTIND"] = std::to_string(optind + 1);
            lastOptind = optind + 1;
        } else if ((size_t)optind < params.size()) {
            state.vars["OPTARG"] = params[(size_t)optind];
            charPos = 1;
            state.vars["OPTIND"] = std::to_string(optind + 2);
            lastOptind = optind + 2;
        } else {
            if (silent) { state.vars[varName] = ":"; state.vars["OPTARG"] = std::string(1, opt); }
            else { std::cerr << "getopts: option requires an argument -- " << opt << "\n"; state.vars[varName] = "?"; state.vars.erase("OPTARG"); }
            charPos = 1;
            state.vars["OPTIND"] = std::to_string(optind + 1);
            lastOptind = optind + 1;
        }
    } else {
        state.vars.erase("OPTARG");
        if (charPos + 1 < cur.size()) charPos++;
        else { charPos = 1; state.vars["OPTIND"] = std::to_string(optind + 1); lastOptind = optind + 1; }
    }
    return 0;
}

int b_hash(const std::vector<std::string>& argv, ShellState&) {
    if (argv.size() >= 2 && argv[1] == "-r") {
        rebuildCommandCache();
        arkcomplete::clearCache();
    }
    return 0;
}

int b_wait(const std::vector<std::string>& argv, ShellState& state) {
    BlockSigchld guard;
    bool waitNext = false;
    std::string pidVar;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-n") waitNext = true;
        else if (argv[i] == "-p" && i + 1 < argv.size()) pidVar = argv[++i];
        else if (argv[i] == "-f") {}
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (waitNext) {
        if (!state.reapedChildStatus.empty()) {
            auto it = state.reapedChildStatus.begin();
            pid_t p = it->first;
            int rc = it->second;
            state.reapedChildStatus.erase(it);
            if (!pidVar.empty()) state.vars[pidVar] = std::to_string(p);
            return rc;
        }
        int st = 0;
        pid_t p = waitpidRetry(-1, &st, 0);
        if (p <= 0) return 127;
        if (!pidVar.empty()) state.vars[pidVar] = std::to_string(p);
        return WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
    }
    if (i >= argv.size()) {
        state.reapedChildStatus.clear();
        if (state.jobs) {
            for (Job* j : state.jobs->all()) {
                for (pid_t pid : j->pids) { int st = 0; waitpidRetry(pid, &st, 0); }
            }
            state.jobs->drainSignalQueue();
        }
        return 0;
    }
    int lastRc = 0;
    for (; i < argv.size(); i++) {
        pid_t pid = (pid_t)std::strtol(argv[i].c_str(), nullptr, 10);
        if (pid <= 0) continue;
        if (auto rit = state.reapedChildStatus.find(pid); rit != state.reapedChildStatus.end()) {
            if (!pidVar.empty()) state.vars[pidVar] = std::to_string(pid);
            lastRc = rit->second;
            state.reapedChildStatus.erase(rit);
            continue;
        }
        int st = 0;
        if (waitpidRetry(pid, &st, 0) > 0) {
            if (!pidVar.empty()) state.vars[pidVar] = std::to_string(pid);
            lastRc = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
        } else lastRc = 127;
    }
    return lastRc;
}

int b_kill(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) { std::cerr << "kill: usage: kill [-s sig|-N] pid...\n"; return 2; }
    if (argv[1] == "-l" || argv[1] == "-L") {
        if (argv.size() >= 3) {
            for (size_t k = 2; k < argv.size(); k++) {
                if (std::isdigit((unsigned char)argv[k][0])) {
                    int n = std::atoi(argv[k].c_str());
                    if (n > 128) n -= 128;
                    if (n == SIGHUP) std::cout << "HUP\n";
                    else if (n == SIGINT) std::cout << "INT\n";
                    else if (n == SIGQUIT) std::cout << "QUIT\n";
                    else if (n == SIGKILL) std::cout << "KILL\n";
                    else if (n == SIGTERM) std::cout << "TERM\n";
                    else if (n == SIGSTOP) std::cout << "STOP\n";
                    else if (n == SIGTSTP) std::cout << "TSTP\n";
                    else if (n == SIGCONT) std::cout << "CONT\n";
                    else if (n == SIGUSR1) std::cout << "USR1\n";
                    else if (n == SIGUSR2) std::cout << "USR2\n";
                    else if (n == SIGALRM) std::cout << "ALRM\n";
                    else if (n == SIGPIPE) std::cout << "PIPE\n";
                    else if (n == SIGWINCH) std::cout << "WINCH\n";
                    else return 1;
                } else {
                    int n = parseSignalNum(argv[k]);
                    if (n < 0) return 1;
                    std::cout << n << "\n";
                }
            }
            return 0;
        }
        std::cout << " 1) SIGHUP\t 2) SIGINT\t 3) SIGQUIT\t 9) SIGKILL\t15) SIGTERM\n"
                  << "17) SIGSTOP\t18) SIGTSTP\t19) SIGCONT\t28) SIGWINCH\t30) SIGUSR1\t31) SIGUSR2\n";
        return 0;
    }
    int sig = SIGTERM;
    size_t i = 1;
    if (argv[i] == "-s" && i + 1 < argv.size()) {
        sig = parseSignalNum(argv[i + 1]); i += 2;
    } else if (!argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        sig = parseSignalNum(argv[i]); i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (sig < 0) { std::cerr << "kill: invalid signal\n"; return 1; }
    int rc = 0;
    for (; i < argv.size(); i++) {
        pid_t target = 0;
        if (!argv[i].empty() && argv[i][0] == '%' && state.jobs) {
            int jid = std::atoi(argv[i].c_str() + 1);
            Job* j = state.jobs->find(jid);
            if (j) target = -j->pgid;
        } else {
            target = (pid_t)std::strtol(argv[i].c_str(), nullptr, 10);
        }
        // Reap any already-exited direct child before checking/signaling it:
        // on POSIX, `kill(zombie, 0)` reports alive until reaped, which would
        // spin `while kill -0 $pid; do ...; done` loops inside subshells where
        // SIGCHLD is SIG_DFL. Save the exit status so a later `wait $pid` gets it.
        if (target > 0) {
            int zst = 0;
            if (waitpid(target, &zst, WNOHANG) == target) {
                int zrc = WIFEXITED(zst) ? WEXITSTATUS(zst)
                                         : (WIFSIGNALED(zst) ? 128 + WTERMSIG(zst) : 1);
                state.reapedChildStatus[target] = zrc;
            }
        }
        if (target == 0 || ::kill(target, sig) != 0) {
            std::cerr << "kill: (" << argv[i] << ") - " << std::strerror(errno) << "\n";
            rc = 1;
        }
    }
    return rc;
}

int b_mapfile(const std::vector<std::string>& argv, ShellState& state) {
    bool stripNl = false;
    char delim = '\n';
    long maxCount = -1, skipCount = 0;
    long long origin = 0;
    bool hasOrigin = false;
    int readFd = STDIN_FILENO;
    std::string callback;
    long quantum = 5000;
    std::string arrName = "MAPFILE";
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "--") { if (i + 1 < argv.size()) arrName = argv[i + 1]; break; }
        if (argv[i] == "-t") stripNl = true;
        else if (argv[i] == "-d" && i + 1 < argv.size()) { const std::string& d = argv[++i]; delim = d.empty() ? '\0' : d[0]; }
        else if (argv[i] == "-n" && i + 1 < argv.size()) maxCount = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if (argv[i] == "-s" && i + 1 < argv.size()) skipCount = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if (argv[i] == "-O" && i + 1 < argv.size()) { origin = std::strtoll(argv[++i].c_str(), nullptr, 10); hasOrigin = true; }
        else if (argv[i] == "-u" && i + 1 < argv.size()) readFd = std::atoi(argv[++i].c_str());
        else if (argv[i] == "-C" && i + 1 < argv.size()) callback = argv[++i];
        else if (argv[i] == "-c" && i + 1 < argv.size()) quantum = std::max(1L, std::strtol(argv[++i].c_str(), nullptr, 10));
        else if (!argv[i].empty() && argv[i][0] != '-') arrName = argv[i];
    }
    if (state.readonlyVars.count(arrName)) {
        std::cerr << "mapfile: " << arrName << ": readonly variable\n";
        return 1;
    }
    auto& arr = state.arrays[arrName];
    if (!hasOrigin) arr.clear();
    long long outIdx = origin;
    long readCount = 0, skipped = 0;
    std::string cur;
    auto pushLine = [&](std::string item) {
        if (skipped < skipCount) { skipped++; return; }
        if (maxCount >= 0 && readCount >= maxCount) return;
        arr.set(outIdx, item);
        if (!callback.empty() && ((readCount + 1) % quantum == 0)) {
            execSourceInState(callback + " " + std::to_string(outIdx) + " " + shellQuoteSingle(item), state, false);
        }
        outIdx++;
        readCount++;
    };
    for (;;) {
        char c;
        ssize_t n = ::read(readFd, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!cur.empty()) pushLine(cur);
            break;
        }
        if (c == delim) {
            if (!stripNl && delim != '\0') cur += delim;
            pushLine(cur);
            cur.clear();
            if (maxCount >= 0 && readCount >= maxCount) break;
        } else {
            cur += c;
        }
    }
    if (arr.has(0)) state.vars[arrName] = arr.get(0);
    else if (!arr.empty()) state.vars[arrName] = arr.firstVal();
    else state.vars.erase(arrName);
    return 0;
}

int b_time(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) return 0;
    std::string cmd;
    for (size_t i = 1; i < argv.size(); i++) {
        if (i > 1) cmd += " ";
        cmd += shellQuoteSingle(argv[i]);
    }
    auto t0 = std::chrono::steady_clock::now();
    int rc = execSourceInState(cmd, state, false);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "\nreal\t%.3fs\n", ms / 1000.0);
    std::cerr << buf;
    return rc;
}

// ── Zsh Compatibility Builtins ───────────────────────────────────────────────
static void activateLocalOpts(ShellState& state) {
    if (state.localOptScopes.empty()) return;
    auto& frame = state.localOptScopes.back();
    if (!frame.active) {
        frame.active = true;
        frame.zshIndexMode = state.zshIndexMode;
        frame.pipefail = state.pipefail;
        frame.errexit = state.errexit;
        frame.nounset = state.nounset;
        frame.xtrace = state.xtrace;
        frame.shellOpts = state.shellOpts;
    }
}

static int setZshOpt(const std::vector<std::string>& argv, ShellState& state, bool enable) {
    if (!arkcompat::zshEnabled()) return 0;
    if (argv.size() == 1) {
        for (const auto& [k, v] : state.shellOpts) if (v) std::cout << k << "\n";
        return 0;
    }
    // Zsh options whose canonical name literally begins with "no": do NOT blindly
    // strip the leading "no" (otherwise `setopt nounset` would invert to `unset=false`!).
    static const auto isCanonicalNoOpt = [](const std::string& o) {
        return o == "nounset" || o == "nomatch" || o == "notify" || o == "noclobber" ||
               o == "noexec" || o == "noglob" || o == "nobadpattern";
    };
    for (size_t i = 1; i < argv.size(); i++) {
        std::string opt = normOptName(argv[i]);
        bool val = enable;
        if (opt == "unset") { opt = "nounset"; val = !val; }
        else if (!isCanonicalNoOpt(opt) && opt.rfind("no", 0) == 0 && opt.size() > 2) {
            val = !val;
            opt = opt.substr(2);
        }
        if (opt == "localoptions" && val) activateLocalOpts(state);
        state.shellOpts[opt] = val;
        if (opt == "pipefail") state.pipefail = val;
        else if (opt == "errexit") state.errexit = val;
        else if (opt == "nounset") state.nounset = val;
        else if (opt == "xtrace") state.xtrace = val;
        else if (opt == "ksharrays") state.zshIndexMode = !val;
        else if (opt == "nullglob") state.shellOpts["nullglob"] = val;
        else if (opt == "globdots") state.shellOpts["dotglob"] = val;
    }
    return 0;
}

int b_setopt(const std::vector<std::string>& argv, ShellState& state) { return setZshOpt(argv, state, true); }
int b_unsetopt(const std::vector<std::string>& argv, ShellState& state) { return setZshOpt(argv, state, false); }

int b_emulate(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 0;
    bool localFlag = false;
    std::string mode, cmdStr;
    bool hasCmd = false;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "-c" && i + 1 < argv.size()) {
            hasCmd = true;
            cmdStr = argv[++i];
            continue;
        }
        if (!argv[i].empty() && argv[i][0] == '-') {
            if (argv[i].find('L') != std::string::npos) localFlag = true;
            continue;
        }
        mode = argv[i];
    }
    if (hasCmd) {
        bool prevIdx = state.zshIndexMode;
        bool prevPipefail = state.pipefail, prevErrexit = state.errexit;
        bool prevNounset = state.nounset, prevXtrace = state.xtrace;
        auto prevOpts = state.shellOpts;
        if (mode == "zsh") state.zshIndexMode = true;
        else if (mode == "sh" || mode == "bash" || mode == "ksh") state.zshIndexMode = false;
        int rc = execSourceInState(cmdStr, state, /*retainAst=*/true);
        state.zshIndexMode = prevIdx;
        state.pipefail = prevPipefail; state.errexit = prevErrexit;
        state.nounset = prevNounset; state.xtrace = prevXtrace;
        state.shellOpts = std::move(prevOpts);
        return rc;
    }
    if (localFlag) activateLocalOpts(state);
    if (mode.empty() && !localFlag) {
        std::cout << (state.shellOpts["ksharrays"] ? "sh" : "zsh") << "\n";
        return 0;
    }
    if (mode == "zsh") { state.zshIndexMode = true; state.shellOpts["ksharrays"] = false; state.shellOpts["_ark_emulate_set"] = true; }
    else if (mode == "sh" || mode == "bash" || mode == "ksh") { state.zshIndexMode = false; state.shellOpts["ksharrays"] = true; state.shellOpts["_ark_emulate_set"] = true; }
    return 0;
}

int b_autoload(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 0;
    const auto& reg = builtinRegistry();
    for (size_t i = 1; i < argv.size(); i++) {
        if (!argv[i].empty() && argv[i][0] == '-') continue; // -U, -z, -X, -k, --
        // Built-in Zsh stdlib shims (colors, compinit, vcs_info, is-at-least, add-zsh-hook)
        // stay handled directly by the native builtin unless shadowed in user fpath.
        if (reg.count(argv[i])) continue;
        state.autoloadFuncs.insert(argv[i]);
    }
    return 0;
}

static bool lookupZstyleValue(const ShellState& state, const std::string& ctx, const std::string& style, std::string& valOut) {
    // Exact key match first
    std::string exactKey = ctx + " " + style;
    if (auto it = state.zstyles.find(exactKey); it != state.zstyles.end()) {
        valOut = it->second;
        return true;
    }
    // Pattern match: stored key is "<ctxPat> <styleName>" — pick most specific (longest pattern)
    size_t bestLen = 0;
    bool found = false;
    for (const auto& [k, v] : state.zstyles) {
        size_t sp = k.find(' ');
        if (sp == std::string::npos) continue;
        std::string kPat = k.substr(0, sp);
        std::string kStyle = k.substr(sp + 1);
        if (kStyle != style) continue;
        if (zshGlobMatch(kPat, ctx) && (!found || kPat.size() > bestLen)) {
            bestLen = kPat.size();
            valOut = v;
            found = true;
        }
    }
    return found;
}

int b_zstyle(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 0;
    if (argv.size() == 1 || argv[1] == "-L") {
        std::string ctxPat = (argv.size() >= 3) ? argv[2] : "";
        std::string stPat  = (argv.size() >= 4) ? argv[3] : "";
        for (const auto& [k, v] : state.zstyles) {
            size_t sp = k.find(' ');
            std::string kc = sp == std::string::npos ? k : k.substr(0, sp);
            std::string ks = sp == std::string::npos ? "" : k.substr(sp + 1);
            if (!ctxPat.empty() && !zshGlobMatch(ctxPat, kc)) continue;
            if (!stPat.empty() && ks != stPat) continue;
            std::cout << "zstyle " << k << " " << v << "\n";
        }
        return 0;
    }
    const std::string& flag = argv[1];
    if (flag == "-d") {
        if (argv.size() == 2) { state.zstyles.clear(); return 0; }
        if (argv.size() >= 4) {
            for (size_t si = 3; si < argv.size(); si++)
                state.zstyles.erase(argv[2] + " " + argv[si]);
        } else {
            std::string prefix = argv[2] + " ";
            for (auto it = state.zstyles.begin(); it != state.zstyles.end(); ) {
                if (it->first == argv[2] || it->first.rfind(prefix, 0) == 0) it = state.zstyles.erase(it);
                else ++it;
            }
        }
        return 0;
    }
    // Query forms: `zstyle -s ctx style var`, `-a ctx style arr`, `-b ctx style var`, `-t/-T ctx style`, `-m ctx style pat`
    if ((flag == "-s" || flag == "-a" || flag == "-b") && argv.size() >= 5) {
        std::string val;
        if (!lookupZstyleValue(state, argv[2], argv[3], val)) return 1;
        const std::string& dst = argv[4];
        if (flag == "-s") {
            state.vars[dst] = val;
        } else if (flag == "-b") {
            std::string low = val;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            bool yes = (low == "yes" || low == "true" || low == "on" || low == "1");
            state.vars[dst] = yes ? "yes" : "no";
            return yes ? 0 : 1;
        } else { // -a
            std::vector<std::string> elems;
            std::istringstream is(val);
            std::string tok;
            while (is >> tok) elems.push_back(tok);
            state.arrays[dst] = std::move(elems);
        }
        return 0;
    }
    if ((flag == "-t" || flag == "-T") && argv.size() >= 4) {
        std::string val;
        if (!lookupZstyleValue(state, argv[2], argv[3], val)) return (flag == "-T") ? 0 : 1;
        std::string low = val;
        for (char& c : low) c = (char)std::tolower((unsigned char)c);
        return (low == "yes" || low == "true" || low == "on" || low == "1") ? 0 : 1;
    }
    if (flag == "-m" && argv.size() >= 5) {
        std::string val;
        if (!lookupZstyleValue(state, argv[2], argv[3], val)) return 1;
        return zshGlobMatch(argv[4], val) ? 0 : 1;
    }
    if (argv.size() >= 4) {
        std::string key = argv[1] + " " + argv[2];
        std::string val = argv[3];
        for (size_t i = 4; i < argv.size(); i++) val += " " + argv[i];
        state.zstyles[key] = val;
    }
    return 0;
}

int b_add_zsh_hook(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 0;
    bool del = false, listOnly = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
        if (argv[i] == "-d" || argv[i] == "-D") del = true;
        else if (argv[i] == "-L") listOnly = true;
        i++;
    }
    if (listOnly) {
        auto listEvent = [&](const std::string& ev) {
            std::vector<std::string> items;
            if (auto it = state.arrays.find(ev + "_functions"); it != state.arrays.end()) {
                auto vals = it->second.values();
                items.insert(items.end(), vals.begin(), vals.end());
            }
            for (const auto& h : arkhooks::list(ev))
                if (std::find(items.begin(), items.end(), h) == items.end()) items.push_back(h);
            if (!items.empty()) {
                std::cout << ev << "_functions=(";
                for (size_t k = 0; k < items.size(); k++) { if (k) std::cout << " "; std::cout << items[k]; }
                std::cout << ")\n";
            }
        };
        if (i < argv.size()) listEvent(argv[i]);
        else for (const char* ev : {"precmd", "preexec", "chpwd", "zshexit"}) listEvent(ev);
        return 0;
    }
    if (i + 1 >= argv.size()) return 1;
    std::string hook = argv[i], fn = argv[i + 1];
    std::string arrName = hook + "_functions";
    if (del) {
        arkhooks::remove(hook, fn);
        auto vals = state.arrays[arrName].values();
        vals.erase(std::remove(vals.begin(), vals.end(), fn), vals.end());
        state.arrays[arrName].assignVec(vals);
    } else {
        auto vals = state.arrays[arrName].values();
        if (std::find(vals.begin(), vals.end(), fn) == vals.end()) state.arrays[arrName].push_back(fn);
    }
    return 0;
}

int b_fc(const std::vector<std::string>& argv, ShellState& state) {
    bool listMode = false, noNums = false, reverse = false;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && !std::isdigit((unsigned char)argv[i][1])) {
        if (argv[i] == "--") { i++; break; }
        for (size_t k = 1; k < argv[i].size(); k++) {
            char f = argv[i][k];
            if (f == 'l') listMode = true;
            else if (f == 'n') noNums = true;
            else if (f == 'r') reverse = true;
            else if (f == 'e' && i + 1 < argv.size()) { i++; break; }
        }
        i++;
    }
    if (!state.history) return 0;
    const auto& lines = state.history->lines();
    int total = (int)lines.size();
    if (total == 0) return 0;
    auto resolveIdx = [&](const std::string& tok, int defIdx) -> int {
        if (tok.empty()) return defIdx;
        char* end = nullptr;
        long v = std::strtol(tok.c_str(), &end, 10);
        if (end != tok.c_str() && *end == '\0') {
            if (v < 0) v = total + v;
            else if (v > 0) v = v - 1;
            if (v < 0) v = 0;
            if (v >= total) v = total - 1;
            return (int)v;
        }
        for (int k = total - 1; k >= 0; k--) {
            if (lines[(size_t)k].rfind(tok, 0) == 0) return k;
        }
        return defIdx;
    };
    int first = std::max(0, total - 16);
    int last = total - 1;
    if (i < argv.size()) {
        first = resolveIdx(argv[i], first);
        if (i + 1 < argv.size()) last = resolveIdx(argv[i + 1], last);
        else last = listMode ? total - 1 : first;
    }
    if (first > last) { std::swap(first, last); reverse = !reverse; }
    if (!reverse) {
        for (int k = first; k <= last; k++) {
            if (noNums) std::cout << "\t" << lines[(size_t)k] << "\n";
            else std::cout << (k + 1) << "\t" << lines[(size_t)k] << "\n";
        }
    } else {
        for (int k = last; k >= first; k--) {
            if (noNums) std::cout << "\t" << lines[(size_t)k] << "\n";
            else std::cout << (k + 1) << "\t" << lines[(size_t)k] << "\n";
        }
    }
    return 0;
}

int b_disown(const std::vector<std::string>& argv, ShellState& state) {
    if (!state.jobs) return 0;
    state.jobs->drainSignalQueue();
    bool all = false, onlyRunning = false;
    std::vector<std::string> specs;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "-a") all = true;
        else if (argv[i] == "-r") onlyRunning = true;
        else if (argv[i] == "-h") {}
        else if (argv[i] == "--") { for (size_t k = i + 1; k < argv.size(); k++) specs.push_back(argv[k]); break; }
        else specs.push_back(argv[i]);
    }
    if (all || (specs.empty() && onlyRunning)) {
        for (Job* j : state.jobs->all()) {
            if (!onlyRunning || j->state == Job::State::Running) state.jobs->remove(j->id);
        }
        return 0;
    }
    if (specs.empty()) {
        auto allJobs = state.jobs->all();
        if (!allJobs.empty()) state.jobs->remove(allJobs.back()->id);
        return 0;
    }
    for (const auto& s : specs) {
        std::string num = (!s.empty() && s[0] == '%') ? s.substr(1) : s;
        int id = std::atoi(num.c_str());
        if (id > 0 && state.jobs->find(id)) state.jobs->remove(id);
    }
    return 0;
}

int b_caller(const std::vector<std::string>& argv, ShellState& state) {
    long frame = (argv.size() >= 2) ? std::strtol(argv[1].c_str(), nullptr, 10) : 0;
    if (frame < 0 || (size_t)frame >= state.funcNameStack.size()) return 1;
    size_t idx = state.funcNameStack.size() - 1 - (size_t)frame;
    int line = (idx < state.lineStack.size()) ? state.lineStack[idx] : 1;
    std::string src = (idx < state.sourceStack.size()) ? state.sourceStack[idx] : state.scriptName;
    std::string fn = state.funcNameStack[idx];
    if (argv.size() >= 2) std::cout << line << " " << fn << " " << src << "\n";
    else std::cout << line << " " << src << "\n";
    return 0;
}

int b_ulimit(const std::vector<std::string>& argv, ShellState&) {
#ifdef _WIN32
    (void)argv;
    std::cout << "unlimited\n";
    return 0;
#else
    int res = RLIMIT_FSIZE;
    bool soft = false, hard = false, showAll = false;
    long long scale = 512;
    std::string valArg;
    for (size_t i = 1; i < argv.size(); i++) {
        if (!argv[i].empty() && argv[i][0] == '-') {
            for (size_t k = 1; k < argv[i].size(); k++) {
                switch (argv[i][k]) {
                    case 'a': showAll = true; break;
                    case 'S': soft = true; break;
                    case 'H': hard = true; break;
                    case 'n': res = RLIMIT_NOFILE; scale = 1; break;
                    case 's': res = RLIMIT_STACK; scale = 1024; break;
                    case 'c': res = RLIMIT_CORE; scale = 512; break;
                    case 'f': res = RLIMIT_FSIZE; scale = 512; break;
                    case 't': res = RLIMIT_CPU; scale = 1; break;
                    case 'd': res = RLIMIT_DATA; scale = 1024; break;
                    case 'u': res = RLIMIT_NPROC; scale = 1; break;
                    case 'v': res = RLIMIT_AS; scale = 1024; break;
                    default: break;
                }
            }
        } else {
            valArg = argv[i];
        }
    }
    auto printLim = [](rlim_t v, long long sc) {
        if (v == RLIM_INFINITY) std::cout << "unlimited\n";
        else std::cout << (unsigned long long)(v / (rlim_t)sc) << "\n";
    };
    if (showAll) {
        struct { const char* name; int r; long long sc; } items[] = {
            {"core file size (blocks, -c)", RLIMIT_CORE, 512},
            {"data seg size (kbytes, -d)", RLIMIT_DATA, 1024},
            {"file size (blocks, -f)", RLIMIT_FSIZE, 512},
            {"open files (-n)", RLIMIT_NOFILE, 1},
            {"stack size (kbytes, -s)", RLIMIT_STACK, 1024},
            {"cpu time (seconds, -t)", RLIMIT_CPU, 1},
            {"max user processes (-u)", RLIMIT_NPROC, 1},
        };
        for (const auto& it : items) {
            struct rlimit rl{};
            if (getrlimit(it.r, &rl) == 0) {
                std::cout << it.name << "\t";
                printLim(hard && !soft ? rl.rlim_max : rl.rlim_cur, it.sc);
            }
        }
        return 0;
    }
    struct rlimit rl{};
    if (getrlimit(res, &rl) != 0) return 1;
    if (valArg.empty()) {
        printLim(hard && !soft ? rl.rlim_max : rl.rlim_cur, scale);
        return 0;
    }
    rlim_t nv = (valArg == "unlimited") ? RLIM_INFINITY
                : (rlim_t)(std::strtoull(valArg.c_str(), nullptr, 10) * (unsigned long long)scale);
    if (!soft && !hard) { rl.rlim_cur = nv; rl.rlim_max = nv; }
    else { if (soft) rl.rlim_cur = nv; if (hard) rl.rlim_max = nv; }
    if (setrlimit(res, &rl) != 0) {
        std::cerr << "ulimit: cannot modify limit: " << std::strerror(errno) << "\n";
        return 1;
    }
    return 0;
#endif
}

int b_times(const std::vector<std::string>&, ShellState&) {
#ifdef _WIN32
    std::cout << "0m0.000s 0m0.000s\n0m0.000s 0m0.000s\n";
    return 0;
#else
    struct rusage self{}, child{};
    getrusage(RUSAGE_SELF, &self);
    getrusage(RUSAGE_CHILDREN, &child);
    auto fmt = [](const struct timeval& tv) {
        double s = tv.tv_sec + tv.tv_usec / 1e6;
        int m = (int)(s / 60.0);
        char b[64];
        std::snprintf(b, sizeof(b), "%dm%.3fs", m, s - m * 60.0);
        return std::string(b);
    };
    std::cout << fmt(self.ru_utime) << " " << fmt(self.ru_stime) << "\n"
              << fmt(child.ru_utime) << " " << fmt(child.ru_stime) << "\n";
    return 0;
#endif
}

int b_help(const std::vector<std::string>& argv, ShellState&) {
    const auto& reg = builtinRegistry();
    if (argv.size() <= 1) {
        std::vector<std::string> names;
        for (const auto& kv : reg) names.push_back(kv.first);
        std::sort(names.begin(), names.end());
        std::cout << "ark shell builtins:\n";
        for (size_t i = 0; i < names.size(); i++) {
            std::cout << "  " << names[i];
            if ((i + 1) % 6 == 0 || i + 1 == names.size()) std::cout << "\n";
        }
        return 0;
    }
    int rc = 0;
    for (size_t i = 1; i < argv.size(); i++) {
        if (!argv[i].empty() && argv[i][0] == '-') continue;
        if (reg.count(argv[i])) std::cout << argv[i] << ": " << argv[i] << " [arguments...]\n";
        else { std::cerr << "help: no help topics match `" << argv[i] << "'\n"; rc = 1; }
    }
    return rc;
}

int b_vared(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    bool create = false;
    std::string prompt, varName;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "-c") create = true;
        else if (argv[i] == "-p" && i + 1 < argv.size()) prompt = argv[++i];
        else if (!argv[i].empty() && argv[i][0] == '-') {}
        else { varName = argv[i]; break; }
    }
    if (varName.empty()) { std::cerr << "vared: missing variable name\n"; return 1; }
    if (!create && !state.vars.count(varName)) { std::cerr << "vared: no such parameter: " << varName << "\n"; return 1; }
    if (state.readonlyVars.count(varName)) { std::cerr << "vared: " << varName << ": readonly variable\n"; return 1; }
    std::string line;
    if (isatty(STDIN_FILENO) && !prompt.empty()) std::cout << arkprompt::expand(prompt, state) << std::flush;
    if (!std::getline(std::cin, line)) return 1;
    state.vars[varName] = line;
    return 0;
}

int b_strftime(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    std::string outVar;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
        if (argv[i] == "-s" && i + 1 < argv.size()) { outVar = argv[++i]; i++; continue; }
        if (argv[i] == "--") { i++; break; }
        i++;
    }
    if (i >= argv.size()) { std::cerr << "strftime: format required\n"; return 1; }
    std::string fmt = argv[i++];
    std::time_t ep = (i < argv.size()) ? (std::time_t)std::strtoll(argv[i].c_str(), nullptr, 10) : std::time(nullptr);
    struct tm tmBuf{};
    localtime_r(&ep, &tmBuf);
    char buf[512];
    size_t n = std::strftime(buf, sizeof(buf), fmt.c_str(), &tmBuf);
    std::string res(buf, n);
    if (!outVar.empty()) state.vars[outVar] = res;
    else std::cout << res << "\n";
    return 0;
}

int b_print(const std::vector<std::string>& argv, ShellState& state) {
    bool raw = false, noNl = false, perLine = false, promptExp = false, tildeDir = false;
    int targetFd = STDOUT_FILENO;
    std::string outVar;
    int cols = 0;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "-" && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "-u" && i + 1 < argv.size()) { targetFd = std::atoi(argv[++i].c_str()); i++; continue; }
        if (f == "-v" && i + 1 < argv.size()) { outVar = argv[++i]; i++; continue; }
        if (f == "-C" && i + 1 < argv.size()) { cols = std::atoi(argv[++i].c_str()); i++; continue; }
        if (f == "-f" && i + 1 < argv.size()) {
            std::vector<std::string> pf{"printf"};
            if (!outVar.empty()) { pf.push_back("-v"); pf.push_back(outVar); }
            pf.insert(pf.end(), argv.begin() + i + 1, argv.end());
            return b_printf(pf, state);
        }
        for (size_t k = 1; k < f.size(); k++) {
            if (f[k] == 'r') raw = true;
            else if (f[k] == 'n') noNl = true;
            else if (f[k] == 'l') perLine = true;
            else if (f[k] == 'P') promptExp = true;
            else if (f[k] == 'D') tildeDir = true;
            else if (f[k] == 'u' && k + 1 < f.size()) { targetFd = std::atoi(f.c_str() + k + 1); break; }
            else if (f[k] == 'v' && i + 1 < argv.size()) { outVar = argv[++i]; break; }
            else if (f[k] == 'C' && k + 1 < f.size()) { cols = std::atoi(f.c_str() + k + 1); break; }
        }
        i++;
    }
    if (i < argv.size() && (argv[i] == "--" || argv[i] == "-")) i++;

    const char* homeEnv = getenv("HOME");
    std::string homeStr = homeEnv ? homeEnv : "";
    std::string out;
    if (cols > 0) {
        size_t count = argv.size() > i ? argv.size() - i : 0;
        size_t rows = (count + (size_t)cols - 1) / (size_t)cols;
        size_t maxW = 0;
        for (size_t k = i; k < argv.size(); k++) maxW = std::max(maxW, argv[k].size());
        for (size_t r = 0; r < rows; r++) {
            for (int c = 0; c < cols; c++) {
                size_t idx = (size_t)c * rows + r;
                if (idx >= count) continue;
                const std::string& item = argv[i + idx];
                out += item;
                if (c + 1 < cols && idx + rows < count)
                    out.append(maxW - item.size() + 2, ' ');
            }
            out += "\n";
        }
    } else {
        for (size_t k = i; k < argv.size(); k++) {
            if (k > i) out += (perLine ? "\n" : " ");
            std::string piece = raw ? argv[k] : unescapePrintf(argv[k]);
            if (tildeDir && !homeStr.empty() && piece.rfind(homeStr, 0) == 0 &&
                (piece.size() == homeStr.size() || piece[homeStr.size()] == '/'))
                piece = "~" + piece.substr(homeStr.size());
            if (promptExp) piece = arkprompt::expand(piece, state);
            out += piece;
        }
        if (!noNl && outVar.empty()) out += "\n";
    }
    if (!outVar.empty()) {
        if (state.readonlyVars.count(outVar)) { std::cerr << "print: " << outVar << ": readonly variable\n"; return 1; }
        state.vars[outVar] = out;
        return 0;
    }
    if (targetFd == STDOUT_FILENO) std::cout << out;
    else if (targetFd == STDERR_FILENO) std::cerr << out;
    else { (void)!::write(targetFd, out.data(), out.size()); }
    return 0;
}

int b_zmodload(const std::vector<std::string>& argv, ShellState&) {
    if (!arkcompat::zshEnabled()) return 1;
    static std::unordered_set<std::string> g_loadedMods = {
        "zsh/main", "zsh/parameter", "zsh/system", "zsh/datetime", "zsh/stat",
        "zsh/mathfunc", "zsh/zle", "zsh/complete", "zsh/complist", "zsh/zutil"
    };
    bool query = false, unload = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') {
        if (argv[i] == "--") { i++; break; }
        for (size_t k = 1; k < argv[i].size(); k++) {
            if (argv[i][k] == 'e') query = true;
            else if (argv[i][k] == 'u') unload = true;
        }
        i++;
    }
    if (i >= argv.size()) {
        for (const auto& m : g_loadedMods) std::cout << m << "\n";
        return 0;
    }
    if (query) {
        for (; i < argv.size(); i++) if (!g_loadedMods.count(argv[i])) return 1;
        return 0;
    }
    if (unload) {
        for (; i < argv.size(); i++) g_loadedMods.erase(argv[i]);
        return 0;
    }
    for (; i < argv.size(); i++) g_loadedMods.insert(argv[i]);
    return 0;
}

// Native Zsh `colors` module: populates `color`, `colour`, `fg`, `fg_bold`,
// `fg_no_bold`, `bg`, `bg_bold`, `bg_no_bold`, `reset_color`, `bold_color`.
int b_colors(const std::vector<std::string>&, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    static const std::pair<const char*, const char*> kColors[] = {
        {"black", "30"}, {"red", "31"}, {"green", "32"}, {"yellow", "33"},
        {"blue", "34"}, {"magenta", "35"}, {"cyan", "36"}, {"white", "37"},
        {"default", "39"}, {"grey", "30"}, {"gray", "30"},
    };
    static const std::pair<const char*, const char*> kBgColors[] = {
        {"black", "40"}, {"red", "41"}, {"green", "42"}, {"yellow", "43"},
        {"blue", "44"}, {"magenta", "45"}, {"cyan", "46"}, {"white", "47"},
        {"default", "49"}, {"grey", "40"}, {"gray", "40"},
    };
    auto& col = state.assocArrays["color"];
    col["00"] = "none"; col["none"] = "00";
    col["01"] = "bold"; col["bold"] = "01";
    col["02"] = "faint"; col["faint"] = "02";
    col["03"] = "italic"; col["italic"] = "03";
    col["04"] = "underline"; col["underline"] = "04";
    col["07"] = "reverse"; col["reverse"] = "07";
    col["22"] = "normal"; col["normal"] = "22";
    for (const auto& [name, code] : kColors) {
        col[name] = code;
        col[std::string("fg-") + name] = code;
        col[code] = name;
        state.assocArrays["fg"][name]         = std::string("\x1b[") + code + "m";
        state.assocArrays["fg_bold"][name]    = std::string("\x1b[01;") + code + "m";
        state.assocArrays["fg_no_bold"][name] = std::string("\x1b[22;") + code + "m";
    }
    for (const auto& [name, code] : kBgColors) {
        col[std::string("bg-") + name] = code;
        col[code] = std::string("bg-") + name;
        state.assocArrays["bg"][name]         = std::string("\x1b[") + code + "m";
        state.assocArrays["bg_bold"][name]    = std::string("\x1b[01;") + code + "m";
        state.assocArrays["bg_no_bold"][name] = std::string("\x1b[22;") + code + "m";
    }
    state.assocArrays["colour"] = col;
    state.vars["reset_color"] = "\x1b[00m";
    state.vars["bold_color"]  = "\x1b[01m";
    return 0;
}

int b_compinit(const std::vector<std::string>&, ShellState&) {
    if (!arkcompat::zshEnabled()) return 1;
    arkcomplete::clearCache();
    return 0;
}

int b_compaudit(const std::vector<std::string>&, ShellState&) {
    return arkcompat::zshEnabled() ? 0 : 1;
}

int b_zrecompile(const std::vector<std::string>&, ShellState&) {
    return arkcompat::zshEnabled() ? 0 : 1;
}

// Native Zsh `is-at-least <min_ver> [cur_ver]`
int b_is_at_least(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) return 0;
    std::string minS = argv[1];
    std::string curS = (argv.size() >= 3) ? argv[2] : getScalarVar("ZSH_VERSION", state);
    if (curS.empty()) curS = "5.9";
    auto parseSegs = [](const std::string& s) {
        std::vector<long> out;
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && !std::isdigit((unsigned char)s[i])) i++;
            if (i >= s.size()) break;
            char* end = nullptr;
            out.push_back(std::strtol(s.c_str() + i, &end, 10));
            i = (size_t)(end - s.c_str());
        }
        return out;
    };
    auto a = parseSegs(curS), b = parseSegs(minS);
    size_t n = std::max(a.size(), b.size());
    for (size_t k = 0; k < n; k++) {
        long va = k < a.size() ? a[k] : 0;
        long vb = k < b.size() ? b[k] : 0;
        if (va > vb) return 0;
        if (va < vb) return 1;
    }
    return 0;
}

// Native Zsh `vcs_info`: populates `vcs_info_msg_0_` honoring `:vcs_info:*` zstyles.
int b_vcs_info(const std::vector<std::string>&, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    std::string branch = findGitBranch(state.cwd);
    if (branch.empty()) {
        state.vars["vcs_info_msg_0_"] = "";
        return 0;
    }
    std::string fmt = " (%s)-[%b]-";
    if (!lookupZstyleValue(state, ":vcs_info:git:default:-all-", "formats", fmt))
        lookupZstyleValue(state, ":vcs_info:*", "formats", fmt);
    std::string staged, unstaged;
    std::string checkVal;
    if (lookupZstyleValue(state, ":vcs_info:git:default:-all-", "check-for-changes", checkVal) &&
        (checkVal == "true" || checkVal == "yes" || checkVal == "1")) {
        std::string stOut = captureCommandOutput("git status --porcelain 2>/dev/null", state);
        bool hasStaged = false, hasUnstaged = false;
        std::istringstream is(stOut);
        std::string ln;
        while (std::getline(is, ln)) {
            if (ln.size() < 2) continue;
            if (ln[0] != ' ' && ln[0] != '?') hasStaged = true;
            if (ln[1] != ' ') hasUnstaged = true;
        }
        if (hasStaged) {
            staged = "+";
            lookupZstyleValue(state, ":vcs_info:git:default:-all-", "stagedstr", staged);
        }
        if (hasUnstaged) {
            unstaged = "*";
            lookupZstyleValue(state, ":vcs_info:git:default:-all-", "unstagedstr", unstaged);
        }
    }
    // Repo basename
    std::string repo = state.cwd;
    while (repo.size() > 1 && repo.back() == '/') repo.pop_back();
    size_t sl = repo.rfind('/');
    if (sl != std::string::npos) repo = repo.substr(sl + 1);

    std::string out;
    for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] == '%' && i + 1 < fmt.size()) {
            char c = fmt[++i];
            if (c == '%') out += '%';
            else if (c == 'b') out += branch;
            else if (c == 's') out += "git";
            else if (c == 'r') out += repo;
            else if (c == 'c') out += staged;
            else if (c == 'u') out += unstaged;
            else if (c == 'a') out += "";
            else if (c == 'R') out += state.cwd;
            else { out += '%'; out += c; }
        } else out += fmt[i];
    }
    state.vars["vcs_info_msg_0_"] = out;
    return 0;
}

int b_whence(const std::vector<std::string>& argv, ShellState& state) {
    bool verbose = false, cshStyle = false, what = false, pathOnly = false, all = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        for (size_t k = 1; k < argv[i].size(); k++) {
            char c = argv[i][k];
            if (c == 'v') verbose = true;
            else if (c == 'c') cshStyle = true;
            else if (c == 'w') what = true;
            else if (c == 'p') pathOnly = true;
            else if (c == 'a') all = true;
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    int rc = 0;
    for (; i < argv.size(); i++) {
        const std::string& name = argv[i];
        bool hit = false;
        if (!pathOnly && state.aliases.count(name)) {
            hit = true;
            if (what) std::cout << name << ": alias\n";
            else if (cshStyle) std::cout << name << ": aliased to " << state.aliases.at(name) << "\n";
            else if (verbose) std::cout << name << " is an alias for " << state.aliases.at(name) << "\n";
            else std::cout << state.aliases.at(name) << "\n";
            if (!all) continue;
        }
        if (!pathOnly && (state.functions.count(name) || state.autoloadFuncs.count(name))) {
            hit = true;
            if (what) std::cout << name << ": function\n";
            else if (cshStyle) std::cout << name << ": shell function\n";
            else if (verbose) std::cout << name << " is a shell function\n";
            else std::cout << name << "\n";
            if (!all) continue;
        }
        if (!pathOnly && builtinRegistry().count(name) && !state.disabledBuiltins.count(name)) {
            hit = true;
            if (what) std::cout << name << ": builtin\n";
            else if (cshStyle) std::cout << name << ": shell built-in command\n";
            else if (verbose) std::cout << name << " is a shell builtin\n";
            else std::cout << name << "\n";
            if (!all) continue;
        }
        if (all) {
            for (const auto& full : searchPathAllExec(name)) {
                hit = true;
                if (what) std::cout << name << ": command\n";
                else if (verbose) std::cout << name << " is " << full << "\n";
                else std::cout << full << "\n";
            }
        } else {
            std::string full = searchPathExec(name);
            if (!full.empty()) {
                hit = true;
                if (what) std::cout << name << ": command\n";
                else if (verbose) std::cout << name << " is " << full << "\n";
                else std::cout << full << "\n";
            }
        }
        if (!hit) {
            if (verbose || cshStyle) std::cout << name << " not found\n";
            rc = 1;
        }
    }
    return rc;
}

int b_where(const std::vector<std::string>& argv, ShellState& state) {
    std::vector<std::string> fwd{"whence", "-ca"};
    fwd.insert(fwd.end(), argv.begin() + 1, argv.end());
    return b_whence(fwd, state);
}

int b_which(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) {
        // Defer to external /usr/bin/which when Zsh compat is disabled.
        std::string p = searchPathExec("which");
        if (p.empty()) { std::cerr << "which: command not found\n"; return 127; }
        std::vector<std::string> ext = argv;
        ext[0] = p;
        return runProgramForBuiltin(ext, state, false);
    }
    std::vector<std::string> fwd{"whence", "-c"};
    fwd.insert(fwd.end(), argv.begin() + 1, argv.end());
    return b_whence(fwd, state);
}

int b_unfunction(const std::vector<std::string>& argv, ShellState& state) {
    int rc = 0;
    for (size_t i = 1; i < argv.size(); i++) {
        size_t n = state.functions.erase(argv[i]) + state.autoloadFuncs.erase(argv[i]);
        state.zshFuncs.erase(argv[i]);
        if (n == 0) rc = 1;
    }
    return rc;
}

int b_rehash(const std::vector<std::string>&, ShellState&) {
    rebuildCommandCache();
    arkcomplete::clearCache();
    return 0;
}

int b_integer(const std::vector<std::string>& argv, ShellState& state) {
    std::vector<std::string> fwd{"declare", "-i"};
    fwd.insert(fwd.end(), argv.begin() + 1, argv.end());
    return b_declare(fwd, state);
}

int b_disable(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    for (size_t i = 1; i < argv.size(); i++) {
        if (!argv[i].empty() && argv[i][0] == '-') continue;
        state.disabledBuiltins.insert(argv[i]);
    }
    return 0;
}

int b_enable(const std::vector<std::string>& argv, ShellState& state) {
    bool disableMode = false, showAll = false, printMode = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        for (size_t k = 1; k < argv[i].size(); k++) {
            if (argv[i][k] == 'n') disableMode = true;
            else if (argv[i][k] == 'a') showAll = true;
            else if (argv[i][k] == 'p') printMode = true;
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (i >= argv.size() || (printMode && i >= argv.size())) {
        std::vector<std::string> names;
        for (const auto& kv : builtinRegistry()) names.push_back(kv.first);
        std::sort(names.begin(), names.end());
        for (const auto& n : names) {
            bool dis = state.disabledBuiltins.count(n) > 0;
            if (showAll) std::cout << "enable " << (dis ? "-n " : "") << n << "\n";
            else if (disableMode && dis) std::cout << "enable -n " << n << "\n";
            else if (!disableMode && !dis) std::cout << "enable " << n << "\n";
        }
        return 0;
    }
    int rc = 0;
    for (; i < argv.size(); i++) {
        if (!builtinRegistry().count(argv[i])) {
            std::cerr << "enable: " << argv[i] << ": not a shell builtin\n";
            rc = 1;
            continue;
        }
        if (disableMode) state.disabledBuiltins.insert(argv[i]);
        else state.disabledBuiltins.erase(argv[i]);
    }
    return rc;
}

// Native Zsh `zparseopts [-D] [-E] [-K] [-M] [-A assoc] [-a arr] spec...`
int b_zparseopts(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::zshEnabled()) return 1;
    bool deleteMatched = false, keepSearching = false, keepDefault = false;
    std::string defaultArr, defaultAssoc;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        for (size_t k = 1; k < f.size(); k++) {
            char c = f[k];
            if (c == 'D') deleteMatched = true;
            else if (c == 'E') keepSearching = true;
            else if (c == 'K') keepDefault = true;
            else if (c == 'a') {
                if (k + 1 < f.size()) { defaultArr = f.substr(k + 1); break; }
                if (i + 1 < argv.size()) defaultArr = argv[++i];
            } else if (c == 'A') {
                if (k + 1 < f.size()) { defaultAssoc = f.substr(k + 1); break; }
                if (i + 1 < argv.size()) defaultAssoc = argv[++i];
            }
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;

    struct Spec { std::string opt; bool takesArg = false; std::string destArr; };
    std::vector<Spec> specs;
    for (; i < argv.size(); i++) {
        std::string sp = argv[i];
        std::string dst = defaultArr;
        size_t eq = sp.find('=');
        if (eq != std::string::npos) { dst = sp.substr(eq + 1); sp = sp.substr(0, eq); }
        bool takesArg = false;
        if (!sp.empty() && sp.back() == ':') { takesArg = true; sp.pop_back(); }
        if (!sp.empty() && sp.back() == ':') { sp.pop_back(); }
        if (!sp.empty() && sp.back() == '+') { sp.pop_back(); }
        std::string opt = (sp.size() == 1 ? "-" : "--") + sp;
        if (!sp.empty() && sp[0] == '-') opt = sp;
        specs.push_back({opt, takesArg, dst});
    }
    if (!keepDefault) {
        if (!defaultAssoc.empty()) state.assocArrays[defaultAssoc].clear();
        if (!defaultArr.empty()) state.arrays[defaultArr].clear();
        for (const auto& sp : specs) if (!sp.destArr.empty()) state.arrays[sp.destArr].clear();
    }
    if (state.argStack.empty()) return 0;
    auto& params = state.argStack.back();
    std::vector<std::string> remaining;
    bool stoppedOpts = false;
    for (size_t p = 0; p < params.size(); p++) {
        if (!stoppedOpts && params[p] == "--") {
            stoppedOpts = true;
            if (!deleteMatched) remaining.push_back(params[p]);
            continue;
        }
        bool matched = false;
        if (!stoppedOpts) {
            for (const auto& sp : specs) {
                if (params[p] == sp.opt) {
                    matched = true;
                    std::string val;
                    if (sp.takesArg && p + 1 < params.size()) val = params[++p];
                    if (!defaultAssoc.empty()) state.assocArrays[defaultAssoc][sp.opt] = val;
                    if (!sp.destArr.empty()) {
                        state.arrays[sp.destArr].push_back(sp.opt);
                        if (sp.takesArg) state.arrays[sp.destArr].push_back(val);
                    }
                    break;
                }
            }
            if (!matched && !keepSearching) stoppedOpts = true;
        }
        if (!matched) remaining.push_back(params[p]);
    }
    if (deleteMatched) params = std::move(remaining);
    return 0;
}

// Native `zstat` (zsh/stat module): `zstat [+field] [-H assoc] [-A arr] file`
int b_zstat(const std::vector<std::string>& argv, ShellState& state) {
    std::string field, assocDst, arrDst, file;
    bool useLstat = false;
    bool afterDash = false;
    for (size_t i = 1; i < argv.size(); i++) {
        if (!afterDash && argv[i] == "--") { afterDash = true; continue; }
        if (!afterDash && !argv[i].empty() && argv[i][0] == '+') field = argv[i].substr(1);
        else if (!afterDash && argv[i] == "-L") useLstat = true;
        else if (!afterDash && argv[i] == "-H" && i + 1 < argv.size()) assocDst = argv[++i];
        else if (!afterDash && argv[i] == "-A" && i + 1 < argv.size()) arrDst = argv[++i];
        else if (!afterDash && !argv[i].empty() && argv[i][0] == '-') {}
        else file = argv[i];
    }
    if (file.empty()) return 1;
    struct stat st{};
    if ((useLstat ? ::lstat(file.c_str(), &st) : ::stat(file.c_str(), &st)) != 0) return 1;
    auto fill = [&](std::unordered_map<std::string, std::string>& m) {
        m["device"] = std::to_string((long long)st.st_dev);
        m["inode"]  = std::to_string((long long)st.st_ino);
        m["mode"]   = std::to_string((long long)st.st_mode);
        m["nlink"]  = std::to_string((long long)st.st_nlink);
        m["uid"]    = std::to_string((long long)st.st_uid);
        m["gid"]    = std::to_string((long long)st.st_gid);
        m["size"]   = std::to_string((long long)st.st_size);
        m["atime"]  = std::to_string((long long)st.st_atime);
        m["mtime"]  = std::to_string((long long)st.st_mtime);
        m["ctime"]  = std::to_string((long long)st.st_ctime);
    };
    if (!assocDst.empty()) {
        fill(state.assocArrays[assocDst]);
        return 0;
    }
    std::unordered_map<std::string, std::string> tmp;
    fill(tmp);
    if (!arrDst.empty()) {
        auto& arr = state.arrays[arrDst];
        arr.clear();
        if (!field.empty()) {
            if (!tmp.count(field)) return 1;
            arr.push_back(tmp[field]);
        } else {
            for (const char* k : {"device","inode","mode","nlink","uid","gid","size","atime","mtime","ctime"})
                arr.push_back(tmp[k]);
        }
        return 0;
    }
    if (!field.empty()) {
        if (tmp.count(field)) { std::cout << tmp[field] << "\n"; return 0; }
        return 1;
    }
    for (const char* k : {"device","inode","mode","nlink","uid","gid","size","atime","mtime","ctime"})
        std::cout << k << "\t" << tmp[k] << "\n";
    return 0;
}

} // namespace arkbuiltins
