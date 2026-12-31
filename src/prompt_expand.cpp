#include "prompt_expand.h"
#include "compat.h"
#include "exec.h"
#include "expand.h"
#include "history.h"
#include "jobs.h"
#include "version.h"
#include "win_compat.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace arkprompt {
namespace {

std::string getHost(bool full) {
    char h[256] = {0};
    if (::gethostname(h, sizeof(h) - 1) != 0) return "localhost";
    std::string s = h;
    if (!full) {
        size_t dot = s.find('.');
        if (dot != std::string::npos) s = s.substr(0, dot);
    }
    return s;
}

std::string getUser(const ShellState& state) {
    auto it = state.vars.find("USER");
    if (it != state.vars.end() && !it->second.empty()) return it->second;
    const char* u = getenv("USER");
    return (u && *u) ? std::string(u) : "user";
}

std::string shortenHome(const std::string& cwd, const std::string& home) {
    if (!home.empty() && cwd == home) return "~";
    if (!home.empty() && cwd.size() > home.size() &&
        cwd.compare(0, home.size(), home) == 0 && cwd[home.size()] == '/') {
        return "~" + cwd.substr(home.size());
    }
    return cwd;
}

std::string tailComponents(const std::string& path, int n) {
    if (n == 0) return path;
    if (path == "/" || path == "~") return path;
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    if (n < 0) {
        // Negative N (e.g. Zsh `%-1~`): leading N components from the front.
        int want = -n;
        int count = 0;
        size_t pos = 0;
        while (pos < p.size()) {
            size_t slash = p.find('/', pos);
            if (slash == 0) { pos = 1; continue; } // leading '/'
            count++;
            if (count >= want) {
                if (slash == std::string::npos) return p;
                return p.substr(0, slash);
            }
            if (slash == std::string::npos) return p;
            pos = slash + 1;
        }
        return p;
    }
    int count = 0;
    size_t pos = p.size();
    while (pos > 0) {
        size_t slash = p.rfind('/', pos - 1);
        count++;
        if (count >= n) {
            if (slash == std::string::npos) return p;
            return p.substr(slash + 1);
        }
        if (slash == std::string::npos) return p;
        pos = slash;
    }
    return p;
}

int countPathComponents(const std::string& path) {
    if (path.empty()) return 0;
    if (path == "/" || path == "~") return 1;
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    int count = 0;
    size_t pos = 0;
    if (!p.empty() && p[0] == '/') pos = 1;
    while (pos < p.size()) {
        count++;
        size_t slash = p.find('/', pos);
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return count;
}

std::string ansiColor(const std::string& spec, bool bg) {
    if (spec.empty() || spec == "default" || spec == "reset" || spec == "none")
        return bg ? "\x1b[49m" : "\x1b[39m";
    std::string low = spec;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);
    int base = bg ? 40 : 30;
    if (low == "black")   return "\x1b[" + std::to_string(base + 0) + "m";
    if (low == "red")     return "\x1b[" + std::to_string(base + 1) + "m";
    if (low == "green")   return "\x1b[" + std::to_string(base + 2) + "m";
    if (low == "yellow")  return "\x1b[" + std::to_string(base + 3) + "m";
    if (low == "blue")    return "\x1b[" + std::to_string(base + 4) + "m";
    if (low == "magenta") return "\x1b[" + std::to_string(base + 5) + "m";
    if (low == "cyan")    return "\x1b[" + std::to_string(base + 6) + "m";
    if (low == "white")   return "\x1b[" + std::to_string(base + 7) + "m";
    if (low == "grey" || low == "gray") return bg ? "\x1b[100m" : "\x1b[90m";
    if (low[0] == '#' && low.size() == 7) {
        auto hex = [&](size_t o) { return (int)std::strtol(low.substr(o, 2).c_str(), nullptr, 16); };
        return std::string("\x1b[") + (bg ? "48" : "38") + ";2;" +
               std::to_string(hex(1)) + ";" + std::to_string(hex(3)) + ";" + std::to_string(hex(5)) + "m";
    }
    char* end = nullptr;
    long n = std::strtol(low.c_str(), &end, 10);
    if (end != low.c_str() && *end == '\0' && n >= 0 && n <= 255)
        return std::string("\x1b[") + (bg ? "48" : "38") + ";5;" + std::to_string(n) + "m";
    return "";
}

std::string formatTime(const char* fmt) {
    time_t now = std::time(nullptr);
    struct tm tmv{};
    localtime_r(&now, &tmv);
    char buf[128] = {0};
    std::strftime(buf, sizeof(buf), fmt, &tmv);
    return buf;
}

bool evalPromptCond(char cond, int num, bool hasNum, const ShellState& state, const std::string& home) {
    switch (cond) {
        case '?': return state.lastStatus == (hasNum ? num : 0);
        case '!': case '#': return geteuid() == 0;
        case '~': return countPathComponents(shortenHome(state.cwd, home)) >= (hasNum ? num : 1);
        case '/': case 'd': return countPathComponents(state.cwd) >= (hasNum ? num : 1);
        case 'L': {
            const char* s = getenv("SHLVL");
            int lvl = s ? std::atoi(s) : 1;
            return lvl >= (hasNum ? num : 1);
        }
        case 'j': {
            int active = 0;
            if (state.jobs) {
                for (Job* j : state.jobs->all()) if (j->state != Job::State::Done) active++;
            }
            return active >= (hasNum ? num : 1);
        }
        default: return false;
    }
}

std::string expandPercentAndBackslash(const std::string& src, const ShellState& state, const std::string& home) {
    std::string out;
    out.reserve(src.size() + 32);
    std::string cwd = state.cwd;
    std::string shortCwd = shortenHome(cwd, home);
    bool isRoot = (geteuid() == 0);

    for (size_t i = 0; i < src.size(); i++) {
        char c = src[i];

        // Bash backslash prompt escapes
        if (c == '\\' && i + 1 < src.size()) {
            char e = src[++i];
            switch (e) {
                case 'a': out += '\x07'; break;
                case 'u': out += getUser(state); break;
                case 'h': out += getHost(false); break;
                case 'H': out += getHost(true); break;
                case 'w': {
                    std::string w = shortCwd;
                    auto dit = state.vars.find("PROMPT_DIRTRIM");
                    int trim = (dit != state.vars.end() && !dit->second.empty()) ? std::atoi(dit->second.c_str()) : 0;
                    if (trim > 0 && w != "/" && w != "~") {
                        bool hadTilde = w.rfind("~/", 0) == 0;
                        std::string body = hadTilde ? w.substr(2) : (w[0] == '/' ? w.substr(1) : w);
                        std::vector<std::string> parts;
                        size_t p = 0;
                        while (p < body.size()) {
                            size_t sl = body.find('/', p);
                            if (sl == std::string::npos) { parts.push_back(body.substr(p)); break; }
                            parts.push_back(body.substr(p, sl - p));
                            p = sl + 1;
                        }
                        if ((int)parts.size() > trim) {
                            w = hadTilde ? "~/..." : "...";
                            for (size_t k = parts.size() - (size_t)trim; k < parts.size(); k++) w += "/" + parts[k];
                        }
                    }
                    out += w;
                    break;
                }
                case 'W': out += (shortCwd == "~" ? "~" : tailComponents(shortCwd, 1)); break;
                case '$': out += (isRoot ? "#" : "$"); break;
                case 't': out += formatTime("%H:%M:%S"); break;
                case 'A': out += formatTime("%H:%M"); break;
                case 'T': out += formatTime("%I:%M:%S"); break;
                case '@': out += formatTime("%I:%M %p"); break;
                case 'd': out += formatTime("%a %b %d"); break;
                case 'D': {
                    if (i + 1 < src.size() && src[i + 1] == '{') {
                        size_t cl = src.find('}', i + 2);
                        if (cl != std::string::npos) {
                            std::string tf = src.substr(i + 2, cl - (i + 2));
                            out += formatTime(tf.empty() ? "%X" : tf.c_str());
                            i = cl;
                            break;
                        }
                    }
                    out += "\\D";
                    break;
                }
                case 'j': {
                    int active = 0;
                    if (state.jobs) {
                        for (Job* j : state.jobs->all()) if (j->state != Job::State::Done) active++;
                    }
                    out += std::to_string(active);
                    break;
                }
                case 'l': {
                    const char* tn = ::ttyname(STDIN_FILENO);
                    std::string ts = tn ? tn : "tty";
                    size_t sl = ts.rfind('/');
                    if (sl != std::string::npos) ts = ts.substr(sl + 1);
                    out += ts;
                    break;
                }
                case '!':
                case '#': {
                    size_t n = state.history ? state.history->lines().size() + 1 : 1;
                    out += std::to_string(n);
                    break;
                }
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 'e': out += '\x1b'; break;
                case '[': case ']': break; // zero-width markers (ANSI stripped in dispWidth)
                case '\\': out += '\\'; break;
                case 's': out += "ark"; break;
                case 'v': out += "5.2"; break;
                case 'V': out += "5.2.37"; break;
                case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
                    int val = e - '0', cnt = 1;
                    while (cnt < 3 && i + 1 < src.size() && src[i + 1] >= '0' && src[i + 1] <= '7') {
                        val = val * 8 + (src[++i] - '0');
                        cnt++;
                    }
                    out += (char)val;
                    break;
                }
                default: out += '\\'; out += e; break;
            }
            continue;
        }

        // Zsh `%` prompt escapes
        if (c == '%' && i + 1 < src.size()) {
            size_t p = i + 1;
            // Optional numeric prefix (e.g. %1~, %2c, %1{➜%}, %0?)
            bool neg = false;
            if (p < src.size() && src[p] == '-') { neg = true; p++; }
            bool hasNum = false;
            int num = 0;
            while (p < src.size() && std::isdigit((unsigned char)src[p])) {
                hasNum = true;
                num = num * 10 + (src[p++] - '0');
            }
            if (neg) num = -num;
            if (p >= src.size()) { out += '%'; break; }
            char code = src[p];

            // %{...%} or %1{glyph%}
            if (code == '{') {
                size_t close = src.find("%}", p + 1);
                if (close != std::string::npos) {
                    out += src.substr(p + 1, close - (p + 1));
                    i = close + 1;
                    continue;
                }
            }
            // %F{color} / %K{color} (supports nested `%` conditionals like Kali's `%F{%(#.blue.green)}`)
            if ((code == 'F' || code == 'K') && p + 1 < src.size() && src[p + 1] == '{') {
                size_t close = src.find('}', p + 2);
                if (close != std::string::npos) {
                    std::string col = src.substr(p + 2, close - (p + 2));
                    if (col.find('%') != std::string::npos)
                        col = expandPercentAndBackslash(col, state, home);
                    out += ansiColor(col, code == 'K');
                    i = close;
                    continue;
                }
            }
            // %D{strftime}
            if (code == 'D' && p + 1 < src.size() && src[p + 1] == '{') {
                size_t close = src.find('}', p + 2);
                if (close != std::string::npos) {
                    std::string fmt = src.substr(p + 2, close - (p + 2));
                    out += formatTime(fmt.empty() ? "%Y-%m-%d" : fmt.c_str());
                    i = close;
                    continue;
                }
            }
            // Conditional ternary: %(cond<delim>true<delim>false)
            if (code == '(' && p + 2 < src.size()) {
                size_t cp = p + 1;
                bool cHasNum = false;
                int cNum = 0;
                while (cp < src.size() && std::isdigit((unsigned char)src[cp])) {
                    cHasNum = true;
                    cNum = cNum * 10 + (src[cp++] - '0');
                }
                if (cp + 1 < src.size()) {
                    char condCh = src[cp++];
                    char delim = src[cp++];
                    // Scan true-branch up to unnested delim, then false-branch up to unnested ')'
                    auto scanBranch = [&](size_t start, char stopCh, size_t& endOut) -> std::string {
                        int condDepth = 0;
                        int parenDepth = 0;
                        size_t k = start;
                        while (k < src.size()) {
                            if (src[k] == '%' && k + 1 < src.size()) {
                                size_t q = k + 1;
                                if (q < src.size() && src[q] == '-') q++;
                                while (q < src.size() && std::isdigit((unsigned char)src[q])) q++;
                                if (q < src.size()) {
                                    if (src[q] == '(') { condDepth++; k = q + 1; continue; }
                                    if (src[q] == '{') {
                                        size_t cl = src.find("%}", q + 1);
                                        if (cl != std::string::npos) { k = cl + 2; continue; }
                                    }
                                    k = q + 1;
                                    continue;
                                }
                            }
                            if (condDepth == 0 && parenDepth == 0 && src[k] == stopCh) break;
                            if (src[k] == '(') { parenDepth++; }
                            else if (src[k] == ')') {
                                if (parenDepth > 0) parenDepth--;
                                else if (condDepth > 0) condDepth--;
                            }
                            k++;
                        }
                        endOut = k;
                        return src.substr(start, k - start);
                    };
                    size_t mid = cp, endP = cp;
                    std::string tBranch = scanBranch(cp, delim, mid);
                    std::string fBranch;
                    if (mid < src.size() && src[mid] == delim) {
                        fBranch = scanBranch(mid + 1, ')', endP);
                    } else {
                        endP = mid;
                    }
                    if (endP < src.size() && src[endP] == ')') {
                        bool ok = evalPromptCond(condCh, cNum, cHasNum, state, home);
                        out += expandPercentAndBackslash(ok ? tBranch : fBranch, state, home);
                        i = endP;
                        continue;
                    }
                }
            }

            i = p;
            switch (code) {
                case '%': out += '%'; break;
                case 'n': out += getUser(state); break;
                case 'm': out += getHost(false); break;
                case 'M': out += getHost(true); break;
                case '~': out += hasNum ? tailComponents(shortCwd, num) : shortCwd; break;
                case 'd': case '/': out += hasNum ? tailComponents(cwd, num) : cwd; break;
                case 'c': case '.': out += tailComponents(shortCwd, hasNum ? num : 1); break;
                case 'C': out += tailComponents(cwd, hasNum ? num : 1); break;
                case '#': out += (isRoot ? "#" : "%"); break;
                case '?': out += std::to_string(state.lastStatus); break;
                case 'N': out += state.scriptName; break;
                case '*': out += formatTime("%H:%M:%S"); break;
                case 'T': out += formatTime("%H:%M"); break;
                case 't': case '@': out += formatTime("%I:%M%p"); break;
                case 'W': out += formatTime("%m/%d/%y"); break;
                case 'D': out += formatTime("%y-%m-%d"); break;
                case 'B': out += "\x1b[1m"; break;
                case 'b': out += "\x1b[22m"; break;
                case 'U': out += "\x1b[4m"; break;
                case 'u': out += "\x1b[24m"; break;
                case 'S': out += "\x1b[7m"; break;
                case 's': out += "\x1b[27m"; break;
                case 'f': out += "\x1b[39m"; break;
                case 'k': out += "\x1b[49m"; break;
                case 'F': out += "\x1b[39m"; break;
                case 'K': out += "\x1b[49m"; break;
                case '}': break;
                default: out += '%'; out += code; break;
            }
            continue;
        }

        out += c;
    }
    return out;
}

