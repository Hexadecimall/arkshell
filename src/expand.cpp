#include "expand.h"
#include "builtins.h"
#include "compat.h"
#include "exec.h"
#include "history.h"
#include "lexer.h"
#include "platform.h"
#include "process_substitution.h"
#include "prompt_expand.h"
#include "pwsh_compat.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <iostream>
#include <random>
#include <sys/stat.h>
#include <unordered_set>
#ifndef _WIN32
#include <fnmatch.h>
#include <glob.h>
#include <sys/ioctl.h>
#include <unistd.h>

extern char** environ;
#endif

static ProcessSubstitutionHook g_processSubstitutionHook;
void setProcessSubstitutionHook(ProcessSubstitutionHook hook) {
    g_processSubstitutionHook = std::move(hook);
}

static CaptureHook g_captureHook;
void setCaptureHook(CaptureHook hook) { g_captureHook = std::move(hook); }

static bool isNameChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// Internal array element separator emitted during expandWords() so `"$@"` and
// `"${arr[@]}"` preserve individual element boundaries even inside double quotes.
static constexpr char ARR_SEP = '\x1f';
// Empty-array marker so `"$@"` / `"${arr[@]}"` with 0 elements collapses to 0 args
// instead of a single empty string "". (Distinct from processSubstitutionMarker '\x03'.)
static constexpr char ARR_EMPTY_MARK = '\x19';
// Sentinels delimiting a Fish list group inside a word so Cartesian product
// (`pre_$list`, `$a$b`, `$a$empty` -> 0 words) expands cleanly in `expandWords`.
static constexpr char FISH_LIST_START = '\x0e';
static constexpr char FISH_LIST_END   = '\x0f';
// Data Link Escape: prefixes any literal byte that collides with an internal
// sentinel (encoded as `SENT_ESC` followed by `byte + 0x40`), decoded back to
// the original byte after quote/field splitting.
static constexpr char SENT_ESC = '\x10';

static inline bool isInternalSentinelByte(char b) {
    unsigned char u = (unsigned char)b;
    return u == 0x01 || u == 0x02 || u == 0x03 ||
           u == 0x0e || u == 0x0f || u == 0x10 ||
           u == 0x19 || u == 0x1c || u == 0x1d ||
           u == 0x1e || u == 0x1f;
}

static std::string escapeSentinels(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char b : raw) {
        if (isInternalSentinelByte(b)) { out += SENT_ESC; out += (char)((unsigned char)b + 0x40); }
        else out += b;
    }
    return out;
}

static bool g_lastExpandEncoded = false;

std::string resolveNameref(const std::string& name, const ShellState& state) {
    std::string cur = name;
    for (int depth = 0; depth < 16; depth++) {
        auto it = state.namerefs.find(cur);
        if (it == state.namerefs.end() || it->second.empty() || it->second == cur) break;
        cur = it->second;
    }
    return cur;
}

// Zsh-extended glob matching: supports standard fnmatch plus:
//   - `(#i)` / `(#I)` case-insensitive toggle
//   - `<->` / `<M-N>` / `<M->` / `<-N>` numeric range match
//   - `(a|b|c)` alternation groups
static bool matchZshGlobRec(const std::string& pat, size_t pi, const std::string& txt, size_t ti, bool icase) {
    while (pi < pat.size()) {
        while (pi + 4 <= pat.size() && pat.compare(pi, 2, "(#") == 0 && pat[pi + 3] == ')') {
            if (pat[pi + 2] == 'i') icase = true;
            else if (pat[pi + 2] == 'I') icase = false;
            pi += 4;
        }
        if (pi >= pat.size()) break;
        char pc = pat[pi];
        if (pc == '\\' && pi + 1 < pat.size()) {
            if (ti >= txt.size()) return false;
            char a = pat[pi + 1], b = txt[ti];
            if (icase) { a = (char)std::tolower((unsigned char)a); b = (char)std::tolower((unsigned char)b); }
            if (a != b) return false;
            pi += 2; ti++;
            continue;
        }
        // Bash extglob `?(a|b)`, `*(a|b)`, `+(a|b)`, `@(a|b)`, `!(a|b)`
        if ((pc == '?' || pc == '*' || pc == '+' || pc == '@' || pc == '!') &&
            pi + 1 < pat.size() && pat[pi + 1] == '(') {
            int depth = 1;
            size_t close = pi + 2;
            std::vector<std::string> alts;
            std::string cur;
            while (close < pat.size() && depth > 0) {
                if (pat[close] == '\\' && close + 1 < pat.size()) { cur += pat[close]; cur += pat[close + 1]; close += 2; continue; }
                if (pat[close] == '(') { depth++; cur += pat[close++]; continue; }
                if (pat[close] == ')') { depth--; if (depth == 0) break; cur += pat[close++]; continue; }
                if (pat[close] == '|' && depth == 1) { alts.push_back(cur); cur.clear(); close++; continue; }
                cur += pat[close++];
            }
            if (depth == 0) {
                alts.push_back(cur);
                std::string tail = pat.substr(close + 1);
                auto matchAnyAlt = [&](const std::string& sub) {
                    for (const auto& alt : alts)
                        if (matchZshGlobRec(alt, 0, sub, 0, icase)) return true;
                    return false;
                };
                if (pc == '@') {
                    for (const auto& alt : alts)
                        if (matchZshGlobRec(alt + tail, 0, txt, ti, icase)) return true;
                    return false;
                }
                if (pc == '?') {
                    if (matchZshGlobRec(tail, 0, txt, ti, icase)) return true;
                    for (const auto& alt : alts)
                        if (matchZshGlobRec(alt + tail, 0, txt, ti, icase)) return true;
                    return false;
                }
                if (pc == '!') {
                    for (size_t k = ti; k <= txt.size(); k++) {
                        if (!matchAnyAlt(txt.substr(ti, k - ti)) &&
                            matchZshGlobRec(tail, 0, txt, k, icase)) return true;
                    }
                    return false;
                }
                // `*(` (0+) or `+(` (1+): greedy/backtracking repetition
                std::function<bool(size_t, int)> repMatch = [&](size_t pos, int count) -> bool {
                    if ((pc == '*' || count >= 1) && matchZshGlobRec(tail, 0, txt, pos, icase)) return true;
                    for (size_t k = pos + 1; k <= txt.size(); k++) {
                        if (matchAnyAlt(txt.substr(pos, k - pos)) && repMatch(k, count + 1)) return true;
                    }
                    return false;
                };
                return repMatch(ti, 0);
            }
        }
        if (pc == '*') {
            while (pi < pat.size() && pat[pi] == '*') pi++;
            if (pi == pat.size()) return true;
            for (size_t k = ti; k <= txt.size(); k++) {
                if (matchZshGlobRec(pat, pi, txt, k, icase)) return true;
            }
            return false;
        }
        if (pc == '?') {
            if (ti >= txt.size()) return false;
            pi++; ti++;
            continue;
        }
        if (pc == '<') {
            size_t gt = pat.find('>', pi + 1);
            if (gt != std::string::npos) {
                std::string inside = pat.substr(pi + 1, gt - pi - 1);
                size_t dash = inside.find('-');
                bool validRange = (dash != std::string::npos);
                std::string loS = validRange ? inside.substr(0, dash) : "";
                std::string hiS = validRange ? inside.substr(dash + 1) : "";
                for (char c : loS) if (!std::isdigit((unsigned char)c)) validRange = false;
                for (char c : hiS) if (!std::isdigit((unsigned char)c)) validRange = false;
                if (validRange) {
                    long long lo = loS.empty() ? 0 : std::strtoll(loS.c_str(), nullptr, 10);
                    long long hi = hiS.empty() ? LLONG_MAX : std::strtoll(hiS.c_str(), nullptr, 10);
                    if (ti >= txt.size() || !std::isdigit((unsigned char)txt[ti])) return false;
                    size_t end = ti;
                    while (end < txt.size() && std::isdigit((unsigned char)txt[end])) end++;
                    for (size_t len = end - ti; len >= 1; len--) {
                        long long v = std::strtoll(txt.substr(ti, len).c_str(), nullptr, 10);
                        if (v >= lo && v <= hi && matchZshGlobRec(pat, gt + 1, txt, ti + len, icase))
                            return true;
                    }
                    return false;
                }
            }
        }
        if (pc == '(') {
            int depth = 1;
            size_t close = pi + 1;
            std::vector<std::string> alts;
            std::string cur;
            while (close < pat.size() && depth > 0) {
                if (pat[close] == '\\' && close + 1 < pat.size()) { cur += pat[close]; cur += pat[close + 1]; close += 2; continue; }
                if (pat[close] == '(') { depth++; cur += pat[close++]; continue; }
                if (pat[close] == ')') { depth--; if (depth == 0) break; cur += pat[close++]; continue; }
                if (pat[close] == '|' && depth == 1) { alts.push_back(cur); cur.clear(); close++; continue; }
                cur += pat[close++];
            }
            if (depth == 0 && !alts.empty()) {
                alts.push_back(cur);
                std::string tail = pat.substr(close + 1);
                for (const auto& alt : alts) {
                    if (matchZshGlobRec(alt + tail, 0, txt, ti, icase)) return true;
                }
                return false;
            }
        }
        if (pc == '[') {
            size_t rb = pi + 1;
            if (rb < pat.size() && (pat[rb] == '!' || pat[rb] == '^')) rb++;
            if (rb < pat.size() && pat[rb] == ']') rb++;
            while (rb < pat.size() && pat[rb] != ']') {
                if (pat[rb] == '[' && rb + 1 < pat.size() && (pat[rb + 1] == ':' || pat[rb + 1] == '.' || pat[rb + 1] == '=')) {
                    char delim = pat[rb + 1];
                    size_t endCls = pat.find(std::string(1, delim) + "]", rb + 2);
                    if (endCls != std::string::npos) { rb = endCls + 2; continue; }
                }
                rb++;
            }
            if (rb < pat.size()) {
                if (ti >= txt.size()) return false;
                std::string cls = pat.substr(pi, rb - pi + 1);
                if (cls.size() >= 2 && cls[1] == '^') cls[1] = '!';
                std::string one(1, txt[ti]);
                int fl = icase ? FNM_CASEFOLD : 0;
                if (::fnmatch(cls.c_str(), one.c_str(), fl) != 0) return false;
                pi = rb + 1; ti++;
                continue;
            }
        }
        if (ti >= txt.size()) return false;
        char a = pc, b = txt[ti];
        if (icase) { a = (char)std::tolower((unsigned char)a); b = (char)std::tolower((unsigned char)b); }
        if (a != b) return false;
        pi++; ti++;
    }
    return ti == txt.size();
}

bool zshGlobMatch(const std::string& pattern, const std::string& text) {
    // Zsh extended-glob exclusion `pat1~pat2` at top level (paren depth 0, unescaped)
    {
        int pd = 0, bd = 0;
        for (size_t i = 0; i < pattern.size(); i++) {
            if (pattern[i] == '\\' && i + 1 < pattern.size()) { i++; continue; }
            if (pattern[i] == '[' && bd == 0) { bd = 1; continue; }
            if (pattern[i] == ']' && bd == 1) { bd = 0; continue; }
            if (bd > 0) continue;
            if (pattern[i] == '(') pd++;
            else if (pattern[i] == ')' && pd > 0) pd--;
            else if (pattern[i] == '~' && pd == 0 && i > 0 && i + 1 < pattern.size()) {
                return zshGlobMatch(pattern.substr(0, i), text) &&
                       !zshGlobMatch(pattern.substr(i + 1), text);
            }
        }
    }
    // Zsh extended-glob negation `^pat`
    if (pattern.size() >= 2 && pattern[0] == '^') {
        return !zshGlobMatch(pattern.substr(1), text);
    }
    if (pattern.find("(#") == std::string::npos &&
        pattern.find('<') == std::string::npos &&
        pattern.find('(') == std::string::npos) {
        return ::fnmatch(pattern.c_str(), text.c_str(), 0) == 0;
    }
    return matchZshGlobRec(pattern, 0, text, 0, false);
}

void dedupArrayIfUnique(const std::string& arrayName, ShellState& state) {
    if (!state.uniqueArrays.count(arrayName)) return;
    auto it = state.arrays.find(arrayName);
    if (it == state.arrays.end()) return;
    std::unordered_set<std::string> seen;
    std::vector<std::string> uniq;
    for (const auto& [_, s] : it->second.elems) {
        if (seen.insert(s).second) uniq.push_back(s);
    }
    it->second.assignVec(uniq);
    if (arrayName == "fpath") state.fpath = uniq;
}

static bool isActiveZshTiedPath(const std::string& name, const ShellState& state) {
    if (!arkcompat::zshEnabled()) return false;
    if (name != "path" && name != "fpath") return false;
    if (state.vars.count(name) || state.unsetLocalVars.count(name)) return false;
    return true;
}

void syncTiedScalarToArray(const std::string& scalarName, ShellState& state) {
    std::string arrName, sep(1, platform::pathListSep());
    if (auto it = state.tiedScalars.find(scalarName); it != state.tiedScalars.end()) {
        arrName = it->second.first; sep = it->second.second;
    } else if (scalarName == "PATH" && isActiveZshTiedPath("path", state)) { arrName = "path"; }
    else if (scalarName == "FPATH" && isActiveZshTiedPath("fpath", state)) { arrName = "fpath"; }
    else return;

    if (sep.empty()) sep = std::string(1, platform::pathListSep());
    std::string val;
    if (auto vit = state.vars.find(scalarName); vit != state.vars.end()) val = vit->second;
    else if (const char* e = getenv(scalarName.c_str())) val = e;

    std::vector<std::string> parts;
    if (!val.empty()) {
        size_t pos = 0;
        while (pos <= val.size()) {
            size_t hit = val.find(sep, pos);
            parts.push_back(hit == std::string::npos ? val.substr(pos) : val.substr(pos, hit - pos));
            if (hit == std::string::npos) break;
            pos = hit + sep.size();
        }
    }
    size_t beforeSz = parts.size();
    state.arrays[arrName].assignVec(parts);
    dedupArrayIfUnique(arrName, state);
    if (state.arrays[arrName].size() != beforeSz) {
        std::string joined;
        auto vec = state.arrays[arrName].values();
        for (size_t i = 0; i < vec.size(); i++) { if (i) joined += sep; joined += vec[i]; }
        state.vars[scalarName] = joined;
        if (scalarName == "PATH" || scalarName == "FPATH" || state.exportedVars.count(scalarName) || getenv(scalarName.c_str()))
            ::setenv(scalarName.c_str(), joined.c_str(), 1);
    }
    if (arrName == "fpath") state.fpath = state.arrays[arrName].values();
}

void syncTiedArrayToScalar(const std::string& arrayName, ShellState& state) {
    dedupArrayIfUnique(arrayName, state);
    if (arrayName == "fpath" && state.arrays.count("fpath")) state.fpath = state.arrays["fpath"].values();

    std::string scalarName, sep(1, platform::pathListSep());
    if (auto it = state.tiedArrays.find(arrayName); it != state.tiedArrays.end()) {
        scalarName = it->second.first; sep = it->second.second;
    } else if (arrayName == "path" && isActiveZshTiedPath("path", state)) { scalarName = "PATH"; }
    else if (arrayName == "fpath" && isActiveZshTiedPath("fpath", state)) { scalarName = "FPATH"; }
    else return;

    std::vector<std::string> vec = (arrayName == "fpath" && !state.arrays.count("fpath"))
                                       ? state.fpath : state.arrays[arrayName].values();
    std::string joined;
    for (size_t i = 0; i < vec.size(); i++) {
        if (i) joined += sep;
        joined += vec[i];
    }
    state.vars[scalarName] = joined;
    if (scalarName == "PATH" || scalarName == "FPATH" || state.exportedVars.count(scalarName) || getenv(scalarName.c_str()))
        ::setenv(scalarName.c_str(), joined.c_str(), 1);
}

