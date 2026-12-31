#include "compat.h"
#include "platform.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace arkcompat {
namespace {

std::string lowerTrim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    s = s.substr(a, b - a + 1);
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool parseBoolFlag(const char* v, bool def) {
    if (!v || !*v) return def;
    std::string s = lowerTrim(v);
    if (s == "0" || s == "false" || s == "off" || s == "no" || s == "none") return false;
    if (s == "1" || s == "true" || s == "on" || s == "yes") return true;
    return def;
}

SyntaxMode parseSyntaxMode(const char* v, SyntaxMode def) {
    if (!v || !*v) return def;
    std::string s = lowerTrim(v);
    if (s == "0" || s == "false" || s == "off" || s == "no" || s == "none") return SyntaxMode::Off;
    if (s == "auto" || s == "detect") return SyntaxMode::Auto;
    if (s == "1" || s == "true" || s == "on" || s == "yes" || s == "always") return SyntaxMode::Always;
    return def;
}

std::string stripQuotedForDetect(const std::string& src) {
    std::string out = src;
    bool inSq = false, inDq = false;
    for (size_t i = 0; i < out.size(); i++) {
        char c = out[i];
        if (!inSq && !inDq && c == '\\' && i + 1 < out.size()) { i++; continue; }
        if (!inDq && c == '\'') { inSq = !inSq; continue; }
        if (!inSq && c == '"')  { inDq = !inDq; continue; }
        if (inSq) out[i] = ' ';
    }
    return out;
}

std::string firstWordToken(const std::string& src) {
    size_t i = src.find_first_not_of(" \t\r\n");
    if (i == std::string::npos) return "";
    size_t j = i;
    while (j < src.size() && !std::isspace((unsigned char)src[j]) &&
           src[j] != ';' && src[j] != '|' && src[j] != '(') j++;
    return src.substr(i, j - i);
}

} // namespace

SyntaxMode syntaxBashMode() {
    return parseSyntaxMode(getenv("ARK_SYNTAX_BASH"), SyntaxMode::Auto);
}

SyntaxMode syntaxZshMode() {
    return parseSyntaxMode(getenv("ARK_SYNTAX_ZSH"), SyntaxMode::Auto);
}

SyntaxMode syntaxFishMode() {
    return parseSyntaxMode(getenv("ARK_SYNTAX_FISH"), SyntaxMode::Auto);
}

SyntaxMode syntaxPwshMode() {
    return parseSyntaxMode(getenv("ARK_SYNTAX_PWSH"), SyntaxMode::Auto);
}

bool bashEnabled() { return syntaxBashMode() != SyntaxMode::Off; }
bool zshEnabled()  { return syntaxZshMode()  != SyntaxMode::Off; }
bool fishEnabled() { return syntaxFishMode() != SyntaxMode::Off; }
bool pwshEnabled() { return syntaxPwshMode() != SyntaxMode::Off; }

bool pluginsEnabled() {
    return parseBoolFlag(getenv("ARK_PLUGINS"), true);
}

bool rpcPluginsEnabled() {
    return pluginsEnabled() && parseBoolFlag(getenv("ARK_RPC_PLUGINS"), true);
}

const char* syntaxModeName(SyntaxMode m) {
    switch (m) {
        case SyntaxMode::Off:    return "off";
        case SyntaxMode::Auto:   return "auto";
        case SyntaxMode::Always: return "always";
    }
    return "auto";
}

bool looksLikeZshSyntax(const std::string& src) {
    if (src.empty()) return false;
    std::string masked = stripQuotedForDetect(src);
    std::string w0 = firstWordToken(src);

    // 1. Zsh parameter expansion flags: `${(k)var}`, `${(f)...}`, `${(L)...}`, etc.
    if (masked.find("${(") != std::string::npos) return true;
    // 2. Zsh subscript flags: `[(r)...]`, `[(R)...]`, `[(i)...]`, `[(I)...]`, `[(k)...]`
    static const std::regex kZshSubFlag(R"(\[\([rRiIwkK][^)]*\))");
    if (std::regex_search(masked, kZshSubFlag)) return true;
    // 3. Zsh extended glob flags: `(#i)`, `(#a1)`, `(#q...)`, `(#m)`, `(#b)`
    static const std::regex kZshGlobFlag(R"(\(#[iaqmbcI][^)]*\))");
    if (std::regex_search(masked, kZshGlobFlag)) return true;
    // 4. Zsh anonymous function: `() { ... }`
    static const std::regex kZshAnonFn(R"((?:^|[;\n|&])[ \t]*\(\)[ \t]*\{)");
    if (std::regex_search(masked, kZshAnonFn)) return true;
    // 5. Zsh `=(cmd)` temp-file process substitution
    static const std::regex kZshEqProcSub(R"((?:^|[ \t])=\()");
    if (std::regex_search(masked, kZshEqProcSub)) return true;
    // 6. Zsh colon history modifiers inside `${var:t|h|r|e|u|l|a|A|P}` (not numeric slice `${var:0:2}`)
    static const std::regex kZshMod(R"(\$\{[A-Za-z_][A-Za-z0-9_]*:[threulaAPqQ](?::[threulaAPqQ])*\})");
    if (std::regex_search(masked, kZshMod)) return true;
    // 7. Zsh-specific builtins / syntax leaders
    static const std::unordered_set<std::string> kZshCmds = {
        "setopt", "unsetopt", "autoload", "zstyle", "bindkey", "zle",
        "compdef", "compctl", "zmodload", "zparseopts", "add-zsh-hook",
        "repeat", "emulate", "vared", "rehash",
    };
    if (kZshCmds.count(w0) > 0) return true;
    if (w0 == "print" && (masked.find(" -P") != std::string::npos ||
                          masked.find(" -l") != std::string::npos ||
                          masked.find(" -r") != std::string::npos))
        return true;
    if (w0 == "typeset" && (masked.find(" -U") != std::string::npos ||
                            masked.find(" -T") != std::string::npos))
        return true;
    return false;
}

