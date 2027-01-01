#include "fish_compat.h"
#include "arkfeatures.h"
#include "compat.h"
#include "exec.h"
#include "expand.h"
#include "hooks.h"
#include "platform.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits.h>
#include <random>
#include <regex>
#include <sstream>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace arkfish {
namespace {

std::string readStdinAll() {
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        out.append(buf, (size_t)n);
    }
    return out;
}

std::vector<std::string> splitLinesStr(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < s.size()) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) { out.push_back(s.substr(start)); break; }
        std::string line = s.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(std::move(line));
        start = nl + 1;
    }
    return out;
}

std::vector<std::string> splitNulStr(const std::string& s) {
    std::vector<std::string> out;
    if (s.empty()) return out;
    size_t start = 0;
    while (start < s.size()) {
        size_t z = s.find('\0', start);
        if (z == std::string::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, z - start));
        start = z + 1;
    }
    return out;
}

std::string trimLeft(const std::string& s) {
    size_t i = s.find_first_not_of(" \t\r\n");
    return i == std::string::npos ? "" : s.substr(i);
}

std::string trimBoth(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string shellSingleQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

size_t utf8CharCount(const std::string& s) {
    size_t cnt = 0;
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) i += 2;
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) i += 3;
        else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) i += 4;
        else i += 1;
        cnt++;
    }
    return cnt;
}

std::vector<size_t> utf8CharOffsets(const std::string& s) {
    std::vector<size_t> off;
    off.reserve(s.size() + 1);
    for (size_t i = 0; i < s.size(); ) {
        off.push_back(i);
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) i += 2;
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) i += 3;
        else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) i += 4;
        else i += 1;
    }
    off.push_back(s.size());
    return off;
}

std::string stripAnsiCodes(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        if (s[i] == '\x1b' && i + 1 < s.size()) {
            if (s[i + 1] == '[') {
                i += 2;
                while (i < s.size() && !(s[i] >= '@' && s[i] <= '~')) i++;
                if (i < s.size()) i++;
                continue;
            }
            if (s[i + 1] == ']') {
                i += 2;
                while (i < s.size()) {
                    if (s[i] == '\x07') { i++; break; }
                    if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '\\') { i += 2; break; }
                    i++;
                }
                continue;
            }
            if (s[i + 1] == '(' && i + 2 < s.size()) { i += 3; continue; }
            i += 2;
            continue;
        }
        out += s[i++];
    }
    return out;
}

// Split a single Fish line into unquoted tokens (respecting Fish \' and \\ inside single quotes).
std::vector<std::string> fishSplitWords(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inS = false, inD = false, tok = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (!inS && !inD && c == '#') break;
        if (inS && c == '\\' && i + 1 < line.size() && (line[i + 1] == '\'' || line[i + 1] == '\\')) {
            cur += line[++i]; tok = true; continue;
        }
        if (c == '\\' && !inS && i + 1 < line.size()) { cur += line[++i]; tok = true; continue; }
        if (c == '\'' && !inD) { inS = !inS; tok = true; continue; }
        if (c == '"' && !inS) { inD = !inD; tok = true; continue; }
        if (!inS && !inD && (c == ' ' || c == '\t')) {
            if (tok) { out.push_back(cur); cur.clear(); tok = false; }
            continue;
        }
        cur += c;
        tok = true;
    }
    if (tok) out.push_back(cur);
    return out;
}

// Split raw Fish arguments preserving quotes/globs/$vars (used for `switch`/`case` patterns).
std::vector<std::string> fishSplitRawWords(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inS = false, inD = false;
    int paren = 0;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (!inS && !inD && paren == 0 && c == '#') break;
        if (inS && c == '\\' && i + 1 < line.size() && (line[i + 1] == '\'' || line[i + 1] == '\\')) {
            cur += c; cur += line[++i]; continue;
        }
        if (c == '\\' && !inS && i + 1 < line.size()) { cur += c; cur += line[++i]; continue; }
        if (c == '\'' && !inD) { inS = !inS; cur += c; continue; }
        if (c == '"' && !inS) { inD = !inD; cur += c; continue; }
        if (!inS && !inD) {
            if (c == '(') paren++;
            else if (c == ')' && paren > 0) paren--;
            if (paren == 0 && (c == ' ' || c == '\t')) {
                if (!cur.empty()) { out.push_back(cur); cur.clear(); }
                continue;
            }
        }
        cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Convert Fish single-quoted escapes (\' and \\), `(cmd)` command substitution,
// Fish redirections (`&|`, `>?`, `^`), and `$status` into Ark syntax.
std::string rewriteFishExprs(const std::string& line) {
    std::string out;
    out.reserve(line.size() + 16);
    bool inS = false, inD = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        bool atBoundary = (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t' ||
                           line[i - 1] == ';' || line[i - 1] == '(' || line[i - 1] == '|' || line[i - 1] == '&');
        if (!inS && !inD && c == '#' && atBoundary) { out += line.substr(i); break; }
        if (inS) {
            if (c == '\\' && i + 1 < line.size()) {
                if (line[i + 1] == '\'') { out += "'\\''"; i++; continue; }
                if (line[i + 1] == '\\') { out += '\\'; i++; continue; }
            }
            if (c == '\'') { inS = false; out += '\''; continue; }
            out += c;
            continue;
        }
        if (c == '\\' && i + 1 < line.size()) { out += c; out += line[++i]; continue; }
        if (c == '\'' && !inD) { inS = true; out += c; continue; }
        if (c == '"' && !inS) { inD = !inD; out += c; continue; }
        if (!inD) {
            // Fish `&|` pipe stdout+stderr -> `2>&1 |`
            if (c == '&' && i + 1 < line.size() && line[i + 1] == '|') {
                out += "2>&1 |";
                i++;
                continue;
            }
            // Fish `>?` / `2>?` noclobber redirect -> `>` (handled safely)
            if (c == '>' && i + 1 < line.size() && line[i + 1] == '?') {
                out += '>';
                i++;
                continue;
            }
            // Legacy Fish stderr redirect `^file` / `^^file` at word start
            if (c == '^' && atBoundary) {
                if (i + 1 < line.size() && line[i + 1] == '^') { out += "2>>"; i++; continue; }
                out += "2>";
                continue;
            }
            // Fish `(cmd)` command substitution (except `$(`, `<(`, `>(`)
            if (c == '(') {
                char prev = i > 0 ? line[i - 1] : ' ';
                if (prev != '$' && prev != '<' && prev != '>') {
                    out += "$(";
                    continue;
                }
            }
        }
        if (c == '$') {
            if (line.compare(i, 7, "$status") == 0 &&
                (i + 7 >= line.size() || !(std::isalnum((unsigned char)line[i + 7]) || line[i + 7] == '_'))) {
                out += "$?";
                i += 6;
                continue;
            }
        }
        out += c;
    }
    return out;
}

// Split a Fish script on top-level newlines and semicolons (ignoring quotes and parens).
std::vector<std::string> splitFishStatements(const std::string& src) {
    std::string joined;
    for (size_t i = 0; i < src.size(); i++) {
        if (src[i] == '\\' && i + 1 < src.size() && src[i + 1] == '\n') { i++; continue; }
        joined += src[i];
    }
    std::vector<std::string> stmts;
    std::string cur;
    bool inS = false, inD = false;
    int paren = 0;
    for (size_t i = 0; i < joined.size(); i++) {
        char c = joined[i];
        bool atWordStart = (i == 0 || joined[i - 1] == ' ' || joined[i - 1] == '\t' ||
                            joined[i - 1] == '\n' || joined[i - 1] == ';' ||
                            joined[i - 1] == '(' || joined[i - 1] == '|' || joined[i - 1] == '&');
        if (!inS && !inD && c == '#' && atWordStart) {
            while (i < joined.size() && joined[i] != '\n') i++;
            if (!trimBoth(cur).empty()) { stmts.push_back(trimBoth(cur)); cur.clear(); }
            continue;
        }
        if (inS && c == '\\' && i + 1 < joined.size() && (joined[i + 1] == '\'' || joined[i + 1] == '\\')) {
            cur += c; cur += joined[++i]; continue;
        }
        if (c == '\\' && !inS && i + 1 < joined.size()) { cur += c; cur += joined[++i]; continue; }
        if (c == '\'' && !inD) { inS = !inS; cur += c; continue; }
        if (c == '"' && !inS) { inD = !inD; cur += c; continue; }
        if (!inS && !inD) {
            if (c == '(') paren++;
            else if (c == ')' && paren > 0) paren--;
            if ((c == '\n' || c == ';') && paren == 0) {
                std::string t = trimBoth(cur);
                if (!t.empty()) stmts.push_back(t);
                cur.clear();
                continue;
            }
        }
        cur += c;
    }
    std::string t = trimBoth(cur);
    if (!t.empty()) stmts.push_back(t);
    return stmts;
}

// ── Full Fish `math` evaluator (floating-point + hex + trig + bitwise + combinatorics) ──
struct MathEval {
    const std::string& s;
    size_t pos = 0;
    bool ok = true;
    int depth = 0;
    static constexpr int kMaxDepth = 128;
    explicit MathEval(const std::string& str) : s(str) {}
    void skip() { while (pos < s.size() && std::isspace((unsigned char)s[pos])) pos++; }
    double parseExpr() {
        if (++depth > kMaxDepth) { ok = false; depth--; return 0.0; }
        double v = parseAdd();
        depth--;
        return v;
    }
    double parseAdd() {
        double v = parseMul();
        for (;;) {
            skip();
            if (pos < s.size() && s[pos] == '+') { pos++; v += parseMul(); }
            else if (pos < s.size() && s[pos] == '-') { pos++; v -= parseMul(); }
            else break;
        }
        return v;
    }
    bool peekXMul() const {
        if (pos >= s.size() || (s[pos] != 'x' && s[pos] != 'X')) return false;
        // Fish allows `3 x 4` as multiply when standalone `x` token
        bool leftOk = (pos > 0 && std::isspace((unsigned char)s[pos - 1]));
        bool rightOk = (pos + 1 < s.size() && std::isspace((unsigned char)s[pos + 1]));
        return leftOk && rightOk;
    }
    double parseMul() {
        double v = parseUnary();
        for (;;) {
            skip();
            if (pos < s.size() && s[pos] == '*' && !(pos + 1 < s.size() && s[pos + 1] == '*')) {
                pos++; v *= parseUnary();
            } else if (peekXMul()) {
                pos++; v *= parseUnary();
            } else if (pos < s.size() && s[pos] == '/') {
                pos++;
                double d = parseUnary();
                if (d == 0.0) { ok = false; return 0.0; }
                v /= d;
            } else if (pos < s.size() && s[pos] == '%') {
                pos++;
                double d = parseUnary();
                if (d == 0.0) { ok = false; return 0.0; }
                v = std::fmod(v, d);
            } else break;
        }
        return v;
    }
    double parseUnary() {
        skip();
        if (pos < s.size() && s[pos] == '-') { pos++; return -parseUnary(); }
        if (pos < s.size() && s[pos] == '+') { pos++; return parseUnary(); }
        return parsePow();
    }
    double parsePow() {
        double v = parsePrimary();
        skip();
        if (pos < s.size() && s[pos] == '^') { pos++; v = std::pow(v, parseUnary()); }
        else if (pos + 1 < s.size() && s[pos] == '*' && s[pos + 1] == '*') { pos += 2; v = std::pow(v, parseUnary()); }
        return v;
    }
    static double factorial(double x) {
        if (x < 0 || x > 170) return std::tgamma(x + 1.0);
        long long n = (long long)std::llround(x);
        if (std::fabs(x - (double)n) < 1e-12) {
            double r = 1.0;
            for (long long k = 2; k <= n; k++) r *= (double)k;
            return r;
        }
        return std::tgamma(x + 1.0);
    }
    double parsePrimary() {
        skip();
        if (pos >= s.size()) { ok = false; return 0.0; }
        if (s[pos] == '(') {
            pos++;
            double v = parseExpr();
            skip();
            if (pos < s.size() && s[pos] == ')') pos++; else ok = false;
            return v;
        }
        if (std::isalpha((unsigned char)s[pos])) {
            size_t j = pos;
            while (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            std::string fn = s.substr(pos, j - pos);
            pos = j;
            if (fn == "pi") return 3.14159265358979323846;
            if (fn == "tau") return 6.28318530717958647692;
            if (fn == "e") return 2.71828182845904523536;
            skip();
            if (pos < s.size() && s[pos] == '(') {
                pos++;
                std::vector<double> args;
                skip();
                if (pos < s.size() && s[pos] != ')') {
                    args.push_back(parseExpr());
                    for (;;) { skip(); if (pos < s.size() && s[pos] == ',') { pos++; args.push_back(parseExpr()); } else break; }
                }
                skip();
                if (pos < s.size() && s[pos] == ')') pos++; else ok = false;
                double a = args.empty() ? 0.0 : args[0];
                double b = args.size() >= 2 ? args[1] : 0.0;
                if (fn == "floor") return std::floor(a);
                if (fn == "ceil") return std::ceil(a);
                if (fn == "round") return std::round(a);
                if (fn == "trunc") return std::trunc(a);
                if (fn == "abs") return std::fabs(a);
                if (fn == "sqrt") return std::sqrt(a);
                if (fn == "exp") return std::exp(a);
                if (fn == "ln" || fn == "log") return std::log(a);
                if (fn == "log10") return std::log10(a);
                if (fn == "log2") return std::log2(a);
                if (fn == "sin") return std::sin(a);
                if (fn == "cos") return std::cos(a);
                if (fn == "tan") return std::tan(a);
                if (fn == "asin") return std::asin(a);
                if (fn == "acos") return std::acos(a);
                if (fn == "atan") return std::atan(a);
                if (fn == "atan2" && args.size() >= 2) return std::atan2(a, b);
                if (fn == "sinh") return std::sinh(a);
                if (fn == "cosh") return std::cosh(a);
                if (fn == "tanh") return std::tanh(a);
                if (fn == "fac") return factorial(a);
                if (fn == "pow" && args.size() >= 2) return std::pow(a, b);
                if (fn == "ncr" && args.size() >= 2) {
                    if (b < 0 || b > a) return 0.0;
                    return std::round(factorial(a) / (factorial(b) * factorial(a - b)));
                }
                if (fn == "npr" && args.size() >= 2) {
                    if (b < 0 || b > a) return 0.0;
                    return std::round(factorial(a) / factorial(a - b));
                }
                if (fn == "bitand" && args.size() >= 2) {
                    long long r = (long long)args[0];
                    for (size_t k = 1; k < args.size(); k++) r &= (long long)args[k];
                    return (double)r;
                }
                if (fn == "bitor" && args.size() >= 2) {
                    long long r = (long long)args[0];
                    for (size_t k = 1; k < args.size(); k++) r |= (long long)args[k];
                    return (double)r;
                }
                if (fn == "bitxor" && args.size() >= 2) {
                    long long r = (long long)args[0];
                    for (size_t k = 1; k < args.size(); k++) r ^= (long long)args[k];
                    return (double)r;
                }
                if (fn == "min" && !args.empty()) {
                    double m = args[0];
                    for (size_t k = 1; k < args.size(); k++) if (args[k] < m) m = args[k];
                    return m;
                }
                if (fn == "max" && !args.empty()) {
                    double m = args[0];
                    for (size_t k = 1; k < args.size(); k++) if (args[k] > m) m = args[k];
                    return m;
                }
            }
            ok = false;
            return 0.0;
        }
        // Hexadecimal literal 0x... / 0X...
        if (pos + 2 < s.size() && s[pos] == '0' && (s[pos + 1] == 'x' || s[pos + 1] == 'X')) {
            char* end = nullptr;
            unsigned long long hv = std::strtoull(s.c_str() + pos, &end, 16);
            if (end > s.c_str() + pos + 2) {
                pos = (size_t)(end - s.c_str());
                return (double)hv;
            }
        }
        char* end = nullptr;
        double v = std::strtod(s.c_str() + pos, &end);
        if (end == s.c_str() + pos) { ok = false; return 0.0; }
        pos = (size_t)(end - s.c_str());
        return v;
    }
};

// Parse Fish list index spec like `arr[2]`, `arr[-1]`, `arr[1..3]` -> base name + indices.
bool splitFishIndexedName(const std::string& raw, std::string& baseOut, std::string& idxOut) {
    size_t lb = raw.find('[');
    if (lb == std::string::npos || raw.back() != ']' || lb == 0) return false;
    baseOut = raw.substr(0, lb);
    idxOut = raw.substr(lb + 1, raw.size() - lb - 2);
    return true;
}

std::vector<long long> resolveFishIndices(const std::string& spec, long long len) {
    std::vector<long long> out;
    auto res = [&](long long idx) -> long long {
        if (idx > 0) return idx - 1;
        if (idx < 0) return len + idx;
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
            std::string loS = tok.substr(0, dots), hiS = tok.substr(dots + 2);
            long long lo = loS.empty() ? 0 : res(std::strtoll(loS.c_str(), nullptr, 10));
            long long hi = hiS.empty() ? (len - 1) : res(std::strtoll(hiS.c_str(), nullptr, 10));
            if (len <= 0) continue;
            lo = std::clamp(lo, 0LL, len - 1);
            hi = std::clamp(hi, 0LL, len - 1);
            if (lo <= hi) for (long long k = lo; k <= hi; k++) out.push_back(k);
            else for (long long k = lo; k >= hi; k--) out.push_back(k);
        } else {
            long long idx = res(std::strtoll(tok.c_str(), nullptr, 10));
            out.push_back(idx);
        }
    }
    return out;
}

std::vector<std::string> getVarList(const std::string& name, const ShellState& state, bool* existsOut = nullptr) {
    if (auto ait = state.arrays.find(name); ait != state.arrays.end()) {
        if (existsOut) *existsOut = true;
        return ait->second.values();
    }
    if (state.emptyLists.count(name) && !state.vars.count(name)) {
        if (existsOut) *existsOut = true;
        return {};
    }
    if (auto vit = state.vars.find(name); vit != state.vars.end()) {
        if (existsOut) *existsOut = true;
        return {vit->second};
    }
    if (const char* ev = getenv(name.c_str())) {
        if (existsOut) *existsOut = true;
        return {ev};
    }
    if (existsOut) *existsOut = false;
    return {};
}

void writeVarList(const std::string& name, const std::vector<std::string>& vals,
                  bool doExport, bool doUnexport, bool scopeUniv, ShellState& state) {
    static constexpr char UVAR_LIST_SEP = '\x1e';
    state.unsetLocalVars.erase(name);
    if (vals.empty()) {
        state.arrays.erase(name);
        state.vars.erase(name);
        state.emptyLists.insert(name);
        if (doExport) { state.exportedVars.insert(name); ::setenv(name.c_str(), "", 1); }
        else if (doUnexport) { state.exportedVars.erase(name); ::unsetenv(name.c_str()); }
        else if (state.exportedVars.count(name)) ::setenv(name.c_str(), "", 1);
        if (scopeUniv) uvar::set(name, "");
        return;
    }
    state.emptyLists.erase(name);
    std::string sep = (name == "PATH" || name == "CDPATH" || name == "MANPATH") ? ":" : " ";
    std::string joined;
    for (size_t k = 0; k < vals.size(); k++) { if (k) joined += sep; joined += vals[k]; }
    if (vals.size() > 1) {
        state.arrays[name] = vals;
        state.vars[name] = joined;
    } else {
        state.arrays.erase(name);
        state.vars[name] = vals[0];
    }
    if (doExport || state.exportedVars.count(name)) {
        state.exportedVars.insert(name);
        ::setenv(name.c_str(), joined.c_str(), 1);
    } else if (doUnexport) {
        state.exportedVars.erase(name);
        ::unsetenv(name.c_str());
    }
    syncTiedScalarToArray(name, state);
    if (scopeUniv) {
        std::string enc;
        for (size_t k = 0; k < vals.size(); k++) { if (k) enc += UVAR_LIST_SEP; enc += vals[k]; }
        uvar::set(name, enc);
    }
}

std::mt19937_64& fishRng() {
    static std::mt19937_64 rng([]() {
        std::random_device rd;
        return ((uint64_t)rd() << 32) ^ (uint64_t)rd() ^ (uint64_t)::getpid();
    }());
    return rng;
}

std::string normalizePathStr(const std::string& p) {
    if (p.empty()) return ".";
    bool abs = (p[0] == '/');
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < p.size()) {
        while (i < p.size() && p[i] == '/') i++;
        size_t s = i;
        while (i < p.size() && p[i] != '/') i++;
        if (i == s) break;
        std::string seg = p.substr(s, i - s);
        if (seg == ".") continue;
        if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") parts.pop_back();
            else if (!abs) parts.push_back("..");
        } else {
            parts.push_back(std::move(seg));
        }
    }
    std::string out = abs ? "/" : "";
    for (size_t k = 0; k < parts.size(); k++) {
        if (k) out += "/";
        out += parts[k];
    }
    return out.empty() ? (abs ? "/" : ".") : out;
}