static std::string findExecOnPath(const std::string& cmd, const ShellState& state) {
    if (cmd.empty()) return "";
    if (cmd.find('/') != std::string::npos || cmd.find('\\') != std::string::npos) {
        return platform::resolveExecutable(cmd);
    }
    std::string pathStr;
    if (auto it = state.vars.find("PATH"); it != state.vars.end()) pathStr = it->second;
    else if (const char* p = getenv("PATH")) pathStr = p;
    char sep = platform::pathListSep();
    size_t pos = 0;
    while (pos <= pathStr.size()) {
        size_t colon = pathStr.find(sep, pos);
        std::string dir = (colon == std::string::npos) ? pathStr.substr(pos) : pathStr.substr(pos, colon - pos);
        if (!dir.empty()) {
            std::string hit = platform::resolveExecutable(dir + "/" + cmd);
            if (!hit.empty()) return hit;
        }
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return "";
}

static bool isZshSpecialAssoc(const std::string& name) {
    return arkcompat::zshEnabled() &&
           (name == "commands" || name == "functions" || name == "aliases" ||
            name == "galiases" || name == "saliases" || name == "builtins" ||
            name == "parameters" || name == "options" || name == "sysparams");
}

static std::string normZshOptKey(const std::string& raw) {
    std::string out;
    for (char c : raw) if (c != '_' && c != '-') out += (char)std::tolower((unsigned char)c);
    return out;
}

static std::string lookupZshSpecialAssoc(const std::string& name, const std::string& key,
                                         const ShellState& state, bool& found) {
    found = false;
    if (name == "commands") {
        std::string p = findExecOnPath(key, state);
        if (!p.empty()) { found = true; return p; }
        return "";
    }
    if (name == "functions") {
        if (state.functions.count(key) || state.autoloadFuncs.count(key)) { found = true; return "defined"; }
        return "";
    }
    if (name == "aliases") {
        auto it = state.aliases.find(key);
        if (it != state.aliases.end()) { found = true; return it->second; }
        return "";
    }
    if (name == "galiases") {
        auto it = state.globalAliases.find(key);
        if (it != state.globalAliases.end()) { found = true; return it->second; }
        return "";
    }
    if (name == "saliases") {
        auto it = state.suffixAliases.find(key);
        if (it != state.suffixAliases.end()) { found = true; return it->second; }
        return "";
    }
    if (name == "builtins") {
        if (builtinRegistry().count(key) && !state.disabledBuiltins.count(key)) { found = true; return "defined"; }
        return "";
    }
    if (name == "parameters") {
        if (state.assocArrays.count(key)) { found = true; return "association"; }
        if (state.arrays.count(key)) { found = true; return "array"; }
        if (state.integerVars.count(key)) { found = true; return "integer"; }
        if (state.vars.count(key) || getenv(key.c_str())) { found = true; return "scalar"; }
        return "";
    }
    if (name == "options") {
        std::string nk = normZshOptKey(key);
        auto it = state.shellOpts.find(nk);
        found = true;
        return (it != state.shellOpts.end() && it->second) ? "on" : "off";
    }
    if (name == "sysparams") {
        if (key == "pid") { found = true; return std::to_string((long)getpid()); }
        if (key == "ppid") { found = true; return std::to_string((long)getppid()); }
        return "";
    }
    return "";
}

static std::vector<std::string> keysZshSpecialAssoc(const std::string& name, const ShellState& state) {
    std::vector<std::string> out;
    if (name == "functions") {
        for (const auto& kv : state.functions) out.push_back(kv.first);
        for (const auto& f : state.autoloadFuncs) out.push_back(f);
    } else if (name == "aliases") {
        for (const auto& kv : state.aliases) out.push_back(kv.first);
    } else if (name == "galiases") {
        for (const auto& kv : state.globalAliases) out.push_back(kv.first);
    } else if (name == "saliases") {
        for (const auto& kv : state.suffixAliases) out.push_back(kv.first);
    } else if (name == "builtins") {
        for (const auto& kv : builtinRegistry())
            if (!state.disabledBuiltins.count(kv.first)) out.push_back(kv.first);
    } else if (name == "parameters") {
        for (const auto& kv : state.vars) out.push_back(kv.first);
        for (const auto& kv : state.arrays) out.push_back(kv.first);
        for (const auto& kv : state.assocArrays) out.push_back(kv.first);
    } else if (name == "options") {
        for (const auto& kv : state.shellOpts) out.push_back(kv.first);
    } else if (name == "sysparams") {
        out = {"pid", "ppid"};
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

static bool hasShellOpt(const ShellState& state, const std::string& opt) {
    auto it = state.shellOpts.find(opt);
    return it != state.shellOpts.end() && it->second;
}

static std::string shellQuoteWord(const std::string& s) {
    if (s.empty()) return "''";
    bool safe = true;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '_' || c == '/' || c == '.' || c == '-' || c == ':' || c == '@')) {
            safe = false; break;
        }
    }
    if (safe) return s;
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

std::string getScalarVar(const std::string& rawName, const ShellState& state) {
    std::string name = resolveNameref(rawName, state);
    if (name == "BASHPID") return std::to_string((long)getpid());
    if (name == "PPID") return std::to_string((long)getppid());
    if (name == "UID") return std::to_string((long)getuid());
    if (name == "EUID") return std::to_string((long)geteuid());
    if (name == "BASH_SUBSHELL") return std::to_string(state.subshellDepth);
    if (name == "BASH_COMMAND") return state.bashCommand;
    if (name == "BASH_EXECUTION_STRING") return state.bashExecString;
    if (name == "LINENO") {
        if (auto it = state.vars.find("LINENO"); it != state.vars.end()) return it->second;
        return std::to_string(state.currentLine);
    }
    if (name == "_") return state.lastArg;
    if (name == "HISTCMD") return state.history ? std::to_string((long)state.history->lines().size() + 1) : "1";
    if (name == "SRANDOM") {
        static std::random_device rd;
        static std::mt19937 srng(rd());
        return std::to_string((unsigned long)srng());
    }
    if (name == "RANDOM") {
        static std::mt19937 rng;
        static pid_t seededPid = 0;
        pid_t curPid = getpid();
        if (seededPid != curPid) {
            seededPid = curPid;
            rng.seed((unsigned)std::chrono::steady_clock::now().time_since_epoch().count() ^ ((unsigned)curPid * 2654435761u));
        }
        return std::to_string(rng() % 32768);
    }
    if (name == "SECONDS") {
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - state.startTime).count();
        return std::to_string(elapsed);
    }
    if (name == "EPOCHSECONDS") {
        return std::to_string((long long)std::time(nullptr));
    }
    if (name == "EPOCHREALTIME") {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        double sec = std::chrono::duration<double>(now).count();
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6f", sec);
        return buf;
    }
    if (name == "PWD") return !state.cwd.empty() ? state.cwd : (getenv("PWD") ? getenv("PWD") : "");
    if (name == "status" && (arkcompat::fishEnabled() || arkcompat::zshEnabled())) {
        auto it = state.vars.find("status");
        if (it != state.vars.end()) return it->second;
        return std::to_string(state.lastStatus);
    }
    if (name == "PIPESTATUS" || name == "pipestatus") {
        return state.pipestatus.empty() ? std::to_string(state.lastStatus) : std::to_string(state.pipestatus[0]);
    }
    if (name == "ARK_COMPAT_SUMMARY") return arkcompat::summary();
    auto it = state.vars.find(name);
    if (it != state.vars.end()) return it->second;
    if (arkcompat::zshEnabled()) {
        const char* aliasName = nullptr;
        if (name == "PS1") aliasName = "PROMPT";
        else if (name == "PROMPT") aliasName = "PS1";
        else if (name == "RPS1") aliasName = "RPROMPT";
        else if (name == "RPROMPT") aliasName = "RPS1";
        else if (name == "PS2") aliasName = "PROMPT2";
        else if (name == "PROMPT2") aliasName = "PS2";
        if (aliasName) {
            if (auto pit = state.vars.find(aliasName); pit != state.vars.end()) return pit->second;
        }
    }
    auto ait = state.arrays.find(name);
    if (ait != state.arrays.end()) return ait->second.firstVal();
    if (state.unsetLocalVars.count(name)) return "";
    if (const char* e = getenv(name.c_str())) return e;
    if (name == "BASH_VERSION" && arkcompat::bashEnabled()) return "5.2.37(1)-release";
    if (name == "BASH" && arkcompat::bashEnabled()) {
        if (auto bit = state.vars.find("ARK_EXE"); bit != state.vars.end() && !bit->second.empty())
            return bit->second;
        return "/usr/local/bin/ark";
    }
    if (name == "BASH_VERSINFO" && arkcompat::bashEnabled()) return "5";
    if (name == "FUNCNAME") return state.funcNameStack.empty() ? "" : state.funcNameStack.back();
    if (name == "BASH_SOURCE") return state.sourceStack.empty() ? state.scriptName : state.sourceStack.back();
    if (name == "BASH_LINENO") return state.lineStack.empty() ? "0" : std::to_string(state.lineStack.back());
    if (name == "DIRSTACK") return state.dirStack.empty() ? state.cwd : state.dirStack.back();
    if (name == "SHELLOPTS") {
        std::string opts;
        auto addO = [&](const char* o, bool on) { if (on) { if (!opts.empty()) opts += ":"; opts += o; } };
        addO("allexport", state.optAllexport); addO("braceexpand", state.optBraceexpand);
        addO("emacs", state.optEmacs); addO("errexit", state.errexit);
        addO("errtrace", state.optErrtrace); addO("functrace", state.optFunctrace);
        addO("hashall", state.optHashall); addO("history", state.optHistory);
        addO("interactive-comments", true);
        addO("monitor", state.optMonitor || state.inInteractive); addO("noclobber", state.optNoclobber);
        addO("noglob", state.optNoglob); addO("nounset", state.nounset);
        addO("pipefail", state.pipefail); addO("posix", state.optPosix);
        addO("vi", state.optVi); addO("xtrace", state.xtrace);
        return opts;
    }
    if (name == "BASHOPTS") {
        std::vector<std::string> onOpts;
        for (const auto& [k, v] : state.shellOpts) if (v) onOpts.push_back(k);
        std::sort(onOpts.begin(), onOpts.end());
        std::string out;
        for (size_t k = 0; k < onOpts.size(); k++) { if (k) out += ":"; out += onOpts[k]; }
        return out;
    }
    if (name == "OSTYPE") {
#ifdef __APPLE__
        return "darwin24.0";
#else
        return "linux-gnu";
#endif
    }
    if (name == "HOSTTYPE") {
#if defined(__aarch64__) || defined(__arm64__)
        return "arm64";
#else
        return "x86_64";
#endif
    }
    if (name == "MACHTYPE") {
#ifdef __APPLE__
        return "arm64-apple-darwin24.0";
#elif defined(_WIN32)
        return "x86_64-pc-windows-gnu";
#else
        return "x86_64-pc-linux-gnu";
#endif
    }
    if (name == "HOST" || name == "HOSTNAME") { char h[256] = {0}; gethostname(h, sizeof(h) - 1); return h; }
    if (name == "USERNAME") { const char* u = getenv("USER"); return u ? u : ""; }
    if (name == "LINES" || name == "COLUMNS") {
        int r = 0, c = 0;
        if (platform::terminalSize(r, c) && r > 0 && c > 0)
            return std::to_string(name == "LINES" ? r : c);
        return name == "LINES" ? "24" : "80";
    }
    if (arkcompat::zshEnabled()) {
        if (name == "ZSH_VERSION") return "5.9";
        if (name == "ZSH_NAME") return "zsh";
    }
    if (arkcompat::fishEnabled()) {
        if (name == "FISH_VERSION" || name == "version") return "4.0.0";
        if (name == "CMD_DURATION") return std::to_string(state.lastCmdDurationMs);
        if (name == "fish_pid") return std::to_string((long)(state.rootPid > 0 ? state.rootPid : getpid()));
        if (name == "last_pid") return state.lastBgPid > 0 ? std::to_string((long)state.lastBgPid) : "";
        if (name == "hostname") { char h[256] = {0}; gethostname(h, sizeof(h) - 1); return h; }
    }
    if (arkcompat::pwshEnabled()) {
        if (name == "LASTEXITCODE") return std::to_string(state.lastStatus);
        if (name == "PID") return std::to_string((long)(state.rootPid > 0 ? state.rootPid : getpid()));
        if (name == "true") return "true";
        if (name == "false") return "false";
        if (name == "null") return "";
        if (name == "PROFILE") return arkpwsh::defaultProfilePath();
#ifdef _WIN32
        if (name == "IsWindows") return "true";
        if (name == "IsMacOS") return "false";
        if (name == "IsLinux") return "false";
#elif defined(__APPLE__)
        if (name == "IsWindows") return "false";
        if (name == "IsMacOS") return "true";
        if (name == "IsLinux") return "false";
#else
        if (name == "IsWindows") return "false";
        if (name == "IsMacOS") return "false";
        if (name == "IsLinux") return "true";
#endif
    }
    return "";
}

static bool isVarSet(const std::string& rawName, const ShellState& state) {
    std::string name = resolveNameref(rawName, state);
    if (state.vars.count(name) || state.arrays.count(name) || state.assocArrays.count(name)) return true;
    if (state.unsetLocalVars.count(name)) return false;
    if (name == "RANDOM" || name == "SRANDOM" || name == "SECONDS" || name == "EPOCHSECONDS" ||
        name == "EPOCHREALTIME" || name == "PWD" || name == "PIPESTATUS" || name == "BASHPID" ||
        name == "PPID" || name == "UID" || name == "EUID" || name == "LINENO" ||
        name == "BASH_SUBSHELL" || name == "SHELLOPTS" || name == "BASHOPTS" ||
        name == "OSTYPE" || name == "HOSTTYPE" || name == "MACHTYPE" || name == "HOSTNAME" ||
        name == "HISTCMD" || name == "LINES" || name == "COLUMNS" || name == "_") return true;
    if (arkcompat::bashEnabled() &&
        (name == "BASH_VERSION" || name == "BASH_VERSINFO" || name == "BASH" ||
         name == "BASH_SOURCE" || name == "FUNCNAME" || name == "BASH_LINENO" || name == "DIRSTACK"))
        return true;
    if (name == "status" && (arkcompat::fishEnabled() || arkcompat::zshEnabled())) return true;
    if (arkcompat::zshEnabled() &&
        (name == "ZSH_VERSION" || name == "ZSH_NAME" ||
         name == "HOST" || name == "USERNAME" || name == "argv" ||
         isActiveZshTiedPath(name, state)))
        return true;
    if (arkcompat::fishEnabled() &&
        (name == "FISH_VERSION" || name == "version" || name == "CMD_DURATION" ||
         name == "fish_pid" || name == "last_pid" || name == "hostname" ||
         state.emptyLists.count(name)))
        return true;
    if (arkcompat::pwshEnabled() &&
        (name == "LASTEXITCODE" || name == "PID" || name == "true" || name == "false" ||
         name == "null" || name == "IsWindows" || name == "IsMacOS" || name == "IsLinux" ||
         name == "PROFILE"))
        return true;
    if (isZshSpecialAssoc(name)) return true;
    return getenv(name.c_str()) != nullptr;
}

static std::string lookupVar(const std::string& name, const ShellState& state) {
    return getScalarVar(name, state);
}