std::string lookupPromptVar(const ShellState& state, const char* name) {
    auto it = state.vars.find(name);
    if (it != state.vars.end()) return it->second;
    if (const char* e = getenv(name)) return e;
    return "";
}

bool hasPromptVar(const ShellState& state, const char* name) {
    return state.vars.count(name) > 0 || getenv(name) != nullptr;
}

} // namespace

std::string expand(const std::string& raw, ShellState& state, const std::string& home) {
    if (raw.empty()) return "";
    std::string h = home;
    if (h.empty()) { if (const char* e = getenv("HOME")) h = e; }

    // Protect top-level Bash `\$` (not preceded by an escaped `\\` and not inside `$(...)`)
    // from `$` variable expansion before running prompt_subst.
    static const std::string kBashDollar = "\x04";
    std::string pre;
    pre.reserve(raw.size());
    int cmdSubDepth = 0;
    for (size_t i = 0; i < raw.size(); i++) {
        if (raw[i] == '$' && i + 1 < raw.size() && raw[i + 1] == '(') {
            cmdSubDepth++;
            pre += "$(";
            i++;
            continue;
        }
        if (cmdSubDepth > 0) {
            if (raw[i] == ')') cmdSubDepth--;
            pre += raw[i];
            continue;
        }
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            if (raw[i + 1] == '\\') {
                pre += "\\\\";
                i++;
                continue;
            }
            if (raw[i + 1] == '$') {
                pre += kBashDollar;
                i++;
                continue;
            }
        }
        pre += raw[i];
    }

    // Perform parameter & command substitution (`$VAR`, `${...}`, `$(...)`) unless
    // explicitly disabled via `unsetopt prompt_subst`.
    bool allowSubst = true;
    if (auto it = state.shellOpts.find("promptsubst"); it != state.shellOpts.end()) {
        allowSubst = it->second;
    }
    std::string subst = pre;
    if (allowSubst && pre.find('$') != std::string::npos) {
        subst = expandWord(pre, state);
    }

    // Restore Bash `\$` so the backslash pass turns it into `#` or `$`.
    std::string restored;
    restored.reserve(subst.size());
    for (char c : subst) {
        if (c == '\x04') restored += "\\$";
        else if (c != '\x01' && c != '\x02') restored += c;
    }

    return expandPercentAndBackslash(restored, state, h);
}