std::string pathBasename(const std::string& p) {
    if (p.empty()) return "";
    size_t end = p.size();
    while (end > 1 && p[end - 1] == '/') end--;
    if (end == 1 && p[0] == '/') return "/";
    size_t sl = p.rfind('/', end - 1);
    return (sl == std::string::npos) ? p.substr(0, end) : p.substr(sl + 1, end - sl - 1);
}

std::string pathDirname(const std::string& p) {
    if (p.empty()) return ".";
    size_t end = p.size();
    while (end > 1 && p[end - 1] == '/') end--;
    if (end == 1 && p[0] == '/') return "/";
    size_t sl = p.rfind('/', end - 1);
    if (sl == std::string::npos) return ".";
    if (sl == 0) return "/";
    while (sl > 1 && p[sl - 1] == '/') sl--;
    return p.substr(0, sl);
}

std::string pathExtension(const std::string& p) {
    std::string base = pathBasename(p);
    if (base.empty() || base == "." || base == "..") return "";
    size_t dot = base.rfind('.');
    if (dot == std::string::npos || dot == 0) return "";
    return base.substr(dot);
}

} // namespace

bool looksLikeFishSyntax(const std::string& src) {
    auto stmts = splitFishStatements(src);
    if (stmts.empty()) return false;
    bool hasEnd = false;
    bool hasFishOpener = false;
    bool hasPosixCloser = false;
    for (const auto& st : stmts) {
        auto w = fishSplitWords(st);
        if (w.empty()) continue;
        const std::string& w0 = w[0];
        if (w0 == "fi" || w0 == "done" || w0 == "esac" || w0 == "then" || w0 == "do") hasPosixCloser = true;
        if (w0 == "end") hasEnd = true;
        if (w0 == "switch" || w0 == "begin") hasFishOpener = true;
        if (w0 == "function" && w.size() >= 2 && st.find('{') == std::string::npos) hasFishOpener = true;
        if ((w0 == "if" || w0 == "while" || w0 == "for") &&
            std::find(w.begin(), w.end(), "then") == w.end() &&
            std::find(w.begin(), w.end(), "do") == w.end()) {
            // Only counts as Fish if paired with `end`
            hasFishOpener = true;
        }
        if ((w0 == "and" || w0 == "or") && w.size() >= 2) return true;
        if (w0 == "not" && w.size() >= 2) return true;
        // Unambiguous Fish `set` flags (`set -g`, `set -gx`, `set -l`, `set -U`, `set -q`, `set --export`)
        if (w0 == "set" && w.size() >= 2 && w[1].size() >= 2 && w[1][0] == '-') {
            const std::string& fl = w[1];
            if (fl == "--global" || fl == "--local" || fl == "--universal" || fl == "--export" || fl == "--query" || fl == "--erase")
                return true;
            if (fl[1] != '-') {
                for (size_t k = 1; k < fl.size(); k++) {
                    if (fl[k] == 'g' || fl[k] == 'l' || fl[k] == 'U' || fl[k] == 'q' || fl[k] == 'S')
                        return true;
                }
            }
        }
    }
    if (hasPosixCloser) return false;
    return hasFishOpener && hasEnd;
}

int tryFishSet(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::fishEnabled()) return -1;
    // Bare `set` in Fish mode lists variables in Fish format
    if (argv.size() == 1) {
        if (!state.fishMode) return -1;
        std::vector<std::string> keys;
        for (const auto& kv : state.vars) keys.push_back(kv.first);
        for (const auto& kv : state.arrays) if (!state.vars.count(kv.first)) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) {
            auto vals = getVarList(k, state);
            std::cout << k;
            for (const auto& v : vals) std::cout << " " << v;
            std::cout << "\n";
        }
        return state.lastStatus;
    }

    bool hasFishFlag = false;
    bool scopeLocal = false, scopeGlobal = false, scopeUniv = false, scopeFunc = false;
    bool doExport = false, doUnexport = false;
    bool doErase = false, doQuery = false, doAppend = false, doPrepend = false, doShow = false, doNames = false;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "-o" || f == "+o") return -1; // POSIX set -o
        if (f == "--global") { hasFishFlag = true; scopeGlobal = true; }
        else if (f == "--local") { hasFishFlag = true; scopeLocal = true; }
        else if (f == "--function") { hasFishFlag = true; scopeFunc = true; scopeLocal = true; }
        else if (f == "--universal") { hasFishFlag = true; scopeUniv = true; }
        else if (f == "--export") { hasFishFlag = true; doExport = true; }
        else if (f == "--unexport") { hasFishFlag = true; doUnexport = true; }
        else if (f == "--erase") { hasFishFlag = true; doErase = true; }
        else if (f == "--query") { hasFishFlag = true; doQuery = true; }
        else if (f == "--append") { hasFishFlag = true; doAppend = true; }
        else if (f == "--prepend") { hasFishFlag = true; doPrepend = true; }
        else if (f == "--show") { hasFishFlag = true; doShow = true; }
        else if (f == "--names") { hasFishFlag = true; doNames = true; }
        else if (f[1] != '-') {
            for (size_t k = 1; k < f.size(); k++) {
                char c = f[k];
                if (c == 'g') { hasFishFlag = true; scopeGlobal = true; }
                else if (c == 'l') { hasFishFlag = true; scopeLocal = true; }
                else if (c == 'f') { scopeFunc = true; scopeLocal = true; }
                else if (c == 'U') { hasFishFlag = true; scopeUniv = true; }
                else if (c == 'x') { doExport = true; }
                else if (c == 'u') { doUnexport = true; }
                else if (c == 'e') { doErase = true; }
                else if (c == 'q') { hasFishFlag = true; doQuery = true; }
                else if (c == 'a') { doAppend = true; }
                else if (c == 'p') { doPrepend = true; }
                else if (c == 'S') { hasFishFlag = true; doShow = true; }
                else if (c == 'n') { hasFishFlag = true; doNames = true; }
                else return -1;
            }
        } else {
            return -1;
        }
        i++;
    }
    (void)scopeGlobal;
    (void)scopeFunc;

    // In Fish mode, bare `set VAR [val...]` (first arg is a valid identifier or `arr[idx]`)
    // is ALWAYS Fish `set` (unless `set -- ...` which sets positional params in POSIX).
    if (!hasFishFlag) {
        if ((doErase || doExport || doUnexport || scopeLocal || doAppend || doPrepend) &&
            i < argv.size() && argv[i] != "--") {
            hasFishFlag = true;
        } else if (state.fishMode && i == 1 && argv[1] != "--" && argv[1][0] != '+' && argv[1][0] != '-') {
            const std::string& first = argv[1];
            if (!first.empty() && (std::isalpha((unsigned char)first[0]) || first[0] == '_')) {
                hasFishFlag = true;
            } else {
                return -1;
            }
        } else {
            return -1;
        }
    }
    if (i < argv.size() && argv[i] == "--") i++;

    if (doNames) {
        std::vector<std::string> names;
        for (const auto& kv : state.vars) {
            if (doExport && !state.exportedVars.count(kv.first) && !getenv(kv.first.c_str())) continue;
            names.push_back(kv.first);
        }
        for (const auto& n : state.emptyLists) {
            if (!state.vars.count(n) && !doExport) names.push_back(n);
        }
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        for (const auto& n : names) std::cout << n << "\n";
        return state.lastStatus;
    }

    if (doQuery) {
        if (i >= argv.size()) return 1;
        int missing = 0;
        for (; i < argv.size(); i++) {
            const std::string& n = argv[i];
            std::string base, idxSpec;
            if (splitFishIndexedName(n, base, idxSpec)) {
                bool exists = false;
                auto list = getVarList(base, state, &exists);
                if (!exists) { missing++; continue; }
                auto idxs = resolveFishIndices(idxSpec, (long long)list.size());
                if (idxs.empty()) { missing++; continue; }
                for (long long idx : idxs) {
                    if (idx < 0 || idx >= (long long)list.size()) { missing++; break; }
                }
            } else {
                bool exists = state.vars.count(n) || state.arrays.count(n) ||
                              state.assocArrays.count(n) || state.emptyLists.count(n) ||
                              getenv(n.c_str()) != nullptr;
                if (!exists) missing++;
            }
        }
        return missing;
    }

    if (doErase) {
        int rc = state.lastStatus;
        for (; i < argv.size(); i++) {
            std::string base, idxSpec;
            if (splitFishIndexedName(argv[i], base, idxSpec)) {
                if (state.readonlyVars.count(base)) {
                    std::cerr << "set: " << base << ": readonly variable\n";
                    rc = 1;
                    continue;
                }
                bool exists = false;
                auto list = getVarList(base, state, &exists);
                if (!exists) continue;
                auto idxs = resolveFishIndices(idxSpec, (long long)list.size());
                std::sort(idxs.begin(), idxs.end(), std::greater<long long>());
                idxs.erase(std::unique(idxs.begin(), idxs.end()), idxs.end());
                for (long long idx : idxs) {
                    if (idx >= 0 && idx < (long long)list.size()) list.erase(list.begin() + idx);
                }
                writeVarList(base, list, false, false, scopeUniv, state);
                arkhooks::notifyVarChange(base, state);
                continue;
            }
            if (state.readonlyVars.count(argv[i])) {
                std::cerr << "set: " << argv[i] << ": readonly variable\n";
                rc = 1;
                continue;
            }
            state.vars.erase(argv[i]);
            state.arrays.erase(argv[i]);
            state.assocArrays.erase(argv[i]);
            state.emptyLists.erase(argv[i]);
            state.exportedVars.erase(argv[i]);
            ::unsetenv(argv[i].c_str());
            if (scopeUniv) uvar::unset(argv[i]);
            arkhooks::notifyVarChange(argv[i], state);
        }
        return rc;
    }

    if (doShow) {
        if (i >= argv.size()) {
            for (const auto& kv : state.vars) {
                std::cout << "$" << kv.first << ": set with value '" << kv.second << "'\n";
            }
            return 0;
        }
        bool anyFound = false;
        for (; i < argv.size(); i++) {
            bool exists = false;
            auto list = getVarList(argv[i], state, &exists);
            if (!exists) continue;
            anyFound = true;
            bool exp = state.exportedVars.count(argv[i]) || getenv(argv[i].c_str()) != nullptr;
            std::cout << "$" << argv[i] << ": set in " << (scopeLocal ? "local" : "global")
                      << " scope, " << (exp ? "exported" : "unexported")
                      << ", with " << list.size() << " element" << (list.size() == 1 ? "" : "s") << "\n";
            for (size_t k = 0; k < list.size(); k++) {
                std::cout << "$" << argv[i] << "[" << (k + 1) << "]: |" << list[k] << "|\n";
            }
        }
        return anyFound ? 0 : 1;
    }

    if (i >= argv.size()) return state.lastStatus;

    std::string rawTarget = argv[i++];
    std::string baseName, idxSpec;
    bool hasIdx = splitFishIndexedName(rawTarget, baseName, idxSpec);
    std::string name = hasIdx ? baseName : rawTarget;

    if (state.readonlyVars.count(name)) {
        std::cerr << "set: " << name << ": readonly variable\n";
        return 1;
    }
    std::vector<std::string> vals(argv.begin() + i, argv.end());

    if (scopeLocal && !state.localScopes.empty()) {
        auto& scope = state.localScopes.back();
        if (scope.find(name) == scope.end()) {
            ShellState::SavedVar sv;
            if (auto it = state.vars.find(name); it != state.vars.end()) { sv.existed = true; sv.value = it->second; }
            if (const char* ev = getenv(name.c_str())) { sv.hadEnv = true; sv.envValue = ev; }
            if (auto it = state.arrays.find(name); it != state.arrays.end()) { sv.hadArray = true; sv.arrayVal = it->second; }
            sv.wasExported = state.exportedVars.count(name) > 0;
            sv.wasEmptyList = state.emptyLists.count(name) > 0;
            scope[name] = std::move(sv);
        }
    }

    if (hasIdx) {
        auto list = getVarList(name, state);
        auto idxs = resolveFishIndices(idxSpec, (long long)list.size());
        if (idxs.size() != vals.size() && !(idxs.size() == 1 && vals.size() == 1)) {
            if (idxs.size() != vals.size()) {
                std::cerr << "set: The number of values (" << vals.size()
                          << ") does not match the number of indices (" << idxs.size() << ")\n";
                return 1;
            }
        }
        for (size_t k = 0; k < idxs.size(); k++) {
            long long idx = idxs[k];
            if (idx < 0) continue;
            if ((size_t)idx >= list.size()) list.resize((size_t)idx + 1, "");
            list[(size_t)idx] = vals[k];
        }
        writeVarList(name, list, doExport, doUnexport, scopeUniv, state);
        arkhooks::notifyVarChange(name, state);
        return state.lastStatus;
    }

    if (doAppend || doPrepend) {
        auto vec = getVarList(name, state);
        if (doAppend) vec.insert(vec.end(), vals.begin(), vals.end());
        else vec.insert(vec.begin(), vals.begin(), vals.end());
        writeVarList(name, vec, doExport, doUnexport, scopeUniv, state);
        arkhooks::notifyVarChange(name, state);
        return state.lastStatus;
    }

    writeVarList(name, vals, doExport, doUnexport, scopeUniv, state);
    arkhooks::notifyVarChange(name, state);
    return state.lastStatus;
}