static std::string joinVec(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

static std::string ifsJoinSep(const ShellState& state) {
    auto it = state.vars.find("IFS");
    if (it == state.vars.end()) return " ";
    return it->second.empty() ? std::string() : it->second.substr(0, 1);
}

static std::string encodeArrayExpansion(const std::vector<std::string>& elems, bool splitElems, const std::string& joinSep = " ") {
    if (!splitElems) { g_lastExpandEncoded = false; return joinVec(elems, joinSep); }
    g_lastExpandEncoded = true;
    if (elems.empty()) return std::string(1, ARR_EMPTY_MARK);
    std::string out;
    for (size_t i = 0; i < elems.size(); i++) {
        if (i) out += ARR_SEP;
        out += escapeSentinels(elems[i]);
    }
    return out;
}

// --- Arithmetic expansion: $(( expr )) --------------------------------------
namespace {
struct ArithEval {
    const std::string& s;
    size_t pos = 0;
    const ShellState& state;
    bool ok = true;

    ArithEval(const std::string& str, const ShellState& st) : s(str), state(st) {}

    void skipSpace() { while (pos < s.size() && std::isspace((unsigned char)s[pos])) pos++; }
    bool eof() { skipSpace(); return pos >= s.size(); }
    char peek() { skipSpace(); return pos < s.size() ? s[pos] : '\0'; }

    bool eat(const char* op) {
        skipSpace();
        size_t n = std::strlen(op);
        if (s.compare(pos, n, op) == 0) { pos += n; return true; }
        return false;
    }

    long parsePrimary() {
        skipSpace();
        if (pos >= s.size()) { ok = false; return 0; }
        char c = s[pos];
        if (c == '(') {
            pos++;
            long v = parseExpr();
            skipSpace();
            if (pos < s.size() && s[pos] == ')') pos++; else ok = false;
            return v;
        }
        if (std::isdigit((unsigned char)c)) {
            size_t j = pos;
            // Support Bash/Zsh `base#number` (bases 2..64, e.g. `10#08`, `16#ff`)
            size_t dEnd = pos;
            while (dEnd < s.size() && std::isdigit((unsigned char)s[dEnd])) dEnd++;
            if (dEnd < s.size() && s[dEnd] == '#') {
                int base = std::atoi(s.substr(pos, dEnd - pos).c_str());
                j = dEnd + 1;
                long long val = 0;
                if (base >= 2 && base <= 64) {
                    while (j < s.size()) {
                        char dc = s[j];
                        int dv = -1;
                        if (dc >= '0' && dc <= '9') dv = dc - '0';
                        else if (dc >= 'a' && dc <= 'z') dv = 10 + (dc - 'a');
                        else if (dc >= 'A' && dc <= 'Z') dv = (base <= 36) ? (10 + (dc - 'A')) : (36 + (dc - 'A'));
                        else if (dc == '@') dv = 62;
                        else if (dc == '_') dv = 63;
                        if (dv < 0 || dv >= base) break;
                        val = val * base + dv;
                        j++;
                    }
                }
                pos = j;
                return (long)val;
            }
            int base = 10;
            if (s[j] == '0' && j + 1 < s.size() && (s[j + 1] == 'x' || s[j + 1] == 'X')) {
                base = 16; j += 2; while (j < s.size() && std::isxdigit((unsigned char)s[j])) j++;
            } else if (s[j] == '0' && j + 1 < s.size() && s[j + 1] >= '0' && s[j + 1] <= '7') {
                base = 8; while (j < s.size() && s[j] >= '0' && s[j] <= '7') j++;
            } else {
                while (j < s.size() && std::isdigit((unsigned char)s[j])) j++;
            }
            long long v = std::strtoll(s.substr(pos, j - pos).c_str(), nullptr, base);
            pos = j;
            return (long)v;
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t j = pos;
            while (j < s.size() && isNameChar(s[j])) j++;
            std::string name = s.substr(pos, j - pos);
            pos = j;
            // Support array element in arithmetic: arr[expr]
            skipSpace();
            if (pos < s.size() && s[pos] == '[') {
                pos++;
                long long idx = parseExpr();
                skipSpace();
                if (pos < s.size() && s[pos] == ']') pos++;
                std::string rname = resolveNameref(name, state);
                auto ait = state.arrays.find(rname);
                if (ait != state.arrays.end()) {
                    long long adj = state.zshIndexMode ? (idx > 0 ? idx - 1 : ait->second.resolveBashIndex(idx))
                                                       : ait->second.resolveBashIndex(idx);
                    bool found = false;
                    std::string elem = ait->second.get(adj, &found);
                    if (found) return (long)std::strtoll(elem.c_str(), nullptr, 0);
                }
                return 0;
            }
            std::string val = lookupVar(name, state);
            if (val.empty()) return 0;
            char* end = nullptr;
            long long v = std::strtoll(val.c_str(), &end, 0);
            if (end != val.c_str() && *end == '\0') return (long)v;
            ArithEval nested(val, state);
            return nested.parseExpr();
        }
        ok = false;
        return 0;
    }

    long parsePower() {
        long base = parsePrimary();
        skipSpace();
        if (pos + 1 < s.size() && s[pos] == '*' && s[pos + 1] == '*') {
            pos += 2;
            long e = parseUnary();
            if (e < 0) return 0;
            if (e > 1024) e = 1024;
            unsigned long r = 1, b = (unsigned long)base;
            for (long k = 0; k < e; k++) r *= b;
            return (long)r;
        }
        return base;
    }

    long parseUnary() {
        skipSpace();
        if (eat("!")) return !parseUnary();
        if (eat("~")) return ~parseUnary();
        if (pos < s.size() && s[pos] == '-') { pos++; return -parseUnary(); }
        if (pos < s.size() && s[pos] == '+') { pos++; return parseUnary(); }
        return parsePower();
    }

    long parseMul() {
        long v = parseUnary();
        for (;;) {
            skipSpace();
            if (eat("*")) v = v * parseUnary();
            else if (eat("/")) { long d = parseUnary(); v = (d && !(v == LONG_MIN && d == -1)) ? v / d : (d == -1 ? v : 0); }
            else if (eat("%")) { long d = parseUnary(); v = (d && !(v == LONG_MIN && d == -1)) ? v % d : 0; }
            else break;
        }
        return v;
    }

    long parseAdd() {
        long v = parseMul();
        for (;;) {
            skipSpace();
            if (pos < s.size() && s[pos] == '+' && !(pos + 1 < s.size() && s[pos + 1] == '+')) { pos++; v = v + parseMul(); }
            else if (pos < s.size() && s[pos] == '-' && !(pos + 1 < s.size() && s[pos + 1] == '-')) { pos++; v = v - parseMul(); }
            else break;
        }
        return v;
    }

    long parseShift() {
        long v = parseAdd();
        for (;;) {
            if (eat("<<")) { long sh = parseAdd(); v = (sh >= 0 && sh < 64) ? (long)((unsigned long)v << sh) : 0; }
            else if (eat(">>")) { long sh = parseAdd(); v = (sh >= 0 && sh < 64) ? (v >> sh) : 0; }
            else break;
        }
        return v;
    }

    long parseRel() {
        long v = parseShift();
        for (;;) {
            if (eat("<=")) v = (v <= parseShift());
            else if (eat(">=")) v = (v >= parseShift());
            else if (eat("<")) v = (v < parseShift());
            else if (eat(">")) v = (v > parseShift());
            else break;
        }
        return v;
    }

    long parseEq() {
        long v = parseRel();
        for (;;) {
            if (eat("==")) v = (v == parseRel());
            else if (eat("!=")) v = (v != parseRel());
            else break;
        }
        return v;
    }

    long parseBAnd() { long v = parseEq(); while (peek() == '&' && !(pos + 1 < s.size() && s[pos + 1] == '&')) { pos++; v = v & parseEq(); } return v; }
    long parseBXor() { long v = parseBAnd(); while (peek() == '^') { pos++; v = v ^ parseBAnd(); } return v; }
    long parseBOr()  { long v = parseBXor(); while (peek() == '|' && !(pos + 1 < s.size() && s[pos + 1] == '|')) { pos++; v = v | parseBXor(); } return v; }
    long parseLAnd() { long v = parseBOr(); while (eat("&&")) { long r = parseBOr(); v = (v && r); } return v; }
    long parseLOr()  { long v = parseLAnd(); while (eat("||")) { long r = parseLAnd(); v = (v || r); } return v; }

    long parseTernary() {
        long c = parseLOr();
        skipSpace();
        if (pos < s.size() && s[pos] == '?') {
            pos++;
            long a = parseTernary();
            skipSpace();
            if (pos < s.size() && s[pos] == ':') pos++; else ok = false;
            long b = parseTernary();
            return c ? a : b;
        }
        return c;
    }

    long parseComma() {
        long v = parseTernary();
        while (peek() == ',') { pos++; v = parseTernary(); }
        return v;
    }

    long parseExpr() { return parseComma(); }
};
} // namespace

static long evalArithmeticLong(const std::string& expr, const ShellState& state) {
    ArithEval e(expr, state);
    return e.parseExpr();
}

static long long evalArithMaybeMut(const std::string& expr, const ShellState& state, ShellState* mutState) {
    if (mutState) return evalArithExpr(expr, *mutState);
    return evalArithmeticLong(expr, state);
}

static std::string evalArithmetic(const std::string& expr, const ShellState& state) {
    return std::to_string(evalArithmeticLong(expr, state));
}

// Forward declaration for recursive expansion inside parameter modifiers.
static std::string expandWordInternal(const std::string& word, const ShellState& state,
                                      ShellState* mutState, bool splitElems);
static std::string stripQuoteSentinels(const std::string& s);

// Expand the operand of a parameter modifier (`${x:-'a b'}`, `${x#'a '}`, etc.):
// respects single quotes (literal), double quotes (expand `$`), and backslash escapes.
static std::string expandParamOperand(const std::string& raw, const ShellState& state,
                                      ShellState* mutState, bool keepQuoteSentinels) {
    std::string out;
    size_t i = 0, n = raw.size();
    while (i < n) {
        char c = raw[i];
        // ANSI-C quoting `$'...'` inside parameter operands (e.g. `${v//[$'\001'-$'\037'$'\177']/}`)
        if (c == '$' && i + 1 < n && raw[i + 1] == '\'') {
            i += 2;
            std::string lit;
            while (i < n && raw[i] != '\'') {
                char ch = raw[i++];
                if (ch == '\\' && i < n) {
                    char e = raw[i++];
                    switch (e) {
                        case 'n': lit += '\n'; break;
                        case 't': lit += '\t'; break;
                        case 'r': lit += '\r'; break;
                        case 'a': lit += '\a'; break;
                        case 'b': lit += '\b'; break;
                        case 'f': lit += '\f'; break;
                        case 'v': lit += '\v'; break;
                        case 'e': case 'E': lit += '\033'; break;
                        case '\\': lit += '\\'; break;
                        case '\'': lit += '\''; break;
                        case '"': lit += '"'; break;
                        case 'x': {
                            int v = 0, cnt = 0;
                            while (cnt < 2 && i < n && std::isxdigit((unsigned char)raw[i])) {
                                char d = raw[i++];
                                v = v * 16 + (d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                                cnt++;
                            }
                            if (cnt > 0) lit += (char)v; else lit += "\\x";
                            break;
                        }
                        case 'u': case 'U': {
                            int maxd = (e == 'u') ? 4 : 8;
                            unsigned cp = 0; int cnt = 0;
                            while (cnt < maxd && i < n && std::isxdigit((unsigned char)raw[i])) {
                                char d = raw[i++];
                                cp = cp * 16 + (unsigned)(d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                                cnt++;
                            }
                            if (cnt == 0) { lit += '\\'; lit += e; }
                            else if (cp < 0x80) lit += (char)cp;
                            else if (cp < 0x800) { lit += (char)(0xC0 | (cp >> 6)); lit += (char)(0x80 | (cp & 0x3F)); }
                            else if (cp < 0x10000) { lit += (char)(0xE0 | (cp >> 12)); lit += (char)(0x80 | ((cp >> 6) & 0x3F)); lit += (char)(0x80 | (cp & 0x3F)); }
                            else { lit += (char)(0xF0 | (cp >> 18)); lit += (char)(0x80 | ((cp >> 12) & 0x3F)); lit += (char)(0x80 | ((cp >> 6) & 0x3F)); lit += (char)(0x80 | (cp & 0x3F)); }
                            break;
                        }
                        default:
                            if (e >= '0' && e <= '7') {
                                int v = e - '0', cnt = 1;
                                while (cnt < 3 && i < n && raw[i] >= '0' && raw[i] <= '7') {
                                    v = v * 8 + (raw[i++] - '0'); cnt++;
                                }
                                lit += (char)v;
                            } else { lit += '\\'; lit += e; }
                            break;
                    }
                } else {
                    lit += ch;
                }
            }
            if (keepQuoteSentinels) { out += '\x02'; out += escapeSentinels(lit); out += '\x02'; }
            else out += lit;
            if (i < n) i++;
            continue;
        }
        if (c == '\'') {
            i++;
            std::string lit;
            while (i < n && raw[i] != '\'') lit += raw[i++];
            if (keepQuoteSentinels) { out += '\x02'; out += escapeSentinels(lit); out += '\x02'; }
            else out += lit;
            if (i < n) i++;
            continue;
        }
        if (c == '"') {
            i++;
            std::string seg;
            while (i < n && raw[i] != '"') {
                if (raw[i] == '\\' && i + 1 < n && (raw[i + 1] == '"' || raw[i + 1] == '\\' || raw[i + 1] == '$' || raw[i + 1] == '`')) {
                    if (raw[i + 1] == '$') { seg += '\x02'; seg += '$'; seg += '\x02'; }
                    else seg += raw[i + 1];
                    i += 2;
                    continue;
                }
                seg += raw[i++];
            }
            if (i < n) i++;
            std::string exp = expandWordInternal(seg, state, mutState, false);
            std::string clean = stripQuoteSentinels(exp);
            if (keepQuoteSentinels) { out += '\x01'; out += escapeSentinels(clean); out += '\x01'; }
            else out += clean;
            continue;
        }
        if (c == '\\' && i + 1 < n) {
            if (keepQuoteSentinels) { out += '\x02'; out += escapeSentinels(std::string(1, raw[i + 1])); out += '\x02'; }
            else out += raw[i + 1];
            i += 2;
            continue;
        }
        std::string seg;
        while (i < n && raw[i] != '\'' && raw[i] != '"' && raw[i] != '\\') seg += raw[i++];
        std::string exp = expandWordInternal(seg, state, mutState, false);
        out += keepQuoteSentinels ? exp : stripQuoteSentinels(exp);
    }
    if (keepQuoteSentinels) g_lastExpandEncoded = true;
    return out;
}

static bool paramGlobMatch(const std::string& pat, const std::string& text) {
    return arkcompat::zshEnabled() ? zshGlobMatch(pat, text) : (fnmatch(pat.c_str(), text.c_str(), 0) == 0);
}

static std::string applyScalarParamModifiers(const std::string& val, bool isSet, const std::string& name,
                                             const std::string& rest, const ShellState& state,
                                             ShellState* mutState, bool splitElems);

// Zsh path/history/text modifiers (:A, :P, :a, :h, :t, :r, :e, :l, :u, :c, :q, :Q, :s/o/n/, :gs/o/n/)
static bool applyZshPathModifiers(std::string& val, const std::string& rest) {
    if (rest.size() < 2 || rest[0] != ':') return false;
    struct ModOp { char kind; bool global = false; std::string a, b; };
    std::vector<ModOp> ops;
    size_t p = 0;
    while (p < rest.size()) {
        if (rest[p] != ':' || p + 1 >= rest.size()) return false;
        p++;
        bool glob = false;
        if (rest[p] == 'g' && p + 1 < rest.size() && rest[p + 1] == 's') { glob = true; p++; }
        char m = rest[p];
        if (m == 's' && p + 2 < rest.size()) {
            char delim = rest[p + 1];
            size_t d2 = rest.find(delim, p + 2);
            if (d2 == std::string::npos) return false;
            size_t d3 = rest.find(delim, d2 + 1);
            std::string pat = rest.substr(p + 2, d2 - (p + 2));
            std::string rep = (d3 == std::string::npos) ? rest.substr(d2 + 1) : rest.substr(d2 + 1, d3 - (d2 + 1));
            ops.push_back({'s', glob, pat, rep});
            p = (d3 == std::string::npos) ? rest.size() : d3 + 1;
            continue;
        }
        if (!std::strchr("APahtrelucqQ", m)) return false;
        ops.push_back({m, false, "", ""});
        p++;
    }
    if (ops.empty()) return false;
    for (const auto& op : ops) {
        char m = op.kind;
        if (m == 'A' || m == 'P') {
            char rp[PATH_MAX];
            if (realpath(val.c_str(), rp)) val = rp;
        } else if (m == 'a') {
            if (!val.empty() && val[0] != '/') {
                char cwd[PATH_MAX];
                if (::getcwd(cwd, sizeof(cwd))) val = std::string(cwd) + "/" + val;
            }
        } else if (m == 'h') {
            while (val.size() > 1 && val.back() == '/') val.pop_back();
            size_t sl = val.rfind('/');
            if (sl == std::string::npos) val = ".";
            else if (sl == 0) val = "/";
            else val = val.substr(0, sl);
        } else if (m == 't') {
            while (val.size() > 1 && val.back() == '/') val.pop_back();
            size_t sl = val.rfind('/');
            if (sl != std::string::npos) val = val.substr(sl + 1);
        } else if (m == 'r') {
            size_t dot = val.rfind('.');
            size_t sl = val.rfind('/');
            if (dot != std::string::npos && (sl == std::string::npos || dot > sl))
                val = val.substr(0, dot);
        } else if (m == 'e') {
            size_t dot = val.rfind('.');
            size_t sl = val.rfind('/');
            if (dot != std::string::npos && (sl == std::string::npos || dot > sl))
                val = val.substr(dot + 1);
            else val.clear();
        } else if (m == 'l') {
            for (char& ch : val) ch = (char)std::tolower((unsigned char)ch);
        } else if (m == 'u') {
            for (char& ch : val) ch = (char)std::toupper((unsigned char)ch);
        } else if (m == 'c') {
            bool nw = true;
            for (char& ch : val) {
                if (std::isalnum((unsigned char)ch)) {
                    ch = (char)(nw ? std::toupper((unsigned char)ch) : std::tolower((unsigned char)ch));
                    nw = false;
                } else nw = true;
            }
        } else if (m == 'q') {
            val = shellQuoteWord(val);
        } else if (m == 'Q') {
            if (val.size() >= 2 && ((val.front() == '\'' && val.back() == '\'') ||
                                    (val.front() == '"' && val.back() == '"')))
                val = val.substr(1, val.size() - 2);
        } else if (m == 's' && !op.a.empty()) {
            std::string out;
            size_t pos = 0;
            for (;;) {
                size_t hit = val.find(op.a, pos);
                if (hit == std::string::npos) { out += val.substr(pos); break; }
                out += val.substr(pos, hit - pos);
                out += op.b;
                pos = hit + op.a.size();
                if (!op.global) { out += val.substr(pos); break; }
            }
            val = std::move(out);
        }
    }
    return true;
}

static std::vector<std::string> getArrayElements(const std::string& rawName, const ShellState& state, bool* found = nullptr) {
    std::string name = resolveNameref(rawName, state);
    if (name == "PIPESTATUS" || name == "pipestatus") {
        if (found) *found = true;
        std::vector<std::string> out;
        for (int c : state.pipestatus) out.push_back(std::to_string(c));
        return out;
    }
    if (name == "BASH_VERSINFO" && arkcompat::bashEnabled()) {
        if (found) *found = true;
#ifdef __APPLE__
        return {"5", "2", "37", "1", "release", "arm64-apple-darwin24.0"};
#else
        return {"5", "2", "37", "1", "release", "x86_64-pc-linux-gnu"};
#endif
    }
    if (name == "FUNCNAME") {
        if (found) *found = true;
        std::vector<std::string> out(state.funcNameStack.rbegin(), state.funcNameStack.rend());
        return out;
    }
    if (name == "BASH_SOURCE") {
        if (found) *found = true;
        if (state.sourceStack.empty()) return {state.scriptName};
        return std::vector<std::string>(state.sourceStack.rbegin(), state.sourceStack.rend());
    }
    if (name == "BASH_LINENO") {
        if (found) *found = true;
        std::vector<std::string> out;
        for (auto it = state.lineStack.rbegin(); it != state.lineStack.rend(); ++it)
            out.push_back(std::to_string(*it));
        return out;
    }
    if (name == "DIRSTACK") {
        if (found) *found = true;
        std::vector<std::string> out;
        if (!state.cwd.empty()) out.push_back(state.cwd);
        for (auto it = state.dirStack.rbegin(); it != state.dirStack.rend(); ++it) out.push_back(*it);
        return out;
    }
    if (name == "argv" && arkcompat::zshEnabled()) {
        if (found) *found = true;
        return state.argStack.empty() ? std::vector<std::string>{} : state.argStack.back();
    }
    if (name == "fpath" && isActiveZshTiedPath("fpath", state)) {
        if (found) *found = true;
        if (auto it = state.arrays.find("fpath"); it != state.arrays.end()) return it->second.values();
        return state.fpath;
    }
    if (name == "path" && isActiveZshTiedPath("path", state)) {
        if (found) *found = true;
        if (auto it = state.arrays.find("path"); it != state.arrays.end()) return it->second.values();
        std::vector<std::string> out;
        std::string p = getScalarVar("PATH", state);
        char sep = platform::pathListSep();
        size_t pos = 0;
        while (!p.empty() && pos <= p.size()) {
            size_t c = p.find(sep, pos);
            out.push_back(c == std::string::npos ? p.substr(pos) : p.substr(pos, c - pos));
            if (c == std::string::npos) break;
            pos = c + 1;
        }
        return out;
    }
    if (isZshSpecialAssoc(name)) {
        if (found) *found = true;
        std::vector<std::string> vals;
        for (const auto& k : keysZshSpecialAssoc(name, state)) {
            bool f = false;
            vals.push_back(lookupZshSpecialAssoc(name, k, state, f));
        }
        return vals;
    }
    auto ait = state.arrays.find(name);
    if (ait != state.arrays.end()) {
        if (found) *found = true;
        return ait->second.values();
    }
    auto mit = state.assocArrays.find(name);
    if (mit != state.assocArrays.end()) {
        if (found) *found = true;
        std::vector<std::string> vals;
        for (const auto& kv : mit->second) vals.push_back(kv.second);
        std::sort(vals.begin(), vals.end());
        return vals;
    }
    if (found) *found = false;
    auto vit = state.vars.find(name);
    if (vit != state.vars.end()) return {vit->second};
    return {};
}

static std::vector<std::string> getArrayKeys(const std::string& rawName, const ShellState& state) {
    std::string name = resolveNameref(rawName, state);
    if (isZshSpecialAssoc(name)) return keysZshSpecialAssoc(name, state);
    auto mit = state.assocArrays.find(name);
    if (mit != state.assocArrays.end()) {
        std::vector<std::string> keys;
        for (const auto& kv : mit->second) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        return keys;
    }
    auto ait = state.arrays.find(name);
    if (ait != state.arrays.end()) {
        std::vector<std::string> keys;
        for (long long idx : ait->second.indices())
            keys.push_back(std::to_string(state.zshIndexMode ? idx + 1 : idx));
        return keys;
    }
    bool foundArr = false;
    auto elems = getArrayElements(name, state, &foundArr);
    if (foundArr) {
        std::vector<std::string> keys;
        for (size_t i = 0; i < elems.size(); i++)
            keys.push_back(std::to_string(state.zshIndexMode ? i + 1 : i));
        return keys;
    }
    if (state.vars.count(name)) return {"0"};
    return {};
}

static std::vector<std::string> splitEncodedElems(const std::string& s) {
    g_lastExpandEncoded = false;
    if (s.size() == 1 && s[0] == ARR_EMPTY_MARK) return {};
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        size_t sep = s.find(ARR_SEP, p);
        std::string raw = (sep == std::string::npos) ? s.substr(p) : s.substr(p, sep - p);
        out.push_back(stripQuoteSentinels(raw));
        if (sep == std::string::npos) break;
        p = sep + 1;
    }
    return out;
}

static std::vector<std::string> getAssocKeyValues(const std::string& rawName, const ShellState& state) {
    std::string name = resolveNameref(rawName, state);
    std::vector<std::string> out;
    if (isZshSpecialAssoc(name)) {
        for (const auto& k : keysZshSpecialAssoc(name, state)) {
            bool f = false;
            out.push_back(k);
            out.push_back(lookupZshSpecialAssoc(name, k, state, f));
        }
        return out;
    }
    auto mit = state.assocArrays.find(name);
    if (mit != state.assocArrays.end()) {
        std::vector<std::string> keys;
        for (const auto& kv : mit->second) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) { out.push_back(k); out.push_back(mit->second.at(k)); }
        return out;
    }
    return getArrayElements(name, state);
}

static bool evalZshExistence(const std::string& expr, const ShellState& state, ShellState* mutState) {
    size_t lb = expr.find('[');
    if (lb != std::string::npos && expr.back() == ']') {
        std::string name = resolveNameref(expr.substr(0, lb), state);
        std::string key = expandWordInternal(expr.substr(lb + 1, expr.size() - lb - 2), state, mutState, false);
        if (key.size() >= 2 && ((key.front() == '"' && key.back() == '"') || (key.front() == '\'' && key.back() == '\'')))
            key = key.substr(1, key.size() - 2);
        if (isZshSpecialAssoc(name)) {
            bool f = false;
            (void)lookupZshSpecialAssoc(name, key, state, f);
            return f;
        }
        if (auto mit = state.assocArrays.find(name); mit != state.assocArrays.end())
            return mit->second.count(key) > 0;
        bool arrFound = false;
        auto elems = getArrayElements(name, state, &arrFound);
        if (arrFound) {
            long long idx = evalArithMaybeMut(key, state, mutState);
            long long adj = state.zshIndexMode ? (idx > 0 ? idx - 1 : idx) : idx;
            if (adj < 0) adj = (long long)elems.size() + adj;
            return adj >= 0 && (size_t)adj < elems.size();
        }
        return false;
    }
    return isVarSet(expr, state);
}

static bool isUtf8Locale(const ShellState& state) {
    auto getLoc = [&](const char* k) -> std::string {
        if (auto it = state.vars.find(k); it != state.vars.end() && !it->second.empty()) return it->second;
        if (const char* e = getenv(k)) if (*e) return e;
        return "";
    };
    std::string loc = getLoc("LC_ALL");
    if (loc.empty()) loc = getLoc("LC_CTYPE");
    if (loc.empty()) loc = getLoc("LANG");
    if (loc.empty() || loc == "C" || loc == "POSIX") return false;
    std::string low = loc;
    for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
    return low.find("utf-8") != std::string::npos || low.find("utf8") != std::string::npos;
}

static size_t charLengthLocale(const std::string& s, const ShellState& state) {
    if (!isUtf8Locale(state)) return s.size();
    size_t cnt = 0;
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) i += 2;
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80 &&
                 ((unsigned char)s[i + 2] & 0xC0) == 0x80) i += 3;
        else if ((c & 0xF8) == 0xF0 && i + 3 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80 &&
                 ((unsigned char)s[i + 2] & 0xC0) == 0x80 && ((unsigned char)s[i + 3] & 0xC0) == 0x80) i += 4;
        else i += 1;
        cnt++;
    }
    return cnt;
}

static std::string substrLocale(const std::string& s, long long offset, long long length, bool hasLength, const ShellState& state) {
    if (!isUtf8Locale(state)) {
        long long n = (long long)s.size();
        if (offset < 0) offset = n + offset;
        if (offset < 0) offset = 0;
        if (offset > n) return "";
        if (!hasLength) return s.substr((size_t)offset);
        long long end = length < 0 ? n + length : offset + length;
        if (end > n) end = n;
        if (end < offset) end = offset;
        return s.substr((size_t)offset, (size_t)(end - offset));
    }
    std::vector<size_t> off;
    off.reserve(s.size() + 1);
    for (size_t i = 0; i < s.size(); ) {
        off.push_back(i);
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) i += 2;
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80 &&
                 ((unsigned char)s[i + 2] & 0xC0) == 0x80) i += 3;
        else if ((c & 0xF8) == 0xF0 && i + 3 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80 &&
                 ((unsigned char)s[i + 2] & 0xC0) == 0x80 && ((unsigned char)s[i + 3] & 0xC0) == 0x80) i += 4;
        else i += 1;
    }
    long long n = (long long)off.size();
    off.push_back(s.size());
    if (offset < 0) offset = n + offset;
    if (offset < 0) offset = 0;
    if (offset > n) return "";
    if (!hasLength) return s.substr(off[(size_t)offset]);
    long long end = length < 0 ? n + length : offset + length;
    if (end > n) end = n;
    if (end < offset) end = offset;
    return s.substr(off[(size_t)offset], off[(size_t)end] - off[(size_t)offset]);
}

