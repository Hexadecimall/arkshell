#include "compat.h"
#include "platform.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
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

// Evaluates the optional comma-separated ARK_COMPAT preset mask
// (e.g. "bash,zsh,fish", "bash,fish", "all", "none"). Returns `def` when
// ARK_COMPAT is unset or empty.
bool presetIncludes(const char* key, bool def) {
    const char* raw = getenv("ARK_COMPAT");
    if (!raw || !*raw) return def;
    std::string s = lowerTrim(raw);
    if (s == "all" || s == "*") return true;
    if (s == "none" || s == "off" || s == "0") return false;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        std::string tok = lowerTrim(comma == std::string::npos ? s.substr(pos) : s.substr(pos, comma - pos));
        if (tok == key || tok == "all") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

} // namespace

bool bashEnabled() {
    bool def = presetIncludes("bash", true);
    return parseBoolFlag(getenv("ARK_COMPAT_BASH"), def);
}

bool zshEnabled() {
    bool def = presetIncludes("zsh", true);
    return parseBoolFlag(getenv("ARK_COMPAT_ZSH"), def);
}

bool fishEnabled() {
    bool def = presetIncludes("fish", true);
    return parseBoolFlag(getenv("ARK_COMPAT_FISH"), def);
}

bool pwshEnabled() {
    bool def = presetIncludes("pwsh", false) || presetIncludes("powershell", true);
    return parseBoolFlag(getenv("ARK_COMPAT_PWSH"), def);
}

bool pluginsEnabled() {
    return parseBoolFlag(getenv("ARK_COMPAT_PLUGINS"), true);
}

bool rpcPluginsEnabled() {
    return pluginsEnabled() && parseBoolFlag(getenv("ARK_COMPAT_RPC_PLUGINS"), true);
}

SyntaxMode syntaxBashMode() {
    if (!bashEnabled()) return SyntaxMode::Off;
    return parseSyntaxMode(getenv("ARK_SYNTAX_BASH"), SyntaxMode::Auto);
}

SyntaxMode syntaxZshMode() {
    if (!zshEnabled()) return SyntaxMode::Off;
    return parseSyntaxMode(getenv("ARK_SYNTAX_ZSH"), SyntaxMode::Auto);
}

SyntaxMode syntaxFishMode() {
    if (!fishEnabled()) return SyntaxMode::Off;
    return parseSyntaxMode(getenv("ARK_SYNTAX_FISH"), SyntaxMode::Auto);
}

SyntaxMode syntaxPwshMode() {
    if (!pwshEnabled()) return SyntaxMode::Off;
    return parseSyntaxMode(getenv("ARK_SYNTAX_PWSH"), SyntaxMode::Auto);
}

const char* syntaxModeName(SyntaxMode m) {
    switch (m) {
        case SyntaxMode::Off:    return "off";
        case SyntaxMode::Auto:   return "auto";
        case SyntaxMode::Always: return "always";
    }
    return "auto";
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

std::string summary() {
    std::ostringstream os;
    os << "compat: bash=" << (bashEnabled() ? "on" : "off")
       << " zsh=" << (zshEnabled() ? "on" : "off")
       << " fish=" << (fishEnabled() ? "on" : "off")
       << " pwsh=" << (pwshEnabled() ? "on" : "off")
       << " plugins=" << (pluginsEnabled() ? "on" : "off")
       << " rpc=" << (rpcPluginsEnabled() ? "on" : "off")
       << " | syntax: bash=" << syntaxModeName(syntaxBashMode())
       << " zsh=" << syntaxModeName(syntaxZshMode())
       << " fish=" << syntaxModeName(syntaxFishMode())
       << " pwsh=" << syntaxModeName(syntaxPwshMode())
       << " | complete: native=" << (completeNativeEnabled() ? "on" : "off")
       << " fish=" << (completeFishEnabled() ? "on" : "off")
       << " bash=" << (completeBashEnabled() ? "on" : "off")
       << " zsh=" << (completeZshEnabled() ? "on" : "off");
    return os.str();
}

} // namespace arkcompat