std::string transpileFishToArk(const std::string& fishSrc) {
    auto stmts = splitFishStatements(fishSrc);
    struct Block {
        enum Kind { If, For, While, Switch, Begin, Function } kind;
        bool switchHasCase = false;
        std::string fnName;
        std::string fnDesc;
        std::string fnWraps;
        std::vector<std::string> onEvents;
        std::vector<std::string> onVars;
        std::vector<std::string> onSignals;
    };
    std::vector<Block> stack;
    std::ostringstream out;

    auto nextIsChain = [&](size_t curIdx) -> bool {
        if (curIdx + 1 >= stmts.size()) return false;
        auto nw = fishSplitWords(stmts[curIdx + 1]);
        return !nw.empty() && (nw[0] == "and" || nw[0] == "or");
    };
    auto rewriteCondPart = [&](const std::string& raw) -> std::string {
        std::string r = rewriteFishExprs(trimLeft(raw));
        if (r.rfind("not ", 0) == 0) r = "! " + r.substr(4);
        return r;
    };

    for (size_t idx = 0; idx < stmts.size(); idx++) {
        std::string line = stmts[idx];
        auto words = fishSplitWords(line);
        if (words.empty()) continue;

        // Peel optional leading `and` / `or` / `not` prefixes so `and begin ... end`,
        // `or if ... end`, `not begin ... end` work seamlessly!
        std::string chainPrefix;
        while (!words.empty() && (words[0] == "and" || words[0] == "or" || words[0] == "not")) {
            std::string kw = words[0];
            if (kw == "and") chainPrefix += "&& ";
            else if (kw == "or") chainPrefix += "|| ";
            else chainPrefix += "! ";
            line = trimLeft(line.substr(kw.size()));
            words = fishSplitWords(line);
        }
        if (words.empty()) {
            if (!chainPrefix.empty()) out << chainPrefix << "true\n";
            continue;
        }
        const std::string& w0 = words[0];

        if (w0 == "if") {
            std::string cond = rewriteCondPart(line.substr(2));
            while (nextIsChain(idx)) {
                idx++;
                auto cw = fishSplitWords(stmts[idx]);
                cond += (cw[0] == "and" ? " && " : " || ") + rewriteCondPart(stmts[idx].substr(cw[0].size()));
            }
            out << chainPrefix << "if " << cond << "; then\n";
            stack.push_back({Block::If, false, "", "", "", {}, {}, {}});
            continue;
        }
        if (w0 == "else") {
            if (words.size() >= 2 && words[1] == "if") {
                size_t p = line.find("if");
                std::string cond = rewriteCondPart(line.substr(p + 2));
                while (nextIsChain(idx)) {
                    idx++;
                    auto cw = fishSplitWords(stmts[idx]);
                    cond += (cw[0] == "and" ? " && " : " || ") + rewriteCondPart(stmts[idx].substr(cw[0].size()));
                }
                out << "elif " << cond << "; then\n";
            } else {
                out << "else\n";
            }
            continue;
        }
        if (w0 == "for") {
            out << chainPrefix << rewriteFishExprs(line) << "; do\n";
            stack.push_back({Block::For, false, "", "", "", {}, {}, {}});
            continue;
        }
        if (w0 == "while") {
            std::string cond = rewriteCondPart(line.substr(5));
            while (nextIsChain(idx)) {
                idx++;
                auto cw = fishSplitWords(stmts[idx]);
                cond += (cw[0] == "and" ? " && " : " || ") + rewriteCondPart(stmts[idx].substr(cw[0].size()));
            }
            out << chainPrefix << "while " << cond << "; do\n";
            stack.push_back({Block::While, false, "", "", "", {}, {}, {}});
            continue;
        }
        if (w0 == "switch") {
            std::string expr = rewriteFishExprs(trimLeft(line.substr(6)));
            out << chainPrefix << "case " << expr << " in\n";
            stack.push_back({Block::Switch, false, "", "", "", {}, {}, {}});
            continue;
        }
        if (w0 == "case" && !stack.empty() && stack.back().kind == Block::Switch) {
            if (stack.back().switchHasCase) out << ";;\n";
            stack.back().switchHasCase = true;
            auto rawItems = fishSplitRawWords(trimLeft(line.substr(4)));
            std::string pat;
            for (size_t k = 0; k < rawItems.size(); k++) {
                if (k > 0) pat += "|";
                std::string item = rewriteFishExprs(rawItems[k]);
                if (item.empty()) pat += "''";
                else pat += item;
            }
            if (pat.empty()) pat = "*";
            out << pat << ")\n";
            continue;
        }
        if (w0 == "begin") {
            out << chainPrefix << "{\n";
            stack.push_back({Block::Begin, false, "", "", "", {}, {}, {}});
            continue;
        }
        if (w0 == "function" && words.size() >= 2) {
            std::string fnName, fnDesc, fnWraps;
            std::vector<std::string> onEv, onVar, onSig, argNames, inheritVars;
            bool collectingArgs = false;
            for (size_t k = 1; k < words.size(); k++) {
                const std::string& w = words[k];
                if (w == "-e" || w == "--on-event") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) onEv.push_back(words[++k]);
                } else if (w.rfind("--on-event=", 0) == 0) {
                    collectingArgs = false;
                    onEv.push_back(w.substr(11));
                } else if (w == "-v" || w == "--on-variable") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) onVar.push_back(words[++k]);
                } else if (w.rfind("--on-variable=", 0) == 0) {
                    collectingArgs = false;
                    onVar.push_back(w.substr(14));
                } else if (w == "-s" || w == "--on-signal") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) onSig.push_back(words[++k]);
                } else if (w.rfind("--on-signal=", 0) == 0) {
                    collectingArgs = false;
                    onSig.push_back(w.substr(12));
                } else if (w == "-j" || w == "--on-job-exit" || w == "-p" || w == "--on-process-exit") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) onEv.push_back("process_exit:" + words[++k]);
                } else if (w == "-d" || w == "--description") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) fnDesc = words[++k];
                } else if (w.rfind("--description=", 0) == 0) {
                    collectingArgs = false;
                    fnDesc = w.substr(14);
                } else if (w == "-w" || w == "--wraps") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) fnWraps = words[++k];
                } else if (w.rfind("--wraps=", 0) == 0) {
                    collectingArgs = false;
                    fnWraps = w.substr(8);
                } else if (w == "-V" || w == "--inherit-variable") {
                    collectingArgs = false;
                    if (k + 1 < words.size()) inheritVars.push_back(words[++k]);
                } else if (w.rfind("--inherit-variable=", 0) == 0) {
                    collectingArgs = false;
                    inheritVars.push_back(w.substr(19));
                } else if (w == "-a" || w == "--argument-names") {
                    collectingArgs = true;
                } else if (w == "-S" || w == "--no-scope-shadowing") {
                    collectingArgs = false;
                } else if (w.rfind("--", 0) == 0 || (w.size() >= 2 && w[0] == '-')) {
                    collectingArgs = false;
                } else if (collectingArgs) {
                    argNames.push_back(w);
                } else if (fnName.empty()) {
                    fnName = w;
                }
            }
            if (fnName.empty()) fnName = words[1];
            // Capture `--inherit-variable VAR` into snapshot globals right at define time
            for (const auto& iv : inheritVars) {
                out << "set -g __ark_fish_inh_" << fnName << "_" << iv << " $" << iv << "\n";
            }
            out << chainPrefix << fnName << "() {\n";
            for (const auto& iv : inheritVars) {
                out << "set -l " << iv << " $__ark_fish_inh_" << fnName << "_" << iv << "\n";
            }
            for (size_t a = 0; a < argNames.size(); a++) {
                out << "local " << argNames[a] << "=\"$" << (a + 1) << "\"\n";
            }
            stack.push_back({Block::Function, false, fnName, fnDesc, fnWraps, onEv, onVar, onSig});
            continue;
        }
        if (w0 == "end") {
            if (stack.empty()) continue;
            Block b = stack.back();
            stack.pop_back();
            std::string suffix = (line.size() > 3) ? (" " + rewriteFishExprs(trimLeft(line.substr(3)))) : "";
            std::string trail = nextIsChain(idx) ? " " : "\n";
            switch (b.kind) {
                case Block::If: out << "fi" << suffix << trail; break;
                case Block::For:
                case Block::While: out << "done" << suffix << trail; break;
                case Block::Switch:
                    if (b.switchHasCase) out << ";;\n";
                    out << "esac" << suffix << trail;
                    break;
                case Block::Begin: out << "}" << suffix << trail; break;
                case Block::Function:
                    out << "}" << suffix << "\n";
                    if (!b.fnDesc.empty())
                        out << "functions -d " << shellSingleQuote(b.fnDesc) << " " << shellSingleQuote(b.fnName) << "\n";
                    if (!b.fnWraps.empty())
                        out << "complete -c " << shellSingleQuote(b.fnName) << " -w " << shellSingleQuote(b.fnWraps) << "\n";
                    for (const auto& ev : b.onEvents)
                        out << "ark-hook add " << shellSingleQuote(ev) << " " << shellSingleQuote(b.fnName) << "\n";
                    for (const auto& vr : b.onVars)
                        out << "ark-hook add " << shellSingleQuote("var_change:" + vr) << " " << shellSingleQuote(b.fnName) << "\n";
                    for (const auto& sg : b.onSignals)
                        out << "trap " << shellSingleQuote(b.fnName) << " " << shellSingleQuote(sg) << "\n";
                    break;
            }
            continue;
        }

        std::string converted = rewriteFishExprs(line);
        out << chainPrefix << converted << (nextIsChain(idx) ? " " : "\n");
    }

    return out.str();
}