// Expands the INNER text of a ${...} form (everything between the braces).
static std::string expandParam(const std::string& inner, const ShellState& state,
                               ShellState* mutState, bool splitElems) {
    if (inner.empty()) return "";

    // ── Zsh nested parameter expansion: ${${...}...} ─────────────────────────
    if (arkcompat::zshEnabled() && inner.size() >= 3 && inner[0] == '$' && inner[1] == '{') {
        int depth = 1;
        size_t j = 2;
        while (j < inner.size() && depth > 0) {
            if (inner[j] == '\\' && j + 1 < inner.size()) { j += 2; continue; }
            if (inner[j] == '\'' || inner[j] == '"') {
                char q = inner[j++];
                while (j < inner.size() && inner[j] != q) {
                    if (q == '"' && inner[j] == '\\' && j + 1 < inner.size()) j++;
                    j++;
                }
                if (j < inner.size()) j++;
                continue;
            }
            if (inner[j] == '{') depth++;
            else if (inner[j] == '}') { depth--; if (depth == 0) break; }
            j++;
        }
        if (depth == 0) {
            std::string subInner = inner.substr(2, j - 2);
            std::string after = inner.substr(j + 1);
            bool needElems = splitElems || (!after.empty() && after[0] == '[') ||
                             (after.size() >= 2 && after[0] == ':' && after[1] == '#');
            std::string val = expandParam(subInner, state, mutState, needElems);
            if (after.empty()) return val;
            if (applyZshPathModifiers(val, after)) return val;
            // Trailing `[(I)pat]` / `[idx]` on nested array expansion
            if (after[0] == '[' && after.back() == ']') {
                auto elems = splitEncodedElems(val);
                std::string sub = after.substr(1, after.size() - 2);
                if (sub.rfind("(I)", 0) == 0 || sub.rfind("(i)", 0) == 0) {
                    bool rev = (sub[1] == 'I');
                    std::string pat = expandWordInternal(sub.substr(3), state, mutState, false);
                    if (rev) {
                        for (long k = (long)elems.size() - 1; k >= 0; k--)
                            if (zshGlobMatch(pat, elems[(size_t)k])) return std::to_string(k + 1);
                        return "0";
                    } else {
                        for (size_t k = 0; k < elems.size(); k++)
                            if (zshGlobMatch(pat, elems[k])) return std::to_string(k + 1);
                        return std::to_string(elems.size() + 1);
                    }
                }
                long long idx = evalArithMaybeMut(expandWordInternal(sub, state, mutState, false), state, mutState);
                long long adj = (idx > 0) ? idx - 1 : (long long)elems.size() + idx;
                return (adj >= 0 && (size_t)adj < elems.size()) ? elems[(size_t)adj] : "";
            }
            if (after.size() >= 2 && after[0] == ':' && after[1] == '-')
                return val.empty() ? expandWordInternal(after.substr(2), state, mutState, false) : val;
            if (after.size() >= 2 && after[0] == ':' && after[1] == '#') {
                std::string pat = expandWordInternal(after.substr(2), state, mutState, false);
                auto elems = splitEncodedElems(val);
                std::vector<std::string> kept;
                for (const auto& e : elems) if (!zshGlobMatch(pat, e)) kept.push_back(e);
                return encodeArrayExpansion(kept, splitElems);
            }
            return val;
        }
    }

    // ── Zsh `${+expr}` existence check (1 if set, 0 if unset) ────────────────
    if (arkcompat::zshEnabled() && inner.size() >= 2 && inner[0] == '+') {
        return evalZshExistence(inner.substr(1), state, mutState) ? "1" : "0";
    }

    // ── Zsh `${=expr}` word split on IFS & `${~expr}` glob-subst ─────────────
    if (arkcompat::zshEnabled() && inner.size() >= 2 && (inner[0] == '=' || inner[0] == '~')) {
        bool wordSplit = (inner[0] == '=');
        std::string val = expandParam(inner.substr(1), state, mutState, false);
        if (!wordSplit) return val;
        std::string ifs = " \t\n";
        if (auto it = state.vars.find("IFS"); it != state.vars.end()) ifs = it->second;
        std::vector<std::string> parts;
        std::string cur;
        for (char c : val) {
            if (ifs.find(c) != std::string::npos) {
                if (!cur.empty()) { parts.push_back(cur); cur.clear(); }
            } else cur += c;
        }
        if (!cur.empty()) parts.push_back(cur);
        return encodeArrayExpansion(parts, splitElems);
    }

    // ── Zsh parameter expansion flags: ${(flags)expr} ────────────────────────
    if (arkcompat::zshEnabled() && inner.size() >= 3 && inner[0] == '(') {
        size_t close = inner.find(')');
        if (close != std::string::npos) {
            std::string flags = inner.substr(1, close - 1);
            std::string restExpr = inner.substr(close + 1);
            bool flagLines = false, flagNul = false, flagLower = false, flagUpper = false, flagCap = false;
            bool flagQuote = false, flagUnquote = false, flagIndirect = false, flagKeys = false, flagVals = false;
            int quoteStyle = 0; // 0=default, 1=qq('...'), 2=qqq("..."), 3=qqqq($'...')
            bool flagGlobEsc = false;
            bool flagType = false, flagUnique = false, flagSortAsc = false, flagSortDesc = false;
            bool flagSortIcase = false, flagSortNum = false, flagRevOrder = false;
            bool flagPrompt = false, flagMatch = false, flagAt = false, flagShellSplit = false, flagWordSplit = false;
            bool flagExpand = false;
            std::string splitSep, joinSep, lPadStr = " ", rPadStr = " ";
            bool hasSplit = false, hasJoin = false;
            int lPadWidth = 0, rPadWidth = 0;

            auto parseDelimArg = [&](size_t& idx, std::string& dst) {
                if (idx + 2 >= flags.size()) return false;
                char delim = flags[idx + 1];
                size_t endD = flags.find(delim, idx + 2);
                if (endD == std::string::npos) return false;
                dst = flags.substr(idx + 2, endD - (idx + 2));
                idx = endD;
                return true;
            };

            for (size_t f = 0; f < flags.size(); f++) {
                char fc = flags[f];
                if (fc == 'f') flagLines = true;
                else if (fc == '0') flagNul = true;
                else if (fc == 'F') { hasJoin = true; joinSep = "\n"; }
                else if (fc == 'L') flagLower = true;
                else if (fc == 'U') flagUpper = true;
                else if (fc == 'C') flagCap = true;
                else if (fc == 'q') {
                    flagQuote = true;
                    int qCount = 1;
                    while (f + 1 < flags.size() && (flags[f + 1] == '-' || flags[f + 1] == '+' || flags[f + 1] == 'q' || flags[f + 1] == 'b')) {
                        if (flags[f + 1] == 'q') qCount++;
                        f++;
                    }
                    if (qCount >= 4) quoteStyle = 3;
                    else if (qCount == 3) quoteStyle = 2;
                    else if (qCount == 2) quoteStyle = 1;
                }
                else if (fc == 'b') flagGlobEsc = true;
                else if (fc == 'Q') flagUnquote = true;
                else if (fc == 'P') flagIndirect = true;
                else if (fc == 'k') flagKeys = true;
                else if (fc == 'v') flagVals = true;
                else if (fc == 't') flagType = true;
                else if (fc == 'u') flagUnique = true;
                else if (fc == 'o') flagSortAsc = true;
                else if (fc == 'O') {
                    if (f + 1 < flags.size() && flags[f + 1] == 'a') { flagRevOrder = true; f++; }
                    else flagSortDesc = true;
                }
                else if (fc == 'i') flagSortIcase = true;
                else if (fc == 'n') flagSortNum = true;
                else if (fc == '%') flagPrompt = true;
                else if (fc == 'M') flagMatch = true;
                else if (fc == '@') flagAt = true;
                else if (fc == 'z') flagShellSplit = true;
                else if (fc == '=') flagWordSplit = true;
                else if (fc == 'e') flagExpand = true;
                else if (fc == 's') { if (parseDelimArg(f, splitSep)) hasSplit = true; }
                else if (fc == 'j') { if (parseDelimArg(f, joinSep)) hasJoin = true; }
                else if (fc == 'l' || fc == 'r') {
                    std::string wStr;
                    if (parseDelimArg(f, wStr)) {
                        int w = std::atoi(wStr.c_str());
                        std::string pad = " ";
                        if (f + 2 < flags.size() && flags[f + 1] == ':') {
                            size_t e2 = flags.find(':', f + 2);
                            if (e2 != std::string::npos) { pad = flags.substr(f + 2, e2 - (f + 2)); f = e2; }
                        }
                        if (pad.empty()) pad = " ";
                        if (fc == 'l') { lPadWidth = w; lPadStr = pad; }
                        else { rPadWidth = w; rPadStr = pad; }
                    }
                }
            }

            // `${(%):-%N}` / `${(%)var}` prompt expansion flag
            if (flagPrompt) {
                std::string raw;
                if (restExpr.size() >= 2 && restExpr[0] == ':' && restExpr[1] == '-')
                    raw = expandWordInternal(restExpr.substr(2), state, mutState, false);
                else
                    raw = expandParam(restExpr, state, mutState, false);
                ShellState tmp = state;
                return arkprompt::expand(raw, tmp);
            }
            if (flagType) {
                std::string rname = resolveNameref(restExpr, state);
                if (state.assocArrays.count(rname) || isZshSpecialAssoc(rname)) return "association";
                if (state.arrays.count(rname) || rname == "path" || rname == "fpath") return "array";
                if (state.integerVars.count(rname)) return "integer";
                if (isVarSet(rname, state)) return "scalar";
                return "";
            }
            // Indirect `(P)` combined with `+`, `#`, or any other flags (`(Pk)`, `(Po)`, `(PU)`, etc.)
            if (flagIndirect) {
                size_t p = 0;
                char prefixOp = 0;
                if (!restExpr.empty() && (restExpr[0] == '+' || restExpr[0] == '#')) { prefixOp = restExpr[0]; p = 1; }
                size_t np = p;
                while (np < restExpr.size() && isNameChar(restExpr[np])) np++;
                std::string target = getScalarVar(restExpr.substr(p, np - p), state);
                std::string tail = restExpr.substr(np);
                if (prefixOp == '+') return evalZshExistence(target, state, mutState) ? "1" : "0";
                if (prefixOp == '#') return expandParam("#" + target + tail, state, mutState, false);
                restExpr = target + tail;
                // Fall through so `(k)`, `(v)`, `(o)`, `(O)`, `(U)`, `(L)`, `:#pat`, etc. all compose with `(P)`!
            }

            // Collect elements (keys, values, kv pairs, or array/scalar result)
            std::vector<std::string> elems;
            bool isMulti = false;
            std::string filterPat;
            bool hasFilter = false;
            std::string baseExpr = restExpr;
            // Check for `:#pat` filter at brace/paren-depth 0 (not inside nested `${...}` or `$(...)`).
            size_t filtPos = std::string::npos;
            {
                int bd = 0, pd = 0;
                for (size_t k = 0; k + 1 < restExpr.size(); k++) {
                    if (restExpr[k] == '{') bd++;
                    else if (restExpr[k] == '}' && bd > 0) bd--;
                    else if (restExpr[k] == '(') pd++;
                    else if (restExpr[k] == ')' && pd > 0) pd--;
                    else if (bd == 0 && pd == 0 && restExpr[k] == ':' && restExpr[k + 1] == '#') { filtPos = k; break; }
                }
            }
            if (filtPos != std::string::npos) {
                baseExpr = restExpr.substr(0, filtPos);
                filterPat = expandWordInternal(restExpr.substr(filtPos + 2), state, mutState, false);
                hasFilter = true;
            }

            if (flagKeys && flagVals) {
                elems = getAssocKeyValues(baseExpr, state);
                isMulti = true;
            } else if (flagKeys) {
                // Handle `${(k)color[(I)fg-*]}`: keys of assoc matching subscript pattern
                size_t lb = baseExpr.find('[');
                if (lb != std::string::npos && baseExpr.back() == ']') {
                    std::string aname = baseExpr.substr(0, lb);
                    std::string sub = baseExpr.substr(lb + 1, baseExpr.size() - lb - 2);
                    if (sub.rfind("(I)", 0) == 0 || sub.rfind("(i)", 0) == 0) {
                        std::string pat = expandWordInternal(sub.substr(3), state, mutState, false);
                        for (const auto& k : getArrayKeys(aname, state))
                            if (zshGlobMatch(pat, k)) elems.push_back(k);
                    } else if (sub.rfind("(r)", 0) == 0 || sub.rfind("(R)", 0) == 0) {
                        bool allMatches = (sub[1] == 'R');
                        std::string pat = expandWordInternal(sub.substr(3), state, mutState, false);
                        auto mit = state.assocArrays.find(resolveNameref(aname, state));
                        if (mit != state.assocArrays.end()) {
                            for (const auto& kv : mit->second) {
                                if (zshGlobMatch(pat, kv.second)) {
                                    elems.push_back(kv.first);
                                    if (!allMatches) break;
                                }
                            }
                        }
                    } else {
                        elems = getArrayKeys(aname, state);
                    }
                } else {
                    elems = getArrayKeys(baseExpr, state);
                }
                isMulti = true;
            } else if (flagVals) {
                elems = getArrayElements(baseExpr, state);
                isMulti = true;
            } else {
                bool foundArr = false;
                auto arr = getArrayElements(baseExpr, state, &foundArr);
                if (foundArr) {
                    elems = std::move(arr);
                    isMulti = true;
                } else {
                    std::string v = (baseExpr.size() >= 2 && baseExpr[0] == '$' &&
                                     (baseExpr[1] == '(' || baseExpr[1] == '{'))
                                        ? expandWordInternal(baseExpr, state, mutState, true)
                                        : expandParam(baseExpr, state, mutState, true);
                    if (v.find(ARR_SEP) != std::string::npos || (v.size() == 1 && v[0] == ARR_EMPTY_MARK)) {
                        elems = splitEncodedElems(v);
                        isMulti = true;
                    } else {
                        elems = {v};
                    }
                }
            }

            // Splitting transforms
            if (flagLines || flagNul || hasSplit || flagWordSplit || flagShellSplit) {
                std::vector<std::string> splitOut;
                for (const auto& item : elems) {
                    if (flagShellSplit) {
                        Lexer lx(item);
                        for (const auto& tk : lx.tokenize())
                            if (tk.kind != TokKind::End && tk.kind != TokKind::Newline) splitOut.push_back(tk.text);
                    } else if (flagWordSplit) {
                        std::string ifs = " \t\n";
                        if (auto it = state.vars.find("IFS"); it != state.vars.end()) ifs = it->second;
                        std::string cur;
                        for (char c : item) {
                            if (ifs.find(c) != std::string::npos) { if (!cur.empty()) { splitOut.push_back(cur); cur.clear(); } }
                            else cur += c;
                        }
                        if (!cur.empty()) splitOut.push_back(cur);
                    } else {
                        std::string sep = flagLines ? "\n" : (flagNul ? std::string(1, '\0') : splitSep);
                        if (sep.empty()) { if (!item.empty()) splitOut.push_back(item); }
                        else {
                            size_t p = 0;
                            while (p <= item.size()) {
                                size_t hit = item.find(sep, p);
                                std::string seg = (hit == std::string::npos) ? item.substr(p) : item.substr(p, hit - p);
                                if (!seg.empty()) splitOut.push_back(seg);
                                if (hit == std::string::npos) break;
                                p = hit + sep.size();
                            }
                        }
                    }
                }
                elems = std::move(splitOut);
                isMulti = true;
            }

            // Filter `:#pat` (with `(M)` keeping matches instead of excluding!)
            if (hasFilter) {
                std::vector<std::string> kept;
                for (const auto& e : elems) {
                    bool m = zshGlobMatch(filterPat, e);
                    if (flagMatch ? m : !m) kept.push_back(e);
                }
                elems = std::move(kept);
                isMulti = true;
            }

            // Per-element transforms
            for (auto& val : elems) {
                if (flagExpand) val = expandWordInternal(val, state, mutState, false);
                if (flagLower) for (char& ch : val) ch = (char)std::tolower((unsigned char)ch);
                if (flagUpper) for (char& ch : val) ch = (char)std::toupper((unsigned char)ch);
                if (flagCap) {
                    bool nw = true;
                    for (char& ch : val) {
                        if (std::isalnum((unsigned char)ch)) {
                            ch = (char)(nw ? std::toupper((unsigned char)ch) : std::tolower((unsigned char)ch));
                            nw = false;
                        } else nw = true;
                    }
                }
                if (flagGlobEsc) {
                    std::string esc;
                    for (char ch : val) {
                        if (std::strchr("?*[]()|~^#<>\\", ch)) esc += '\\';
                        esc += ch;
                    }
                    val = std::move(esc);
                }
                if (flagUnquote && val.size() >= 2 && ((val.front() == '\'' && val.back() == '\'') || (val.front() == '"' && val.back() == '"')))
                    val = val.substr(1, val.size() - 2);
                if (flagQuote) {
                    if (quoteStyle == 1) {
                        std::string q = "'";
                        for (char ch : val) q += (ch == '\'' ? "'\\''" : std::string(1, ch));
                        q += "'";
                        val = std::move(q);
                    } else if (quoteStyle == 2) {
                        std::string q = "\"";
                        for (char ch : val) {
                            if (ch == '"' || ch == '\\' || ch == '$' || ch == '`') q += '\\';
                            q += ch;
                        }
                        q += "\"";
                        val = std::move(q);
                    } else if (quoteStyle == 3) {
                        std::string q = "$'";
                        for (unsigned char ch : val) {
                            if (ch == '\'') q += "\\'";
                            else if (ch == '\\') q += "\\\\";
                            else if (ch == '\n') q += "\\n";
                            else if (ch == '\t') q += "\\t";
                            else if (ch == '\r') q += "\\r";
                            else if (ch < 0x20 || ch == 0x7f) {
                                char hx[8]; std::snprintf(hx, sizeof(hx), "\\x%02x", (unsigned)ch); q += hx;
                            } else q += (char)ch;
                        }
                        q += "'";
                        val = std::move(q);
                    } else {
                        val = shellQuoteWord(val);
                    }
                }
                if (lPadWidth > 0 && (int)val.size() < lPadWidth) {
                    std::string pad;
                    while ((int)(pad.size() + val.size()) < lPadWidth) pad += lPadStr;
                    pad.resize((size_t)(lPadWidth - (int)val.size()));
                    val = pad + val;
                }
                if (rPadWidth > 0 && (int)val.size() < rPadWidth) {
                    std::string pad;
                    while ((int)(pad.size() + val.size()) < rPadWidth) pad += rPadStr;
                    pad.resize((size_t)(rPadWidth - (int)val.size()));
                    val += pad;
                }
            }

            // Array-wide ordering / deduplication
            if (flagUnique) {
                std::unordered_set<std::string> seen;
                std::vector<std::string> uniq;
                for (const auto& e : elems) if (seen.insert(e).second) uniq.push_back(e);
                elems = std::move(uniq);
            }
            if (flagRevOrder) {
                std::reverse(elems.begin(), elems.end());
            } else if (flagSortAsc || flagSortDesc) {
                auto cmp = [&](const std::string& a, const std::string& b) {
                    if (flagSortNum) {
                        // Numeric-aware comparison (handles Zsh `(n)` / `(On)` numeric sort)
                        size_t ia = 0, ib = 0;
                        while (ia < a.size() && ib < b.size()) {
                            if (std::isdigit((unsigned char)a[ia]) && std::isdigit((unsigned char)b[ib])) {
                                char *ea = nullptr, *eb = nullptr;
                                long long va = std::strtoll(a.c_str() + ia, &ea, 10);
                                long long vb = std::strtoll(b.c_str() + ib, &eb, 10);
                                if (va != vb) return va < vb;
                                ia = (size_t)(ea - a.c_str());
                                ib = (size_t)(eb - b.c_str());
                            } else {
                                unsigned char ca = flagSortIcase ? (unsigned char)std::tolower((unsigned char)a[ia]) : (unsigned char)a[ia];
                                unsigned char cb = flagSortIcase ? (unsigned char)std::tolower((unsigned char)b[ib]) : (unsigned char)b[ib];
                                if (ca != cb) return ca < cb;
                                ia++; ib++;
                            }
                        }
                        size_t ra = a.size() - ia, rb = b.size() - ib;
                        if (ra != rb) return ra < rb;
                        return a < b;
                    }
                    if (flagSortIcase) {
                        size_t n = std::min(a.size(), b.size());
                        for (size_t k = 0; k < n; k++) {
                            unsigned char ca = (unsigned char)std::tolower((unsigned char)a[k]);
                            unsigned char cb = (unsigned char)std::tolower((unsigned char)b[k]);
                            if (ca != cb) return ca < cb;
                        }
                        return a.size() < b.size();
                    }
                    return a < b;
                };
                std::sort(elems.begin(), elems.end(), cmp);
                if (flagSortDesc) std::reverse(elems.begin(), elems.end());
            }

            if (hasJoin) return joinVec(elems, joinSep);
            if (isMulti) return encodeArrayExpansion(elems, splitElems || flagAt);
            return elems.empty() ? "" : elems[0];
        }
    }

    // ── ${!name...} indirect expansion & ${!arr[@]} / ${!prefix*} keys ───────
    if (inner[0] == '!' && inner.size() > 1) {
        std::string body = inner.substr(1);
        size_t lb = body.find('[');
        if (lb != std::string::npos && body.back() == ']') {
            std::string aname = body.substr(0, lb);
            std::string sub = body.substr(lb + 1, body.size() - lb - 2);
            if (sub == "@" || sub == "*") {
                auto keys = getArrayKeys(aname, state);
                return encodeArrayExpansion(keys, splitElems && sub == "@");
            }
        }
        // ${!prefix@} / ${!prefix*}: names of variables matching prefix (including environ)
        if (body.size() >= 2 && (body.back() == '@' || body.back() == '*')) {
            bool allName = true;
            for (size_t k = 0; k + 1 < body.size(); k++) if (!isNameChar(body[k])) { allName = false; break; }
            if (allName) {
                std::string pfx = body.substr(0, body.size() - 1);
                std::vector<std::string> names;
                for (const auto& kv : state.vars) if (kv.first.rfind(pfx, 0) == 0) names.push_back(kv.first);
                for (const auto& kv : state.arrays) if (kv.first.rfind(pfx, 0) == 0) names.push_back(kv.first);
                for (const auto& kv : state.assocArrays) if (kv.first.rfind(pfx, 0) == 0) names.push_back(kv.first);
                if (environ) {
                    for (char** ep = environ; *ep; ep++) {
                        const char* eq = std::strchr(*ep, '=');
                        if (!eq) continue;
                        std::string en(*ep, (size_t)(eq - *ep));
                        if (en.rfind(pfx, 0) == 0) names.push_back(std::move(en));
                    }
                }
                std::sort(names.begin(), names.end());
                names.erase(std::unique(names.begin(), names.end()), names.end());
                return encodeArrayExpansion(names, splitElems && body.back() == '@');
            }
        }
        // Full indirect expansion: `${!1}`, `${!var+set}`, `${!var-}`, `${!1@a}`, `${!kref}` (where kref=`arr[i]`)
        size_t rp = 0;
        if (std::isdigit((unsigned char)body[0])) {
            while (rp < body.size() && std::isdigit((unsigned char)body[rp])) rp++;
        } else {
            while (rp < body.size() && isNameChar(body[rp])) rp++;
        }
        std::string refName = body.substr(0, rp);
        std::string tail = body.substr(rp);
        std::string target = refName.empty() ? "" : expandParam(refName, state, mutState, false);
        if (target.empty()) {
            if (tail.empty()) return "";
            return applyScalarParamModifiers("", false, "", tail, state, mutState, splitElems);
        }
        return expandParam(target + tail, state, mutState, splitElems);
    }

    // ── ${#...} length (scalar, array element count, or $#) ──────────────────
    if (inner[0] == '#' && inner.size() > 1) {
        std::string body = inner.substr(1);
        if (body == "@" || body == "*") {
            return std::to_string(state.argStack.empty() ? 0 : (long)state.argStack.back().size());
        }
        // Positional parameters `${#0}`, `${#1}`, `${#10}`, ...
        bool allDigits = !body.empty();
        for (char ch : body) if (!std::isdigit((unsigned char)ch)) { allDigits = false; break; }
        if (allDigits) {
            long idx = std::strtol(body.c_str(), nullptr, 10);
            std::string pv;
            if (idx == 0) pv = state.scriptName;
            else if (!state.argStack.empty() && idx >= 1 && (size_t)idx <= state.argStack.back().size())
                pv = state.argStack.back()[(size_t)idx - 1];
            return std::to_string(charLengthLocale(pv, state));
        }
        size_t lb = body.find('[');
        if (lb != std::string::npos && body.back() == ']') {
            std::string aname = resolveNameref(body.substr(0, lb), state);
            std::string sub = body.substr(lb + 1, body.size() - lb - 2);
            if (sub == "@" || sub == "*") {
                if (isZshSpecialAssoc(aname)) return std::to_string(keysZshSpecialAssoc(aname, state).size());
                bool foundArr = false;
                auto elems = getArrayElements(aname, state, &foundArr);
                if (foundArr) return std::to_string(elems.size());
                return state.vars.count(aname) ? "1" : "0";
            }
            // Length of specific element ${#arr[i]}
            return std::to_string(charLengthLocale(expandParam(body, state, mutState, false), state));
        }
        // In Zsh mode (or for Zsh tied/special arrays), ${#arr} returns element count.
        // In Bash (and ALWAYS for Bash special arrays like BASH_REMATCH), ${#arr} is the
        // character length of element 0 (e.g. `${#BASH_REMATCH}` == length of full regex match).
        std::string rbody = resolveNameref(body, state);
        bool isBashSpecialArr = (rbody == "BASH_REMATCH" || rbody == "BASH_VERSINFO" ||
                                 rbody == "FUNCNAME" || rbody == "BASH_SOURCE" ||
                                 rbody == "BASH_LINENO" || rbody == "PIPESTATUS" ||
                                 rbody == "COMPREPLY" || rbody == "DIRSTACK" ||
                                 rbody == "MAPFILE" || rbody == "READARRAY");
        if (arkcompat::zshEnabled() && !isBashSpecialArr) {
            if (isZshSpecialAssoc(rbody)) return std::to_string(keysZshSpecialAssoc(rbody, state).size());
            bool isZshArr = state.zshIndexMode || state.tiedArrays.count(rbody) ||
                            isActiveZshTiedPath(rbody, state) ||
                            rbody == "argv" || rbody == "pipestatus" || rbody == "match" ||
                            rbody == "reply" || rbody == "precmd_functions" ||
                            rbody == "preexec_functions" || rbody == "chpwd_functions";
            if (isZshArr) {
                bool foundArr = false;
                auto elems = getArrayElements(rbody, state, &foundArr);
                if (foundArr) return std::to_string(elems.size());
            }
        }
        return std::to_string(charLengthLocale(lookupVar(body, state), state));
    }

    // ── Special single-char names inside braces: ${?}, ${$}, ${!}, ${#}, ${-}, ${@}, ${*}, ${0}, ${1} ──
    if (inner == "?") return std::to_string(state.lastStatus);
    if (inner == "$") return std::to_string((long)(state.rootPid > 0 ? state.rootPid : getpid()));
    if (inner == "!") return state.lastBgPid > 0 ? std::to_string((long)state.lastBgPid) : "";
    if (inner == "#") return std::to_string(state.argStack.empty() ? 0 : (long)state.argStack.back().size());
    if (inner == "-") return state.formatOptionFlags();
    if (!inner.empty() && (inner[0] == '@' || inner[0] == '*')) {
        char sp = inner[0];
        std::string afterSub = inner.substr(1);
        std::string sep = (sp == '*') ? ifsJoinSep(state) : " ";
        std::vector<std::string> elems = state.argStack.empty() ? std::vector<std::string>{} : state.argStack.back();
        if (afterSub.empty()) return encodeArrayExpansion(elems, splitElems && sp == '@', sep);
        // Slicing `${@:off[:len]}` / `${*:off[:len]}` (offset 0 prepends $0 per Bash spec!)
        if (afterSub[0] == ':' && afterSub.size() > 1 &&
            afterSub[1] != '-' && afterSub[1] != '=' && afterSub[1] != '+' && afterSub[1] != '?') {
            std::string body = afterSub.substr(1);
            size_t c2 = body.find(':');
            long long off = evalArithMaybeMut(expandWordInternal(body.substr(0, c2), state, mutState, false), state, mutState);
            std::vector<std::string> pool;
            if (off == 0) {
                pool.push_back(state.scriptName);
                pool.insert(pool.end(), elems.begin(), elems.end());
            } else {
                pool = elems;
                if (off > 0) off -= 1;
                else off = (long long)pool.size() + off;
            }
            if (off < 0) off = 0;
            if (off > (long long)pool.size()) off = (long long)pool.size();
            long long cnt = (long long)pool.size() - off;
            if (c2 != std::string::npos) {
                cnt = evalArithMaybeMut(expandWordInternal(body.substr(c2 + 1), state, mutState, false), state, mutState);
                if (cnt < 0) cnt = 0;
            }
            std::vector<std::string> sliced;
            for (long long k = off; k < (long long)pool.size() && k < off + cnt; k++) sliced.push_back(pool[(size_t)k]);
            return encodeArrayExpansion(sliced, splitElems && sp == '@', sep);
        }
        if (afterSub[0] == '#' || afterSub[0] == '%' || afterSub[0] == '/' ||
            afterSub[0] == '^' || afterSub[0] == ',' || afterSub[0] == '~' || afterSub[0] == '@') {
            for (auto& e : elems)
                e = applyScalarParamModifiers(e, true, "", afterSub, state, mutState, false);
            return encodeArrayExpansion(elems, splitElems && sp == '@', sep);
        }
        std::string joined = joinVec(elems, sep);
        return applyScalarParamModifiers(joined, !elems.empty(), "", afterSub, state, mutState, splitElems);
    }
    if (inner.size() >= 1 && std::isdigit((unsigned char)inner[0])) {
        size_t dp = 0;
        while (dp < inner.size() && std::isdigit((unsigned char)inner[dp])) dp++;
        std::string numStr = inner.substr(0, dp);
        std::string rest = inner.substr(dp);
        long idx = std::strtol(numStr.c_str(), nullptr, 10);
        std::string val;
        bool isSet = false;
        if (idx == 0) { val = state.scriptName; isSet = true; }
        else if (!state.argStack.empty() && idx >= 1 && (size_t)idx <= state.argStack.back().size()) {
            val = state.argStack.back()[(size_t)idx - 1];
            isSet = true;
        }
        if (rest.empty()) return val;
        return applyScalarParamModifiers(val, isSet, "", rest, state, mutState, splitElems);
    }

    // PowerShell `${env:VAR}` syntax
    if (arkcompat::pwshEnabled() && inner.size() > 4 &&
        (inner[0] == 'e' || inner[0] == 'E') &&
        (inner[1] == 'n' || inner[1] == 'N') &&
        (inner[2] == 'v' || inner[2] == 'V') && inner[3] == ':') {
        size_t ep = 4;
        while (ep < inner.size() && isNameChar(inner[ep])) ep++;
        if (ep > 4) {
            std::string evName = inner.substr(4, ep - 4);
            std::string evRest = inner.substr(ep);
            bool found = false;
            std::string evVal = arkpwsh::lookupEnvCaseInsensitive(evName, state, &found);
            if (evRest.empty()) return evVal;
            return applyScalarParamModifiers(evVal, found, evName, evRest, state, mutState, splitElems);
        }
    }

    // Parse variable name + optional [subscript]
    size_t np = 0;
    while (np < inner.size() && isNameChar(inner[np])) np++;
    std::string rawName = inner.substr(0, np);
    std::string name = resolveNameref(rawName, state);
    std::string rest = inner.substr(np);

    // ── Array subscript: ${arr[...]} ─────────────────────────────────────────
    if (!rest.empty() && rest[0] == '[') {
        int depth = 0;
        size_t close = std::string::npos;
        for (size_t k = 0; k < rest.size(); k++) {
            if (rest[k] == '[') depth++;
            else if (rest[k] == ']') { depth--; if (depth == 0) { close = k; break; } }
        }
        if (close != std::string::npos) {
            std::string subRaw = rest.substr(1, close - 1);
            std::string afterSub = rest.substr(close + 1);
            // Zsh subscript flags: `[(i)pat]`, `[(I)pat]`, `[(Ie)pat]`, `[(r)pat]`, `[(R)pat]`
            if (arkcompat::zshEnabled() && subRaw.size() >= 3 && subRaw[0] == '(') {
                size_t closeP = subRaw.find(')', 1);
                if (closeP != std::string::npos && closeP > 1) {
                    std::string sflags = subRaw.substr(1, closeP - 1);
                    char sf = 0;
                    bool exact = false;
                    bool validSubFlags = true;
                    for (char fc : sflags) {
                        if (fc == 'i' || fc == 'I' || fc == 'r' || fc == 'R') sf = fc;
                        else if (fc == 'e') exact = true;
                        else if (fc == 'k' || fc == 'w' || fc == 'n' || fc == 'b') {}
                        else { validSubFlags = false; break; }
                    }
                    if (validSubFlags && sf != 0) {
                        std::string pat = expandWordInternal(subRaw.substr(closeP + 1), state, mutState, false);
                        auto matches = [&](const std::string& candidate) {
                            return exact ? (candidate == pat) : zshGlobMatch(pat, candidate);
                        };
                        if (isZshSpecialAssoc(name) || state.assocArrays.count(name)) {
                            auto keys = getArrayKeys(name, state);
                            std::vector<std::string> hits;
                            for (const auto& k : keys) {
                                bool f = false;
                                std::string v = isZshSpecialAssoc(name)
                                                    ? lookupZshSpecialAssoc(name, k, state, f)
                                                    : state.assocArrays.at(name).at(k);
                                if (sf == 'I' || sf == 'i') {
                                    if (matches(k)) hits.push_back(k);
                                } else if (sf == 'r' || sf == 'R') {
                                    if (matches(v)) hits.push_back(v);
                                }
                            }
                            if ((sf == 'i' || sf == 'r') && !hits.empty()) return hits.front();
                            if (sf == 'R' && !hits.empty()) return hits.back();
                            return encodeArrayExpansion(hits, splitElems);
                        } else {
                            auto elems = getArrayElements(name, state);
                            if (sf == 'i') {
                                for (size_t k = 0; k < elems.size(); k++)
                                    if (matches(elems[k])) return std::to_string(k + 1);
                                return std::to_string(elems.size() + 1);
                            }
                            if (sf == 'I') {
                                for (long k = (long)elems.size() - 1; k >= 0; k--)
                                    if (matches(elems[(size_t)k])) return std::to_string(k + 1);
                                return "0";
                            }
                            if (sf == 'r') {
                                for (const auto& e : elems) if (matches(e)) return e;
                                return "";
                            }
                            if (sf == 'R') {
                                for (long k = (long)elems.size() - 1; k >= 0; k--)
                                    if (matches(elems[(size_t)k])) return elems[(size_t)k];
                                return "";
                            }
                        }
                    }
                }
            }
            // Zsh array/string slice: `${arr[a,b]}`
            if (arkcompat::zshEnabled() && subRaw.find(',') != std::string::npos &&
                !isZshSpecialAssoc(name) && !state.assocArrays.count(name)) {
                size_t comma = subRaw.find(',');
                long long a = evalArithMaybeMut(expandWordInternal(subRaw.substr(0, comma), state, mutState, false), state, mutState);
                long long b = evalArithMaybeMut(expandWordInternal(subRaw.substr(comma + 1), state, mutState, false), state, mutState);
                bool arrFound = false;
                auto elems = getArrayElements(name, state, &arrFound);
                if (arrFound) {
                    long n = (long)elems.size();
                    long lo = (a > 0) ? a - 1 : n + a;
                    long hi = (b > 0) ? b - 1 : n + b;
                    if (lo < 0) lo = 0;
                    if (hi >= n) hi = n - 1;
                    std::vector<std::string> sl;
                    for (long k = lo; k <= hi && k < n; k++) sl.push_back(elems[(size_t)k]);
                    return encodeArrayExpansion(sl, splitElems);
                } else {
                    std::string sv = lookupVar(name, state);
                    long n = (long)sv.size();
                    long lo = (a > 0) ? a - 1 : n + a;
                    long hi = (b > 0) ? b - 1 : n + b;
                    if (lo < 0) lo = 0;
                    if (hi >= n) hi = n - 1;
                    return (lo <= hi && lo < n) ? sv.substr((size_t)lo, (size_t)(hi - lo + 1)) : "";
                }
            }
            if (subRaw == "@" || subRaw == "*") {
                auto elems = getArrayElements(name, state);
                std::string sep = (subRaw == "*") ? ifsJoinSep(state) : " ";
                if (arkcompat::zshEnabled() && afterSub.size() >= 2 && afterSub[0] == ':' && afterSub[1] == '#') {
                    std::string pat = expandParamOperand(afterSub.substr(2), state, mutState, false);
                    std::vector<std::string> kept;
                    for (const auto& e : elems) if (!zshGlobMatch(pat, e)) kept.push_back(e);
                    return encodeArrayExpansion(kept, splitElems && subRaw == "@", sep);
                }
                // Array slicing: ${arr[@]:offset[:length]}
                if (!afterSub.empty() && afterSub[0] == ':' && afterSub.size() > 1 &&
                    afterSub[1] != '-' && afterSub[1] != '=' && afterSub[1] != '+' && afterSub[1] != '?') {
                    std::string body = afterSub.substr(1);
                    size_t c2 = body.find(':');
                    long long off = evalArithMaybeMut(expandWordInternal(body.substr(0, c2), state, mutState, false), state, mutState);
                    long long n = (long long)elems.size();
                    if (off < 0) off = n + off;
                    if (off < 0) off = 0;
                    if (off > n) off = n;
                    long long cnt = n - off;
                    if (c2 != std::string::npos) {
                        cnt = evalArithMaybeMut(expandWordInternal(body.substr(c2 + 1), state, mutState, false), state, mutState);
                        if (cnt < 0) cnt = 0;
                    }
                    std::vector<std::string> sliced;
                    for (long long k = off; k < n && k < off + cnt; k++) sliced.push_back(elems[(size_t)k]);
                    return encodeArrayExpansion(sliced, splitElems && subRaw == "@", sep);
                }
                if (!afterSub.empty() && (afterSub[0] == '#' || afterSub[0] == '%' || afterSub[0] == '/' ||
                                          afterSub[0] == '^' || afterSub[0] == ',' || afterSub[0] == '@')) {
                    for (auto& e : elems)
                        e = applyScalarParamModifiers(e, true, "", afterSub, state, mutState, false);
                    return encodeArrayExpansion(elems, splitElems && subRaw == "@", sep);
                }
                if (!afterSub.empty() && (afterSub[0] == ':' || afterSub[0] == '-' || afterSub[0] == '+')) {
                    std::string joined = joinVec(elems, sep);
                    if (elems.empty())
                        return applyScalarParamModifiers("", false, "", afterSub, state, mutState, splitElems);
                    if (afterSub.size() >= 2 && afterSub[0] == ':' && afterSub[1] == '+')
                        return applyScalarParamModifiers(joined, true, "", afterSub, state, mutState, splitElems);
                    if (afterSub[0] == '+')
                        return applyScalarParamModifiers(joined, true, "", afterSub, state, mutState, splitElems);
                }
                return encodeArrayExpansion(elems, splitElems && subRaw == "@", sep);
            }
            // Specific key or index lookup
            std::string elemVal;
            bool elemSet = false;
            std::string computedKey;
            long long computedIdx = 0;
            bool hasComputedIdx = false;
            if (isZshSpecialAssoc(name)) {
                std::string key = expandWordInternal(subRaw, state, mutState, false);
                if (key.size() >= 2 && ((key.front() == '"' && key.back() == '"') || (key.front() == '\'' && key.back() == '\'')))
                    key = key.substr(1, key.size() - 2);
                computedKey = key;
                elemVal = lookupZshSpecialAssoc(name, key, state, elemSet);
            } else if (auto mit = state.assocArrays.find(name); mit != state.assocArrays.end()) {
                std::string key = expandWordInternal(subRaw, state, mutState, false);
                if (key.size() >= 2 && ((key.front() == '"' && key.back() == '"') || (key.front() == '\'' && key.back() == '\'')))
                    key = key.substr(1, key.size() - 2);
                computedKey = key;
                auto kv = mit->second.find(key);
                if (kv != mit->second.end()) { elemVal = kv->second; elemSet = true; }
            } else {
                long long idx = evalArithMaybeMut(expandWordInternal(subRaw, state, mutState, false), state, mutState);
                computedIdx = idx;
                hasComputedIdx = true;
                if (auto ait = state.arrays.find(name); ait != state.arrays.end()) {
                    long long adj = state.zshIndexMode
                                        ? (idx > 0 ? idx - 1 : ait->second.resolveBashIndex(idx))
                                        : ait->second.resolveBashIndex(idx);
                    elemVal = ait->second.get(adj, &elemSet);
                } else {
                    bool arrFound = false;
                    auto elems = getArrayElements(name, state, &arrFound);
                    if (arrFound) {
                        long long adj = state.zshIndexMode ? (idx > 0 ? idx - 1 : idx) : idx;
                        if (adj < 0) adj = (long long)elems.size() + adj;
                        if (adj >= 0 && (size_t)adj < elems.size()) {
                            elemVal = elems[(size_t)adj]; elemSet = true;
                        }
                    } else if (arkcompat::zshEnabled() && state.vars.count(name)) {
                        // Zsh string character indexing: `${str[1]}`, `${str[-1]}`
                        const std::string& sv = state.vars.at(name);
                        long long adj = (idx > 0) ? idx - 1 : (long long)sv.size() + idx;
                        if (adj >= 0 && (size_t)adj < sv.size()) { elemVal = std::string(1, sv[(size_t)adj]); elemSet = true; }
                    } else if (idx == 0 || (state.zshIndexMode && idx == 1)) {
                        auto vit = state.vars.find(name);
                        if (vit != state.vars.end()) { elemVal = vit->second; elemSet = true; }
                    }
                }
            }
            if (afterSub.empty()) return elemVal;
            // Support `${arr[idx]:=val}` / `${arr[idx]=val}` assign-back on array/assoc elements
            if (mutState && !name.empty() && !mutState->readonlyVars.count(name) &&
                ((afterSub.size() >= 2 && afterSub[0] == ':' && afterSub[1] == '=') || afterSub[0] == '=')) {
                bool isColon = (afterSub[0] == ':');
                if ((isColon && elemVal.empty()) || (!isColon && !elemSet)) {
                    std::string word = expandParamOperand(afterSub.substr(isColon ? 2 : 1), state, mutState, false);
                    if (mutState->assocArrays.count(name)) {
                        mutState->assocArrays[name][computedKey] = word;
                    } else {
                        long long idx = hasComputedIdx ? computedIdx : evalArithMaybeMut(expandWordInternal(subRaw, state, mutState, false), state, mutState);
                        long long adj = state.zshIndexMode ? (idx > 0 ? idx - 1 : mutState->arrays[name].resolveBashIndex(idx))
                                                           : mutState->arrays[name].resolveBashIndex(idx);
                        if (adj >= 0) {
                            mutState->arrays[name].set(adj, word);
                            if (adj == 0) mutState->vars[name] = word;
                        }
                    }
                    return word;
                }
                return elemVal;
            }
            return applyScalarParamModifiers(elemVal, elemSet, "", afterSub, state, mutState, splitElems);
        }
    }

    // Zsh array set operations: `${arr:|exclude}` (difference) and `${arr:*include}` (intersection)
    if (arkcompat::zshEnabled() && rest.size() >= 3 && rest[0] == ':' && (rest[1] == '|' || rest[1] == '*')) {
        bool isDiff = (rest[1] == '|');
        std::string otherName = resolveNameref(rest.substr(2), state);
        auto lhs = getArrayElements(name, state);
        auto rhs = getArrayElements(otherName, state);
        std::unordered_set<std::string> rhsSet(rhs.begin(), rhs.end());
        std::vector<std::string> kept;
        for (const auto& e : lhs) {
            bool inRhs = rhsSet.count(e) > 0;
            if (isDiff ? !inRhs : inRhs) kept.push_back(e);
        }
        return encodeArrayExpansion(kept, splitElems);
    }

    // Zsh `${arr:#pat}` array/scalar element filter
    if (arkcompat::zshEnabled() && rest.size() >= 2 && rest[0] == ':' && rest[1] == '#') {
        std::string pat = expandParamOperand(rest.substr(2), state, mutState, false);
        bool arrFound = false;
        auto elems = getArrayElements(name, state, &arrFound);
        if (arrFound) {
            std::vector<std::string> kept;
            for (const auto& e : elems) if (!zshGlobMatch(pat, e)) kept.push_back(e);
            return encodeArrayExpansion(kept, splitElems);
        }
        std::string sv = lookupVar(name, state);
        return zshGlobMatch(pat, sv) ? "" : sv;
    }

    // Bare array in Zsh (`$path`/`$fpath`/`$argv`/`$pipestatus` ALWAYS expand as arrays
    // when Zsh compat is on; user arrays expand all elements when in Zsh index mode)
    if (rest.empty()) {
        bool isZshSpecialArr = arkcompat::zshEnabled() &&
                               (isActiveZshTiedPath(name, state) || name == "argv" || name == "pipestatus");
        if (isZshSpecialArr || state.arrays.count(name)) {
            auto elems = getArrayElements(name, state);
            if (isZshSpecialArr || (arkcompat::zshEnabled() && state.zshIndexMode))
                return encodeArrayExpansion(elems, splitElems);
            if (!state.vars.count(name))
                return elems.empty() ? "" : elems[0];
        }
    }

    std::string val = lookupVar(name, state);
    bool isSet = isVarSet(name, state);

    if (rest.empty()) {
        if (state.nounset && !isSet && !name.empty()) {
            std::cerr << "ark: " << name << ": unbound variable\n";
            if (mutState) mutState->nounsetTriggered = true;
        }
        return val;
    }

    return applyScalarParamModifiers(val, isSet, name, rest, state, mutState, splitElems);
}