std::string buildLeftPrompt(ShellState& state, const std::string& home) {
    if (state.functions.count("ark_prompt")) {
        return captureCommandOutput("ark_prompt", state);
    }
    if (arkcompat::fishEnabled() && state.functions.count("fish_prompt")) {
        return captureCommandOutput("fish_prompt", state);
    }
    if (hasPromptVar(state, "PROMPT")) {
        return expand(lookupPromptVar(state, "PROMPT"), state, home);
    }
    if (hasPromptVar(state, "PS1")) {
        return expand(lookupPromptVar(state, "PS1"), state, home);
    }
    return (geteuid() == 0) ? "# " : (arkcompat::zshEnabled() ? "% " : "$ ");
}

std::string buildRightPrompt(ShellState& state, const std::string& home) {
    if (state.functions.count("ark_rprompt")) {
        std::string s = captureCommandOutput("ark_rprompt", state);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        return s;
    }
    if (arkcompat::fishEnabled() && state.functions.count("fish_right_prompt")) {
        std::string s = captureCommandOutput("fish_right_prompt", state);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        return s;
    }
    if (hasPromptVar(state, "RPROMPT")) {
        return expand(lookupPromptVar(state, "RPROMPT"), state, home);
    }
    if (hasPromptVar(state, "RPS1")) {
        return expand(lookupPromptVar(state, "RPS1"), state, home);
    }
    return "";
}

std::string buildContinuationPrompt(ShellState& state, const std::string& home) {
    if (hasPromptVar(state, "PROMPT2")) return expand(lookupPromptVar(state, "PROMPT2"), state, home);
    if (hasPromptVar(state, "PS2"))     return expand(lookupPromptVar(state, "PS2"), state, home);
    return "";
}

} // namespace arkprompt