int execFishSource(const std::string& fishSrc, const std::string& filename, ShellState& state) {
    if (!arkcompat::fishEnabled()) {
        std::cerr << "ark: fish syntax disabled (set ARK_SYNTAX_FISH=auto to run " << filename << ")\n";
        return 1;
    }
    struct FishModeGuard {
        ShellState& st;
        bool prevFish;
        std::string prevScript;
        ~FishModeGuard() {
            st.fishMode = prevFish;
            st.scriptName = std::move(prevScript);
        }
    } guard{state, state.fishMode, state.scriptName};

    state.fishMode = true;
    if (!filename.empty()) state.scriptName = filename;
    std::string arkCode = transpileFishToArk(fishSrc);
    return execSourceInState(arkCode, state, /*retainAst=*/true);
}

// ── Fish `string` builtin (full 3.x/4.x subcommand & flag parity) ────────────
int b_string(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) { std::cerr << "string: subcommand required\n"; return 2; }
    const std::string& sub = argv[1];

    auto getInputs = [&](size_t firstIdx) -> std::vector<std::string> {
        if (firstIdx < argv.size()) return std::vector<std::string>(argv.begin() + firstIdx, argv.end());
        return splitLinesStr(readStdinAll());
    };

    if (sub == "length") {
        bool quiet = false, visible = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "--quiet") quiet = true;
            else if (f == "--visible") visible = true;
            else if (f[1] != '-') {
                for (size_t k = 1; k < f.size(); k++) {
                    if (f[k] == 'q') quiet = true;
                    else if (f[k] == 'V') visible = true;
                }
            }
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        auto in = getInputs(i);
        bool anyNonEmpty = false;
        for (const auto& s : in) {
            std::string target = visible ? stripAnsiCodes(s) : s;
            size_t len = utf8CharCount(target);
            if (len > 0) anyNonEmpty = true;
            if (!quiet) std::cout << len << "\n";
        }
        return anyNonEmpty ? 0 : 1;
    }

    if (sub == "lower" || sub == "upper") {
        bool quiet = false;
        size_t i = 2;
        while (i < argv.size() && (argv[i] == "-q" || argv[i] == "--quiet")) { quiet = true; i++; }
        if (i < argv.size() && argv[i] == "--") i++;
        auto in = getInputs(i);
        bool changed = false;
        for (std::string s : in) {
            std::string orig = s;
            for (char& c : s) c = (char)(sub == "lower" ? std::tolower((unsigned char)c) : std::toupper((unsigned char)c));
            if (s != orig) changed = true;
            if (!quiet) std::cout << s << "\n";
        }
        return changed ? 0 : 1;
    }

    if (sub == "trim") {
        bool left = false, right = false, quiet = false;
        std::string chars = " \t\r\n\v\f";
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "--left") left = true;
            else if (f == "--right") right = true;
            else if (f == "--quiet") quiet = true;
            else if (f == "--chars" && i + 1 < argv.size()) chars = argv[++i];
            else if (f.rfind("--chars=", 0) == 0) chars = f.substr(8);
            else if (f[1] != '-') {
                for (size_t k = 1; k < f.size(); k++) {
                    if (f[k] == 'l') left = true;
                    else if (f[k] == 'r') right = true;
                    else if (f[k] == 'q') quiet = true;
                    else if (f[k] == 'c') {
                        if (k + 1 < f.size()) { chars = f.substr(k + 1); break; }
                        else if (i + 1 < argv.size()) chars = argv[++i];
                    }
                }
            }
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        if (!left && !right) { left = right = true; }
        auto in = getInputs(i);
        bool changed = false;
        for (std::string s : in) {
            std::string orig = s;
            if (left) { size_t a = s.find_first_not_of(chars); s = (a == std::string::npos) ? "" : s.substr(a); }
            if (right) { size_t b = s.find_last_not_of(chars); s = (b == std::string::npos) ? "" : s.substr(0, b + 1); }
            if (s != orig) changed = true;
            if (!quiet) std::cout << s << "\n";
        }
        return changed ? 0 : 1;
    }

    if (sub == "join" || sub == "join0") {
        bool quiet = false, noEmpty = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "-q" || f == "--quiet") quiet = true;
            else if (f == "-n" || f == "--no-empty") noEmpty = true;
            else break;
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        std::string sep = (sub == "join0") ? std::string(1, '\0') : (i < argv.size() ? argv[i++] : "");
        auto raw = getInputs(i);
        std::vector<std::string> in;
        for (auto& x : raw) if (!noEmpty || !x.empty()) in.push_back(std::move(x));
        if (!quiet) {
            for (size_t k = 0; k < in.size(); k++) {
                if (k) std::cout.write(sep.data(), (std::streamsize)sep.size());
                std::cout.write(in[k].data(), (std::streamsize)in[k].size());
            }
            if (!in.empty()) {
                if (sub == "join0") std::cout.put('\0');
                else std::cout << "\n";
            }
        }
        return in.size() > 1 ? 0 : 1;
    }

    if (sub == "split" || sub == "split0") {
        size_t i = 2;
        bool right = false, noEmpty = false, quiet = false;
        int maxSplits = -1;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "--right") right = true;
            else if (f == "--no-empty") noEmpty = true;
            else if (f == "--quiet") quiet = true;
            else if (f == "--max" && i + 1 < argv.size()) maxSplits = std::atoi(argv[++i].c_str());
            else if (f.rfind("--max=", 0) == 0) maxSplits = std::atoi(f.substr(6).c_str());
            else if (f[1] != '-') {
                for (size_t k = 1; k < f.size(); k++) {
                    if (f[k] == 'r') right = true;
                    else if (f[k] == 'n') noEmpty = true;
                    else if (f[k] == 'q') quiet = true;
                    else if (f[k] == 'm') {
                        if (k + 1 < f.size()) { maxSplits = std::atoi(f.substr(k + 1).c_str()); break; }
                        else if (i + 1 < argv.size()) maxSplits = std::atoi(argv[++i].c_str());
                    }
                }
            }
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        if (sub == "split0") {
            std::string raw = (i < argv.size()) ? argv[i] : readStdinAll();
            for (size_t k = i + 1; k < argv.size(); k++) raw += argv[k];
            bool hadNul = raw.find('\0') != std::string::npos;
            auto parts = splitNulStr(raw);
            if (!quiet) {
                for (const auto& pt : parts) {
                    if (noEmpty && pt.empty()) continue;
                    std::cout << pt << "\n";
                }
            }
            return hadNul ? 0 : 1;
        }
        std::string sep = (i < argv.size()) ? argv[i++] : "";
        auto in = getInputs(i);
        bool didSplit = false;
        auto emitPart = [&](const std::string& part) {
            if (noEmpty && part.empty()) return;
            if (!quiet) std::cout << part << "\n";
        };
        for (const auto& s : in) {
            if (sep.empty()) {
                auto off = utf8CharOffsets(s);
                for (size_t k = 0; k + 1 < off.size(); k++)
                    emitPart(s.substr(off[k], off[k + 1] - off[k]));
                if (off.size() > 2) didSplit = true;
                continue;
            }
            if (right && maxSplits > 0) {
                std::vector<std::string> rev;
                std::string cur = s;
                int cnt = 0;
                while (cnt < maxSplits) {
                    size_t hit = cur.rfind(sep);
                    if (hit == std::string::npos) break;
                    rev.push_back(cur.substr(hit + sep.size()));
                    cur = cur.substr(0, hit);
                    cnt++; didSplit = true;
                }
                rev.push_back(cur);
                for (auto it = rev.rbegin(); it != rev.rend(); ++it) emitPart(*it);
                continue;
            }
            size_t p = 0; int cnt = 0;
            for (;;) {
                if (maxSplits >= 0 && cnt >= maxSplits) { emitPart(s.substr(p)); break; }
                size_t hit = s.find(sep, p);
                if (hit == std::string::npos) { emitPart(s.substr(p)); break; }
                emitPart(s.substr(p, hit - p));
                p = hit + sep.size();
                cnt++; didSplit = true;
            }
        }
        return didSplit ? 0 : 1;
    }

    if (sub == "sub") {
        long start = 1, len = -1, endIdx = 0;
        bool hasEnd = false, quiet = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if ((f == "-s" || f == "--start") && i + 1 < argv.size()) start = std::strtol(argv[++i].c_str(), nullptr, 10);
            else if (f.rfind("--start=", 0) == 0) start = std::strtol(f.substr(8).c_str(), nullptr, 10);
            else if ((f == "-l" || f == "--length") && i + 1 < argv.size()) len = std::strtol(argv[++i].c_str(), nullptr, 10);
            else if (f.rfind("--length=", 0) == 0) len = std::strtol(f.substr(9).c_str(), nullptr, 10);
            else if ((f == "-e" || f == "--end") && i + 1 < argv.size()) { endIdx = std::strtol(argv[++i].c_str(), nullptr, 10); hasEnd = true; }
            else if (f.rfind("--end=", 0) == 0) { endIdx = std::strtol(f.substr(6).c_str(), nullptr, 10); hasEnd = true; }
            else if (f == "-q" || f == "--quiet") quiet = true;
            else if (f.size() > 2 && f[1] == 's') start = std::strtol(f.substr(2).c_str(), nullptr, 10);
            else if (f.size() > 2 && f[1] == 'l') len = std::strtol(f.substr(2).c_str(), nullptr, 10);
            else if (f.size() > 2 && f[1] == 'e') { endIdx = std::strtol(f.substr(2).c_str(), nullptr, 10); hasEnd = true; }
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        auto in = getInputs(i);
        bool anyNonEmpty = false;
        for (const auto& s : in) {
            auto off = utf8CharOffsets(s);
            long n = (long)off.size() - 1;
            long idx = (start > 0) ? (start - 1) : (start < 0 ? n + start : 0);
            if (idx < 0) idx = 0;
            long stop = n;
            if (hasEnd) {
                stop = (endIdx > 0) ? endIdx : (endIdx < 0 ? n + endIdx : 0);
                stop = std::clamp(stop, 0L, n);
            } else if (len >= 0) {
                stop = std::min(n, idx + len);
            }
            std::string piece;
            if (idx < n && stop > idx) piece = s.substr(off[(size_t)idx], off[(size_t)stop] - off[(size_t)idx]);
            if (!piece.empty()) anyNonEmpty = true;
            if (!quiet) std::cout << piece << "\n";
        }
        return anyNonEmpty ? 0 : 1;
    }

    if (sub == "replace") {
        bool regexMode = false, all = false, icase = false, quiet = false, filterOnly = false;
        int maxMatches = -1;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "--regex") regexMode = true;
            else if (f == "--all") all = true;
            else if (f == "--ignore-case") icase = true;
            else if (f == "--quiet") quiet = true;
            else if (f == "--filter") filterOnly = true;
            else if (f == "--max-matches" && i + 1 < argv.size()) maxMatches = std::atoi(argv[++i].c_str());
            else if (f.rfind("--max-matches=", 0) == 0) maxMatches = std::atoi(f.substr(14).c_str());
            else if (f[1] != '-') {
                for (size_t k = 1; k < f.size(); k++) {
                    if (f[k] == 'r') regexMode = true;
                    else if (f[k] == 'a') all = true;
                    else if (f[k] == 'i') icase = true;
                    else if (f[k] == 'q') quiet = true;
                    else if (f[k] == 'f') filterOnly = true;
                    else if (f[k] == 'm') {
                        if (k + 1 < f.size()) { maxMatches = std::atoi(f.substr(k + 1).c_str()); break; }
                        else if (i + 1 < argv.size()) maxMatches = std::atoi(argv[++i].c_str());
                    }
                }
            }
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        if (i + 1 >= argv.size()) return 2;
        std::string pat = argv[i++], repl = argv[i++];
        auto in = getInputs(i);
        bool changed = false;
        int totalMatched = 0;
        for (const auto& s : in) {
            if (maxMatches >= 0 && totalMatched >= maxMatches) break;
            std::string res = s;
            if (regexMode) {
                try {
                    auto flags = std::regex::ECMAScript | (icase ? std::regex::icase : (std::regex::flag_type)0);
                    std::regex re(pat, flags);
                    auto mflags = all ? std::regex_constants::format_default : std::regex_constants::format_first_only;
                    res = std::regex_replace(s, re, repl, mflags);
                } catch (...) {}
            } else if (!pat.empty()) {
                res.clear();
                std::string hay = s, needle = pat;
                if (icase) {
                    for (char& c : hay) c = (char)std::tolower((unsigned char)c);
                    for (char& c : needle) c = (char)std::tolower((unsigned char)c);
                }
                size_t p = 0;
                for (;;) {
                    size_t hit = hay.find(needle, p);
                    if (hit == std::string::npos) { res += s.substr(p); break; }
                    res += s.substr(p, hit - p) + repl;
                    p = hit + pat.size();
                    if (!all) { res += s.substr(p); break; }
                }
            }
            bool didChange = (res != s);
            if (didChange) { changed = true; totalMatched++; }
            if (!quiet && (!filterOnly || didChange)) std::cout << res << "\n";
        }
        return changed ? 0 : 1;
    }

    if (sub == "match") {
        bool regexMode = false, quiet = false, invert = false, icase = false, all = false;
        bool groupsOnly = false, entire = false, showIndex = false;
        int maxMatches = -1;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "--regex") regexMode = true;
            else if (f == "--quiet") quiet = true;
            else if (f == "--invert") invert = true;
            else if (f == "--ignore-case") icase = true;
            else if (f == "--all") all = true;
            else if (f == "--groups-only") groupsOnly = true;
            else if (f == "--entire") entire = true;
            else if (f == "--index") showIndex = true;
            else if (f == "--max-matches" && i + 1 < argv.size()) maxMatches = std::atoi(argv[++i].c_str());
            else if (f.rfind("--max-matches=", 0) == 0) maxMatches = std::atoi(f.substr(14).c_str());
            else if (f[1] != '-') {
                for (size_t k = 1; k < f.size(); k++) {
                    if (f[k] == 'r') regexMode = true;
                    else if (f[k] == 'q') quiet = true;
                    else if (f[k] == 'v') invert = true;
                    else if (f[k] == 'i') icase = true;
                    else if (f[k] == 'a') all = true;
                    else if (f[k] == 'g') groupsOnly = true;
                    else if (f[k] == 'e') entire = true;
                    else if (f[k] == 'n') showIndex = true;
                    else if (f[k] == 'm') {
                        if (k + 1 < f.size()) { maxMatches = std::atoi(f.substr(k + 1).c_str()); break; }
                        else if (i + 1 < argv.size()) maxMatches = std::atoi(argv[++i].c_str());
                    }
                }
            }
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        if (i >= argv.size()) return 2;
        std::string rawPat = argv[i++];
        // Extract PCRE/Fish named capture groups `(?<name>...)` -> standard `(...)` + map groupIdx -> name
        std::vector<std::pair<size_t, std::string>> namedGroups;
        std::string stdPat = rawPat;
        if (regexMode && rawPat.find("(?<") != std::string::npos) {
            stdPat.clear();
            size_t gIdx = 0;
            for (size_t k = 0; k < rawPat.size(); k++) {
                if (rawPat[k] == '\\' && k + 1 < rawPat.size()) { stdPat += rawPat[k]; stdPat += rawPat[++k]; continue; }
                if (rawPat[k] == '(') {
                    if (k + 2 < rawPat.size() && rawPat[k + 1] == '?' && rawPat[k + 2] == '<') {
                        size_t gt = rawPat.find('>', k + 3);
                        if (gt != std::string::npos) {
                            gIdx++;
                            namedGroups.emplace_back(gIdx, rawPat.substr(k + 3, gt - (k + 3)));
                            stdPat += '(';
                            k = gt;
                            continue;
                        }
                    } else if (!(k + 1 < rawPat.size() && rawPat[k + 1] == '?')) {
                        gIdx++;
                    }
                }
                stdPat += rawPat[k];
            }
        }

        auto in = getInputs(i);
        bool matchedAny = false;
        int matchCnt = 0;
        std::unordered_map<std::string, std::vector<std::string>> capturedNamed;

        for (const auto& s : in) {
            if (maxMatches >= 0 && matchCnt >= maxMatches) break;
            if (regexMode) {
                try {
                    auto flags = std::regex::ECMAScript | (icase ? std::regex::icase : (std::regex::flag_type)0);
                    std::regex re(stdPat, flags);
                    std::smatch m;
                    bool hit = std::regex_search(s, m, re);
                    if (invert) {
                        if (!hit) { matchedAny = true; matchCnt++; if (!quiet) std::cout << s << "\n"; }
                    } else if (hit) {
                        matchedAny = true;
                        matchCnt++;
                        if (all) {
                            auto it = std::sregex_iterator(s.begin(), s.end(), re);
                            auto end = std::sregex_iterator();
                            for (; it != end; ++it) {
                                const auto& sm = *it;
                                for (const auto& [gi, gname] : namedGroups)
                                    if (gi < sm.size() && sm[gi].matched) capturedNamed[gname].push_back(sm[gi].str());
                                if (!quiet) {
                                    if (entire) { std::cout << s << "\n"; break; }
                                    size_t startG = groupsOnly ? 1 : 0;
                                    size_t endG = groupsOnly ? sm.size() : 1;
                                    for (size_t g = startG; g < endG; g++) {
                                        if (!sm[g].matched) continue;
                                        if (showIndex) std::cout << (sm.position(g) + 1) << " " << sm.length(g) << "\n";
                                        else std::cout << sm[g].str() << "\n";
                                    }
                                }
                            }
                        } else {
                            for (const auto& [gi, gname] : namedGroups)
                                if (gi < m.size() && m[gi].matched) capturedNamed[gname].push_back(m[gi].str());
                            if (!quiet) {
                                if (entire) {
                                    std::cout << s << "\n";
                                } else {
                                    size_t startG = groupsOnly ? 1 : 0;
                                    for (size_t g = startG; g < m.size(); g++) {
                                        if (!m[g].matched) continue;
                                        if (showIndex) std::cout << (m.position(g) + 1) << " " << m.length(g) << "\n";
                                        else std::cout << m[g].str() << "\n";
                                    }
                                }
                            }
                        }
                    }
                } catch (...) {}
            } else {
                std::string p2 = rawPat, s2 = s;
                if (icase) {
                    for (char& ch : p2) ch = (char)std::tolower((unsigned char)ch);
                    for (char& ch : s2) ch = (char)std::tolower((unsigned char)ch);
                }
                bool hit = zshGlobMatch(p2, s2);
                if (invert ? !hit : hit) {
                    matchedAny = true;
                    matchCnt++;
                    if (!quiet) {
                        if (showIndex) std::cout << "1 " << utf8CharCount(s) << "\n";
                        else std::cout << s << "\n";
                    }
                }
            }
        }
        // Populate named capture variables in shell state (Fish `string match -r '(?<key>\w+)=(?<val>.*)'`)
        for (const auto& [gname, gvals] : capturedNamed) {
            writeVarList(gname, gvals, false, false, false, state);
        }
        return matchedAny ? 0 : 1;
    }

    if (sub == "repeat") {
        long count = 1, maxLen = -1;
        bool noNewline = false, quiet = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if ((f == "-n" || f == "--count") && i + 1 < argv.size()) count = std::strtol(argv[++i].c_str(), nullptr, 10);
            else if (f.rfind("--count=", 0) == 0) count = std::strtol(f.substr(8).c_str(), nullptr, 10);
            else if ((f == "-m" || f == "--max") && i + 1 < argv.size()) maxLen = std::strtol(argv[++i].c_str(), nullptr, 10);
            else if (f.rfind("--max=", 0) == 0) maxLen = std::strtol(f.substr(6).c_str(), nullptr, 10);
            else if (f == "-N" || f == "--no-newline") noNewline = true;
            else if (f == "-q" || f == "--quiet") quiet = true;
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        auto in = getInputs(i);
        bool emitted = false;
        for (const auto& s : in) {
            if (s.empty() || count <= 0 || maxLen == 0) continue;
            std::string rep;
            if (maxLen > 0) {
                while ((long)utf8CharCount(rep) < maxLen && (count <= 0 || (long)rep.size() < (long)s.size() * count)) {
                    rep += s;
                    if (count > 0 && (long)rep.size() >= (long)s.size() * count) break;
                }
                auto off = utf8CharOffsets(rep);
                if ((long)off.size() - 1 > maxLen) rep = rep.substr(0, off[(size_t)maxLen]);
            } else {
                for (long k = 0; k < count; k++) rep += s;
            }
            if (!rep.empty()) emitted = true;
            if (!quiet) {
                std::cout << rep;
                if (!noNewline) std::cout << "\n";
            }
        }
        return emitted ? 0 : 1;
    }

    if (sub == "pad") {
        long width = 0;
        std::string padChar = " ";
        bool rightPad = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if ((f == "-w" || f == "--width") && i + 1 < argv.size()) width = std::strtol(argv[++i].c_str(), nullptr, 10);
            else if (f.rfind("--width=", 0) == 0) width = std::strtol(f.substr(8).c_str(), nullptr, 10);
            else if ((f == "-c" || f == "--char") && i + 1 < argv.size()) padChar = argv[++i];
            else if (f.rfind("--char=", 0) == 0) padChar = f.substr(7);
            else if (f == "-r" || f == "--right") rightPad = true;
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        if (padChar.empty()) padChar = " ";
        auto in = getInputs(i);
        if (width <= 0) {
            for (const auto& s : in) width = std::max(width, (long)utf8CharCount(stripAnsiCodes(s)));
        }
        for (const auto& s : in) {
            long cur = (long)utf8CharCount(stripAnsiCodes(s));
            long need = std::max(0L, width - cur);
            std::string pad;
            for (long k = 0; k < need; k++) pad += padChar;
            if (rightPad) std::cout << s << pad << "\n";
            else std::cout << pad << s << "\n";
        }
        return 0;
    }

    if (sub == "shorten") {
        long maxW = 0;
        std::string ellip = "…";
        bool left = false, noNewline = false, quiet = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if ((f == "-m" || f == "--max") && i + 1 < argv.size()) maxW = std::strtol(argv[++i].c_str(), nullptr, 10);
            else if (f.rfind("--max=", 0) == 0) maxW = std::strtol(f.substr(6).c_str(), nullptr, 10);
            else if ((f == "-c" || f == "--char") && i + 1 < argv.size()) ellip = argv[++i];
            else if (f.rfind("--char=", 0) == 0) ellip = f.substr(7);
            else if (f == "-l" || f == "--left") left = true;
            else if (f == "-N" || f == "--no-newline") noNewline = true;
            else if (f == "-q" || f == "--quiet") quiet = true;
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        auto in = getInputs(i);
        bool shortened = false;
        long eLen = (long)utf8CharCount(ellip);
        for (const auto& s : in) {
            auto off = utf8CharOffsets(s);
            long n = (long)off.size() - 1;
            std::string out = s;
            if (maxW > 0 && n > maxW) {
                shortened = true;
                long keep = std::max(0L, maxW - eLen);
                if (left) out = ellip + s.substr(off[(size_t)(n - keep)]);
                else out = s.substr(0, off[(size_t)keep]) + ellip;
            }
            if (!quiet) {
                std::cout << out;
                if (!noNewline) std::cout << "\n";
            }
        }
        return shortened ? 0 : 1;
    }

    if (sub == "escape" || sub == "unescape") {
        bool noQuoted = false;
        std::string style = "script";
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            const std::string& f = argv[i];
            if (f == "-n" || f == "--no-quoted") noQuoted = true;
            else if (f == "--style" && i + 1 < argv.size()) style = argv[++i];
            else if (f.rfind("--style=", 0) == 0) style = f.substr(8);
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        auto in = getInputs(i);
        for (const auto& s : in) {
            if (sub == "escape") {
                if (style == "url") {
                    for (unsigned char c : s) {
                        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') std::cout << (char)c;
                        else { char b[4]; std::snprintf(b, sizeof(b), "%%%02X", c); std::cout << b; }
                    }
                    std::cout << "\n";
                } else if (style == "regex") {
                    for (char c : s) {
                        if (std::strchr(".^$*+?()[]{}|\\", c)) std::cout << '\\';
                        std::cout << c;
                    }
                    std::cout << "\n";
                } else if (style == "var") {
                    for (unsigned char c : s) {
                        if (std::isalnum(c)) std::cout << (char)c;
                        else { char b[6]; std::snprintf(b, sizeof(b), "_%02X_", c); std::cout << b; }
                    }
                    std::cout << "\n";
                } else if (noQuoted) {
                    for (char c : s) {
                        if (!(std::isalnum((unsigned char)c) || c == '_' || c == '/' || c == '.' || c == '-')) std::cout << '\\';
                        std::cout << c;
                    }
                    std::cout << "\n";
                } else {
                    std::cout << shellSingleQuote(s) << "\n";
                }
            } else {
                // unescape
                if (style == "url") {
                    for (size_t k = 0; k < s.size(); k++) {
                        if (s[k] == '%' && k + 2 < s.size() &&
                            std::isxdigit((unsigned char)s[k + 1]) && std::isxdigit((unsigned char)s[k + 2])) {
                            char hx[3] = {s[k + 1], s[k + 2], 0};
                            std::cout << (char)std::strtol(hx, nullptr, 16);
                            k += 2;
                        } else if (s[k] == '+') std::cout << ' ';
                        else std::cout << s[k];
                    }
                    std::cout << "\n";
                } else if (style == "var") {
                    for (size_t k = 0; k < s.size(); k++) {
                        if (s[k] == '_' && k + 3 < s.size() && s[k + 3] == '_' &&
                            std::isxdigit((unsigned char)s[k + 1]) && std::isxdigit((unsigned char)s[k + 2])) {
                            char hx[3] = {s[k + 1], s[k + 2], 0};
                            std::cout << (char)std::strtol(hx, nullptr, 16);
                            k += 3;
                        } else std::cout << s[k];
                    }
                    std::cout << "\n";
                } else {
                    std::string out;
                    bool inS = false;
                    for (size_t k = 0; k < s.size(); k++) {
                        char c = s[k];
                        if (c == '\'' && !inS) { inS = true; continue; }
                        if (c == '\'' && inS) { inS = false; continue; }
                        if (!inS && c == '\\' && k + 1 < s.size()) {
                            char e = s[++k];
                            if (e == 'n') out += '\n';
                            else if (e == 't') out += '\t';
                            else if (e == 'r') out += '\r';
                            else if (e == 'e') out += '\x1b';
                            else out += e;
                            continue;
                        }
                        out += c;
                    }
                    std::cout << out << "\n";
                }
            }
        }
        return 0;
    }

    if (sub == "collect") {
        bool noTrim = false, allowEmpty = false;
        size_t i = 2;
        while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
            if (argv[i] == "-N" || argv[i] == "--no-trim-newlines") noTrim = true;
            else if (argv[i] == "-a" || argv[i] == "--allow-empty") allowEmpty = true;
            i++;
        }
        if (i < argv.size() && argv[i] == "--") i++;
        if (i < argv.size()) {
            for (size_t k = i; k < argv.size(); k++) { if (k > i) std::cout << "\n"; std::cout << argv[k]; }
            std::cout << "\n";
            return 0;
        }
        std::string raw = readStdinAll();
        if (!noTrim) while (!raw.empty() && raw.back() == '\n') raw.pop_back();
        if (raw.empty()) {
            if (allowEmpty) std::cout << "\n";
            return allowEmpty ? 0 : 1;
        }
        std::cout << raw << "\n";
        return 0;
    }

    std::cerr << "string: unknown subcommand '" << sub << "'\n";
    return 2;
}