bool looksLikeBashSyntax(const std::string& src) {
    if (src.empty()) return false;
    std::string masked = stripQuotedForDetect(src);
    std::string w0 = firstWordToken(src);

    // 1. Bash-specific builtins
    static const std::unordered_set<std::string> kBashCmds = {
        "shopt", "mapfile", "readarray", "compgen", "coproc",
    };
    if (kBashCmds.count(w0) > 0) return true;
    if (w0 == "declare" && (masked.find(" -A") != std::string::npos ||
                            masked.find(" -a") != std::string::npos ||
                            masked.find(" -n") != std::string::npos ||
                            masked.find(" -l") != std::string::npos ||
                            masked.find(" -u") != std::string::npos))
        return true;
    if (w0 == "bind" && masked.find(" -x") != std::string::npos) return true;
    // 2. Bash indirect / keys / prefix expansion `${!arr[@]}`, `${!var}`
    if (masked.find("${!") != std::string::npos) return true;
    // 3. Bash case-conversion & transform operators: `${v^^}`, `${v,,}`, `${v@Q}`
    static const std::regex kBashParamOp(R"(\$\{[A-Za-z_][A-Za-z0-9_]*(?:\[[^\]]+\])?(?:\^\^|,,|@[QEPaAuULK])\})");
    if (std::regex_search(masked, kBashParamOp)) return true;
    // 4. Bash special arrays
    if (masked.find("BASH_REMATCH") != std::string::npos ||
        masked.find("BASH_VERSINFO") != std::string::npos ||
        masked.find("PIPESTATUS") != std::string::npos)
        return true;
    // 5. Bash extglob `@(...)`, `!(...)`, `+(...)`
    static const std::regex kBashExtglob(R"((?:^|[ \t/=])[@+!]\([^)]+\))");
    if (std::regex_search(masked, kBashExtglob)) return true;
    return false;
}

bool completeNativeEnabled() {
    return parseBoolFlag(getenv("ARK_COMPLETE_NATIVE"), true);
}

bool completeFishEnabled() {
    return parseBoolFlag(getenv("ARK_COMPLETE_FISH"), fishEnabled());
}

bool completeBashEnabled() {
    return parseBoolFlag(getenv("ARK_COMPLETE_BASH"), bashEnabled());
}

bool completeZshEnabled() {
    return parseBoolFlag(getenv("ARK_COMPLETE_ZSH"), zshEnabled());
}

bool completeExternalDirsEnabled() {
    return parseBoolFlag(getenv("ARK_COMPLETE_EXTERNAL_DIRS"), true);
}

static std::string expandTildePath(const std::string& p) {
    if (!p.empty() && p[0] == '~' && (p.size() == 1 || p[1] == '/' || p[1] == '\\')) {
        const char* h = getenv("HOME");
        if (h && *h) return std::string(h) + p.substr(1);
    }
    return p;
}

std::string primaryCompletionsDir() {
    std::string dir;
    const char* custom = getenv("ARK_COMPLETIONS_DIR");
    if (custom && *custom) dir = expandTildePath(custom);
    else {
        const char* h = getenv("HOME");
        dir = std::string(h ? h : "") + "/.config/ark/completions";
    }
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    return dir;
}

std::vector<std::string> extraCompletionDirs() {
    std::vector<std::string> out;
    const char* raw = getenv("ARK_COMPLETION_DIRS");
    if (!raw || !*raw) return out;
    std::string s = raw;
    char sep = platform::pathListSep();
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t colon = s.find(sep, pos);
        std::string seg = (colon == std::string::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
        if (!seg.empty()) out.push_back(expandTildePath(seg));
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return out;
}

bool fullCustomEnabled() {
    return parseBoolFlag(getenv("ARK_FULL_CUSTOM"), false);
}

std::vector<std::string> customConfigPaths() {
    std::vector<std::string> out;
    const char* raw = getenv("ARK_CUSTOM_CONFIG");
    if (!raw || !*raw) return out;
    std::string s = raw;
    char sep = platform::pathListSep();
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t colon = s.find(sep, pos);
        std::string seg = (colon == std::string::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
        if (!seg.empty()) out.push_back(expandTildePath(seg));
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    return out;
}

std::string activeConfigPath() {
    auto custom = customConfigPaths();
    if (!custom.empty()) return custom[0];
    const char* h = getenv("HOME");
    return std::string(h ? h : "") + "/.config/ark/ark.config";
}

std::string summary() {
    std::ostringstream os;
    os << "syntax: bash=" << syntaxModeName(syntaxBashMode())
       << " zsh=" << syntaxModeName(syntaxZshMode())
       << " fish=" << syntaxModeName(syntaxFishMode())
       << " pwsh=" << syntaxModeName(syntaxPwshMode())
       << " | plugins=" << (pluginsEnabled() ? "on" : "off")
       << " rpc=" << (rpcPluginsEnabled() ? "on" : "off")
       << " | complete: native=" << (completeNativeEnabled() ? "on" : "off")
       << " fish=" << (completeFishEnabled() ? "on" : "off")
       << " bash=" << (completeBashEnabled() ? "on" : "off")
       << " zsh=" << (completeZshEnabled() ? "on" : "off");
    return os.str();
}

} // namespace arkcompat