static std::string applyScalarParamModifiers(const std::string& val, bool isSet, const std::string& name,
                                             const std::string& rest, const ShellState& state,
                                             ShellState* mutState, bool splitElems) {
    // Zsh path/case modifiers (:A, :h, :t, :r, :e, :l, :u)
    {
        std::string tmp = val;
        if (arkcompat::zshEnabled() && applyZshPathModifiers(tmp, rest)) return tmp;
    }

    // Bash 4.4+/5.x parameter transformation: ${var@Q/E/P/A/a/U/u/L/K/k}
    if (rest.size() == 2 && rest[0] == '@') {
        char op = rest[1];
        if (op == 'Q') {
            bool hasCtrl = false;
            for (unsigned char ch : val) if (ch < 0x20 || ch == 0x7f) { hasCtrl = true; break; }
            if (!hasCtrl) {
                std::string q = "'";
                for (char ch : val) q += (ch == '\'' ? "'\\''" : std::string(1, ch));
                return q + "'";
            }
            std::string q = "$'";
            for (unsigned char ch : val) {
                if (ch == '\'') q += "\\'";
                else if (ch == '\\') q += "\\\\";
                else if (ch == '\n') q += "\\n";
                else if (ch == '\t') q += "\\t";
                else if (ch == '\r') q += "\\r";
                else if (ch == '\x1b') q += "\\E";
                else if (ch < 0x20 || ch == 0x7f) { char hx[8]; std::snprintf(hx, sizeof(hx), "\\x%02x", (unsigned)ch); q += hx; }
                else q += (char)ch;
            }
            return q + "'";
        }
        if (op == 'E') {
            std::string out;
            for (size_t k = 0; k < val.size(); k++) {
                if (val[k] == '\\' && k + 1 < val.size()) {
                    char e = val[++k];
                    switch (e) {
                        case 'n': out += '\n'; break; case 't': out += '\t'; break;
                        case 'r': out += '\r'; break; case 'a': out += '\a'; break;
                        case 'b': out += '\b'; break; case 'f': out += '\f'; break;
                        case 'v': out += '\v'; break; case 'e': case 'E': out += '\033'; break;
                        case '\\': out += '\\'; break; case '\'': out += '\''; break;
                        case '"': out += '"'; break;
                        case 'x': {
                            int v = 0, cnt = 0;
                            while (cnt < 2 && k + 1 < val.size() && std::isxdigit((unsigned char)val[k + 1])) {
                                char d = val[++k];
                                v = v * 16 + (d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                                cnt++;
                            }
                            if (cnt > 0) out += (char)v; else out += "\\x";
                            break;
                        }
                        case 'u': case 'U': {
                            int maxd = (e == 'u') ? 4 : 8;
                            unsigned cp = 0; int cnt = 0;
                            while (cnt < maxd && k + 1 < val.size() && std::isxdigit((unsigned char)val[k + 1])) {
                                char d = val[++k];
                                cp = cp * 16 + (unsigned)(d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                                cnt++;
                            }
                            if (cnt == 0) { out += '\\'; out += e; }
                            else if (cp < 0x80) out += (char)cp;
                            else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                            else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                            else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                            break;
                        }
                        default:
                            if (e >= '0' && e <= '7') {
                                int v = e - '0', cnt = 1;
                                while (cnt < 3 && k + 1 < val.size() && val[k + 1] >= '0' && val[k + 1] <= '7') {
                                    v = v * 8 + (val[++k] - '0'); cnt++;
                                }
                                out += (char)v;
                            } else { out += '\\'; out += e; }
                            break;
                    }
                } else out += val[k];
            }
            return out;
        }
        if (op == 'P') {
            ShellState tmp = state;
            return arkprompt::expand(val, tmp);
        }
        if (op == 'A' && !name.empty()) {
            return name + "=" + applyScalarParamModifiers(val, isSet, "", "@Q", state, mutState, false);
        }
        if (op == 'K' || op == 'k') return applyScalarParamModifiers(val, isSet, "", "@Q", state, mutState, false);
        if (op == 'U') { std::string r = val; for (char& ch : r) ch = (char)std::toupper((unsigned char)ch); return r; }
        if (op == 'L') { std::string r = val; for (char& ch : r) ch = (char)std::tolower((unsigned char)ch); return r; }
        if (op == 'u') { std::string r = val; if (!r.empty()) r[0] = (char)std::toupper((unsigned char)r[0]); return r; }
        if (op == 'a' && !name.empty()) {
            std::string flags;
            if (state.arrays.count(name)) flags += 'a';
            if (state.assocArrays.count(name)) flags += 'A';
            if (state.integerVars.count(name)) flags += 'i';
            if (state.lowerVars.count(name)) flags += 'l';
            if (state.namerefs.count(name)) flags += 'n';
            if (state.readonlyVars.count(name)) flags += 'r';
            if (state.upperVars.count(name)) flags += 'u';
            if (state.exportedVars.count(name)) flags += 'x';
            return flags;
        }
    }

    auto isModifierColon = [&](char after) {
        return after == '-' || after == '=' || after == '+' || after == '?';
    };
    if (rest[0] == ':' && rest.size() > 1 && !isModifierColon(rest[1])) {
        std::string body = rest.substr(1);
        size_t colon2 = body.find(':');
        bool hasLength = colon2 != std::string::npos;
        long long offset = evalArithMaybeMut(expandWordInternal(body.substr(0, colon2), state, mutState, false), state, mutState);
        long long length = hasLength ? evalArithMaybeMut(expandWordInternal(body.substr(colon2 + 1), state, mutState, false), state, mutState) : 0;
        return substrLocale(val, offset, length, hasLength, state);
    }

    // Colon-modifier forms: :- := :+ :? (expand word operand recursively!)
    if (rest.size() >= 2 && rest[0] == ':' && isModifierColon(rest[1])) {
        char op = rest[1];
        bool unsetOrEmpty = val.empty();
        if (op == '-') return unsetOrEmpty ? expandParamOperand(rest.substr(2), state, mutState, splitElems) : val;
        if (op == '=') {
            if (!unsetOrEmpty) return val;
            std::string word = expandParamOperand(rest.substr(2), state, mutState, false);
            if (mutState && !name.empty() && !mutState->readonlyVars.count(name)) {
                mutState->vars[name] = word;
                if (mutState->exportedVars.count(name) || getenv(name.c_str()))
                    ::setenv(name.c_str(), word.c_str(), 1);
            }
            return word;
        }
        if (op == '+') return unsetOrEmpty ? "" : expandParamOperand(rest.substr(2), state, mutState, splitElems);
        if (op == '?') {
            if (unsetOrEmpty) {
                std::string msg = expandParamOperand(rest.substr(2), state, mutState, false);
                std::cerr << "ark: " << name << ": " << (msg.empty() ? "parameter null or not set" : msg) << "\n";
                if (mutState) mutState->nounsetTriggered = true;
            }
            return val;
        }
    }
    // Non-colon modifier forms: - = + ?
    if (rest[0] == '-' || rest[0] == '=' || rest[0] == '+' || rest[0] == '?') {
        char op = rest[0];
        if (op == '-') return isSet ? val : expandParamOperand(rest.substr(1), state, mutState, splitElems);
        if (op == '=') {
            if (isSet) return val;
            std::string word = expandParamOperand(rest.substr(1), state, mutState, false);
            if (mutState && !name.empty() && !mutState->readonlyVars.count(name)) {
                mutState->vars[name] = word;
                if (mutState->exportedVars.count(name) || getenv(name.c_str()))
                    ::setenv(name.c_str(), word.c_str(), 1);
            }
            return word;
        }
        if (op == '+') return isSet ? expandParamOperand(rest.substr(1), state, mutState, splitElems) : "";
        if (op == '?') {
            if (!isSet) {
                std::string msg = expandParamOperand(rest.substr(1), state, mutState, false);
                std::cerr << "ark: " << name << ": " << (msg.empty() ? "parameter not set" : msg) << "\n";
                if (mutState) mutState->nounsetTriggered = true;
            }
            return val;
        }
    }

    // ${name#pat} / ${name##pat}
    if (rest[0] == '#') {
        bool longest = rest.size() > 1 && rest[1] == '#';
        std::string pat = expandParamOperand(rest.substr(longest ? 2 : 1), state, mutState, false);
        if (longest) {
            for (size_t len = val.size() + 1; len-- > 0; )
                if (paramGlobMatch(pat, val.substr(0, len))) return val.substr(len);
        } else {
            for (size_t len = 0; len <= val.size(); len++)
                if (paramGlobMatch(pat, val.substr(0, len))) return val.substr(len);
        }
        return val;
    }
    // ${name%pat} / ${name%%pat}
    if (rest[0] == '%') {
        bool longest = rest.size() > 1 && rest[1] == '%';
        std::string pat = expandParamOperand(rest.substr(longest ? 2 : 1), state, mutState, false);
        if (longest) {
            for (size_t len = val.size() + 1; len-- > 0; )
                if (paramGlobMatch(pat, val.substr(val.size() - len))) return val.substr(0, val.size() - len);
        } else {
            for (size_t len = 0; len <= val.size(); len++)
                if (paramGlobMatch(pat, val.substr(val.size() - len))) return val.substr(0, val.size() - len);
        }
        return val;
    }
    // ${name/pat/repl} / ${name//pat/repl} / ${name/#pat/repl} / ${name/%pat/repl}
    // Supports glob/char-class/extglob matching (e.g. `${v//[$'\001'-$'\037'$'\177']/}`),
    // longest-match at earliest position, and `patsub_replacement` (`&` / `\&`).
    if (rest[0] == '/') {
        bool all = rest.size() > 1 && rest[1] == '/';
        std::string body = rest.substr(all ? 2 : 1);
        bool anchorStart = !all && !body.empty() && body[0] == '#';
        bool anchorEnd   = !all && !body.empty() && body[0] == '%';
        if (anchorStart || anchorEnd) body = body.substr(1);
        size_t slash = std::string::npos;
        int brk = 0;
        for (size_t k = 0; k < body.size(); k++) {
            if (body[k] == '\\' && k + 1 < body.size()) { k++; continue; }
            if (body[k] == '\'' || body[k] == '"') {
                char q = body[k++];
                while (k < body.size() && body[k] != q) { if (q == '"' && body[k] == '\\' && k + 1 < body.size()) k++; k++; }
                continue;
            }
            if (body[k] == '[' && brk == 0) { brk = 1; continue; }
            if (body[k] == ']' && brk == 1) { brk = 0; continue; }
            if (brk == 0 && body[k] == '/') { slash = k; break; }
        }
        std::string rawPat = (slash == std::string::npos) ? body : body.substr(0, slash);
        std::string pat = expandParamOperand(rawPat, state, mutState, false);
        std::string repl = slash == std::string::npos ? "" : expandParamOperand(body.substr(slash + 1), state, mutState, false);
        if (pat.empty()) {
            if (anchorStart) return repl + val;
            if (anchorEnd) return val + repl;
            return val;
        }
        bool patsubRep = !state.shellOpts.count("patsub_replacement") || state.shellOpts.at("patsub_replacement");
        auto applyRepl = [&](const std::string& matched) -> std::string {
            if (!patsubRep || repl.find('&') == std::string::npos) return repl;
            std::string r;
            for (size_t k = 0; k < repl.size(); k++) {
                if (repl[k] == '\\' && k + 1 < repl.size() && (repl[k + 1] == '&' || repl[k + 1] == '\\')) {
                    r += repl[++k];
                } else if (repl[k] == '&') {
                    r += matched;
                } else r += repl[k];
            }
            return r;
        };
        bool hasGlob = (pat.find_first_of("*?[") != std::string::npos) ||
                       (pat.find('(') != std::string::npos && pat.find(')') != std::string::npos);
        bool nocase = hasShellOpt(state, "nocasematch");
        auto matchPat = [&](const std::string& sub) -> bool {
            if (!hasGlob) {
                if (!nocase) return sub == pat;
                if (sub.size() != pat.size()) return false;
                for (size_t k = 0; k < sub.size(); k++)
                    if (std::tolower((unsigned char)sub[k]) != std::tolower((unsigned char)pat[k])) return false;
                return true;
            }
            if (nocase) return zshGlobMatch("(#i)" + pat, sub);
            return paramGlobMatch(pat, sub);
        };
        if (anchorStart) {
            if (!hasGlob && !nocase) {
                if (val.rfind(pat, 0) == 0) return applyRepl(pat) + val.substr(pat.size());
                return val;
            }
            for (size_t len = val.size() + 1; len-- > 0;) {
                if (matchPat(val.substr(0, len))) return applyRepl(val.substr(0, len)) + val.substr(len);
            }
            return val;
        }
        if (anchorEnd) {
            if (!hasGlob && !nocase) {
                if (val.size() >= pat.size() && val.compare(val.size() - pat.size(), pat.size(), pat) == 0)
                    return val.substr(0, val.size() - pat.size()) + applyRepl(pat);
                return val;
            }
            for (size_t pos = 0; pos <= val.size(); pos++) {
                if (matchPat(val.substr(pos))) return val.substr(0, pos) + applyRepl(val.substr(pos));
            }
            return val;
        }
        if (!hasGlob && !nocase) {
            std::string out;
            size_t p = 0;
            for (;;) {
                size_t hit = val.find(pat, p);
                if (hit == std::string::npos) { out += val.substr(p); break; }
                out += val.substr(p, hit - p);
                out += applyRepl(pat);
                p = hit + pat.size();
                if (!all) { out += val.substr(p); break; }
            }
            return out;
        }
        std::string out;
        size_t p = 0;
        while (p < val.size()) {
            bool matched = false;
            for (size_t len = val.size() - p; len >= 1; len--) {
                if (matchPat(val.substr(p, len))) {
                    out += applyRepl(val.substr(p, len));
                    p += len;
                    matched = true;
                    break;
                }
            }
            if (matched) {
                if (!all) { out += val.substr(p); break; }
            } else {
                out += val[p++];
            }
        }
        return out;
    }

    // ${name,} ${name,,} ${name^} ${name^^} ${name~} ${name~~} (with optional pattern)
    if (rest[0] == ',' || rest[0] == '^' || rest[0] == '~') {
        char op = rest[0];
        bool all = rest.size() > 1 && rest[1] == op;
        std::string pat = expandParamOperand(rest.substr(all ? 2 : 1), state, mutState, false);
        auto matchCh = [&](char ch) {
            if (pat.empty()) return true;
            return paramGlobMatch(pat, std::string(1, ch));
        };
        std::string r = val;
        for (size_t k = 0; k < r.size(); k++) {
            if (matchCh(r[k])) {
                if (op == ',') r[k] = (char)std::tolower((unsigned char)r[k]);
                else if (op == '^') r[k] = (char)std::toupper((unsigned char)r[k]);
                else r[k] = std::islower((unsigned char)r[k]) ? (char)std::toupper((unsigned char)r[k])
                                                              : (char)std::tolower((unsigned char)r[k]);
            }
            if (!all) break;
        }
        return r;
    }

    return val;
}

static std::string encodeFishList(const std::vector<std::string>& elems, bool splitElems) {
    if (!splitElems) { g_lastExpandEncoded = false; return joinVec(elems, " "); }
    g_lastExpandEncoded = true;
    std::string out;
    out += FISH_LIST_START;
    if (elems.empty()) {
        out += ARR_EMPTY_MARK;
    } else {
        for (size_t i = 0; i < elems.size(); i++) {
            if (i) out += ARR_SEP;
            out += escapeSentinels(elems[i]);
        }
    }
    out += FISH_LIST_END;
    return out;
}

static std::vector<std::string> fishSliceList(const std::vector<std::string>& elems,
                                              const std::string& rawSpec,
                                              const ShellState& state,
                                              ShellState* mutState) {
    std::string spec = stripQuoteSentinels(expandWordInternal(rawSpec, state, mutState, false));
    std::vector<std::string> out;
    long long n = (long long)elems.size();
    auto resolveIdx = [&](long long idx) -> long long {
        if (idx > 0) return idx - 1;
        if (idx < 0) return n + idx;
        return -1;
    };
    size_t p = 0;
    while (p < spec.size()) {
        while (p < spec.size() && std::isspace((unsigned char)spec[p])) p++;
        if (p >= spec.size()) break;
        size_t s = p;
        while (p < spec.size() && !std::isspace((unsigned char)spec[p])) p++;
        std::string tok = spec.substr(s, p - s);
        size_t dots = tok.find("..");
        if (dots != std::string::npos) {
            std::string loS = tok.substr(0, dots);
            std::string hiS = tok.substr(dots + 2);
            long long lo = loS.empty() ? 0 : resolveIdx(evalArithMaybeMut(loS, state, mutState));
            long long hi = hiS.empty() ? (n - 1) : resolveIdx(evalArithMaybeMut(hiS, state, mutState));
            if (n == 0) continue;
            if (lo < 0) lo = 0;
            if (lo >= n) lo = n - 1;
            if (hi < 0) hi = 0;
            if (hi >= n) hi = n - 1;
            if (lo <= hi) {
                for (long long k = lo; k <= hi; k++) out.push_back(elems[(size_t)k]);
            } else {
                for (long long k = lo; k >= hi; k--) out.push_back(elems[(size_t)k]);
            }
        } else {
            long long idx = resolveIdx(evalArithMaybeMut(tok, state, mutState));
            if (idx >= 0 && idx < n) out.push_back(elems[(size_t)idx]);
        }
    }
    return out;
}

static std::vector<std::string> fishGetListElems(const std::string& name, const ShellState& state) {
    if (name == "argv") return state.argStack.empty() ? std::vector<std::string>{} : state.argStack.back();
    if (name == "pipestatus") {
        std::vector<std::string> ps;
        if (state.pipestatus.empty()) ps.push_back(std::to_string(state.lastStatus));
        else for (int st : state.pipestatus) ps.push_back(std::to_string(st));
        return ps;
    }
    if (auto ait = state.arrays.find(name); ait != state.arrays.end()) return ait->second.values();
    if (state.emptyLists.count(name) && !state.vars.count(name)) return {};
    if (name == "PATH") {
        std::string p = getScalarVar("PATH", state);
        std::vector<std::string> parts;
        char sep = platform::pathListSep();
        size_t pos = 0;
        while (!p.empty() && pos <= p.size()) {
            size_t col = p.find(sep, pos);
            parts.push_back(col == std::string::npos ? p.substr(pos) : p.substr(pos, col - pos));
            if (col == std::string::npos) break;
            pos = col + 1;
        }
        return parts;
    }
    if (isVarSet(name, state)) return {lookupVar(name, state)};
    return {};
}

static std::string expandOne(const std::string& src, size_t& i, const ShellState& state,
                             ShellState* mutState, bool splitElems) {
    size_t start = i;
    i++; // skip '$'
    if (i < src.size() && src[i] == '{') {
        // Balanced brace scan so nested `${a:-${b}}` finds the matching outer '}'.
        int depth = 1;
        size_t j = i + 1;
        while (j < src.size() && depth > 0) {
            if (src[j] == '\\' && j + 1 < src.size()) { j += 2; continue; }
            if (src[j] == '\x02') { j++; while (j < src.size() && src[j] != '\x02') j++; if (j < src.size()) j++; continue; }
            if (src[j] == '\'' || src[j] == '"') {
                char q = src[j++];
                while (j < src.size() && src[j] != q) {
                    if (q == '"' && src[j] == '\\' && j + 1 < src.size()) j++;
                    j++;
                }
                if (j < src.size()) j++;
                continue;
            }
            if (src[j] == '{') depth++;
            else if (src[j] == '}') { depth--; if (depth == 0) break; }
            j++;
        }
        if (depth != 0) { i = src.size(); return src.substr(start); }
        std::string inner = src.substr(i + 1, j - i - 1);
        i = j + 1;
        return expandParam(inner, state, mutState, splitElems);
    }
    if (i + 1 < src.size() && src[i] == '(' && src[i + 1] == '(') {
        size_t j = i + 2;
        int depth = 0;
        std::string expr;
        while (j < src.size()) {
            if (src[j] == '\'' || src[j] == '"') {
                char q = src[j]; expr += src[j]; j++;
                while (j < src.size() && src[j] != q) { if (q == '"' && src[j] == '\\' && j + 1 < src.size()) { expr += src[j]; j++; } expr += src[j]; j++; }
                if (j < src.size()) { expr += src[j]; j++; }
                continue;
            }
            if (src[j] == '(') { depth++; expr += src[j]; j++; }
            else if (src[j] == ')') {
                if (depth == 0) {
                    if (j + 1 < src.size() && src[j + 1] == ')') j += 2;
                    else j += 1;
                    break;
                }
                depth--; expr += src[j]; j++;
            } else { expr += src[j]; j++; }
        }
        i = j;
        std::string expandedExpr = expandWordInternal(expr, state, mutState, false);
        if (mutState) return std::to_string(evalArithExpr(expandedExpr, *mutState));
        return evalArithmetic(expandedExpr, state);
    }
    if (i < src.size() && src[i] == '(') {
        int depth = 1;
        size_t j = i + 1;
        while (j < src.size() && depth > 0) {
            char c = src[j];
            if (c == '\'' || c == '"') {
                char q = c; j++;
                while (j < src.size() && src[j] != q) { if (q == '"' && src[j] == '\\' && j + 1 < src.size()) j++; j++; }
                if (j < src.size()) j++;
                continue;
            }
            if (c == '\\' && j + 1 < src.size()) { j += 2; continue; }
            if (c == '(') depth++;
            else if (c == ')') { depth--; if (depth == 0) break; }
            j++;
        }
        if (depth != 0) { i = src.size(); return src.substr(start); }
        std::string cmd = src.substr(i + 1, j - i - 1);
        i = j + 1;
        std::string output = g_captureHook ? g_captureHook(cmd, state, mutState) : "";
        while (!output.empty() && output.back() == '\n') {
            output.pop_back();
#ifdef _WIN32
            if (!output.empty() && output.back() == '\r') output.pop_back();
#endif
        }
        if (state.fishMode) {
            std::vector<std::string> lines;
            if (!output.empty()) {
                size_t lp = 0;
                while (lp <= output.size()) {
                    size_t nl = output.find('\n', lp);
                    if (nl == std::string::npos) { lines.push_back(output.substr(lp)); break; }
                    lines.push_back(output.substr(lp, nl - lp));
                    lp = nl + 1;
                }
            }
            if (i < src.size() && src[i] == '[') {
                int bd = 1;
                size_t k = i + 1;
                while (k < src.size() && bd > 0) {
                    if (src[k] == '[') bd++;
                    else if (src[k] == ']') { bd--; if (bd == 0) break; }
                    k++;
                }
                if (bd == 0) {
                    lines = fishSliceList(lines, src.substr(i + 1, k - i - 1), state, mutState);
                    i = k + 1;
                }
            }
            return encodeFishList(lines, splitElems);
        }
        return output;
    }
    if (i < src.size()) {
        char sp = src[i];
        if (sp == '?') { i++; return std::to_string(state.lastStatus); }
        if (sp == '$') {
            if (state.fishMode && i + 1 < src.size() && (isNameChar(src[i + 1]) || src[i + 1] == '$')) {
                size_t derefs = 1;
                while (i + derefs < src.size() && src[i + derefs] == '$') derefs++;
                size_t nj = i + derefs;
                while (nj < src.size() && isNameChar(src[nj])) nj++;
                std::string curName = src.substr(i + derefs, nj - (i + derefs));
                i = nj;
                std::vector<std::string> vals = fishGetListElems(curName, state);
                for (size_t d = 0; d < derefs; d++) {
                    std::vector<std::string> next;
                    for (const auto& vn : vals) {
                        auto sub = fishGetListElems(vn, state);
                        next.insert(next.end(), sub.begin(), sub.end());
                    }
                    vals = std::move(next);
                }
                if (i < src.size() && src[i] == '[') {
                    int bd = 1; size_t k = i + 1;
                    while (k < src.size() && bd > 0) {
                        if (src[k] == '[') bd++;
                        else if (src[k] == ']') { bd--; if (bd == 0) break; }
                        k++;
                    }
                    if (bd == 0) {
                        vals = fishSliceList(vals, src.substr(i + 1, k - i - 1), state, mutState);
                        i = k + 1;
                    }
                }
                return encodeFishList(vals, splitElems);
            }
            i++; return std::to_string((long)(state.rootPid > 0 ? state.rootPid : getpid()));
        }
        if (sp == '!') { i++; return state.lastBgPid > 0 ? std::to_string((long)state.lastBgPid) : ""; }
        if (sp == '-') { i++; return state.formatOptionFlags(); }
        if (sp == '#') {
            i++;
            return std::to_string(state.argStack.empty() ? 0 : (long)state.argStack.back().size());
        }
        if (sp == '@' || sp == '*') {
            i++;
            std::string sep = (sp == '*') ? ifsJoinSep(state) : " ";
            if (state.argStack.empty()) return encodeArrayExpansion({}, splitElems && sp == '@', sep);
            return encodeArrayExpansion(state.argStack.back(), splitElems && sp == '@', sep);
        }
        if (sp == '0') { i++; return state.scriptName; }
    }
    if (i < src.size() && std::isdigit((unsigned char)src[i])) {
        size_t j = i;
        while (j < src.size() && std::isdigit((unsigned char)src[j])) j++;
        long idx = std::strtol(src.substr(i, j - i).c_str(), nullptr, 10);
        i = j;
        if (!state.argStack.empty() && idx >= 1 && (size_t)idx <= state.argStack.back().size()) {
            return state.argStack.back()[(size_t)idx - 1];
        }
        return "";
    }
    // Zsh unbraced existence check: `$+var` / `$+commands[git]`
    if (arkcompat::zshEnabled() && i < src.size() && src[i] == '+') {
        size_t p = i + 1;
        size_t np = p;
        while (np < src.size() && isNameChar(src[np])) np++;
        if (np > p) {
            if (np < src.size() && src[np] == '[') {
                int depth = 1;
                size_t k = np + 1;
                while (k < src.size() && depth > 0) {
                    if (src[k] == '[') depth++;
                    else if (src[k] == ']') { depth--; if (depth == 0) break; }
                    k++;
                }
                if (depth == 0) {
                    std::string expr = src.substr(p, k - p + 1);
                    i = k + 1;
                    return evalZshExistence(expr, state, mutState) ? "1" : "0";
                }
            }
            std::string expr = src.substr(p, np - p);
            i = np;
            return evalZshExistence(expr, state, mutState) ? "1" : "0";
        }
    }
    size_t j = i;
    while (j < src.size() && isNameChar(src[j])) j++;
    std::string name = src.substr(i, j - i);
    i = j;
    if (name.empty()) return "$";
    // PowerShell `$env:VAR` environment variable expansion
    if (arkcompat::pwshEnabled() && name.size() == 3 &&
        (name[0] == 'e' || name[0] == 'E') &&
        (name[1] == 'n' || name[1] == 'N') &&
        (name[2] == 'v' || name[2] == 'V') &&
        i + 1 < src.size() && src[i] == ':' && isNameChar(src[i + 1])) {
        size_t k = i + 1;
        while (k < src.size() && isNameChar(src[k])) k++;
        std::string evName = src.substr(i + 1, k - (i + 1));
        i = k;
        return arkpwsh::lookupEnvCaseInsensitive(evName, state);
    }
    // Fish list indexing, slicing, and multi-element expansion:
    // `$list[1]`, `$list[-1]`, `$list[1..3]`, `$list[-1..1]`, `$list[1 3]`, bare `$list`
    if (state.fishMode) {
        std::vector<std::string> elems = fishGetListElems(name, state);
        if (i < src.size() && src[i] == '[') {
            int depth = 1;
            size_t k = i + 1;
            while (k < src.size() && depth > 0) {
                if (src[k] == '[') depth++;
                else if (src[k] == ']') { depth--; if (depth == 0) break; }
                k++;
            }
            if (depth == 0) {
                elems = fishSliceList(elems, src.substr(i + 1, k - i - 1), state, mutState);
                i = k + 1;
            }
        }
        return encodeFishList(elems, splitElems);
    }
    // Zsh unbraced subscript: `$fg[cyan]`, `$fg_bold[green]`, `$arr[1]`, `$arr[1,3]`
    if (arkcompat::zshEnabled() && i < src.size() && src[i] == '[') {
        std::string rname = resolveNameref(name, state);
        bool isIndexable = state.assocArrays.count(rname) || state.arrays.count(rname) ||
                           isZshSpecialAssoc(rname) || rname == "path" || rname == "fpath" ||
                           rname == "argv" || rname == "pipestatus" || state.zshIndexMode;
        if (isIndexable) {
            int depth = 1;
            size_t k = i + 1;
            while (k < src.size() && depth > 0) {
                if (src[k] == '[') depth++;
                else if (src[k] == ']') { depth--; if (depth == 0) break; }
                k++;
            }
            if (depth == 0) {
                std::string expr = name + src.substr(i, k - i + 1);
                i = k + 1;
                return expandParam(expr, state, mutState, splitElems);
            }
        }
    }
    if (arkcompat::zshEnabled()) {
        std::string rname = resolveNameref(name, state);
        if (isActiveZshTiedPath(rname, state) || rname == "argv" || rname == "pipestatus" ||
            (state.zshIndexMode && state.arrays.count(rname))) {
            return encodeArrayExpansion(getArrayElements(rname, state), splitElems);
        }
    }
    if (state.nounset && !isVarSet(name, state)) {
        std::cerr << "ark: " << name << ": unbound variable\n";
        if (mutState) mutState->nounsetTriggered = true;
    }
    return lookupVar(name, state);
}

static std::string expandWordInternal(const std::string& word, const ShellState& state,
                                      ShellState* mutState, bool splitElems) {
    std::string out;
    out.reserve(word.size());
    size_t i = 0;
    bool inSq = false, inDq = false;
    while (i < word.size()) {
        char c = word[i];
        if (c == SENT_ESC && i + 1 < word.size()) { out += c; out += word[i + 1]; i += 2; continue; }
        if (c == '\x02') { inSq = !inSq; out += c; i++; continue; }
        if (c == '\x01' && !inSq) { inDq = !inDq; out += c; i++; continue; }
        if (c == processSubstitutionMarker && !inSq) {
            auto sub = processSubstitutionText(word, i);
            if (!g_processSubstitutionHook)
                throw std::runtime_error("process substitution outside an execution context");
            out += escapeSentinels(g_processSubstitutionHook(word.substr(sub.body, sub.end - sub.body),
                                                             sub.direction, state));
            i = sub.end;
        } else if (c == '$' && !inSq && i + 1 < word.size()) {
            bool passSplit = (state.fishMode && inDq) ? false : splitElems;
            g_lastExpandEncoded = false;
            std::string val = expandOne(word, i, state, mutState, passSplit);
            out += g_lastExpandEncoded ? val : escapeSentinels(val);
            g_lastExpandEncoded = false;
        } else {
            out += word[i++];
        }
    }
    return out;
}

std::string expandWord(const std::string& word, const ShellState& state) {
    return stripQuoteSentinels(expandWordInternal(word, state, nullptr, false));
}

std::string expandWordMut(const std::string& word, ShellState& state) {
    return expandWordInternal(word, state, &state, false);
}

static std::string expandTilde(const std::string& word) {
    if (word.empty() || word[0] != '~') return word;
    if (word.size() > 1 && word[1] != '/') return word;
    const char* home = getenv("HOME");
    if (!home) return word;
    return "\x02" + escapeSentinels(std::string(home)) + "\x02" + word.substr(1);
}

static std::string stripQuoteSentinels(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == SENT_ESC && i + 1 < s.size()) {
            out += (char)((unsigned char)s[++i] - 0x40);
            continue;
        }
        if (c != '\x01' && c != '\x02' && c != ARR_EMPTY_MARK &&
            c != FISH_LIST_START && c != FISH_LIST_END)
            out += c;
    }
    return out;
}