int b_status(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) {
        std::cout << (state.inInteractive ? "interactive" : "non-interactive") << "\n";
        return 0;
    }
    const std::string& sub = argv[1];
    if (sub == "is-interactive" || sub == "-i") return state.inInteractive ? 0 : 1;
    if (sub == "is-login" || sub == "-l") return state.isLoginShell ? 0 : 1;
    if (sub == "is-command-substitution" || sub == "-c") return state.inCmdSubst ? 0 : 1;
    if (sub == "is-block" || sub == "-b") return (!state.localScopes.empty() || state.loopDepth > 0) ? 0 : 1;
    if (sub == "is-full-job-control" || sub == "is-interactive-job-control") return state.inInteractive ? 0 : 1;
    if (sub == "filename" || sub == "current-filename" || sub == "-f") {
        std::cout << state.scriptName << "\n";
        return 0;
    }
    if (sub == "dirname") {
        std::cout << pathDirname(state.scriptName) << "\n";
        return 0;
    }
    if (sub == "current-function" || sub == "function") {
        std::cout << (state.funcNameStack.empty() ? "Not a function" : state.funcNameStack.back()) << "\n";
        return state.funcNameStack.empty() ? 1 : 0;
    }
    if (sub == "current-command") {
        std::cout << (!state.bashCommand.empty() ? state.bashCommand : "status") << "\n";
        return 0;
    }
    if (sub == "line-number" || sub == "current-line-number" || sub == "-n") {
        std::cout << state.currentLine << "\n";
        return 0;
    }
    if (sub == "stack-trace" || sub == "-t") {
        for (size_t k = state.funcNameStack.size(); k-- > 0; ) {
            std::string src = k < state.sourceStack.size() ? state.sourceStack[k] : state.scriptName;
            int ln = k < state.lineStack.size() ? state.lineStack[k] : state.currentLine;
            std::cout << "in function '" << state.funcNameStack[k] << "' (" << src << ":" << ln << ")\n";
        }
        return 0;
    }
    if (sub == "fish-path") {
        std::cout << (state.vars.count("ARK_EXE") ? state.vars.at("ARK_EXE") : "/usr/local/bin/ark") << "\n";
        return 0;
    }
    return 0;
}

int b_math(const std::vector<std::string>& argv, ShellState&) {
    int scale = 6;
    bool fixedScale = false;
    int base = 10;
    bool afterDash = false;
    std::string expr;
    for (size_t i = 1; i < argv.size(); i++) {
        if (!afterDash && argv[i] == "--") { afterDash = true; continue; }
        auto parseBase = [&](const std::string& bv) {
            if (bv == "hex" || bv == "16") base = 16;
            else if (bv == "octal" || bv == "oct" || bv == "8") base = 8;
            else base = 10;
        };
        if (!afterDash && argv[i].rfind("--scale=", 0) == 0) {
            std::string sv = argv[i].substr(8);
            if (sv == "max") { scale = 15; fixedScale = false; }
            else { scale = std::clamp(std::atoi(sv.c_str()), 0, 15); fixedScale = true; }
        } else if (!afterDash && (argv[i] == "-s" || argv[i] == "--scale") && i + 1 < argv.size()) {
            std::string sv = argv[++i];
            if (sv == "max") { scale = 15; fixedScale = false; }
            else { scale = std::clamp(std::atoi(sv.c_str()), 0, 15); fixedScale = true; }
        } else if (!afterDash && argv[i].rfind("--base=", 0) == 0) {
            parseBase(argv[i].substr(7));
        } else if (!afterDash && (argv[i] == "-b" || argv[i] == "--base") && i + 1 < argv.size()) {
            parseBase(argv[++i]);
        } else {
            if (!expr.empty()) expr += " ";
            expr += argv[i];
        }
    }
    if (expr.empty()) return 1;
    MathEval ev(expr);
    double v = ev.parseExpr();
    ev.skip();
    if (!ev.ok || ev.pos < expr.size() || !std::isfinite(v)) return 1;
    if (base == 16 || base == 8) {
        long long iv = (long long)std::llround(v);
        bool neg = iv < 0;
        unsigned long long u = neg ? (unsigned long long)(-(iv + 1)) + 1ULL : (unsigned long long)iv;
        if (neg) std::cout << "-";
        if (base == 16) std::cout << "0x" << std::hex << u << std::dec << "\n";
        else std::cout << "0" << std::oct << u << std::dec << "\n";
        return 0;
    }
    bool fitsLL = (v > -9.0e18 && v < 9.0e18);
    if (!fixedScale && fitsLL && std::fabs(v - std::round(v)) < 1e-12) {
        std::cout << (long long)std::llround(v) << "\n";
    } else if (scale == 0 && fitsLL) {
        std::cout << (long long)std::trunc(v) << "\n";
    } else {
        std::ostringstream os;
        os << std::fixed << std::setprecision(scale) << v;
        std::string s = os.str();
        if (!fixedScale && s.find('.') != std::string::npos) {
            while (!s.empty() && s.back() == '0') s.pop_back();
            if (!s.empty() && s.back() == '.') s.pop_back();
        }
        std::cout << s << "\n";
    }
    return 0;
}

int b_contains(const std::vector<std::string>& argv, ShellState&) {
    bool showIdx = false;
    size_t i = 1;
    while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-' && argv[i] != "--") {
        if (argv[i] == "-i" || argv[i] == "--index") showIdx = true;
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (i >= argv.size()) return 1;
    const std::string& needle = argv[i++];
    for (size_t k = i; k < argv.size(); k++) {
        if (argv[k] == needle) {
            if (showIdx) std::cout << (k - i + 1) << "\n";
            return 0;
        }
    }
    return 1;
}

int b_count(const std::vector<std::string>& argv, ShellState&) {
    size_t n = argv.size() > 1 ? argv.size() - 1 : 0;
    std::cout << n << "\n";
    return n > 0 ? 0 : 1;
}

int b_emit(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2) return 1;
    std::vector<std::string> args(argv.begin() + 2, argv.end());
    return arkhooks::emit(argv[1], args, state);
}

int b_functions(const std::vector<std::string>& argv, ShellState& state) {
    bool query = false, erase = false, all = false, copyMode = false, details = false, handlers = false, namesOnly = false;
    std::string setDesc;
    bool hasSetDesc = false;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "-q" || f == "--query") query = true;
        else if (f == "-e" || f == "--erase") erase = true;
        else if (f == "-a" || f == "--all") all = true;
        else if (f == "-c" || f == "--copy") copyMode = true;
        else if (f == "-D" || f == "--details") details = true;
        else if (f == "-H" || f == "--handlers") handlers = true;
        else if (f == "-n" || f == "--names") namesOnly = true;
        else if ((f == "-d" || f == "--description") && i + 1 < argv.size()) { setDesc = argv[++i]; hasSetDesc = true; }
        else if (f.rfind("--description=", 0) == 0) { setDesc = f.substr(14); hasSetDesc = true; }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;

    if (hasSetDesc) {
        if (i < argv.size()) state.funcDescriptions[argv[i]] = setDesc;
        else if (!state.funcNameStack.empty()) state.funcDescriptions[state.funcNameStack.back()] = setDesc;
        return 0;
    }
    if (handlers) {
        for (const auto& [ev, act] : arkhooks::listAll()) std::cout << ev << "\t" << act << "\n";
        return 0;
    }
    if (copyMode) {
        if (i + 1 >= argv.size()) return 1;
        const std::string& src = argv[i];
        const std::string& dst = argv[i + 1];
        if (!state.functions.count(src)) return 1;
        state.functions[dst] = state.functions[src];
        if (state.funcDefNodes.count(src)) state.funcDefNodes[dst] = state.funcDefNodes[src];
        if (state.funcSources.count(src)) state.funcSources[dst] = state.funcSources[src];
        if (state.funcDescriptions.count(src)) state.funcDescriptions[dst] = state.funcDescriptions[src];
        if (state.fishFuncs.count(src)) state.fishFuncs.insert(dst);
        if (state.zshFuncs.count(src)) state.zshFuncs.insert(dst);
        return 0;
    }
    if (query) {
        if (i >= argv.size()) return 1;
        int missing = 0;
        for (; i < argv.size(); i++) if (!state.functions.count(argv[i])) missing++;
        return missing;
    }
    if (erase) {
        for (; i < argv.size(); i++) {
            state.functions.erase(argv[i]);
            state.funcDefNodes.erase(argv[i]);
            state.funcSources.erase(argv[i]);
            state.funcDescriptions.erase(argv[i]);
            state.fishFuncs.erase(argv[i]);
        }
        return 0;
    }
    if (details) {
        if (i >= argv.size()) return 1;
        int rc = 0;
        for (; i < argv.size(); i++) {
            if (!state.functions.count(argv[i])) { std::cout << "n/a\n"; rc = 1; continue; }
            std::cout << (state.scriptName.empty() ? "stdin" : state.scriptName) << "\n";
            if (state.funcDescriptions.count(argv[i])) std::cout << state.funcDescriptions[argv[i]] << "\n";
        }
        return rc;
    }
    if (!namesOnly && i < argv.size()) {
        int rc = 0;
        for (; i < argv.size(); i++) {
            if (!state.functions.count(argv[i])) { rc = 1; continue; }
            std::cout << "function " << argv[i];
            if (state.funcDescriptions.count(argv[i]))
                std::cout << " --description " << shellSingleQuote(state.funcDescriptions[argv[i]]);
            std::cout << "\n";
            if (state.funcSources.count(argv[i])) std::cout << state.funcSources[argv[i]] << "\n";
            std::cout << "end\n";
        }
        return rc;
    }
    std::vector<std::string> names;
    for (const auto& kv : state.functions) {
        if (!all && !kv.first.empty() && kv.first[0] == '_') continue;
        names.push_back(kv.first);
    }
    std::sort(names.begin(), names.end());
    for (const auto& n : names) std::cout << n << "\n";
    return 0;
}

int b_fish_add_path(const std::vector<std::string>& argv, ShellState& state) {
    bool append = false, move = false, verbose = false, dryRun = false;
    bool scopeUniv = false;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "--append") append = true;
        else if (f == "--prepend") append = false;
        else if (f == "--move") move = true;
        else if (f == "--verbose") verbose = true;
        else if (f == "--dry-run") dryRun = true;
        else if (f == "--universal") scopeUniv = true;
        else if (f == "--global" || f == "--path") {}
        else if (f[1] != '-') {
            for (size_t k = 1; k < f.size(); k++) {
                if (f[k] == 'a') append = true;
                else if (f[k] == 'p') append = false;
                else if (f[k] == 'm') move = true;
                else if (f[k] == 'v') verbose = true;
                else if (f[k] == 'n') dryRun = true;
                else if (f[k] == 'U') scopeUniv = true;
            }
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    std::string cur = getScalarVar("PATH", state);
    std::vector<std::string> parts;
    char sep = platform::pathListSep();
    {
        size_t pos = 0;
        while (!cur.empty() && pos <= cur.size()) {
            size_t col = cur.find(sep, pos);
            std::string seg = (col == std::string::npos) ? cur.substr(pos) : cur.substr(pos, col - pos);
            if (!seg.empty()) parts.push_back(seg);
            if (col == std::string::npos) break;
            pos = col + 1;
        }
    }
    for (; i < argv.size(); i++) {
        std::string dir = argv[i];
        if (dir.empty()) continue;
        while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
        auto it = std::find(parts.begin(), parts.end(), dir);
        if (it != parts.end()) {
            if (!move) continue;
            parts.erase(it);
        }
        if (append) parts.push_back(dir);
        else parts.insert(parts.begin(), dir);
    }
    std::string joined;
    for (size_t k = 0; k < parts.size(); k++) { if (k) joined += sep; joined += parts[k]; }
    if (verbose || dryRun) std::cout << "set PATH " << joined << "\n";
    if (!dryRun) {
        state.vars["PATH"] = joined;
        state.exportedVars.insert("PATH");
        ::setenv("PATH", joined.c_str(), 1);
        syncTiedScalarToArray("PATH", state);
        if (scopeUniv) uvar::set("fish_user_paths", joined);
    }
    return 0;
}

int b_abbr(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() == 1 || (argv.size() == 2 && (argv[1] == "-l" || argv[1] == "--list" || argv[1] == "-s" || argv[1] == "--show"))) {
        bool listOnly = (argv.size() == 2 && (argv[1] == "-l" || argv[1] == "--list"));
        std::vector<std::string> keys;
        for (const auto& kv : state.abbrs) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) {
            if (listOnly) {
                std::cout << k << "\n";
            } else {
                std::cout << "abbr -a";
                if (auto it = state.fishAbbrs.find(k); it != state.fishAbbrs.end()) {
                    if (it->second.position == "anywhere") std::cout << " --position anywhere";
                    if (!it->second.regexPat.empty()) std::cout << " --regex " << shellSingleQuote(it->second.regexPat);
                    if (!it->second.setCursor.empty()) std::cout << " --set-cursor=" << shellSingleQuote(it->second.setCursor);
                    if (!it->second.funcName.empty()) std::cout << " --function " << shellSingleQuote(it->second.funcName);
                }
                std::cout << " -- " << k << " " << shellSingleQuote(state.abbrs[k]) << "\n";
            }
        }
        return 0;
    }
    bool erase = false, query = false, rename = false;
    ShellState::FishAbbr entry;
    size_t i = 1;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "-a" || f == "--add" || f == "-g" || f == "--global" || f == "-U" || f == "--universal") {}
        else if (f == "-e" || f == "--erase") erase = true;
        else if (f == "-q" || f == "--query") query = true;
        else if (f == "--rename") rename = true;
        else if ((f == "-p" || f == "--position") && i + 1 < argv.size()) entry.position = argv[++i];
        else if (f.rfind("--position=", 0) == 0) entry.position = f.substr(11);
        else if ((f == "-r" || f == "--regex") && i + 1 < argv.size()) entry.regexPat = argv[++i];
        else if (f.rfind("--regex=", 0) == 0) entry.regexPat = f.substr(8);
        else if (f == "--set-cursor") entry.setCursor = "%";
        else if (f.rfind("--set-cursor=", 0) == 0) entry.setCursor = f.substr(13);
        else if ((f == "-f" || f == "--function") && i + 1 < argv.size()) entry.funcName = argv[++i];
        else if (f.rfind("--function=", 0) == 0) entry.funcName = f.substr(11);
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    if (rename) {
        if (i + 1 >= argv.size()) return 1;
        const std::string& oldN = argv[i], &newN = argv[i + 1];
        if (!state.abbrs.count(oldN)) return 1;
        state.abbrs[newN] = state.abbrs[oldN];
        state.abbrs.erase(oldN);
        if (state.fishAbbrs.count(oldN)) {
            state.fishAbbrs[newN] = state.fishAbbrs[oldN];
            state.fishAbbrs.erase(oldN);
        }
        return 0;
    }
    if (query) {
        if (i >= argv.size()) return 1;
        for (; i < argv.size(); i++) if (!state.abbrs.count(argv[i])) return 1;
        return 0;
    }
    if (erase) {
        if (i >= argv.size()) return 1;
        int rc = 1;
        for (; i < argv.size(); i++) {
            state.fishAbbrs.erase(argv[i]);
            if (state.abbrs.erase(argv[i]) > 0) rc = 0;
        }
        return rc;
    }
    if (i < argv.size()) {
        std::string key = argv[i];
        std::string val;
        if (!entry.funcName.empty() && i + 1 >= argv.size()) {
            val = entry.funcName;
        } else if (size_t eq = key.find('='); eq != std::string::npos && i + 1 >= argv.size()) {
            val = key.substr(eq + 1);
            key = key.substr(0, eq);
        } else if (i + 1 < argv.size()) {
            val = argv[i + 1];
            for (size_t k = i + 2; k < argv.size(); k++) val += " " + argv[k];
        } else {
            return 1;
        }
        entry.expansion = val;
        state.abbrs[key] = val;
        state.fishAbbrs[key] = std::move(entry);
        return 0;
    }
    return 1;
}