struct SplitField {
    std::string plain;
    std::string globPat;
    bool hasUnquotedGlob = false;
};

static std::vector<SplitField> splitFieldsWithGlob(const std::string& s, const ShellState& state) {
    std::string ifs = " \t\n";
    auto it = state.vars.find("IFS");
    if (it != state.vars.end()) ifs = it->second;

    std::vector<SplitField> out;
    SplitField cur;
    bool started = false, inDq = false, inSq = false;
    auto isIfsWs = [&](char c) { return (c == ' ' || c == '\t' || c == '\n') && ifs.find(c) != std::string::npos; };
    auto isIfsNonWs = [&](char c) { return !(c == ' ' || c == '\t' || c == '\n') && ifs.find(c) != std::string::npos; };
    auto pushCur = [&]() { out.push_back(std::move(cur)); cur = SplitField{}; };

    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        bool escapedLiteral = false;
        if (c == SENT_ESC && i + 1 < s.size()) {
            c = (char)((unsigned char)s[++i] - 0x40);
            escapedLiteral = true;
        }
        if (!escapedLiteral) {
            if (c == ARR_EMPTY_MARK) continue;
            if (c == ARR_SEP) {
                pushCur();
                started = true;
                continue;
            }
            if (c == '\x01' && !inSq) {
                inDq = !inDq;
                if (inDq && i + 2 < s.size() && s[i + 1] == ARR_EMPTY_MARK && s[i + 2] == '\x01') {
                    i += 2; inDq = false; continue;
                }
                started = true;
                continue;
            }
            if (c == '\x02') {
                if (!inDq) inSq = !inSq;
                started = true;
                continue;
            }
        }
        if (!inDq && !inSq && !ifs.empty()) {
            if (isIfsWs(c)) {
                if (started) { pushCur(); started = false; }
                continue;
            }
            if (isIfsNonWs(c)) {
                pushCur();
                started = false;
                continue;
            }
        }
        cur.plain += c;
        if (inDq || inSq) {
            if (c == '*' || c == '?' || c == '[' || c == ']' || c == '\\') cur.globPat += '\\';
            cur.globPat += c;
        } else {
            if (c == '*' || c == '?' || c == '[' || (arkcompat::zshEnabled() && c == '(')) cur.hasUnquotedGlob = true;
            cur.globPat += c;
        }
        started = true;
    }
    if (started) pushCur();
    return out;
}