// ── Fish `path` builtin ──────────────────────────────────────────────────────
int b_path(const std::vector<std::string>& argv, ShellState&) {
    if (argv.size() < 2) { std::cerr << "path: subcommand required\n"; return 2; }
    const std::string& sub = argv[1];
    bool nullIn = false, nullOut = false, quiet = false, invert = false, reverse = false, unique = false, relative = false;
    bool noExt = false;
    std::string typeFilter, permFilter, sortKey;
    size_t i = 2;
    while (i < argv.size() && argv[i].size() >= 2 && argv[i][0] == '-' && argv[i] != "--") {
        const std::string& f = argv[i];
        if (f == "-z" || f == "--null-in") nullIn = true;
        else if (f == "-Z" || f == "--null-out") nullOut = true;
        else if (f == "-q" || f == "--quiet") quiet = true;
        else if (f == "-v" || f == "--invert") invert = true;
        else if (f == "-r" || f == "--reverse") reverse = true;
        else if (f == "-u" || f == "--unique") unique = true;
        else if (f == "-R" || f == "--relative") relative = true;
        else if (f == "-E" || f == "--no-extension") noExt = true;
        else if ((f == "-t" || f == "--type") && i + 1 < argv.size()) typeFilter = argv[++i];
        else if (f.rfind("--type=", 0) == 0) typeFilter = f.substr(7);
        else if ((f == "-p" || f == "--perm") && i + 1 < argv.size()) permFilter = argv[++i];
        else if (f.rfind("--perm=", 0) == 0) permFilter = f.substr(7);
        else if (f == "--key" && i + 1 < argv.size()) sortKey = argv[++i];
        else if (f.rfind("--key=", 0) == 0) sortKey = f.substr(6);
        else if (f[1] != '-') {
            for (size_t k = 1; k < f.size(); k++) {
                char c = f[k];
                if (c == 'z') nullIn = true;
                else if (c == 'Z') nullOut = true;
                else if (c == 'q') quiet = true;
                else if (c == 'v') invert = true;
                else if (c == 'r') { if (sub == "sort") reverse = true; else permFilter += "read,"; }
                else if (c == 'w') permFilter += "write,";
                else if (c == 'x') permFilter += "exec,";
                else if (c == 'f') typeFilter += "file,";
                else if (c == 'd') typeFilter += "dir,";
                else if (c == 'L') typeFilter += "link,";
                else if (c == 'u') unique = true;
                else if (c == 'E') noExt = true;
                else if (c == 'R') relative = true;
            }
        }
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;

    std::string newExt;
    if (sub == "change-extension") {
        if (i >= argv.size()) return 2;
        newExt = argv[i++];
        if (!newExt.empty() && newExt[0] != '.') newExt = "." + newExt;
    }

    std::vector<std::string> inputs;
    if (i < argv.size()) {
        inputs.assign(argv.begin() + i, argv.end());
    } else {
        std::string raw = readStdinAll();
        inputs = nullIn ? splitNulStr(raw) : splitLinesStr(raw);
    }

    auto emit = [&](const std::string& s) {
        if (quiet) return;
        std::cout << s;
        if (nullOut) std::cout.put('\0');
        else std::cout << "\n";
    };

    if (sub == "basename") {
        bool any = false;
        for (const auto& p : inputs) {
            std::string b = pathBasename(p);
            if (noExt) {
                std::string ext = pathExtension(b);
                if (!ext.empty()) b.resize(b.size() - ext.size());
            }
            if (!b.empty()) any = true;
            emit(b);
        }
        return any ? 0 : 1;
    }
    if (sub == "dirname") {
        for (const auto& p : inputs) emit(pathDirname(p));
        return inputs.empty() ? 1 : 0;
    }
    if (sub == "extension") {
        bool any = false;
        for (const auto& p : inputs) {
            std::string ext = pathExtension(p);
            if (!ext.empty()) any = true;
            emit(ext);
        }
        return any ? 0 : 1;
    }
    if (sub == "change-extension") {
        for (const auto& p : inputs) {
            std::string ext = pathExtension(p);
            std::string stem = ext.empty() ? p : p.substr(0, p.size() - ext.size());
            emit(stem + newExt);
        }
        return inputs.empty() ? 1 : 0;
    }
    if (sub == "normalize") {
        for (const auto& p : inputs) emit(normalizePathStr(p));
        return inputs.empty() ? 1 : 0;
    }
    if (sub == "resolve") {
        bool any = false;
        for (const auto& p : inputs) {
            char buf[PATH_MAX];
            if (realpath(p.c_str(), buf)) { emit(buf); any = true; }
        }
        return any ? 0 : 1;
    }
    if (sub == "mtime") {
        bool any = false;
        time_t now = std::time(nullptr);
        for (const auto& p : inputs) {
            struct stat st{};
            if (stat(p.c_str(), &st) == 0) {
                any = true;
                long long val = relative ? (long long)(now - st.st_mtime) : (long long)st.st_mtime;
                emit(std::to_string(val));
            }
        }
        return any ? 0 : 1;
    }
    if (sub == "filter" || sub == "is") {
        if (sub == "is") quiet = true;
        bool any = false;
        for (const auto& p : inputs) {
            struct stat st{}, lst{};
            bool exists = (stat(p.c_str(), &st) == 0);
            bool lexists = (lstat(p.c_str(), &lst) == 0);
            bool ok = exists || lexists;
            if (ok && !typeFilter.empty()) {
                bool matchedType = false;
                if (typeFilter.find("file") != std::string::npos && exists && S_ISREG(st.st_mode)) matchedType = true;
                if (typeFilter.find("dir") != std::string::npos && exists && S_ISDIR(st.st_mode)) matchedType = true;
                if (typeFilter.find("link") != std::string::npos && lexists && S_ISLNK(lst.st_mode)) matchedType = true;
                if (typeFilter.find("fifo") != std::string::npos && exists && S_ISFIFO(st.st_mode)) matchedType = true;
                if (typeFilter.find("sock") != std::string::npos && exists && S_ISSOCK(st.st_mode)) matchedType = true;
                ok = matchedType;
            }
            if (ok && !permFilter.empty()) {
                if (permFilter.find("read") != std::string::npos && access(p.c_str(), R_OK) != 0) ok = false;
                if (permFilter.find("write") != std::string::npos && access(p.c_str(), W_OK) != 0) ok = false;
                if (permFilter.find("exec") != std::string::npos && access(p.c_str(), X_OK) != 0) ok = false;
            }
            if (invert) ok = !ok;
            if (ok) { any = true; emit(p); }
        }
        return any ? 0 : 1;
    }
    if (sub == "sort") {
        auto keyOf = [&](const std::string& p) -> std::string {
            if (sortKey == "basename") return pathBasename(p);
            if (sortKey == "dirname") return pathDirname(p);
            if (sortKey == "extension") return pathExtension(p);
            return p;
        };
        if (sortKey == "mtime") {
            std::stable_sort(inputs.begin(), inputs.end(), [&](const std::string& a, const std::string& b) {
                struct stat sa{}, sb{};
                time_t ta = (stat(a.c_str(), &sa) == 0) ? sa.st_mtime : 0;
                time_t tb = (stat(b.c_str(), &sb) == 0) ? sb.st_mtime : 0;
                return reverse ? (ta < tb) : (ta > tb);
            });
        } else {
            std::stable_sort(inputs.begin(), inputs.end(), [&](const std::string& a, const std::string& b) {
                std::string ka = keyOf(a), kb = keyOf(b);
                return reverse ? (ka > kb) : (ka < kb);
            });
        }
        if (unique) {
            std::vector<std::string> dedup;
            std::unordered_set<std::string> seen;
            for (auto& p : inputs) if (seen.insert(keyOf(p)).second) dedup.push_back(std::move(p));
            inputs = std::move(dedup);
        }
        for (const auto& p : inputs) emit(p);
        return inputs.empty() ? 1 : 0;
    }
    std::cerr << "path: unknown subcommand '" << sub << "'\n";
    return 2;
}

// ── Fish `fish_opt` & `argparse` builtins ────────────────────────────────────
int b_fish_opt(const std::vector<std::string>& argv, ShellState&) {
    std::string shortOpt, longOpt;
    bool longOnly = false, reqVal = false, optVal = false, multi = false;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if ((a == "-s" || a == "--short") && i + 1 < argv.size()) shortOpt = argv[++i];
        else if ((a == "-l" || a == "--long") && i + 1 < argv.size()) longOpt = argv[++i];
        else if (a == "-o" || a == "--optional-val") optVal = true;
        else if (a == "-r" || a == "--required-val") reqVal = true;
        else if (a == "--long-only") longOnly = true;
        else if (a == "--multiple-vals") multi = true;
    }
    std::string spec = shortOpt;
    if (!longOpt.empty()) {
        spec += (longOnly ? "/" : "/");
        if (longOnly && shortOpt.empty()) spec = "/" + longOpt;
        else spec = shortOpt + "/" + longOpt;
    }
    if (multi) spec += "=+";
    else if (optVal) spec += "=?";
    else if (reqVal) spec += "=";
    std::cout << spec << "\n";
    return 0;
}

int b_argparse(const std::vector<std::string>& argv, ShellState& state) {
    struct OptSpec {
        std::string shortName;
        std::string longName;
        bool takesVal = false;
        bool optVal = false;
        bool multi = false;
        bool intOnly = false;
    };
    std::string cmdName = "argparse";
    int minArgs = 0, maxArgs = -1;
    bool ignoreUnknown = false, stopNonopt = false;
    std::vector<OptSpec> specs;
    size_t i = 1;
    while (i < argv.size() && argv[i] != "--") {
        const std::string& a = argv[i];
        if (a == "-n" || a == "--name") { if (i + 1 < argv.size()) cmdName = argv[++i]; i++; continue; }
        if (a.rfind("--name=", 0) == 0) { cmdName = a.substr(7); i++; continue; }
        if (a == "-N" || a == "--min-args") { if (i + 1 < argv.size()) minArgs = std::atoi(argv[++i].c_str()); i++; continue; }
        if (a.rfind("--min-args=", 0) == 0) { minArgs = std::atoi(a.substr(11).c_str()); i++; continue; }
        if (a == "-X" || a == "--max-args") { if (i + 1 < argv.size()) maxArgs = std::atoi(argv[++i].c_str()); i++; continue; }
        if (a.rfind("--max-args=", 0) == 0) { maxArgs = std::atoi(a.substr(11).c_str()); i++; continue; }
        if (a == "-i" || a == "--ignore-unknown") { ignoreUnknown = true; i++; continue; }
        if (a == "-s" || a == "--stop-nonopt") { stopNonopt = true; i++; continue; }
        if (a == "-x" || a == "--exclusive") { if (i + 1 < argv.size()) i++; i++; continue; }
        if (a.rfind("--exclusive=", 0) == 0) { i++; continue; }
        // Parse spec string like `h/help`, `n/num=!_validate_int`, `o/opt=?`, `m/multi=+`, `v`
        OptSpec sp;
        std::string lhs = a;
        if (size_t eq = a.find('='); eq != std::string::npos) {
            lhs = a.substr(0, eq);
            std::string rhs = a.substr(eq + 1);
            sp.takesVal = true;
            if (!rhs.empty() && rhs[0] == '?') sp.optVal = true;
            if (!rhs.empty() && rhs[0] == '+') sp.multi = true;
            if (rhs.find("_validate_int") != std::string::npos) sp.intOnly = true;
        }
        if (size_t sl = lhs.find('/'); sl != std::string::npos) {
            sp.shortName = lhs.substr(0, sl);
            sp.longName = lhs.substr(sl + 1);
        } else if (lhs.size() == 1) {
            sp.shortName = lhs;
        } else {
            sp.longName = lhs;
        }
        specs.push_back(std::move(sp));
        i++;
    }
    if (i < argv.size() && argv[i] == "--") i++;
    std::vector<std::string> inputs(argv.begin() + i, argv.end());
    std::vector<std::string> remaining;
    std::unordered_map<std::string, std::vector<std::string>> flagVals;

    auto findShort = [&](char c) -> const OptSpec* {
        for (const auto& sp : specs) if (sp.shortName.size() == 1 && sp.shortName[0] == c) return &sp;
        return nullptr;
    };
    auto findLong = [&](const std::string& l) -> const OptSpec* {
        for (const auto& sp : specs) if (sp.longName == l) return &sp;
        return nullptr;
    };
    auto recordFlag = [&](const OptSpec& sp, const std::string& val) -> bool {
        if (sp.intOnly) {
            char* end = nullptr;
            (void)std::strtoll(val.c_str(), &end, 10);
            if (val.empty() || !end || *end != '\0') {
                std::cerr << cmdName << ": Value '" << val << "' is not a valid integer\n";
                return false;
            }
        }
        auto addVar = [&](const std::string& vn) {
            if (sp.multi || !sp.takesVal) flagVals[vn].push_back(val);
            else flagVals[vn] = {val};
        };
        if (!sp.shortName.empty()) addVar("_flag_" + sp.shortName);
        if (!sp.longName.empty()) {
            std::string norm = sp.longName;
            for (char& ch : norm) if (ch == '-') ch = '_';
            addVar("_flag_" + norm);
        }
        return true;
    };

    bool stopOpts = false;
    for (size_t k = 0; k < inputs.size(); k++) {
        const std::string& arg = inputs[k];
        if (stopOpts) { remaining.push_back(arg); continue; }
        if (arg == "--") { stopOpts = true; continue; }
        if (arg.rfind("--", 0) == 0 && arg.size() > 2) {
            std::string body = arg.substr(2);
            std::string val; bool hasEq = false;
            if (size_t eq = body.find('='); eq != std::string::npos) {
                val = body.substr(eq + 1);
                body = body.substr(0, eq);
                hasEq = true;
            }
            const OptSpec* sp = findLong(body);
            if (!sp) {
                if (ignoreUnknown) { remaining.push_back(arg); continue; }
                std::cerr << cmdName << ": Unknown option '--" << body << "'\n";
                return 1;
            }
            if (sp->takesVal) {
                if (!hasEq) {
                    if (sp->optVal) val = "";
                    else if (k + 1 < inputs.size()) val = inputs[++k];
                    else { std::cerr << cmdName << ": Option '--" << body << "' requires an argument\n"; return 1; }
                }
                if (!recordFlag(*sp, val)) return 1;
            } else {
                if (!recordFlag(*sp, "--" + body)) return 1;
            }
        } else if (arg.size() >= 2 && arg[0] == '-') {
            for (size_t c = 1; c < arg.size(); c++) {
                const OptSpec* sp = findShort(arg[c]);
                if (!sp) {
                    if (ignoreUnknown) { remaining.push_back(arg); break; }
                    std::cerr << cmdName << ": Unknown option '-" << arg[c] << "'\n";
                    return 1;
                }
                if (sp->takesVal) {
                    std::string val;
                    if (c + 1 < arg.size()) { val = arg.substr(c + 1); c = arg.size(); }
                    else if (sp->optVal) val = "";
                    else if (k + 1 < inputs.size()) val = inputs[++k];
                    else { std::cerr << cmdName << ": Option '-" << arg[c] << "' requires an argument\n"; return 1; }
                    if (!recordFlag(*sp, val)) return 1;
                    break;
                } else {
                    if (!recordFlag(*sp, std::string("-") + arg[c])) return 1;
                }
            }
        } else {
            remaining.push_back(arg);
            if (stopNonopt) stopOpts = true;
        }
    }

    if ((int)remaining.size() < minArgs) {
        std::cerr << cmdName << ": Expected at least " << minArgs << " args, got " << remaining.size() << "\n";
        return 1;
    }
    if (maxArgs >= 0 && (int)remaining.size() > maxArgs) {
        std::cerr << cmdName << ": Expected at most " << maxArgs << " args, got " << remaining.size() << "\n";
        return 1;
    }

    // Clear previous _flag_* vars for defined specs, then set matched ones
    for (const auto& sp : specs) {
        if (!sp.shortName.empty()) {
            std::string vn = "_flag_" + sp.shortName;
            state.vars.erase(vn); state.arrays.erase(vn); state.emptyLists.erase(vn);
        }
        if (!sp.longName.empty()) {
            std::string norm = sp.longName;
            for (char& ch : norm) if (ch == '-') ch = '_';
            std::string vn = "_flag_" + norm;
            state.vars.erase(vn); state.arrays.erase(vn); state.emptyLists.erase(vn);
        }
    }
    for (const auto& [vn, vals] : flagVals) writeVarList(vn, vals, false, false, false, state);
    if (state.argStack.empty()) state.argStack.push_back(remaining);
    else state.argStack.back() = remaining;
    return 0;
}

// ── Fish `random` builtin ────────────────────────────────────────────────────
int b_random(const std::vector<std::string>& argv, ShellState&) {
    auto& rng = fishRng();
    if (argv.size() == 1) {
        std::uniform_int_distribution<long long> dist(0, 32767);
        std::cout << dist(rng) << "\n";
        return 0;
    }
    if (argv[1] == "choice") {
        if (argv.size() < 3) return 1;
        std::uniform_int_distribution<size_t> dist(2, argv.size() - 1);
        std::cout << argv[dist(rng)] << "\n";
        return 0;
    }
    if (argv.size() == 2) {
        unsigned long long seed = std::strtoull(argv[1].c_str(), nullptr, 10);
        rng.seed(seed);
        return 0;
    }
    if (argv.size() == 3) {
        long long lo = std::strtoll(argv[1].c_str(), nullptr, 10);
        long long hi = std::strtoll(argv[2].c_str(), nullptr, 10);
        if (lo > hi) std::swap(lo, hi);
        std::uniform_int_distribution<long long> dist(lo, hi);
        std::cout << dist(rng) << "\n";
        return 0;
    }
    if (argv.size() >= 4) {
        long long lo = std::strtoll(argv[1].c_str(), nullptr, 10);
        long long step = std::strtoll(argv[2].c_str(), nullptr, 10);
        long long hi = std::strtoll(argv[3].c_str(), nullptr, 10);
        if (step <= 0 || lo > hi) return 1;
        long long count = (hi - lo) / step;
        std::uniform_int_distribution<long long> dist(0, count);
        std::cout << (lo + dist(rng) * step) << "\n";
        return 0;
    }
    return 0;
}

// ── Fish `set_color` builtin ─────────────────────────────────────────────────
int b_set_color(const std::vector<std::string>& argv, ShellState&) {
    auto parseColorCode = [](std::string name, bool bg) -> std::string {
        for (char& c : name) c = (char)std::tolower((unsigned char)c);
        if (name == "normal" || name == "reset") return "\x1b[0m";
        int base = bg ? 40 : 30;
        int brBase = bg ? 100 : 90;
        if (name == "black") return "\x1b[" + std::to_string(base + 0) + "m";
        if (name == "red") return "\x1b[" + std::to_string(base + 1) + "m";
        if (name == "green") return "\x1b[" + std::to_string(base + 2) + "m";
        if (name == "yellow" || name == "brown") return "\x1b[" + std::to_string(base + 3) + "m";
        if (name == "blue") return "\x1b[" + std::to_string(base + 4) + "m";
        if (name == "magenta" || name == "purple") return "\x1b[" + std::to_string(base + 5) + "m";
        if (name == "cyan") return "\x1b[" + std::to_string(base + 6) + "m";
        if (name == "white") return "\x1b[" + std::to_string(base + 7) + "m";
        if (name == "brblack" || name == "grey" || name == "gray") return "\x1b[" + std::to_string(brBase + 0) + "m";
        if (name == "brred") return "\x1b[" + std::to_string(brBase + 1) + "m";
        if (name == "brgreen") return "\x1b[" + std::to_string(brBase + 2) + "m";
        if (name == "bryellow") return "\x1b[" + std::to_string(brBase + 3) + "m";
        if (name == "brblue") return "\x1b[" + std::to_string(brBase + 4) + "m";
        if (name == "brmagenta" || name == "brpurple") return "\x1b[" + std::to_string(brBase + 5) + "m";
        if (name == "brcyan") return "\x1b[" + std::to_string(brBase + 6) + "m";
        if (name == "brwhite") return "\x1b[" + std::to_string(brBase + 7) + "m";
        std::string hex = (!name.empty() && name[0] == '#') ? name.substr(1) : name;
        if (hex.size() == 3 && hex.find_first_not_of("0123456789abcdef") == std::string::npos) {
            std::string exp;
            for (char h : hex) { exp += h; exp += h; }
            hex = exp;
        }
        if (hex.size() == 6 && hex.find_first_not_of("0123456789abcdef") == std::string::npos) {
            int r = (int)std::strtol(hex.substr(0, 2).c_str(), nullptr, 16);
            int g = (int)std::strtol(hex.substr(2, 2).c_str(), nullptr, 16);
            int b = (int)std::strtol(hex.substr(4, 2).c_str(), nullptr, 16);
            return "\x1b[" + std::string(bg ? "48" : "38") + ";2;" +
                   std::to_string(r) + ";" + std::to_string(g) + ";" + std::to_string(b) + "m";
        }
        return "";
    };

    std::string out;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if (a == "-c" || a == "--print-colors") {
            for (const char* c : {"black","red","green","yellow","blue","magenta","cyan","white",
                                  "brblack","brred","brgreen","bryellow","brblue","brmagenta","brcyan","brwhite","normal"})
                std::cout << c << "\n";
            return 0;
        }
        if (a == "-o" || a == "--bold") out += "\x1b[1m";
        else if (a == "-d" || a == "--dim") out += "\x1b[2m";
        else if (a == "-i" || a == "--italics") out += "\x1b[3m";
        else if (a == "-u" || a == "--underline") out += "\x1b[4m";
        else if (a == "-r" || a == "--reverse") out += "\x1b[7m";
        else if ((a == "-b" || a == "--background") && i + 1 < argv.size()) out += parseColorCode(argv[++i], true);
        else if (a.rfind("--background=", 0) == 0) out += parseColorCode(a.substr(13), true);
        else if (a == "--") continue;
        else if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
            for (size_t k = 1; k < a.size(); k++) {
                if (a[k] == 'o') out += "\x1b[1m";
                else if (a[k] == 'd') out += "\x1b[2m";
                else if (a[k] == 'i') out += "\x1b[3m";
                else if (a[k] == 'u') out += "\x1b[4m";
                else if (a[k] == 'r') out += "\x1b[7m";
            }
        } else {
            out += parseColorCode(a, false);
        }
    }
    std::cout << out << std::flush;
    return 0;
}

// ── Fish `block`, `psub`, `isatty`, `prevd`, `nextd`, `dirh`, `prompt_pwd` ───
int b_block(const std::vector<std::string>& argv, ShellState& state) {
    bool erase = false;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "-e" || argv[i] == "--erase") erase = true;
    }
    if (erase) {
        if (state.fishBlockEventsDepth > 0) state.fishBlockEventsDepth--;
    } else {
        state.fishBlockEventsDepth++;
    }
    return 0;
}

int b_psub(const std::vector<std::string>& argv, ShellState&) {
    std::string suffix;
    for (size_t i = 1; i < argv.size(); i++) {
        if ((argv[i] == "-s" || argv[i] == "--suffix") && i + 1 < argv.size()) suffix = argv[++i];
        else if (argv[i].rfind("--suffix=", 0) == 0) suffix = argv[i].substr(9);
    }
    std::string data = readStdinAll();
    std::string tmpl = platform::tempDir() + "/ark_psub_XXXXXX";
    int fd = ::mkstemp(tmpl.data());
    if (fd < 0) return 1;
    std::string path = tmpl;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w > 0) off += (size_t)w;
        else if (w < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(fd);
    if (!suffix.empty()) {
        std::string withSuf = path + suffix;
        if (::rename(path.c_str(), withSuf.c_str()) == 0) path = withSuf;
    }
    std::cout << path << "\n";
    return 0;
}

int b_isatty(const std::vector<std::string>& argv, ShellState&) {
    int fd = 0;
    if (argv.size() >= 2) {
        const std::string& a = argv[1];
        if (a == "stdin") fd = 0;
        else if (a == "stdout") fd = 1;
        else if (a == "stderr") fd = 2;
        else fd = std::atoi(a.c_str());
    }
    return ::isatty(fd) ? 0 : 1;
}

int b_prevd(const std::vector<std::string>& argv, ShellState& state) {
    int steps = 1;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "-l" || argv[i] == "--list") continue;
        if (!argv[i].empty() && std::isdigit((unsigned char)argv[i][0])) steps = std::max(1, std::atoi(argv[i].c_str()));
    }
    while (steps-- > 0) {
        if (state.fishDirPrev.empty()) return 1;
        std::string target = state.fishDirPrev.back();
        state.fishDirPrev.pop_back();
        std::string prev = state.cwd;
        if (::chdir(target.c_str()) != 0) return 1;
        state.fishDirNext.push_back(prev);
        char buf[PATH_MAX];
        if (::getcwd(buf, sizeof(buf))) state.cwd = buf;
        state.vars["OLDPWD"] = prev;
        state.vars["PWD"] = state.cwd;
        ::setenv("OLDPWD", prev.c_str(), 1);
        ::setenv("PWD", state.cwd.c_str(), 1);
    }
    return 0;
}

int b_nextd(const std::vector<std::string>& argv, ShellState& state) {
    int steps = 1;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == "-l" || argv[i] == "--list") continue;
        if (!argv[i].empty() && std::isdigit((unsigned char)argv[i][0])) steps = std::max(1, std::atoi(argv[i].c_str()));
    }
    while (steps-- > 0) {
        if (state.fishDirNext.empty()) return 1;
        std::string target = state.fishDirNext.back();
        state.fishDirNext.pop_back();
        std::string prev = state.cwd;
        if (::chdir(target.c_str()) != 0) return 1;
        state.fishDirPrev.push_back(prev);
        char buf[PATH_MAX];
        if (::getcwd(buf, sizeof(buf))) state.cwd = buf;
        state.vars["OLDPWD"] = prev;
        state.vars["PWD"] = state.cwd;
        ::setenv("OLDPWD", prev.c_str(), 1);
        ::setenv("PWD", state.cwd.c_str(), 1);
    }
    return 0;
}

int b_dirh(const std::vector<std::string>&, ShellState& state) {
    for (size_t k = 0; k < state.fishDirPrev.size(); k++)
        std::cout << " " << (state.fishDirPrev.size() - k) << ") " << state.fishDirPrev[k] << "\n";
    std::cout << "    " << state.cwd << "\n";
    for (size_t k = state.fishDirNext.size(); k-- > 0; )
        std::cout << " " << (state.fishDirNext.size() - k) << ") " << state.fishDirNext[k] << "\n";
    return 0;
}

int b_prompt_pwd(const std::vector<std::string>& argv, ShellState& state) {
    int dirLen = 1;
    int fullDirs = 1;
    if (auto it = state.vars.find("fish_prompt_pwd_dir_length"); it != state.vars.end())
        dirLen = std::max(0, std::atoi(it->second.c_str()));
    if (auto it = state.vars.find("fish_prompt_pwd_full_dirs"); it != state.vars.end())
        fullDirs = std::max(1, std::atoi(it->second.c_str()));
    std::vector<std::string> targets;
    for (size_t i = 1; i < argv.size(); i++) {
        const std::string& a = argv[i];
        if ((a == "-d" || a == "--dir-length") && i + 1 < argv.size()) dirLen = std::max(0, std::atoi(argv[++i].c_str()));
        else if (a.rfind("--dir-length=", 0) == 0) dirLen = std::max(0, std::atoi(a.substr(13).c_str()));
        else if ((a == "-D" || a == "--full-length-dirs") && i + 1 < argv.size()) fullDirs = std::max(1, std::atoi(argv[++i].c_str()));
        else if (a.rfind("--full-length-dirs=", 0) == 0) fullDirs = std::max(1, std::atoi(a.substr(19).c_str()));
        else targets.push_back(a);
    }
    if (targets.empty()) targets.push_back(state.cwd);
    const char* homeEnv = getenv("HOME");
    std::string home = homeEnv ? homeEnv : "";

    for (size_t ti = 0; ti < targets.size(); ti++) {
        std::string p = targets[ti];
        bool hadHome = false;
        if (!home.empty() && p.rfind(home, 0) == 0 && (p.size() == home.size() || p[home.size()] == '/')) {
            p = "~" + p.substr(home.size());
            hadHome = true;
        }
        if (dirLen == 0 || p == "/" || p == "~") {
            std::cout << p << "\n";
            continue;
        }
        std::vector<std::string> segs;
        size_t pos = 0;
        bool leadingSlash = (!hadHome && !p.empty() && p[0] == '/');
        if (leadingSlash) pos = 1;
        while (pos <= p.size()) {
            size_t sl = p.find('/', pos);
            segs.push_back(sl == std::string::npos ? p.substr(pos) : p.substr(pos, sl - pos));
            if (sl == std::string::npos) break;
            pos = sl + 1;
        }
        std::string out = leadingSlash ? "/" : "";
        int n = (int)segs.size();
        for (int k = 0; k < n; k++) {
            if (k > 0) out += "/";
            const std::string& seg = segs[(size_t)k];
            if (seg == "~" || k >= n - fullDirs) {
                out += seg;
            } else {
                int keep = (!seg.empty() && seg[0] == '.') ? dirLen + 1 : dirLen;
                auto off = utf8CharOffsets(seg);
                int clen = (int)off.size() - 1;
                out += (clen <= keep) ? seg : seg.substr(0, off[(size_t)keep]);
            }
        }
        std::cout << out << "\n";
    }
    return 0;
}

} // namespace arkfish