// --- Brace expansion: {a,b,c} and {1..5} ------------------------------------
static std::vector<std::string> braceRange(const std::string& body) {
    size_t dots = body.find("..");
    if (dots == std::string::npos) return {};
    std::string lo = body.substr(0, dots);
    std::string afterLo = body.substr(dots + 2);
    std::string hi, stepStr;
    size_t dots2 = afterLo.find("..");
    if (dots2 == std::string::npos) {
        hi = afterLo;
    } else {
        hi = afterLo.substr(0, dots2);
        stepStr = afterLo.substr(dots2 + 2);
        if (stepStr.find("..") != std::string::npos) return {};
    }
    if (lo.empty() || hi.empty()) return {};

    auto allDigits = [](const std::string& s) {
        size_t k = (s[0] == '-') ? 1 : 0;
        if (k == s.size()) return false;
        for (; k < s.size(); k++) if (!std::isdigit((unsigned char)s[k])) return false;
        return true;
    };
    unsigned long ustep = 1;
    if (!stepStr.empty()) {
        if (!allDigits(stepStr)) return {};
        const char* sp = (stepStr[0] == '-') ? stepStr.c_str() + 1 : stepStr.c_str();
        ustep = std::strtoul(sp, nullptr, 10);
        if (ustep == 0) ustep = 1;
    }
    std::vector<std::string> out;
    if (allDigits(lo) && allDigits(hi)) {
        long a = std::strtol(lo.c_str(), nullptr, 10);
        long b = std::strtol(hi.c_str(), nullptr, 10);
        constexpr unsigned long kMaxRange = 100000;
        unsigned long span = (a <= b) ? (unsigned long)b - (unsigned long)a
                                      : (unsigned long)a - (unsigned long)b;
        unsigned long count = span / ustep;
        if (count >= kMaxRange) return {};
        for (unsigned long k = 0; k <= count; k++) {
            unsigned long delta = k * ustep;
            long val = (a <= b) ? (long)((unsigned long)a + delta) : (long)((unsigned long)a - delta);
            out.push_back(std::to_string(val));
        }
        return out;
    }
    if (lo.size() == 1 && hi.size() == 1 && std::isalpha((unsigned char)lo[0]) && std::isalpha((unsigned char)hi[0])) {
        long a = (unsigned char)lo[0], b = (unsigned char)hi[0];
        long stepL = (ustep > 256) ? 256L : (long)ustep;
        if (a <= b) for (long c = a; c <= b; c += stepL) out.push_back(std::string(1, (char)c));
        else for (long c = a; c >= b; c -= stepL) out.push_back(std::string(1, (char)c));
        return out;
    }
    return {};
}

static std::vector<std::string> braceSplitCommas(const std::string& body) {
    std::vector<std::string> parts;
    std::string cur;
    int depth = 0;
    for (size_t i = 0; i < body.size(); ++i) {
        char c = body[i];
        if (c == '\x01' || c == '\x02') {
            char q = c;
            cur += c;
            while (i + 1 < body.size()) {
                cur += body[++i];
                if (body[i] == q) break;
            }
            continue;
        }
        if (c == processSubstitutionMarker) {
            auto sub = processSubstitutionText(body, i);
            cur += body.substr(i, sub.end - i);
            i = sub.end - 1;
            continue;
        }
        if (c == '$' && i + 1 < body.size() && (body[i + 1] == '(' || body[i + 1] == '{')) {
            char open = body[i + 1], close = (open == '{') ? '}' : ')';
            int sd = 0;
            cur += c;
            while (i + 1 < body.size()) {
                char sc = body[++i];
                cur += sc;
                if (sc == open) sd++;
                else if (sc == close) { if (--sd == 0) break; }
            }
            continue;
        }
        if (c == '{') { depth++; cur += c; }
        else if (c == '}') { depth--; cur += c; }
        else if (c == ',' && depth == 0) { parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    parts.push_back(cur);
    return parts;
}

static std::vector<std::string> braceExpand(const std::string& w) {
    size_t n = w.size();
    for (size_t i = 0; i < n; i++) {
        if (w[i] == processSubstitutionMarker) {
            i = processSubstitutionText(w, i).end - 1;
            continue;
        }
        if (w[i] == '\x01' || w[i] == '\x02') {
            char s = w[i];
            size_t j = i + 1;
            while (j < n && w[j] != s) j++;
            i = j;
            continue;
        }
        if (w[i] == '$' && i + 1 < n && (w[i + 1] == '{' || w[i + 1] == '(')) {
            char open = w[i + 1], close = (open == '{') ? '}' : ')';
            int depth = 0; size_t j = i + 1;
            for (; j < n; j++) {
                if (w[j] == open) depth++;
                else if (w[j] == close) { depth--; if (depth == 0) { j++; break; } }
            }
            i = j - 1;
            continue;
        }
        if (w[i] != '{') continue;
        int depth = 1;
        size_t j = i + 1;
        for (; j < n && depth > 0; j++) {
            if (w[j] == '\x01' || w[j] == '\x02') {
                char q = w[j++];
                while (j < n && w[j] != q) j++;
                continue;
            }
            if (w[j] == processSubstitutionMarker) {
                j = processSubstitutionText(w, j).end - 1;
                continue;
            }
            if (w[j] == '$' && j + 1 < n && (w[j + 1] == '(' || w[j + 1] == '{')) {
                char open = w[j + 1], close = (open == '{') ? '}' : ')';
                int sd = 0;
                for (j = j + 1; j < n; j++) {
                    if (w[j] == open) sd++;
                    else if (w[j] == close) { if (--sd == 0) break; }
                }
                continue;
            }
            if (w[j] == '{') depth++;
            else if (w[j] == '}') depth--;
            if (depth == 0) break;
        }
        if (depth != 0) continue;
        std::string body = w.substr(i + 1, j - (i + 1));
        std::string pre = w.substr(0, i);
        std::string post = w.substr(j + 1);

        std::vector<std::string> alts = braceSplitCommas(body);
        if (alts.size() < 2) {
            alts = braceRange(body);
            if (alts.empty()) continue;
        }
        std::vector<std::string> result;
        for (const auto& alt : alts) {
            for (const auto& sub : braceExpand(pre + alt + post)) {
                result.push_back(sub);
            }
        }
        return result;
    }
    return {w};
}

// --- Recursive & metadata globbing ------------------------------------------
static void collectDirsRecursive(const std::string& base, std::vector<std::string>& dirs, bool dotglob, int depth = 0) {
    dirs.push_back(base);
    if (depth >= 64) return;
    DIR* d = opendir(base.empty() ? "." : base.c_str());
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        if (!dotglob && !name.empty() && name[0] == '.') continue;
        std::string full = base + name;
        struct stat st;
        // lstat: never follow directory symlinks (prevents symlink cycle stack/FD exhaustion)
        if (lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            collectDirsRecursive(full + "/", dirs, dotglob, depth + 1);
        }
    }
    closedir(d);
}

static std::vector<std::string> recursiveGlob(const std::string& pattern, bool dotglob) {
    size_t stars = pattern.find("**");
    size_t slash = pattern.rfind('/', stars);
    std::string prefix = (slash == std::string::npos) ? "" : pattern.substr(0, slash + 1);
    size_t after = stars + 2;
    if (after < pattern.size() && pattern[after] == '/') after++;
    std::string suffix = pattern.substr(after);
    if (suffix.empty()) suffix = "*";

    std::vector<std::string> dirs;
    collectDirsRecursive(prefix, dirs, dotglob);

    std::vector<std::string> out;
    for (const auto& dir : dirs) {
        glob_t gl;
        std::string p = dir + suffix;
        if (::glob(p.c_str(), 0, nullptr, &gl) == 0) {
            for (size_t i = 0; i < gl.gl_pathc; i++) out.push_back(gl.gl_pathv[i]);
        }
        globfree(&gl);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (out.empty()) out.push_back(pattern);
    return out;
}

static bool applyOneQualifier(const std::string& path, const char*& q) {
    struct stat st;
    char c = *q++;
    switch (c) {
        case '.': return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
        case '/': return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        case '@': return lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
        case 'x': case '*': return access(path.c_str(), X_OK) == 0;
        case 'r': return access(path.c_str(), R_OK) == 0;
        case 'w': return access(path.c_str(), W_OK) == 0;
        case 'L': {
            long long unit = 1;
            if (*q == 'k') { unit = 1024; q++; }
            else if (*q == 'm') { unit = 1024LL * 1024; q++; }
            else if (*q == 'g') { unit = 1024LL * 1024 * 1024; q++; }
            char sign = '=';
            if (*q == '+' || *q == '-') sign = *q++;
            long long n = 0; bool any = false;
            while (std::isdigit((unsigned char)*q)) { n = n * 10 + (*q++ - '0'); any = true; }
            if (!any || stat(path.c_str(), &st) != 0) return false;
            long long bytes = (long long)st.st_size, threshold = n * unit;
            if (sign == '+') return bytes > threshold;
            if (sign == '-') return bytes < threshold;
            return bytes == threshold;
        }
        case '-': return true; // symlink-follow modifier in Zsh qualifiers (e.g. `(-.N)`)
        case 'm': {
            long long unit = 86400; // Zsh default for `m` is days (`m-1` = modified within 1 day)
            if (*q == 's') { unit = 1; q++; }
            else if (*q == 'm') { unit = 60; q++; }
            else if (*q == 'h') { unit = 3600; q++; }
            else if (*q == 'd') { unit = 86400; q++; }
            else if (*q == 'w') { unit = 604800; q++; }
            else if (*q == 'M') { unit = 2592000; q++; }
            char sign = '-';
            if (*q == '+' || *q == '-') sign = *q++;
            long long n = 0; bool any = false;
            while (std::isdigit((unsigned char)*q)) { n = n * 10 + (*q++ - '0'); any = true; }
            if (!any || stat(path.c_str(), &st) != 0) return false;
            long long age = (long long)time(nullptr) - (long long)st.st_mtime;
            long long threshold = n * unit;
            return sign == '-' ? age < threshold : age > threshold;
        }
        default: return true;
    }
}

static std::vector<std::string> applyGlobQualifiers(const std::vector<std::string>& in,
                                                    const std::string& qual) {
    std::vector<std::string> out;
    for (const auto& path : in) {
        const char* q = qual.c_str();
        bool ok = true;
        while (*q && ok) ok = applyOneQualifier(path, q);
        if (ok) out.push_back(path);
    }
    return out;
}

static std::vector<std::string> globExpand(const std::string& pattern, const ShellState& state) {
    std::string base = pattern, qual;
    bool nullglob = hasShellOpt(state, "nullglob") || hasShellOpt(state, "null_glob");
    bool dotglob  = hasShellOpt(state, "dotglob")  || hasShellOpt(state, "glob_dots");
    char sortMode = 0;  // 'm'=mtime, 'L'=size, 'n'=name
    bool sortRev  = false;
    int sliceLo = 0, sliceHi = 0;
    bool hasSlice = false;
    bool hadQual = false;
    std::string qualMods;

    if (base.size() >= 3 && base.back() == ')') {
        size_t open = base.rfind('(');
        if (open != std::string::npos && open + 1 < base.size() - 1) {
            std::string inside = base.substr(open + 1, base.size() - open - 2);
            // Support Zsh explicit glob-qualifier marker `(#q...)` as well as bare `(...)`.
            if (inside.size() >= 2 && inside[0] == '#' && inside[1] == 'q') inside = inside.substr(2);
            // Validate every token of `inside` is a genuine glob qualifier before stripping `(...)`.
            bool validQual = !inside.empty();
            std::string kept, tmpMods;
            bool tmpNull = nullglob, tmpDot = dotglob, tmpRev = sortRev, tmpHasSlice = hasSlice;
            char tmpSort = sortMode;
            int tmpLo = sliceLo, tmpHi = sliceHi;
            for (size_t k = 0; validQual && k < inside.size(); k++) {
                char qc = inside[k];
                if (qc == ':') {
                    // Trailing Zsh history modifiers inside glob qualifier (e.g. `(-/N:t)`, `(:h:t)`).
                    std::string tail = inside.substr(k);
                    std::string probe = "/a/b.txt";
                    if (applyZshPathModifiers(probe, tail)) { tmpMods = tail; break; }
                    validQual = false;
                    break;
                } else if (qc == 'N') { tmpNull = true; }
                else if (qc == 'D') { tmpDot = true; }
                else if ((qc == 'o' || qc == 'O') && k + 1 < inside.size() && std::strchr("mLn", inside[k + 1])) {
                    tmpRev = (qc == 'O');
                    tmpSort = inside[++k];
                } else if (qc == '[') {
                    size_t rb = inside.find(']', k + 1);
                    if (rb == std::string::npos) { validQual = false; break; }
                    std::string sl = inside.substr(k + 1, rb - k - 1);
                    size_t cm = sl.find(',');
                    if (cm == std::string::npos) { tmpLo = tmpHi = std::atoi(sl.c_str()); }
                    else { tmpLo = std::atoi(sl.substr(0, cm).c_str()); tmpHi = std::atoi(sl.substr(cm + 1).c_str()); }
                    tmpHasSlice = true;
                    k = rb;
                } else if (std::strchr("./@x*rw-", qc)) {
                    kept += qc;
                } else if (qc == 'L' || qc == 'm') {
                    size_t s0 = k;
                    if (k + 1 < inside.size() && ((qc == 'L' && std::strchr("kmg", inside[k + 1])) ||
                                                  (qc == 'm' && std::strchr("smhdwM", inside[k + 1])))) k++;
                    if (k + 1 < inside.size() && (inside[k + 1] == '+' || inside[k + 1] == '-')) k++;
                    size_t d0 = k + 1;
                    while (k + 1 < inside.size() && std::isdigit((unsigned char)inside[k + 1])) k++;
                    if (k + 1 == d0) { validQual = false; break; }
                    kept += inside.substr(s0, k - s0 + 1);
                } else {
                    validQual = false;
                }
            }
            if (validQual) {
                nullglob = tmpNull; dotglob = tmpDot; sortRev = tmpRev; sortMode = tmpSort;
                hasSlice = tmpHasSlice; sliceLo = tmpLo; sliceHi = tmpHi;
                qual = kept;
                qualMods = tmpMods;
                hadQual = true;
                base = base.substr(0, open);
            }
        }
    }
    if (base.find_first_of("*?[") == std::string::npos && qual.empty() && !sortMode && !hasSlice && !hadQual) return {pattern};

    std::vector<std::string> out;
    if (base.find("**") != std::string::npos) {
        out = recursiveGlob(base, dotglob);
        if (out.size() == 1 && out[0] == base) out.clear();
    } else if (base.find_first_of("*?[") == std::string::npos) {
        // Concrete path with a Zsh glob qualifier (e.g. `"$cache"(Nm-1)`): check existence directly.
        std::string plainBase;
        for (size_t k = 0; k < base.size(); k++) {
            if (base[k] == '\\' && k + 1 < base.size()) plainBase += base[++k];
            else plainBase += base[k];
        }
        struct stat st{};
        if (lstat(plainBase.c_str(), &st) == 0) out.push_back(plainBase);
    } else {
        glob_t gl;
        if (::glob(base.c_str(), 0, nullptr, &gl) == 0)
            for (size_t i = 0; i < gl.gl_pathc; i++) out.push_back(gl.gl_pathv[i]);
        globfree(&gl);
        if (dotglob && !base.empty() && base[0] != '.' && base.find('/') == std::string::npos) {
            glob_t gl2;
            std::string dotPat = "." + base;
            if (::glob(dotPat.c_str(), 0, nullptr, &gl2) == 0) {
                for (size_t i = 0; i < gl2.gl_pathc; i++) {
                    std::string s = gl2.gl_pathv[i];
                    if (s != "." && s != "..") out.push_back(s);
                }
            }
            globfree(&gl2);
            std::sort(out.begin(), out.end());
            out.erase(std::unique(out.begin(), out.end()), out.end());
        }
    }
    if (!qual.empty()) out = applyGlobQualifiers(out, qual);
    if (sortMode && out.size() > 1) {
        if (sortMode == 'm') {
            std::sort(out.begin(), out.end(), [&](const std::string& a, const std::string& b) {
                struct stat sa{}, sb{};
                stat(a.c_str(), &sa); stat(b.c_str(), &sb);
                return sortRev ? (sa.st_mtime < sb.st_mtime) : (sa.st_mtime > sb.st_mtime);
            });
        } else if (sortMode == 'L') {
            std::sort(out.begin(), out.end(), [&](const std::string& a, const std::string& b) {
                struct stat sa{}, sb{};
                stat(a.c_str(), &sa); stat(b.c_str(), &sb);
                return sortRev ? (sa.st_size > sb.st_size) : (sa.st_size < sb.st_size);
            });
        } else if (sortMode == 'n') {
            std::sort(out.begin(), out.end());
            if (sortRev) std::reverse(out.begin(), out.end());
        }
    }
    if (hasSlice && !out.empty()) {
        int n = (int)out.size();
        int lo = sliceLo > 0 ? sliceLo - 1 : n + sliceLo;
        int hi = sliceHi > 0 ? sliceHi - 1 : n + sliceHi;
        if (lo < 0) lo = 0;
        if (hi >= n) hi = n - 1;
        std::vector<std::string> sl;
        for (int k = lo; k <= hi && k < n; k++) sl.push_back(out[(size_t)k]);
        out = std::move(sl);
    }
    if (!qualMods.empty()) {
        for (auto& item : out) applyZshPathModifiers(item, qualMods);
    }
    if (out.empty()) {
        if (nullglob) return {};
        out.push_back(pattern);
    }
    return out;
}

std::string expandNoSplit(const std::string& w, ShellState& state) {
    // Expand tilde only when the leading '~' is unquoted.
    std::string prep = (!w.empty() && w[0] == '~') ? expandTilde(w) : w;
    std::string expanded = expandWordInternal(prep, state, &state, false);
    return stripQuoteSentinels(expanded);
}

std::vector<std::string> expandWords(const std::vector<std::string>& words, ShellState& state,
                                     bool disableGlob, bool allowDeclNoSplit) {
    std::vector<std::string> result;
    auto isDeclCmd = [&]() -> bool {
        if (!allowDeclNoSplit || result.empty()) return false;
        size_t idx = 0;
        if (result[0] == "builtin" || result[0] == "command") idx = 1;
        if (idx >= result.size()) return false;
        const std::string& c = result[idx];
        return c == "local" || c == "declare" || c == "typeset" ||
               c == "export" || c == "readonly" || c == "integer" || c == "float";
    };
    auto isDeclAssignWord = [](const std::string& rw, size_t& eqOut) -> bool {
        if (rw.empty() || !(std::isalpha((unsigned char)rw[0]) || rw[0] == '_')) return false;
        size_t i = 1;
        while (i < rw.size() && (std::isalnum((unsigned char)rw[i]) || rw[i] == '_')) i++;
        if (i < rw.size() && rw[i] == '[') {
            int d = 1;
            i++;
            while (i < rw.size() && d > 0) {
                if (rw[i] == '[') d++;
                else if (rw[i] == ']') d--;
                i++;
            }
            if (d != 0) return false;
        }
        if (i < rw.size() && rw[i] == '+') i++;
        if (i < rw.size() && rw[i] == '=') {
            eqOut = i;
            return true;
        }
        return false;
    };
    for (const auto& rawWord : words) {
        // Array literal passed to `declare`/`local`/`typeset` (e.g. `declare -a x=(1 2)`):
        // preserve the raw `name=\x1cbody` intact so the builtin parses elements itself.
        if (rawWord.find('\x1c') != std::string::npos) {
            result.push_back(rawWord);
            continue;
        }
        bool inDecl = isDeclCmd();
        for (const auto& w : braceExpand(rawWord)) {
            size_t eqPos = 0;
            if (inDecl && isDeclAssignWord(w, eqPos)) {
                // POSIX/Bash declaration utility rule: `local x=$val`, `declare a=$b`,
                // `export P=$Q`, `readonly R=$S` do NOT word-split or glob the RHS.
                std::string lhs = expandNoSplit(w.substr(0, eqPos + 1), state);
                std::string rhs = expandNoSplit(w.substr(eqPos + 1), state);
                result.push_back(lhs + rhs);
                continue;
            }
            bool fullySingle = w.size() >= 2 && w.front() == '\x02' && w.back() == '\x02' &&
                               w.find('\x02', 1) == w.size() - 1;
            if (fullySingle) {
                result.push_back(stripQuoteSentinels(w.substr(1, w.size() - 2)));
                continue;
            }
            bool fullyDouble = w.size() >= 2 && w.front() == '\x01' && w.back() == '\x01' &&
                               w.find('\x01', 1) == w.size() - 1;
            if (fullyDouble) {
                std::string inner = w.substr(1, w.size() - 2);
                bool passSplit = !state.fishMode || inner.find("$@") != std::string::npos;
                std::string expanded = expandWordInternal(inner, state, &state, passSplit);
                if (expanded.size() == 1 && expanded[0] == ARR_EMPTY_MARK) {
                    // "$@" or "${arr[@]}" with 0 elements -> 0 arguments!
                    continue;
                }
                if (expanded.find(ARR_SEP) != std::string::npos) {
                    size_t p = 0;
                    while (p <= expanded.size()) {
                        size_t sep = expanded.find(ARR_SEP, p);
                        std::string elem = (sep == std::string::npos) ? expanded.substr(p) : expanded.substr(p, sep - p);
                        result.push_back(stripQuoteSentinels(elem));
                        if (sep == std::string::npos) break;
                        p = sep + 1;
                    }
                    continue;
                }
                result.push_back(stripQuoteSentinels(expanded));
                continue;
            }

            std::string prep = expandTilde(w);
            std::string expanded = expandWordInternal(prep, state, &state, /*splitElems=*/true);
            if (expanded.find(FISH_LIST_START) != std::string::npos) {
                struct CartPart {
                    bool isList = false;
                    std::string litPlain;
                    std::string litGlob;
                    bool litHasGlob = false;
                    std::vector<std::string> items;
                };
                std::vector<CartPart> parts;
                bool inDq = false, inSq = false;
                size_t p = 0;
                while (p < expanded.size()) {
                    if (expanded[p] == FISH_LIST_START) {
                        size_t end = expanded.find(FISH_LIST_END, p + 1);
                        if (end == std::string::npos) end = expanded.size();
                        std::string inner = expanded.substr(p + 1, end - p - 1);
                        CartPart cp;
                        cp.isList = true;
                        if (!(inner.size() == 1 && inner[0] == ARR_EMPTY_MARK)) {
                            size_t ip = 0;
                            while (ip <= inner.size()) {
                                size_t sep = inner.find(ARR_SEP, ip);
                                std::string el = (sep == std::string::npos) ? inner.substr(ip) : inner.substr(ip, sep - ip);
                                cp.items.push_back(stripQuoteSentinels(el));
                                if (sep == std::string::npos) break;
                                ip = sep + 1;
                            }
                        }
                        parts.push_back(std::move(cp));
                        p = (end < expanded.size()) ? end + 1 : end;
                        continue;
                    }
                    CartPart lp;
                    while (p < expanded.size() && expanded[p] != FISH_LIST_START) {
                        char ch = expanded[p++];
                        bool escLit = false;
                        if (ch == SENT_ESC && p < expanded.size()) {
                            ch = (char)((unsigned char)expanded[p++] - 0x40);
                            escLit = true;
                        }
                        if (!escLit) {
                            if (ch == ARR_EMPTY_MARK || ch == FISH_LIST_END) continue;
                            if (ch == '\x01' && !inSq) { inDq = !inDq; continue; }
                            if (ch == '\x02') { if (!inDq) inSq = !inSq; continue; }
                        }
                        lp.litPlain += ch;
                        if (!inDq && !inSq && (ch == '*' || ch == '?' || ch == '[')) {
                            lp.litHasGlob = true;
                            lp.litGlob += ch;
                        } else {
                            if (ch == '*' || ch == '?' || ch == '[' || ch == '\\') lp.litGlob += '\\';
                            lp.litGlob += ch;
                        }
                    }
                    if (!lp.litPlain.empty()) parts.push_back(std::move(lp));
                }
                struct Combo { std::string plain; std::string glob; bool hasGlob = false; };
                std::vector<Combo> combos{{"", "", false}};
                bool zeroOut = false;
                for (const auto& pt : parts) {
                    if (pt.isList) {
                        if (pt.items.empty()) { zeroOut = true; break; }
                        std::vector<Combo> next;
                        next.reserve(combos.size() * pt.items.size());
                        for (const auto& c : combos) {
                            for (const auto& it : pt.items) {
                                Combo nc = c;
                                nc.plain += it;
                                for (char ch : it) {
                                    if (ch == '*' || ch == '?' || ch == '[' || ch == '\\') nc.glob += '\\';
                                    nc.glob += ch;
                                }
                                next.push_back(std::move(nc));
                            }
                        }
                        combos = std::move(next);
                    } else {
                        for (auto& c : combos) {
                            c.plain += pt.litPlain;
                            c.glob += pt.litGlob;
                            if (pt.litHasGlob) c.hasGlob = true;
                        }
                    }
                }
                if (!zeroOut) {
                    for (auto& c : combos) {
                        if (disableGlob || state.optNoglob || !c.hasGlob) {
                            result.push_back(std::move(c.plain));
                        } else {
                            auto globbed = globExpand(c.glob, state);
                            if (globbed.size() == 1 && globbed[0] == c.glob) result.push_back(std::move(c.plain));
                            else for (auto& g : globbed) result.push_back(std::move(g));
                        }
                    }
                }
                continue;
            }
            auto pieces = splitFieldsWithGlob(expanded, state);
            for (auto& p : pieces) {
                if (disableGlob || state.optNoglob || !p.hasUnquotedGlob) {
                    result.push_back(std::move(p.plain));
                } else {
                    auto globbed = globExpand(p.globPat, state);
                    if (globbed.size() == 1 && globbed[0] == p.globPat) {
                        result.push_back(std::move(p.plain));
                    } else {
                        for (auto& g : globbed) result.push_back(std::move(g));
                    }
                }
            }
        }
    }
    return result;
}

std::vector<std::string> parseArrayLiteral(const std::string& rawBody, ShellState& state) {
    return parseSparseArrayLiteral(rawBody, state).values();
}

SparseArray parseSparseArrayLiteral(const std::string& rawBody, ShellState& state) {
    Lexer lex(rawBody);
    auto toks = lex.tokenize();
    SparseArray sa;
    long long nextIdx = 0;
    for (const auto& t : toks) {
        if (t.kind == TokKind::End) break;
        if (t.kind == TokKind::Newline) continue;
        const std::string& w = t.text;
        // Bash sparse indexed array element: `[expr]=value` or `[expr]+=value`
        if (!w.empty() && w[0] == '[') {
            int bd = 0;
            size_t rb = std::string::npos;
            for (size_t k = 0; k < w.size(); k++) {
                if (w[k] == '[') bd++;
                else if (w[k] == ']') { if (--bd == 0) { rb = k; break; } }
            }
            if (rb != std::string::npos && rb + 1 < w.size() &&
                (w[rb + 1] == '=' || (w[rb + 1] == '+' && rb + 2 < w.size() && w[rb + 2] == '='))) {
                bool app = (w[rb + 1] == '+');
                long long idx = evalArithExpr(expandNoSplit(w.substr(1, rb - 1), state), state);
                std::string val = expandNoSplit(w.substr(rb + (app ? 3 : 2)), state);
                if (app) sa.set(idx, sa.get(idx) + val);
                else sa.set(idx, std::move(val));
                nextIdx = idx + 1;
                continue;
            }
        }
        auto expanded = expandWords({w}, state);
        for (auto& e : expanded) {
            sa.set(nextIdx++, std::move(e));
        }
    }
    return sa;
}

std::vector<std::pair<std::string, std::string>> parseAssocLiteral(const std::string& rawBody, ShellState& state) {
    Lexer lex(rawBody);
    auto toks = lex.tokenize();
    std::vector<std::pair<std::string, std::string>> pairs;
    std::vector<std::string> positional;
    for (const auto& t : toks) {
        if (t.kind == TokKind::End) break;
        if (t.kind == TokKind::Newline) continue;
        const std::string& w = t.text;
        // `[key]=value` form (Bash & Zsh)
        if (!w.empty() && w[0] == '[') {
            size_t rb = w.find("]=");
            if (rb != std::string::npos) {
                std::string k = expandNoSplit(w.substr(1, rb - 1), state);
                std::string v = expandNoSplit(w.substr(rb + 2), state);
                pairs.emplace_back(std::move(k), std::move(v));
                continue;
            }
        }
        positional.push_back(w);
    }
    // Zsh alternating key value form: `typeset -A m=(k1 v1 k2 v2)`
    if (!positional.empty()) {
        auto exp = expandWords(positional, state);
        for (size_t i = 0; i + 1 < exp.size(); i += 2)
            pairs.emplace_back(exp[i], exp[i + 1]);
    }
    return pairs;
}
