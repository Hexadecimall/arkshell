#include "pwsh_compat.h"
#include "builtins.h"
#include "compat.h"
#include "complete.h"
#include "exec.h"
#include "expand.h"
#include "history.h"
#include "hooks.h"
#include "platform.h"
#include "plugins.h"
#include "value.h"
#include "win_compat.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unordered_set>

#ifndef _WIN32
#include <fnmatch.h>
#include <unistd.h>
extern char** environ;
#else
#include <stdlib.h>
#endif

namespace fs = std::filesystem;

namespace arkpwsh {
namespace {

std::string toLower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool ieq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    return true;
}

std::string psSingleQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "''";
        else out += c;
    }
    out += "'";
    return out;
}

// Format a command line for `pwsh -NoProfile -Command`: keep bare switches
// (`-Name`, `-Recurse`), simple identifiers, and scriptblocks (`{ ... }`) intact
// while safely quoting values that contain spaces or shell metacharacters.
std::string buildPwshCommandLine(const std::vector<std::string>& argv) {
    std::string out;
    for (size_t i = 0; i < argv.size(); i++) {
        if (i > 0) out += ' ';
        const std::string& a = argv[i];
        if (i == 0) {
            if (!a.empty() && a[0] == '[' && a.find("::") != std::string::npos) {
                out += a;
            } else {
                out += a;
            }
            continue;
        }
        bool isSwitch = !a.empty() && a[0] == '-' && a.size() > 1 && std::isalpha((unsigned char)a[1]);
        bool isScriptBlock = a.size() >= 2 && a.front() == '{' && a.back() == '}';
        bool isNumeric = !a.empty() && std::all_of(a.begin(), a.end(), [](unsigned char c) {
            return std::isdigit(c) || c == '.';
        });
        if (isSwitch || isScriptBlock || isNumeric) {
            out += a;
        } else {
            out += psSingleQuote(a);
        }
    }
    return out;
}

bool isEnvDrivePath(const std::string& p, std::string& varOut) {
    if (p.size() < 4) return false;
    if (toLower(p.substr(0, 4)) != "env:") return false;
    size_t start = 4;
    if (start < p.size() && (p[start] == '\\' || p[start] == '/')) start++;
    varOut = p.substr(start);
    return true;
}

std::string resolveCanonicalEnvKey(const std::string& name, const ShellState& state) {
    if (state.vars.count(name)) return name;
    for (const auto& kv : state.vars) {
        if (ieq(kv.first, name)) return kv.first;
    }
    if (getenv(name.c_str())) return name;
    if (environ) {
        for (char** ep = environ; *ep; ep++) {
            const char* eq = std::strchr(*ep, '=');
            if (!eq) continue;
            std::string k(*ep, (size_t)(eq - *ep));
            if (ieq(k, name)) return k;
        }
    }
    return name;
}

std::string ansiColorForPsColor(const std::string& color) {
    std::string c = toLower(color);
    if (c == "black")       return "\x1b[30m";
    if (c == "darkblue")    return "\x1b[34m";
    if (c == "darkgreen")   return "\x1b[32m";
    if (c == "darkcyan")    return "\x1b[36m";
    if (c == "darkred")     return "\x1b[31m";
    if (c == "darkmagenta") return "\x1b[35m";
    if (c == "darkyellow")  return "\x1b[33m";
    if (c == "gray")        return "\x1b[37m";
    if (c == "darkgray")    return "\x1b[90m";
    if (c == "blue")        return "\x1b[94m";
    if (c == "green")       return "\x1b[92m";
    if (c == "cyan")        return "\x1b[96m";
    if (c == "red")         return "\x1b[91m";
    if (c == "magenta")     return "\x1b[95m";
    if (c == "yellow")      return "\x1b[93m";
    if (c == "white")       return "\x1b[97m";
    return "";
}

std::string normalizePathArg(const std::string& p) {
    if (p.empty()) return ".";
    return expandHome(p);
}

bool globMatchSimple(const std::string& pat, const std::string& text) {
#ifdef _WIN32
    return fnmatch(pat.c_str(), text.c_str(), FNM_CASEFOLD) == 0;
#else
    return fnmatch(pat.c_str(), text.c_str(), 0) == 0;
#endif
}

std::string formatBytesHuman(uintmax_t sz) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%10llu", (unsigned long long)sz);
    return buf;
}

std::string formatMtime(time_t t) {
    struct tm lt{};
    localtime_r(&t, &lt);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d  %02d:%02d",
             lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
    return buf;
}

// Read all bytes directly from STDIN_FILENO (never std::cin, whose streambuf
// can hold stale EOF/buffer state across dup2/fork in pipeline stages).
std::string readStdinAll() {
    std::string data;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        data.append(buf, (size_t)n);
    }
    return data;
}

std::vector<std::string> readStdinLines() {
    std::string data = readStdinAll();
    std::vector<std::string> lines;
    std::istringstream is(data);
    std::string line;
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}

std::string readWholeFile(const std::string& path, bool& ok) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) { ok = false; return ""; }
    ok = true;
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

const std::unordered_set<std::string>& approvedVerbs() {
    static const std::unordered_set<std::string> verbs = {
        "add", "approve", "assert", "backup", "block", "build", "checkpoint",
        "clear", "close", "compare", "complete", "compress", "confirm",
        "connect", "convert", "convertfrom", "convertto", "copy", "debug",
        "deny", "deploy", "disable", "disconnect", "dismount", "edit",
        "enable", "enter", "exit", "expand", "export", "find", "foreach",
        "format", "get", "grant", "group", "hide", "import", "initialize",
        "install", "invoke", "join", "limit", "lock", "measure", "merge",
        "mount", "move", "new", "open", "optimize", "out", "ping", "pop",
        "protect", "publish", "push", "read", "receive", "redo", "register",
        "remove", "rename", "repair", "request", "reset", "resize", "resolve",
        "restart", "restore", "resume", "revoke", "save", "search", "select",
        "send", "set", "show", "skip", "sort", "split", "start", "step",
        "stop", "submit", "suspend", "switch", "sync", "tee", "test", "trace",
        "unblock", "undo", "uninstall", "unlock", "unprotect", "unpublish",
        "unregister", "update", "use", "wait", "watch", "where", "write"
    };
    return verbs;
}

// Canonical lowercase map of unambiguous native PowerShell cmdlets & aliases.
std::string canonicalNativeCmdlet(const std::string& raw) {
    std::string k = toLower(raw);
    static const std::unordered_map<std::string, std::string> map = {
        // Navigation & filesystem
        {"get-location", "get-location"},       {"gl", "get-location"},
        {"set-location", "set-location"},       {"sl", "set-location"},
        {"push-location", "push-location"},
        {"pop-location", "pop-location"},
        {"get-childitem", "get-childitem"},     {"gci", "get-childitem"},
        {"get-content", "get-content"},
        {"set-content", "set-content"},
        {"add-content", "add-content"},
        {"new-item", "new-item"},               {"ni", "new-item"},
        {"remove-item", "remove-item"},         {"ri", "remove-item"},
        {"copy-item", "copy-item"},             {"cpi", "copy-item"},
        {"move-item", "move-item"},             {"mi", "move-item"},
        {"rename-item", "rename-item"},         {"rni", "rename-item"},
        {"test-path", "test-path"},
        {"resolve-path", "resolve-path"},       {"rvpa", "resolve-path"},
        {"split-path", "split-path"},
        {"join-path", "join-path"},
        // Output & text pipeline
        {"write-output", "write-output"},
        {"write-host", "write-host"},
        {"write-error", "write-error"},
        {"write-warning", "write-warning"},
        {"select-string", "select-string"},     {"sls", "select-string"},
        {"select-object", "select-object"},
        {"sort-object", "sort-object"},
        {"measure-object", "measure-object"},
        {"where-object", "where-object"},
        {"foreach-object", "foreach-object"},
        {"group-object", "group-object"},
        {"get-unique", "get-unique"},           {"gu", "get-unique"},
        {"convertfrom-json", "convertfrom-json"},
        {"convertto-json", "convertto-json"},
        {"format-table", "format-table"},       {"ft", "format-table"},
        {"format-list", "format-list"},         {"fl", "format-list"},
        {"out-null", "out-null"},
        {"out-file", "out-file"},
        {"tee-object", "tee-object"},
        {"clear-host", "clear-host"},           {"cls", "clear-host"},
        // Commands, environment, variables, aliases
        {"get-command", "get-command"},         {"gcm", "get-command"},
        {"get-item", "get-item"},
        {"get-variable", "get-variable"},       {"gv", "get-variable"},
        {"set-variable", "set-variable"},       {"sv", "set-variable"},
        {"remove-variable", "remove-variable"}, {"rv", "remove-variable"},
        {"get-alias", "get-alias"},             {"gal", "get-alias"},
        {"set-alias", "set-alias"},             {"sal", "set-alias"},
        {"invoke-expression", "invoke-expression"}, {"iex", "invoke-expression"},
        {"read-host", "read-host"},
        // System & utilities
        {"get-date", "get-date"},
        {"get-random", "get-random"},
        {"new-guid", "new-guid"},
        {"get-filehash", "get-filehash"},
        {"get-process", "get-process"},         {"gps", "get-process"},
        {"stop-process", "stop-process"},       {"spps", "stop-process"},
        {"get-service", "get-service"},         {"gsv", "get-service"},
        {"start-sleep", "start-sleep"},
        {"start-process", "start-process"},     {"saps", "start-process"},
        {"get-clipboard", "get-clipboard"},     {"gcb", "get-clipboard"},
        {"set-clipboard", "set-clipboard"},     {"scb", "set-clipboard"},
        {"get-history", "get-history"},         {"ghy", "get-history"},
        {"invoke-webrequest", "invoke-webrequest"}, {"iwr", "invoke-webrequest"},
        {"invoke-restmethod", "invoke-restmethod"}, {"irm", "invoke-restmethod"},
    };
    auto it = map.find(k);
    return (it == map.end()) ? "" : it->second;
}

// ── Native Cmdlet Implementations ───────────────────────────────────────────

int cmdGetChildItem(const std::vector<std::string>& argv, ShellState& state) {
    std::string target = ".";
    std::string filter;
    bool showAll = false, nameOnly = false, dirsOnly = false, filesOnly = false, recurse = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) { target = argv[++i]; }
        else if (low == "-filter" && i + 1 < argv.size()) { filter = argv[++i]; }
        else if (low == "-force" || low == "-hidden") { showAll = true; }
        else if (low == "-name") { nameOnly = true; }
        else if (low == "-directory" || low == "-ad") { dirsOnly = true; }
        else if (low == "-file" || low == "-af") { filesOnly = true; }
        else if (low == "-recurse" || low == "-r") { recurse = true; }
        else if (!argv[i].empty() && argv[i][0] != '-') { target = argv[i]; }
    }

    // `Get-ChildItem Env:` lists live environment variables!
    std::string envName;
    if (isEnvDrivePath(target, envName)) {
        std::map<std::string, std::string> envMap;
        if (environ) {
            for (char** ep = environ; *ep; ep++) {
                const char* eq = std::strchr(*ep, '=');
                if (!eq) continue;
                envMap[std::string(*ep, (size_t)(eq - *ep))] = eq + 1;
            }
        }
        for (const auto& k : state.exportedVars) {
            if (auto it = state.vars.find(k); it != state.vars.end()) envMap[k] = it->second;
        }
        for (const auto& [k, v] : envMap) {
            if (!envName.empty() && !globMatchSimple(envName, k)) continue;
            if (nameOnly) std::cout << k << "\n";
            else std::cout << k << "=" << v << "\n";
        }
        return 0;
    }

    std::string root = normalizePathArg(target);
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        std::cerr << "Get-ChildItem: Cannot find path '" << target << "' because it does not exist.\n";
        return 1;
    }

    auto emitEntry = [&](const fs::path& p, const std::string& display) {
        std::string base = p.filename().string();
        if (!showAll && !base.empty() && base[0] == '.') return;
        if (!filter.empty() && !globMatchSimple(filter, base)) return;
        struct stat st{};
        bool hasStat = (::stat(p.string().c_str(), &st) == 0);
        bool isDir = hasStat && S_ISDIR(st.st_mode);
        if (dirsOnly && !isDir) return;
        if (filesOnly && isDir) return;
        if (nameOnly) {
            std::cout << display << "\n";
        } else {
            char mode[7] = "------";
            if (isDir) mode[0] = 'd';
            else mode[1] = 'a';
            std::string sz = isDir ? "          " : formatBytesHuman(hasStat ? (uintmax_t)st.st_size : 0);
            std::string mt = hasStat ? formatMtime(st.st_mtime) : "                  ";
            std::cout << mode << "  " << mt << "  " << sz << "  " << display << (isDir ? "/" : "") << "\n";
        }
    };

    if (!fs::is_directory(root, ec)) {
        emitEntry(fs::path(root), fs::path(root).filename().string());
        return 0;
    }

    if (recurse) {
        std::vector<fs::path> entries;
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            entries.push_back(it->path());
        }
        std::sort(entries.begin(), entries.end());
        for (const auto& p : entries) emitEntry(p, p.string());
    } else {
        std::vector<fs::path> entries;
        for (auto it = fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::directory_iterator(); it.increment(ec)) {
            entries.push_back(it->path());
        }
        std::sort(entries.begin(), entries.end());
        for (const auto& p : entries) emitEntry(p, p.filename().string());
    }
    return 0;
}

int cmdGetContent(const std::vector<std::string>& argv) {
    std::vector<std::string> paths;
    long headCount = -1, tailCount = -1;
    bool rawMode = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) paths.push_back(argv[++i]);
        else if ((low == "-totalcount" || low == "-head" || low == "-first") && i + 1 < argv.size())
            headCount = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if ((low == "-tail" || low == "-last") && i + 1 < argv.size())
            tailCount = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if (low == "-raw") rawMode = true;
        else if (!argv[i].empty() && argv[i][0] != '-') paths.push_back(argv[i]);
    }
    if (paths.empty()) {
        std::cerr << "Get-Content: missing file path\n";
        return 1;
    }
    int rc = 0;
    for (const auto& rawPath : paths) {
        std::string p = normalizePathArg(rawPath);
        if (rawMode && headCount < 0 && tailCount < 0) {
            bool ok = false;
            std::string body = readWholeFile(p, ok);
            if (!ok) { std::cerr << "Get-Content: Cannot find path '" << rawPath << "'\n"; rc = 1; continue; }
            std::cout << body;
            continue;
        }
        std::ifstream in(p);
        if (!in.is_open()) { std::cerr << "Get-Content: Cannot find path '" << rawPath << "'\n"; rc = 1; continue; }
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
        }
        size_t begin = 0, end = lines.size();
        if (headCount >= 0 && (size_t)headCount < end) end = (size_t)headCount;
        if (tailCount >= 0) {
            size_t tc = (size_t)tailCount;
            begin = (tc < end) ? (end - tc) : 0;
        }
        for (size_t k = begin; k < end; k++) std::cout << lines[k] << "\n";
    }
    return rc;
}

int cmdWriteContent(const std::vector<std::string>& argv, bool append) {
    std::string path;
    std::vector<std::string> values;
    bool noNewline = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath" || low == "-filepath") && i + 1 < argv.size()) path = argv[++i];
        else if (low == "-value" && i + 1 < argv.size()) values.push_back(argv[++i]);
        else if (low == "-append") append = true;
        else if (low == "-nonewline") noNewline = true;
        else if (low == "-encoding" && i + 1 < argv.size()) { ++i; }
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (path.empty()) path = argv[i];
            else values.push_back(argv[i]);
        }
    }
    if (path.empty()) {
        std::cerr << (append ? "Add-Content" : "Set-Content") << ": missing -Path\n";
        return 1;
    }
    std::ofstream out(normalizePathArg(path), append ? (std::ios::out | std::ios::app) : (std::ios::out | std::ios::trunc));
    if (!out.is_open()) {
        std::cerr << (append ? "Add-Content" : "Set-Content") << ": cannot open '" << path << "'\n";
        return 1;
    }
    if (!values.empty()) {
        for (size_t i = 0; i < values.size(); i++) {
            out << values[i];
            if (!noNewline) out << "\n";
        }
    } else if (!isatty(STDIN_FILENO)) {
        out << readStdinAll();
    }
    return 0;
}

int cmdNewItem(const std::vector<std::string>& argv) {
    std::string path, name, itemType = "file", value;
    bool force = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) path = argv[++i];
        else if (low == "-name" && i + 1 < argv.size()) name = argv[++i];
        else if ((low == "-itemtype" || low == "-type") && i + 1 < argv.size()) itemType = toLower(argv[++i]);
        else if (low == "-value" && i + 1 < argv.size()) value = argv[++i];
        else if (low == "-force") force = true;
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (path.empty()) path = argv[i];
            else if (name.empty()) name = argv[i];
        }
    }
    std::string full;
    if (!path.empty() && !name.empty()) full = normalizePathArg(path) + "/" + name;
    else if (!path.empty()) full = normalizePathArg(path);
    else if (!name.empty()) full = normalizePathArg(name);
    else { std::cerr << "New-Item: missing path\n"; return 1; }

    std::error_code ec;
    if (itemType == "directory" || itemType == "dir") {
        fs::create_directories(full, ec);
        if (ec) { std::cerr << "New-Item: " << ec.message() << "\n"; return 1; }
        std::cout << full << "\n";
        return 0;
    }
    fs::path fp(full);
    if (force && fp.has_parent_path()) fs::create_directories(fp.parent_path(), ec);
    if (!force && fs::exists(fp, ec)) {
        std::cerr << "New-Item: file already exists: " << full << "\n";
        return 1;
    }
    std::ofstream out(full, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) { std::cerr << "New-Item: cannot create '" << full << "'\n"; return 1; }
    if (!value.empty()) out << value;
    std::cout << full << "\n";
    return 0;
}

int cmdRemoveItem(const std::vector<std::string>& argv, ShellState& state) {
    std::vector<std::string> targets;
    bool recurse = false, force = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) targets.push_back(argv[++i]);
        else if (low == "-recurse" || low == "-r") recurse = true;
        else if (low == "-force" || low == "-f") force = true;
        else if (low == "-erroraction" && i + 1 < argv.size()) {
            if (ieq(argv[++i], "silentlycontinue") || ieq(argv[i], "ignore")) force = true;
        }
        else if (!argv[i].empty() && argv[i][0] != '-') targets.push_back(argv[i]);
    }
    if (targets.empty()) { std::cerr << "Remove-Item: missing path\n"; return 1; }
    int rc = 0;
    for (const auto& t : targets) {
        std::string envName;
        if (isEnvDrivePath(t, envName) && !envName.empty()) {
            std::string key = resolveCanonicalEnvKey(envName, state);
            state.vars.erase(key);
            state.exportedVars.erase(key);
            ::unsetenv(key.c_str());
            continue;
        }
        std::string p = normalizePathArg(t);
        std::error_code ec;
        if (!fs::exists(p, ec) && !fs::is_symlink(p, ec)) {
            if (!force) { std::cerr << "Remove-Item: Cannot find path '" << t << "'\n"; rc = 1; }
            continue;
        }
        if (recurse) fs::remove_all(p, ec);
        else fs::remove(p, ec);
        if (ec && !force) { std::cerr << "Remove-Item: " << t << ": " << ec.message() << "\n"; rc = 1; }
    }
    return rc;
}

int cmdCopyOrMoveItem(const std::vector<std::string>& argv, bool isMove) {
    std::string src, dst;
    bool recurse = false, force = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) src = argv[++i];
        else if (low == "-destination" && i + 1 < argv.size()) dst = argv[++i];
        else if (low == "-recurse" || low == "-r") recurse = true;
        else if (low == "-force") force = true;
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (src.empty()) src = argv[i];
            else if (dst.empty()) dst = argv[i];
        }
    }
    const char* cname = isMove ? "Move-Item" : "Copy-Item";
    if (src.empty() || dst.empty()) { std::cerr << cname << ": missing source or destination\n"; return 1; }
    fs::path sp(normalizePathArg(src));
    fs::path dp(normalizePathArg(dst));
    std::error_code ec;
    if (fs::is_directory(dp, ec)) dp /= sp.filename();
    if (isMove) {
        if (force && fs::exists(dp, ec)) fs::remove_all(dp, ec);
        fs::rename(sp, dp, ec);
        if (ec) {
            auto opts = fs::copy_options::recursive | (force ? fs::copy_options::overwrite_existing : fs::copy_options::none);
            ec.clear();
            fs::copy(sp, dp, opts, ec);
            if (!ec) fs::remove_all(sp, ec);
        }
    } else {
        auto opts = (recurse ? fs::copy_options::recursive : fs::copy_options::none) |
                    (force ? fs::copy_options::overwrite_existing : fs::copy_options::none);
        fs::copy(sp, dp, opts, ec);
    }
    if (ec) { std::cerr << cname << ": " << ec.message() << "\n"; return 1; }
    return 0;
}

int cmdRenameItem(const std::vector<std::string>& argv) {
    std::string path, newName;
    bool force = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) path = argv[++i];
        else if (low == "-newname" && i + 1 < argv.size()) newName = argv[++i];
        else if (low == "-force") force = true;
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (path.empty()) path = argv[i];
            else if (newName.empty()) newName = argv[i];
        }
    }
    if (path.empty() || newName.empty()) { std::cerr << "Rename-Item: missing -Path or -NewName\n"; return 1; }
    fs::path sp(normalizePathArg(path));
    fs::path dp = sp.has_parent_path() ? (sp.parent_path() / newName) : fs::path(newName);
    std::error_code ec;
    if (force && fs::exists(dp, ec)) fs::remove_all(dp, ec);
    fs::rename(sp, dp, ec);
    if (ec) { std::cerr << "Rename-Item: " << ec.message() << "\n"; return 1; }
    return 0;
}

int cmdTestPath(const std::vector<std::string>& argv, ShellState& state) {
    std::string target, pathType;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) target = argv[++i];
        else if (low == "-pathtype" && i + 1 < argv.size()) pathType = toLower(argv[++i]);
        else if (!argv[i].empty() && argv[i][0] != '-') target = argv[i];
    }
    std::string envName;
    bool ok = false;
    if (isEnvDrivePath(target, envName)) {
        if (envName.empty()) ok = true;
        else { lookupEnvCaseInsensitive(envName, state, &ok); }
    } else if (!target.empty()) {
        std::string p = normalizePathArg(target);
        std::error_code ec;
        if (pathType == "leaf") ok = fs::is_regular_file(p, ec);
        else if (pathType == "container") ok = fs::is_directory(p, ec);
        else ok = fs::exists(p, ec);
    }
    std::cout << (ok ? "True\n" : "False\n");
    return ok ? 0 : 1;
}

int cmdResolvePath(const std::vector<std::string>& argv) {
    std::vector<std::string> targets;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) targets.push_back(argv[++i]);
        else if (!argv[i].empty() && argv[i][0] != '-') targets.push_back(argv[i]);
    }
    if (targets.empty()) targets.push_back(".");
    int rc = 0;
    for (const auto& t : targets) {
        std::error_code ec;
        fs::path cp = fs::weakly_canonical(normalizePathArg(t), ec);
        if (ec) { std::cerr << "Resolve-Path: " << t << ": " << ec.message() << "\n"; rc = 1; }
        else std::cout << cp.string() << "\n";
    }
    return rc;
}

int cmdSplitPath(const std::vector<std::string>& argv) {
    std::string target;
    bool leaf = false, leafBase = false, ext = false, qualifier = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) target = argv[++i];
        else if (low == "-leaf") leaf = true;
        else if (low == "-leafbase") leafBase = true;
        else if (low == "-extension") ext = true;
        else if (low == "-qualifier") qualifier = true;
        else if (low == "-parent") { leaf = leafBase = ext = qualifier = false; }
        else if (!argv[i].empty() && argv[i][0] != '-') target = argv[i];
    }
    fs::path p(target);
    if (leaf) std::cout << p.filename().string() << "\n";
    else if (leafBase) std::cout << p.stem().string() << "\n";
    else if (ext) std::cout << p.extension().string() << "\n";
    else if (qualifier) std::cout << p.root_name().string() << "\n";
    else std::cout << p.parent_path().string() << "\n";
    return 0;
}

int cmdJoinPath(const std::vector<std::string>& argv) {
    std::vector<std::string> parts;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-path" || low == "-childpath" || low == "-additionalchildpath") && i + 1 < argv.size())
            parts.push_back(argv[++i]);
        else if (!argv[i].empty() && argv[i][0] != '-')
            parts.push_back(argv[i]);
    }
    if (parts.empty()) return 0;
    fs::path res(parts[0]);
    for (size_t i = 1; i < parts.size(); i++) res /= parts[i];
    std::cout << res.string() << "\n";
    return 0;
}

int cmdWriteHost(const std::vector<std::string>& argv) {
    std::string fg, sep = " ";
    bool noNewline = false;
    std::vector<std::string> items;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-foregroundcolor" && i + 1 < argv.size()) fg = argv[++i];
        else if (low == "-backgroundcolor" && i + 1 < argv.size()) { ++i; }
        else if (low == "-separator" && i + 1 < argv.size()) sep = argv[++i];
        else if (low == "-nonewline") noNewline = true;
        else if (low == "-object" && i + 1 < argv.size()) items.push_back(argv[++i]);
        else items.push_back(argv[i]);
    }
    std::string ansi = ansiColorForPsColor(fg);
    if (!ansi.empty()) std::cout << ansi;
    for (size_t i = 0; i < items.size(); i++) {
        if (i) std::cout << sep;
        std::cout << items[i];
    }
    if (!ansi.empty()) std::cout << "\x1b[0m";
    if (!noNewline) std::cout << "\n";
    std::cout.flush();
    return 0;
}

int cmdSelectString(const std::vector<std::string>& argv) {
    std::string pattern;
    std::vector<std::string> paths;
    bool caseSens = false, simpleMatch = false, quiet = false, notMatch = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-pattern" && i + 1 < argv.size()) pattern = argv[++i];
        else if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) paths.push_back(argv[++i]);
        else if (low == "-casesensitive") caseSens = true;
        else if (low == "-simplematch") simpleMatch = true;
        else if (low == "-quiet") quiet = true;
        else if (low == "-notmatch") notMatch = true;
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (pattern.empty()) pattern = argv[i];
            else paths.push_back(argv[i]);
        }
    }
    if (pattern.empty()) { std::cerr << "Select-String: missing -Pattern\n"; return 2; }
    std::regex re;
    bool useRegex = !simpleMatch;
    if (useRegex) {
        try {
            re = std::regex(pattern, caseSens ? std::regex::ECMAScript : (std::regex::ECMAScript | std::regex::icase));
        } catch (...) {
            useRegex = false;
        }
    }
    std::string patLower = toLower(pattern);
    auto matchLine = [&](const std::string& ln) -> bool {
        bool hit = false;
        if (useRegex) hit = std::regex_search(ln, re);
        else if (caseSens) hit = (ln.find(pattern) != std::string::npos);
        else hit = (toLower(ln).find(patLower) != std::string::npos);
        return notMatch ? !hit : hit;
    };

    bool any = false;
    if (paths.empty()) {
        for (const auto& ln : readStdinLines()) {
            if (matchLine(ln)) {
                any = true;
                if (quiet) { std::cout << "True\n"; return 0; }
                std::cout << ln << "\n";
            }
        }
    } else {
        for (const auto& rawPath : paths) {
            std::ifstream in(normalizePathArg(rawPath));
            if (!in.is_open()) continue;
            std::string ln;
            size_t lineNo = 0;
            while (std::getline(in, ln)) {
                lineNo++;
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                if (matchLine(ln)) {
                    any = true;
                    if (quiet) { std::cout << "True\n"; return 0; }
                    std::cout << rawPath << ":" << lineNo << ":" << ln << "\n";
                }
            }
        }
    }
    if (quiet && !any) std::cout << "False\n";
    return any ? 0 : 1;
}

int cmdSelectObject(const std::vector<std::string>& argv) {
    long firstN = -1, lastN = -1, skipN = 0;
    bool uniqueOnly = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-first" && i + 1 < argv.size()) firstN = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if (low == "-last" && i + 1 < argv.size()) lastN = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if (low == "-skip" && i + 1 < argv.size()) skipN = std::strtol(argv[++i].c_str(), nullptr, 10);
        else if (low == "-unique") uniqueOnly = true;
    }
    auto lines = readStdinLines();
    if (uniqueOnly) {
        std::unordered_set<std::string> seen;
        std::vector<std::string> dedup;
        for (auto& l : lines) if (seen.insert(l).second) dedup.push_back(std::move(l));
        lines = std::move(dedup);
    }
    size_t start = (skipN > 0 && (size_t)skipN < lines.size()) ? (size_t)skipN : (skipN > 0 ? lines.size() : 0);
    size_t end = lines.size();
    if (firstN >= 0 && start + (size_t)firstN < end) end = start + (size_t)firstN;
    if (lastN >= 0) {
        size_t cnt = (size_t)lastN;
        if (cnt < (end - start)) start = end - cnt;
    }
    for (size_t i = start; i < end; i++) std::cout << lines[i] << "\n";
    return 0;
}

int cmdSortObject(const std::vector<std::string>& argv) {
    bool desc = false, uniqueOnly = false, caseSens = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-descending") desc = true;
        else if (low == "-unique") uniqueOnly = true;
        else if (low == "-casesensitive") caseSens = true;
    }
    auto lines = readStdinLines();
    auto cmp = [&](const std::string& a, const std::string& b) {
        std::string la = caseSens ? a : toLower(a);
        std::string lb = caseSens ? b : toLower(b);
        return desc ? (la > lb) : (la < lb);
    };
    std::sort(lines.begin(), lines.end(), cmp);
    if (uniqueOnly) {
        lines.erase(std::unique(lines.begin(), lines.end(), [&](const std::string& a, const std::string& b) {
            return caseSens ? (a == b) : ieq(a, b);
        }), lines.end());
    }
    for (const auto& l : lines) std::cout << l << "\n";
    return 0;
}

int cmdMeasureObject(const std::vector<std::string>& argv) {
    bool wantLines = false, wantWords = false, wantChars = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-line" || low == "-lines") wantLines = true;
        else if (low == "-word" || low == "-words") wantWords = true;
        else if (low == "-character" || low == "-characters") wantChars = true;
    }
    auto lines = readStdinLines();
    if (!wantLines && !wantWords && !wantChars) {
        std::cout << "Count : " << lines.size() << "\n";
        return 0;
    }
    size_t words = 0, chars = 0;
    for (const auto& ln : lines) {
        chars += ln.size();
        bool inW = false;
        for (unsigned char c : ln) {
            if (std::isspace(c)) inW = false;
            else if (!inW) { inW = true; words++; }
        }
    }
    if (wantLines) std::cout << "Lines      : " << lines.size() << "\n";
    if (wantWords) std::cout << "Words      : " << words << "\n";
    if (wantChars) std::cout << "Characters : " << chars << "\n";
    return 0;
}

int cmdGetCommand(const std::vector<std::string>& argv, ShellState& state) {
    std::vector<std::string> names;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-name" && i + 1 < argv.size()) names.push_back(argv[++i]);
        else if (low == "-erroraction" && i + 1 < argv.size()) { ++i; }
        else if (!argv[i].empty() && argv[i][0] != '-') names.push_back(argv[i]);
    }
    if (names.empty()) {
        for (const auto& kv : builtinRegistry()) std::cout << "Builtin          " << kv.first << "\n";
        return 0;
    }
    int rc = 0;
    for (const auto& n : names) {
        if (auto ait = state.aliases.find(n); ait != state.aliases.end()) {
            std::cout << "Alias            " << n << " -> " << ait->second << "\n";
        } else if (state.functions.count(n)) {
            std::cout << "Function         " << n << "\n";
        } else if (builtinRegistry().count(n) && !state.disabledBuiltins.count(n)) {
            std::cout << "Builtin          " << n << "\n";
        } else if (isNativeCmdlet(n)) {
            std::cout << "Cmdlet           " << n << "\n";
        } else if (std::string p = platform::resolveExecutable(n); !p.empty()) {
            std::cout << "Application      " << p << "\n";
        } else {
            std::cerr << "Get-Command: The term '" << n << "' is not recognized.\n";
            rc = 1;
        }
    }
    return rc;
}

int cmdGetDate(const std::vector<std::string>& argv) {
    std::string fmt, ufmt;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-format" && i + 1 < argv.size()) fmt = argv[++i];
        else if (low == "-uformat" && i + 1 < argv.size()) ufmt = argv[++i];
    }
    std::time_t now = std::time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    char buf[128];
    if (!ufmt.empty()) {
        std::strftime(buf, sizeof(buf), ufmt.c_str(), &lt);
        std::cout << buf << "\n";
        return 0;
    }
    if (!fmt.empty()) {
        // Translate common .NET date tokens (yyyy, MM, dd, HH, mm, ss) cleanly.
        std::string out;
        auto pad2 = [](int v) { char b[8]; snprintf(b, sizeof(b), "%02d", v); return std::string(b); };
        auto pad4 = [](int v) { char b[16]; snprintf(b, sizeof(b), "%04d", v); return std::string(b); };
        for (size_t i = 0; i < fmt.size(); ) {
            if (fmt.compare(i, 4, "yyyy") == 0) { out += pad4(lt.tm_year + 1900); i += 4; }
            else if (fmt.compare(i, 2, "yy") == 0) { out += pad2((lt.tm_year + 1900) % 100); i += 2; }
            else if (fmt.compare(i, 2, "MM") == 0) { out += pad2(lt.tm_mon + 1); i += 2; }
            else if (fmt.compare(i, 2, "dd") == 0) { out += pad2(lt.tm_mday); i += 2; }
            else if (fmt.compare(i, 2, "HH") == 0) { out += pad2(lt.tm_hour); i += 2; }
            else if (fmt.compare(i, 2, "hh") == 0) { int h = lt.tm_hour % 12; out += pad2(h == 0 ? 12 : h); i += 2; }
            else if (fmt.compare(i, 2, "mm") == 0) { out += pad2(lt.tm_min); i += 2; }
            else if (fmt.compare(i, 2, "ss") == 0) { out += pad2(lt.tm_sec); i += 2; }
            else { out += fmt[i++]; }
        }
        std::cout << out << "\n";
        return 0;
    }
    std::strftime(buf, sizeof(buf), "%A, %B %d, %Y %H:%M:%S", &lt);
    std::cout << buf << "\n";
    return 0;
}

#ifndef _WIN32
static volatile sig_atomic_t g_pwshSigintFlag = 0;

struct ScopedPwshSigint {
    struct sigaction oldSa{};
    bool active = false;
    ScopedPwshSigint() {
        g_pwshSigintFlag = 0;
        if (sigaction(SIGINT, nullptr, &oldSa) == 0 && oldSa.sa_handler == SIG_IGN) {
            struct sigaction sa{};
            sa.sa_handler = [](int) { g_pwshSigintFlag = 1; };
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = 0;
            if (sigaction(SIGINT, &sa, &oldSa) == 0) active = true;
        }
    }
    ~ScopedPwshSigint() {
        if (active) sigaction(SIGINT, &oldSa, nullptr);
    }
    bool hit() const { return g_pwshSigintFlag != 0; }
};
#endif

int cmdStartSleep(const std::vector<std::string>& argv) {
    double secs = 0.0;
    bool hasVal = false;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-seconds" || low == "-s") && i + 1 < argv.size()) {
            secs = std::strtod(argv[++i].c_str(), nullptr); hasVal = true;
        } else if ((low == "-milliseconds" || low == "-m") && i + 1 < argv.size()) {
            secs = std::strtod(argv[++i].c_str(), nullptr) / 1000.0; hasVal = true;
        } else if (!argv[i].empty() && argv[i][0] != '-') {
            secs = std::strtod(argv[i].c_str(), nullptr); hasVal = true;
        }
    }
    if (!hasVal || secs <= 0) return 0;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds((long long)(secs * 1000.0));
#ifdef _WIN32
    int baseCtrlC = platform::ctrlCCount();
#else
    ScopedPwshSigint sigGuard;
#endif
    for (;;) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        std::this_thread::sleep_for(std::chrono::milliseconds(remMs > 50 ? 50 : remMs));
#ifdef _WIN32
        if (platform::ctrlCCount() != baseCtrlC) {
            std::cout << "\n" << std::flush;
            return 130;
        }
#else
        if (sigGuard.hit()) {
            std::cout << "\n" << std::flush;
            return 130;
        }
#endif
    }
    return 0;
}

int cmdStartProcess(const std::vector<std::string>& argv, ShellState& state) {
    std::string target;
    std::vector<std::string> extra;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-filepath" && i + 1 < argv.size()) target = argv[++i];
        else if (low == "-argumentlist" && i + 1 < argv.size()) extra.push_back(argv[++i]);
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (target.empty()) target = argv[i];
            else extra.push_back(argv[i]);
        }
    }
    if (target.empty()) { std::cerr << "Start-Process: missing -FilePath\n"; return 1; }
#ifdef _WIN32
    std::vector<std::string> cmd{"cmd.exe", "/c", "start", "", target};
    cmd.insert(cmd.end(), extra.begin(), extra.end());
    return runProgramForBuiltin(cmd, state, false);
#elif defined(__APPLE__)
    std::vector<std::string> cmd{"open", target};
    cmd.insert(cmd.end(), extra.begin(), extra.end());
    return runProgramForBuiltin(cmd, state, false);
#else
    std::vector<std::string> cmd{"xdg-open", target};
    return runProgramForBuiltin(cmd, state, false);
#endif
}

int cmdClipboard(const std::vector<std::string>& argv, ShellState& state, bool isSet) {
    if (!isSet) {
#ifdef _WIN32
        std::string ps = findPwshExecutable();
        if (ps.empty()) { std::cerr << "Get-Clipboard: PowerShell not found\n"; return 1; }
        return runProgramForBuiltin({ps, "-NoProfile", "-Command", "Get-Clipboard -Raw"}, state, false);
#elif defined(__APPLE__)
        return runProgramForBuiltin({"pbpaste"}, state, false);
#else
        if (!platform::resolveExecutable("wl-paste").empty()) return runProgramForBuiltin({"wl-paste"}, state, false);
        return runProgramForBuiltin({"xclip", "-selection", "clipboard", "-o"}, state, false);
#endif
    }
    std::string val;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-value" && i + 1 < argv.size()) val = argv[++i];
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (!val.empty()) val += " ";
            val += argv[i];
        }
    }
    if (val.empty() && !isatty(STDIN_FILENO)) {
        val = readStdinAll();
    }
#ifdef _WIN32
    std::string ps = findPwshExecutable();
    if (ps.empty()) return 1;
    return runProgramForBuiltin({ps, "-NoProfile", "-Command", "Set-Clipboard -Value " + psSingleQuote(val)}, state, false);
#elif defined(__APPLE__)
    return execSourceInState("printf '%s' " + psSingleQuote(val) + " | pbcopy", state, false);
#else
    std::string clip = !platform::resolveExecutable("wl-copy").empty() ? "wl-copy" : "xclip -selection clipboard";
    return execSourceInState("printf '%s' " + psSingleQuote(val) + " | " + clip, state, false);
#endif
}

int cmdInvokeWeb(const std::vector<std::string>& argv, ShellState& state) {
    std::string uri, method, outFile;
    std::vector<std::string> curlArgs{"curl", "-fsSL"};
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-uri" && i + 1 < argv.size()) uri = argv[++i];
        else if (low == "-method" && i + 1 < argv.size()) method = argv[++i];
        else if (low == "-outfile" && i + 1 < argv.size()) outFile = argv[++i];
        else if (low == "-usebasicparsing") {}
        else if (!argv[i].empty() && argv[i][0] != '-') { if (uri.empty()) uri = argv[i]; }
        else {
            // Complex flags (-Headers, -Body, -Credential, etc.): defer to real pwsh.
            int rc = 1;
            if (tryRunPwshFallback(argv, state, rc)) return rc;
        }
    }
    if (uri.empty()) { std::cerr << argv[0] << ": missing -Uri\n"; return 1; }
    if (!method.empty()) { curlArgs.push_back("-X"); curlArgs.push_back(method); }
    if (!outFile.empty()) { curlArgs.push_back("-o"); curlArgs.push_back(outFile); }
    curlArgs.push_back(uri);
    return runProgramForBuiltin(curlArgs, state, false);
}

std::string trimWs(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string stripQuotes(const std::string& s) {
    std::string t = trimWs(s);
    if (t.size() >= 2 && ((t.front() == '\'' && t.back() == '\'') ||
                          (t.front() == '"' && t.back() == '"'))) {
        return t.substr(1, t.size() - 2);
    }
    return t;
}

bool evalPsComparison(const std::string& lhs, const std::string& opRaw, const std::string& rhs) {
    std::string op = toLower(opRaw);
    bool caseSens = (!op.empty() && op[0] == '-' && op.size() > 2 && op[1] == 'c');
    if (caseSens) op = "-" + op.substr(2);
    else if (op.size() > 2 && op[0] == '-' && op[1] == 'i') op = "-" + op.substr(2);

    auto asNum = [](const std::string& s, double& out) -> bool {
        if (s.empty()) return false;
        char* end = nullptr;
        out = std::strtod(s.c_str(), &end);
        return end && *end == '\0';
    };
    double ln = 0, rn = 0;
    bool bothNum = asNum(lhs, ln) && asNum(rhs, rn);

    if (op == "-eq") return bothNum ? (ln == rn) : (caseSens ? (lhs == rhs) : ieq(lhs, rhs));
    if (op == "-ne") return bothNum ? (ln != rn) : !(caseSens ? (lhs == rhs) : ieq(lhs, rhs));
    if (op == "-gt") return bothNum ? (ln > rn) : (caseSens ? (lhs > rhs) : (toLower(lhs) > toLower(rhs)));
    if (op == "-ge") return bothNum ? (ln >= rn) : (caseSens ? (lhs >= rhs) : (toLower(lhs) >= toLower(rhs)));
    if (op == "-lt") return bothNum ? (ln < rn) : (caseSens ? (lhs < rhs) : (toLower(lhs) < toLower(rhs)));
    if (op == "-le") return bothNum ? (ln <= rn) : (caseSens ? (lhs <= rhs) : (toLower(lhs) <= toLower(rhs)));
    if (op == "-like" || op == "-notlike") {
        bool m = fnmatch(rhs.c_str(), lhs.c_str(), caseSens ? 0 : FNM_CASEFOLD) == 0;
        return (op == "-like") ? m : !m;
    }
    if (op == "-match" || op == "-notmatch") {
        bool m = false;
        try {
            std::regex re(rhs, caseSens ? std::regex::ECMAScript : (std::regex::ECMAScript | std::regex::icase));
            m = std::regex_search(lhs, re);
        } catch (...) {
            m = caseSens ? (lhs.find(rhs) != std::string::npos) : (toLower(lhs).find(toLower(rhs)) != std::string::npos);
        }
        return (op == "-match") ? m : !m;
    }
    return false;
}

int cmdConvertFromJson(const std::vector<std::string>& argv) {
    std::string input;
    for (size_t i = 1; i < argv.size(); i++) {
        if (ieq(argv[i], "-inputobject") && i + 1 < argv.size()) input = argv[++i];
        else if (!argv[i].empty() && argv[i][0] != '-') input = argv[i];
    }
    if (input.empty() && !isatty(STDIN_FILENO)) input = readStdinAll();
    Value v;
    if (!fromJson(input, v)) {
        std::cerr << "ConvertFrom-Json: invalid JSON input\n";
        return 1;
    }
    std::string rendered = renderText(v);
    std::cout << rendered;
    if (!rendered.empty() && rendered.back() != '\n') std::cout << "\n";
    return 0;
}

int cmdConvertToJson(const std::vector<std::string>& argv) {
    bool compress = false;
    std::vector<std::string> items;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-compress") compress = true;
        else if (low == "-depth" && i + 1 < argv.size()) { ++i; }
        else if (low == "-inputobject" && i + 1 < argv.size()) items.push_back(argv[++i]);
        else if (!argv[i].empty() && argv[i][0] != '-') items.push_back(argv[i]);
    }
    if (items.empty() && !isatty(STDIN_FILENO)) items = readStdinLines();
    Value out;
    if (items.size() == 1 && fromJson(items[0], out)) {
        std::cout << toJson(out, !compress) << "\n";
        return 0;
    }
    // Check if every line is `key=value` -> emit JSON object; else JSON array.
    bool allKv = !items.empty();
    for (const auto& ln : items) {
        size_t eq = ln.find('=');
        if (eq == std::string::npos || eq == 0) { allKv = false; break; }
    }
    if (allKv) {
        Value rec = Value::record();
        for (const auto& ln : items) {
            size_t eq = ln.find('=');
            std::string k = trimWs(ln.substr(0, eq));
            std::string val = trimWs(ln.substr(eq + 1));
            char* end = nullptr;
            long long iv = std::strtoll(val.c_str(), &end, 10);
            if (!val.empty() && end && *end == '\0') rec.set(k, Value::integer(iv));
            else if (ieq(val, "true")) rec.set(k, Value::boolean(true));
            else if (ieq(val, "false")) rec.set(k, Value::boolean(false));
            else rec.set(k, Value::str(val));
        }
        out = std::move(rec);
    } else if (items.size() == 1) {
        out = Value::str(items[0]);
    } else {
        std::vector<Value> lst;
        for (const auto& s : items) lst.push_back(Value::str(s));
        out = Value::makeList(std::move(lst));
    }
    std::cout << toJson(out, !compress) << "\n";
    return 0;
}

int cmdWhereObject(const std::vector<std::string>& argv) {
    std::string op, rhs, block;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if ((low == "-eq" || low == "-ne" || low == "-gt" || low == "-ge" ||
             low == "-lt" || low == "-le" || low == "-like" || low == "-notlike" ||
             low == "-match" || low == "-notmatch") && i + 1 < argv.size()) {
            op = low; rhs = argv[++i];
        } else if (low == "-filterscript" && i + 1 < argv.size()) {
            block = argv[++i];
        } else {
            if (!block.empty()) block += " ";
            block += argv[i];
        }
    }
    auto lines = readStdinLines();
    if (!op.empty()) {
        for (const auto& ln : lines) {
            if (evalPsComparison(ln, op, rhs)) std::cout << ln << "\n";
        }
        return 0;
    }
    std::string inner = trimWs(block);
    if (inner.size() >= 2 && inner.front() == '{' && inner.back() == '}')
        inner = trimWs(inner.substr(1, inner.size() - 2));
    // Parse simple `$_ <op> <val>` or `$_.Length <op> <N>` or `$_`
    static const std::regex kExprRe(R"(^\$(?:_|PSItem)(\.Length)?\s+(-[A-Za-z]+)\s+(.+)$)", std::regex::icase);
    std::smatch m;
    bool hasExpr = std::regex_match(inner, m, kExprRe);
    for (const auto& ln : lines) {
        if (hasExpr) {
            std::string lhsVal = m[1].matched ? std::to_string(ln.size()) : ln;
            std::string cop = m[2].str();
            std::string crhs = stripQuotes(m[3].str());
            if (evalPsComparison(lhsVal, cop, crhs)) std::cout << ln << "\n";
        } else if (!trimWs(ln).empty()) {
            std::cout << ln << "\n";
        }
    }
    return 0;
}

int cmdForEachObject(const std::vector<std::string>& argv) {
    std::string member, block;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-membername" && i + 1 < argv.size()) member = toLower(argv[++i]);
        else if (low == "-process" && i + 1 < argv.size()) block = argv[++i];
        else {
            if (!block.empty()) block += " ";
            block += argv[i];
        }
    }
    auto lines = readStdinLines();
    std::string inner = trimWs(block);
    if (inner.size() >= 2 && inner.front() == '{' && inner.back() == '}')
        inner = trimWs(inner.substr(1, inner.size() - 2));

    auto applyMember = [](const std::string& ln, const std::string& mem) -> std::string {
        if (mem == "toupper") { std::string r = ln; for (char& c : r) c = (char)std::toupper((unsigned char)c); return r; }
        if (mem == "tolower") return toLower(ln);
        if (mem == "trim") return trimWs(ln);
        if (mem == "length") return std::to_string(ln.size());
        return ln;
    };
    if (!member.empty()) {
        for (const auto& ln : lines) std::cout << applyMember(ln, member) << "\n";
        return 0;
    }

    static const std::regex kMemRe(R"(^\$(?:_|PSItem)\.([A-Za-z]+)(?:\(\))?$)", std::regex::icase);
    static const std::regex kMathRe(R"(^\$(?:_|PSItem)\s*([+\-*/%])\s*(-?\d+(?:\.\d+)?)$)", std::regex::icase);
    std::smatch m;
    for (const auto& ln : lines) {
        if (std::regex_match(inner, m, kMemRe)) {
            std::cout << applyMember(ln, toLower(m[1].str())) << "\n";
        } else if (std::regex_match(inner, m, kMathRe)) {
            double a = std::strtod(ln.c_str(), nullptr);
            double b = std::strtod(m[2].str().c_str(), nullptr);
            char op = m[1].str()[0];
            double res = a;
            if (op == '+') res = a + b;
            else if (op == '-') res = a - b;
            else if (op == '*') res = a * b;
            else if (op == '/' && b != 0) res = a / b;
            else if (op == '%' && b != 0) res = std::fmod(a, b);
            if (std::floor(res) == res && std::fabs(res) < 1e15) std::cout << (long long)res << "\n";
            else std::cout << res << "\n";
        } else if (inner.empty() || ieq(inner, "$_") || ieq(inner, "$psitem")) {
            std::cout << ln << "\n";
        } else {
            // Template substitution: replace `$_` / `$PSItem` inside string.
            std::string t = stripQuotes(inner);
            size_t p = 0;
            while ((p = t.find("$_", p)) != std::string::npos) {
                t.replace(p, 2, ln);
                p += ln.size();
            }
            std::cout << t << "\n";
        }
    }
    return 0;
}

int cmdGroupObject(const std::vector<std::string>& argv) {
    bool noElem = false;
    for (size_t i = 1; i < argv.size(); i++)
        if (ieq(argv[i], "-noelement")) noElem = true;
    std::map<std::string, size_t> counts;
    for (const auto& ln : readStdinLines()) counts[ln]++;
    std::cout << "Count Name\n----- ----\n";
    for (const auto& [k, v] : counts) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%5zu ", v);
        std::cout << buf << k << "\n";
    }
    (void)noElem;
    return 0;
}

int cmdGetUnique(const std::vector<std::string>& argv) {
    (void)argv;
    auto lines = readStdinLines();
    std::string prev;
    bool havePrev = false;
    for (const auto& ln : lines) {
        if (!havePrev || ln != prev) {
            std::cout << ln << "\n";
            prev = ln;
            havePrev = true;
        }
    }
    return 0;
}

int cmdGetRandom(const std::vector<std::string>& argv) {
    long long minV = 0, maxV = 2147483647LL;
    bool hasMin = false, hasMax = false;
    long long count = 1;
    std::vector<std::string> items;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-minimum" && i + 1 < argv.size()) { minV = std::strtoll(argv[++i].c_str(), nullptr, 10); hasMin = true; }
        else if (low == "-maximum" && i + 1 < argv.size()) { maxV = std::strtoll(argv[++i].c_str(), nullptr, 10); hasMax = true; }
        else if (low == "-count" && i + 1 < argv.size()) { count = std::max(1LL, std::strtoll(argv[++i].c_str(), nullptr, 10)); }
        else if (low == "-inputobject" && i + 1 < argv.size()) { items.push_back(argv[++i]); }
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (!hasMax) { maxV = std::strtoll(argv[i].c_str(), nullptr, 10); hasMax = true; }
            else items.push_back(argv[i]);
        }
    }
    static std::mt19937_64 rng(std::random_device{}());
    if (items.empty() && !hasMin && !hasMax && !isatty(STDIN_FILENO)) items = readStdinLines();
    if (!items.empty()) {
        std::uniform_int_distribution<size_t> dist(0, items.size() - 1);
        for (long long k = 0; k < count; k++) std::cout << items[dist(rng)] << "\n";
        return 0;
    }
    if (maxV <= minV) maxV = minV + 1;
    std::uniform_int_distribution<long long> dist(minV, maxV - 1);
    for (long long k = 0; k < count; k++) std::cout << dist(rng) << "\n";
    return 0;
}

int cmdNewGuid() {
    static std::mt19937_64 rng(std::random_device{}());
    uint64_t a = rng(), b = rng();
    uint32_t d1 = (uint32_t)(a >> 32);
    uint16_t d2 = (uint16_t)((a >> 16) & 0xFFFF);
    uint16_t d3 = (uint16_t)(((a & 0x0FFF) | 0x4000)); // version 4
    uint16_t d4 = (uint16_t)(((b >> 48) & 0x3FFF) | 0x8000); // variant 1
    uint64_t d5 = b & 0xFFFFFFFFFFFFULL;
    char buf[40];
    snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx",
             d1, d2, d3, d4, (unsigned long long)d5);
    std::cout << buf << "\n";
    return 0;
}

int cmdReadHost(const std::vector<std::string>& argv) {
    std::string prompt;
    for (size_t i = 1; i < argv.size(); i++) {
        if (ieq(argv[i], "-prompt") && i + 1 < argv.size()) prompt = argv[++i];
        else if (ieq(argv[i], "-assecurestring")) {}
        else if (!argv[i].empty() && argv[i][0] != '-') {
            if (!prompt.empty()) prompt += " ";
            prompt += argv[i];
        }
    }
    if (!prompt.empty()) { std::cerr << prompt << ": "; std::cerr.flush(); }
    std::string line;
    if (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::cout << line << "\n";
    }
    return 0;
}

int cmdGetFileHash(const std::vector<std::string>& argv, ShellState& state) {
    std::string algo = "SHA256", path;
    for (size_t i = 1; i < argv.size(); i++) {
        std::string low = toLower(argv[i]);
        if (low == "-algorithm" && i + 1 < argv.size()) algo = toLower(argv[++i]);
        else if ((low == "-path" || low == "-literalpath") && i + 1 < argv.size()) path = argv[++i];
        else if (!argv[i].empty() && argv[i][0] != '-') path = argv[i];
    }
    if (path.empty()) { std::cerr << "Get-FileHash: missing -Path\n"; return 1; }
    std::string p = normalizePathArg(path);
#ifdef _WIN32
    int rc = 1;
    if (tryRunPwshFallback(argv, state, rc)) return rc;
    std::string calgo = "SHA256";
    if (ieq(algo, "md5")) calgo = "MD5";
    else if (ieq(algo, "sha1")) calgo = "SHA1";
    else if (ieq(algo, "sha512")) calgo = "SHA512";
    return runProgramForBuiltin({"certutil", "-hashfile", p, calgo}, state, false);
#else
    if (ieq(algo, "md5") && !platform::resolveExecutable("md5").empty())
        return runProgramForBuiltin({"md5", "-q", p}, state, false);
    if (ieq(algo, "md5") && !platform::resolveExecutable("md5sum").empty())
        return runProgramForBuiltin({"md5sum", p}, state, false);
    std::string bits = "256";
    if (ieq(algo, "sha1")) bits = "1";
    else if (ieq(algo, "sha384")) bits = "384";
    else if (ieq(algo, "sha512")) bits = "512";
    if (!platform::resolveExecutable("shasum").empty())
        return runProgramForBuiltin({"shasum", "-a", bits, p}, state, false);
    return runProgramForBuiltin({"sha256sum", p}, state, false);
#endif
}

int cmdFormatTableOrList(const std::vector<std::string>& argv, ShellState& state, bool isList) {
    // If explicit property formatting is requested and pwsh is available, defer.
    if (argv.size() > 1 && !findPwshExecutable().empty()) {
        int rc = 1;
        if (tryRunPwshFallback(argv, state, rc)) return rc;
    }
    std::string data = readStdinAll();
    if (data.empty()) return 0;
    Value v = parseLegacyText(data);
    if (isList && v.isRecord()) {
        for (size_t i = 0; i < v.recSize(); i++)
            std::cout << v.recKeys[i] << " : " << v.recVals[i].asString() << "\n";
        return 0;
    }
    std::string out = renderText(v);
    std::cout << out;
    if (!out.empty() && out.back() != '\n') std::cout << "\n";
    return 0;
}

} // namespace

std::string lookupEnvCaseInsensitive(const std::string& name, const ShellState& state, bool* foundOut) {
    if (foundOut) *foundOut = false;
    if (name.empty()) return "";
    if (auto it = state.vars.find(name); it != state.vars.end()) {
        if (foundOut) *foundOut = true;
        return it->second;
    }
    if (const char* v = getenv(name.c_str())) {
        if (foundOut) *foundOut = true;
        return v;
    }
    for (const auto& kv : state.vars) {
        if (ieq(kv.first, name)) {
            if (foundOut) *foundOut = true;
            return kv.second;
        }
    }
    if (environ) {
        for (char** ep = environ; *ep; ep++) {
            const char* eq = std::strchr(*ep, '=');
            if (!eq) continue;
            std::string k(*ep, (size_t)(eq - *ep));
            if (ieq(k, name)) {
                if (foundOut) *foundOut = true;
                return eq + 1;
            }
        }
    }
    return "";
}

std::string defaultProfilePath() {
    const char* h = getenv("HOME");
    std::string home = h ? h : "";
#ifdef _WIN32
    std::vector<std::string> cands = {
        home + "/Documents/PowerShell/Microsoft.PowerShell_profile.ps1",
        home + "/OneDrive/Documents/PowerShell/Microsoft.PowerShell_profile.ps1",
        home + "/Documents/WindowsPowerShell/Microsoft.PowerShell_profile.ps1",
        home + "/OneDrive/Documents/WindowsPowerShell/Microsoft.PowerShell_profile.ps1",
    };
    for (const auto& c : cands) {
        struct stat st{};
        if (::stat(c.c_str(), &st) == 0) return c;
    }
    return cands[0];
#else
    return home + "/.config/powershell/Microsoft.PowerShell_profile.ps1";
#endif
}

std::string findPwshExecutable() {
    std::string p = platform::resolveExecutable("pwsh");
    if (!p.empty()) return p;
#ifdef _WIN32
    p = platform::resolveExecutable("powershell");
    if (!p.empty()) return p;
#endif
    return "";
}

bool tryHandleAssignment(const std::vector<std::string>& rawWords, ShellState& state, int& rcOut) {
    if (!arkcompat::pwshEnabled() || rawWords.empty()) return false;
    // Strip quote sentinels only to inspect the LHS token structure; never match quoted "$foo".
    const std::string& w0 = rawWords[0];
    if (w0.size() < 2 || w0[0] != '$') return false;

    auto isIdentChar = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };

    // Two forms:
    //   Form A (spaced):   `$env:FOO = bar`  /  `$env:FOO += ;bar`  /  `$x = 42`
    //   Form B (compact):  `$env:FOO=bar`    /  `$env:FOO+=;bar`
    std::string lhs, op, rhsRaw;
    if (rawWords.size() >= 2 && (rawWords[1] == "=" || rawWords[1] == "+=")) {
        lhs = w0.substr(1);
        op = rawWords[1];
        for (size_t i = 2; i < rawWords.size(); i++) {
            if (i > 2) rhsRaw += " ";
            rhsRaw += rawWords[i];
        }
    } else if (rawWords.size() == 1) {
        size_t eq = w0.find('=');
        if (eq == std::string::npos || eq < 2) return false;
        if (w0[eq - 1] == '+') {
            lhs = w0.substr(1, eq - 2);
            op = "+=";
        } else {
            lhs = w0.substr(1, eq - 1);
            op = "=";
        }
        rhsRaw = w0.substr(eq + 1);
    } else {
        return false;
    }

    bool isEnv = false;
    std::string varName = lhs;
    if (lhs.size() > 4 && toLower(lhs.substr(0, 4)) == "env:") {
        isEnv = true;
        varName = lhs.substr(4);
    }
    if (varName.empty() || !(std::isalpha((unsigned char)varName[0]) || varName[0] == '_')) return false;
    for (char c : varName) if (!isIdentChar(c)) return false;

    bool isNullRhs = ieq(rhsRaw, "$null");
    std::string val = isNullRhs ? "" : expandWordMut(rhsRaw, state);
    // Strip outer quote sentinels produced by expandWordMut
    std::string cleanVal;
    for (size_t i = 0; i < val.size(); i++) {
        char c = val[i];
        if (c == '\x05' && i + 1 < val.size()) { cleanVal += (char)((unsigned char)val[++i] - 0x40); continue; }
        if (c != '\x01' && c != '\x02' && c != '\x1a' && c != '\x1c' && c != '\x1b') cleanVal += c;
    }

    if (isEnv) {
        std::string key = resolveCanonicalEnvKey(varName, state);
        if (isNullRhs && op == "=") {
            state.vars.erase(key);
            state.exportedVars.erase(key);
            ::unsetenv(key.c_str());
        } else {
            std::string next = (op == "+=") ? (lookupEnvCaseInsensitive(key, state) + cleanVal) : cleanVal;
            state.vars[key] = next;
            state.exportedVars.insert(key);
            ::setenv(key.c_str(), next.c_str(), 1);
        }
        rcOut = 0;
        return true;
    }

    // Scalar PowerShell `$var = value` assignment
    if (isNullRhs && op == "=") {
        state.vars.erase(varName);
    } else {
        std::string prev = state.vars.count(varName) ? state.vars[varName] : "";
        std::string next = (op == "+=") ? (prev + cleanVal) : cleanVal;
        state.vars[varName] = next;
        if (state.exportedVars.count(varName)) ::setenv(varName.c_str(), next.c_str(), 1);
    }
    rcOut = 0;
    return true;
}

bool isNativeCmdlet(const std::string& name) {
    if (!arkcompat::pwshEnabled()) return false;
    return !canonicalNativeCmdlet(name).empty();
}

int runNativeCmdlet(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.empty()) return 0;
    std::string c = canonicalNativeCmdlet(argv[0]);
    if (c == "get-location")  return builtinRegistry().at("pwd")({"pwd"}, state);
    if (c == "set-location") {
        std::string dest;
        for (size_t i = 1; i < argv.size(); i++) {
            if ((ieq(argv[i], "-path") || ieq(argv[i], "-literalpath")) && i + 1 < argv.size()) dest = argv[++i];
            else if (!argv[i].empty() && argv[i][0] != '-') dest = argv[i];
        }
        return dest.empty() ? builtinRegistry().at("cd")({"cd"}, state)
                            : builtinRegistry().at("cd")({"cd", dest}, state);
    }
    if (c == "push-location") {
        std::vector<std::string> a{"pushd"};
        for (size_t i = 1; i < argv.size(); i++) if (!ieq(argv[i], "-path")) a.push_back(argv[i]);
        return builtinRegistry().at("pushd")(a, state);
    }
    if (c == "pop-location")  return builtinRegistry().at("popd")({"popd"}, state);
    if (c == "get-childitem") return cmdGetChildItem(argv, state);
    if (c == "get-content")   return cmdGetContent(argv);
    if (c == "set-content")   return cmdWriteContent(argv, false);
    if (c == "add-content")   return cmdWriteContent(argv, true);
    if (c == "new-item")      return cmdNewItem(argv);
    if (c == "remove-item")   return cmdRemoveItem(argv, state);
    if (c == "copy-item")     return cmdCopyOrMoveItem(argv, false);
    if (c == "move-item")     return cmdCopyOrMoveItem(argv, true);
    if (c == "rename-item")   return cmdRenameItem(argv);
    if (c == "test-path")     return cmdTestPath(argv, state);
    if (c == "resolve-path")  return cmdResolvePath(argv);
    if (c == "split-path")    return cmdSplitPath(argv);
    if (c == "join-path")     return cmdJoinPath(argv);
    if (c == "write-output") {
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-inputobject") || ieq(argv[i], "-noenumerate")) continue;
            std::cout << argv[i] << "\n";
        }
        return 0;
    }
    if (c == "write-host")    return cmdWriteHost(argv);
    if (c == "write-error") {
        std::cerr << "\x1b[91m";
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-message")) continue;
            if (i > 1) std::cerr << " ";
            std::cerr << argv[i];
        }
        std::cerr << "\x1b[0m\n";
        return 1;
    }
    if (c == "write-warning") {
        std::cerr << "\x1b[93mWARNING: ";
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-message")) continue;
            if (i > 1) std::cerr << " ";
            std::cerr << argv[i];
        }
        std::cerr << "\x1b[0m\n";
        return 0;
    }
    if (c == "select-string")  return cmdSelectString(argv);
    if (c == "select-object")  return cmdSelectObject(argv);
    if (c == "sort-object")    return cmdSortObject(argv);
    if (c == "measure-object") return cmdMeasureObject(argv);
    if (c == "where-object")   return cmdWhereObject(argv);
    if (c == "foreach-object") return cmdForEachObject(argv);
    if (c == "group-object")   return cmdGroupObject(argv);
    if (c == "get-unique")     return cmdGetUnique(argv);
    if (c == "convertfrom-json") return cmdConvertFromJson(argv);
    if (c == "convertto-json")   return cmdConvertToJson(argv);
    if (c == "format-table")     return cmdFormatTableOrList(argv, state, false);
    if (c == "format-list")      return cmdFormatTableOrList(argv, state, true);
    if (c == "invoke-expression") {
        std::string expr;
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-command")) continue;
            if (!expr.empty()) expr += " ";
            expr += argv[i];
        }
        if (expr.empty()) return 0;
        return execPwshSource(expr, state);
    }
    if (c == "read-host")      return cmdReadHost(argv);
    if (c == "get-random")     return cmdGetRandom(argv);
    if (c == "new-guid")       return cmdNewGuid();
    if (c == "get-filehash")   return cmdGetFileHash(argv, state);
    if (c == "get-process" || c == "stop-process" || c == "get-service") {
        int rc = 1;
        if (tryRunPwshFallback(argv, state, rc)) return rc;
#ifndef _WIN32
        if (c == "get-process") return runProgramForBuiltin({"ps", "-ef"}, state, false);
#endif
        std::cerr << argv[0] << ": requires pwsh/powershell\n";
        return 127;
    }
    if (c == "out-null") {
        if (!isatty(STDIN_FILENO)) (void)readStdinAll();
        return 0;
    }
    if (c == "out-file")       return cmdWriteContent(argv, false);
    if (c == "tee-object") {
        std::string fp;
        bool append = false;
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-filepath") && i + 1 < argv.size()) fp = argv[++i];
            else if (ieq(argv[i], "-append")) append = true;
            else if (!argv[i].empty() && argv[i][0] != '-') fp = argv[i];
        }
        std::ofstream out;
        if (!fp.empty()) out.open(normalizePathArg(fp), append ? (std::ios::out | std::ios::app) : (std::ios::out | std::ios::trunc));
        for (const auto& line : readStdinLines()) {
            std::cout << line << "\n";
            if (out.is_open()) out << line << "\n";
        }
        return 0;
    }
    if (c == "clear-host")    return builtinRegistry().at("clear")({"clear"}, state);
    if (c == "get-command")   return cmdGetCommand(argv, state);
    if (c == "get-item") {
        std::string target = argv.size() > 1 ? argv[1] : ".";
        if (argv.size() > 2 && ieq(argv[1], "-path")) target = argv[2];
        std::string envName;
        if (isEnvDrivePath(target, envName)) {
            bool found = false;
            std::string val = lookupEnvCaseInsensitive(envName, state, &found);
            if (!found) { std::cerr << "Get-Item: Cannot find Env:" << envName << "\n"; return 1; }
            std::cout << envName << "=" << val << "\n";
            return 0;
        }
        return cmdGetChildItem({"Get-ChildItem", target}, state);
    }
    if (c == "get-variable") {
        std::string name;
        bool valOnly = false;
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-name") && i + 1 < argv.size()) name = argv[++i];
            else if (ieq(argv[i], "-valueonly")) valOnly = true;
            else if (!argv[i].empty() && argv[i][0] != '-') name = argv[i];
        }
        if (name.empty()) {
            for (const auto& [k, v] : state.vars) std::cout << k << "=" << v << "\n";
            return 0;
        }
        auto it = state.vars.find(name);
        if (it == state.vars.end()) { std::cerr << "Get-Variable: Cannot find variable '" << name << "'\n"; return 1; }
        if (valOnly) std::cout << it->second << "\n";
        else std::cout << it->first << "=" << it->second << "\n";
        return 0;
    }
    if (c == "set-variable") {
        std::string name, val;
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-name") && i + 1 < argv.size()) name = argv[++i];
            else if (ieq(argv[i], "-value") && i + 1 < argv.size()) val = argv[++i];
            else if (!argv[i].empty() && argv[i][0] != '-') {
                if (name.empty()) name = argv[i];
                else val = argv[i];
            }
        }
        if (name.empty()) { std::cerr << "Set-Variable: missing -Name\n"; return 1; }
        state.vars[name] = val;
        if (state.exportedVars.count(name)) ::setenv(name.c_str(), val.c_str(), 1);
        return 0;
    }
    if (c == "remove-variable") {
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-name")) continue;
            if (!argv[i].empty() && argv[i][0] != '-') state.vars.erase(argv[i]);
        }
        return 0;
    }
    if (c == "get-alias") {
        if (argv.size() <= 1) {
            for (const auto& [k, v] : state.aliases) std::cout << k << " -> " << v << "\n";
            return 0;
        }
        std::string n = (argv.size() > 2 && ieq(argv[1], "-name")) ? argv[2] : argv[1];
        if (auto it = state.aliases.find(n); it != state.aliases.end()) {
            std::cout << it->first << " -> " << it->second << "\n";
            return 0;
        }
        std::cerr << "Get-Alias: alias '" << n << "' not found\n";
        return 1;
    }
    if (c == "set-alias") {
        std::string name, val;
        for (size_t i = 1; i < argv.size(); i++) {
            if (ieq(argv[i], "-name") && i + 1 < argv.size()) name = argv[++i];
            else if (ieq(argv[i], "-value") && i + 1 < argv.size()) val = argv[++i];
            else if (!argv[i].empty() && argv[i][0] != '-') {
                if (name.empty()) name = argv[i];
                else val = argv[i];
            }
        }
        if (name.empty() || val.empty()) { std::cerr << "Set-Alias: missing -Name or -Value\n"; return 1; }
        state.aliases[name] = val;
        return 0;
    }
    if (c == "get-date")          return cmdGetDate(argv);
    if (c == "start-sleep")       return cmdStartSleep(argv);
    if (c == "start-process")     return cmdStartProcess(argv, state);
    if (c == "get-clipboard")     return cmdClipboard(argv, state, false);
    if (c == "set-clipboard")     return cmdClipboard(argv, state, true);
    if (c == "get-history")       return builtinRegistry().at("history")({"history"}, state);
    if (c == "invoke-webrequest" || c == "invoke-restmethod") return cmdInvokeWeb(argv, state);
    return 1;
}

bool looksLikeCmdletOrDotNet(const std::string& cmd) {
    if (cmd.empty()) return false;
    // Static .NET call, e.g. [Environment]::GetFolderPath('Desktop') or [System.Guid]::NewGuid()
    if (cmd[0] == '[' && cmd.find("::") != std::string::npos) return true;
    // Approved PowerShell Verb-Noun cmdlet (case-insensitive)
    size_t dash = cmd.find('-');
    if (dash != std::string::npos && dash >= 2 && dash + 2 <= cmd.size()) {
        std::string verb = toLower(cmd.substr(0, dash));
        std::string noun = cmd.substr(dash + 1);
        if (approvedVerbs().count(verb) > 0 && std::isalpha((unsigned char)noun[0])) {
            bool ok = true;
            for (char c : noun) {
                if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-')) { ok = false; break; }
            }
            if (ok) return true;
        }
    }
    return false;
}

bool tryRunPwshFallback(const std::vector<std::string>& argv, ShellState& state, int& rcOut) {
    if (!arkcompat::pwshEnabled() || argv.empty()) return false;
    if (!looksLikeCmdletOrDotNet(argv[0])) return false;
    std::string psExe = findPwshExecutable();
    if (psExe.empty()) return false;
    std::string cmdline = buildPwshCommandLine(argv);
    rcOut = runProgramForBuiltin({psExe, "-NoProfile", "-Command", cmdline}, state, false);
    return true;
}

// ── PowerShell syntax auto-detection & stateful execution ───────────────────

namespace {

// Strip content inside single/double quotes (replacing with spaces) so syntax
// pattern checks never false-trigger on string literals like `echo "@{a=1}"`.
std::string maskQuotedContent(const std::string& src) {
    std::string out = src;
    bool inSq = false, inDq = false;
    for (size_t i = 0; i < out.size(); i++) {
        char c = out[i];
        if (!inSq && !inDq && c == '\\' && i + 1 < out.size()) { i++; continue; }
        if (!inDq && c == '\'') { inSq = !inSq; continue; }
        if (!inSq && c == '"') { inDq = !inDq; continue; }
        if (inSq || inDq) out[i] = ' ';
    }
    return out;
}

bool hasWordToken(const std::string& text, const std::string& word) {
    size_t pos = 0;
    while ((pos = text.find(word, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !(std::isalnum((unsigned char)text[pos - 1]) || text[pos - 1] == '_' || text[pos - 1] == '-');
        size_t end = pos + word.size();
        bool rightOk = (end >= text.size()) || !(std::isalnum((unsigned char)text[end]) || text[end] == '_' || text[end] == '-');
        if (leftOk && rightOk) return true;
        pos = end;
    }
    return false;
}

std::string firstWordOf(const std::string& src) {
    size_t i = src.find_first_not_of(" \t\r\n");
    if (i == std::string::npos) return "";
    size_t j = i;
    while (j < src.size() && !std::isspace((unsigned char)src[j]) &&
           src[j] != ';' && src[j] != '|' && src[j] != '(') j++;
    return src.substr(i, j - i);
}

// Native pure-C++ evaluator fallback for common PowerShell expressions/blocks
// when neither `pwsh` nor `powershell` is installed on the host.
std::string evalNativePsAtom(const std::string& raw, ShellState& state) {
    std::string t = trimWs(raw);
    if (t.empty()) return "";
    if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') return t.substr(1, t.size() - 2);
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') {
        std::string inner = t.substr(1, t.size() - 2);
        // Simple $var and $env:VAR interpolation inside double quotes
        std::string out;
        for (size_t i = 0; i < inner.size(); ) {
            if (inner[i] == '$' && i + 1 < inner.size()) {
                size_t j = i + 1;
                if (inner.size() - j > 4 && ieq(inner.substr(j, 4), "env:")) {
                    j += 4;
                    size_t k = j;
                    while (k < inner.size() && (std::isalnum((unsigned char)inner[k]) || inner[k] == '_')) k++;
                    out += lookupEnvCaseInsensitive(inner.substr(j, k - j), state);
                    i = k; continue;
                }
                while (j < inner.size() && (std::isalnum((unsigned char)inner[j]) || inner[j] == '_')) j++;
                if (j > i + 1) {
                    std::string vn = inner.substr(i + 1, j - i - 1);
                    if (auto it = state.vars.find(vn); it != state.vars.end()) out += it->second;
                    else if (const char* ev = getenv(vn.c_str())) out += ev;
                    i = j; continue;
                }
            }
            out += inner[i++];
        }
        return out;
    }
    if (t[0] == '$' && t.size() > 1) {
        std::string name = t.substr(1);
        if (name.size() > 4 && ieq(name.substr(0, 4), "env:"))
            return lookupEnvCaseInsensitive(name.substr(4), state);
        if (ieq(name, "true")) return "True";
        if (ieq(name, "false")) return "False";
        if (ieq(name, "null")) return "";
        if (auto it = state.vars.find(name); it != state.vars.end()) return it->second;
        if (const char* ev = getenv(name.c_str())) return ev;
        return "";
    }
    return t;
}

// Wrap unquoted PowerShell `{ ... }` scriptblocks in single quotes so Ark's
// POSIX expander doesn't glob-expand `*` or substitute `$_` inside them.
std::string quotePsScriptBlocksForArk(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    bool inSq = false, inDq = false;
    for (size_t i = 0; i < s.size(); ) {
        char c = s[i];
        if (!inSq && !inDq && c == '{') {
            int depth = 1;
            size_t j = i + 1;
            while (j < s.size() && depth > 0) {
                if (s[j] == '{') depth++;
                else if (s[j] == '}') depth--;
                j++;
            }
            if (depth == 0) {
                std::string blk = s.substr(i, j - i);
                out += '\'';
                for (char bc : blk) {
                    if (bc == '\'') out += "'\\''";
                    else out += bc;
                }
                out += '\'';
                i = j;
                continue;
            }
        }
        if (!inDq && c == '\'') inSq = !inSq;
        else if (!inSq && c == '"') inDq = !inDq;
        out += c;
        i++;
    }
    return out;
}

bool tryEvalNativePwshFallback(const std::string& src, ShellState& state, int& rcOut) {
    std::string t = trimWs(src);
    if (t.empty()) { rcOut = 0; return true; }

    // 1. Range pipeline `A..B | ...` or bare `A..B`
    static const std::regex kRangePipeRe(R"(^(-?\d+)\.\.(-?\d+)(?:\s*\|\s*(.+))?$)");
    std::smatch m;
    if (std::regex_match(t, m, kRangePipeRe)) {
        long long a = std::strtoll(m[1].str().c_str(), nullptr, 10);
        long long b = std::strtoll(m[2].str().c_str(), nullptr, 10);
        long long step = (a <= b) ? 1 : -1;
        if (!m[3].matched) {
            for (long long v = a; ; v += step) {
                std::cout << v << "\n";
                if (v == b) break;
            }
            rcOut = 0;
            return true;
        }
        // Feed range into Ark's native pipeline (Where-Object / ForEach-Object / Measure-Object / etc.)
        std::ostringstream gen;
        gen << "printf '%s\\n'";
        for (long long v = a; ; v += step) {
            gen << " " << v;
            if (v == b) break;
        }
        gen << " | " << quotePsScriptBlocksForArk(m[3].str());
        rcOut = execSourceInState(gen.str(), state, false);
        return true;
    }

    // 2. String/var method call: `"abc".ToUpper()`, `'  hi  '.Trim()`, `$x.ToLower()`, `$x.Length`
    static const std::regex kMethodRe(R"(^(\"[^\"]*\"|'[^']*'|\$[A-Za-z_][A-Za-z0-9_:]*)\.([A-Za-z]+)(?:\(([^)]*)\))?$)");
    if (std::regex_match(t, m, kMethodRe)) {
        std::string base = evalNativePsAtom(m[1].str(), state);
        std::string meth = toLower(m[2].str());
        std::string arg = m[3].matched ? stripQuotes(m[3].str()) : "";
        if (meth == "toupper") { for (char& c : base) c = (char)std::toupper((unsigned char)c); std::cout << base << "\n"; rcOut = 0; return true; }
        if (meth == "tolower") { std::cout << toLower(base) << "\n"; rcOut = 0; return true; }
        if (meth == "trim")    { std::cout << trimWs(base) << "\n"; rcOut = 0; return true; }
        if (meth == "length")  { std::cout << base.size() << "\n"; rcOut = 0; return true; }
        if (meth == "split" && !arg.empty()) {
            size_t pos = 0;
            while (pos <= base.size()) {
                size_t p = base.find(arg, pos);
                std::cout << (p == std::string::npos ? base.substr(pos) : base.substr(pos, p - pos)) << "\n";
                if (p == std::string::npos) break;
                pos = p + arg.size();
            }
            rcOut = 0; return true;
        }
    }

    // 3. Static .NET `[math]::Fn(args)` & `[guid]::NewGuid()` & `[Environment]::Prop`
    static const std::regex kDotNetRe(R"(^\[([A-Za-z0-9_.]+)\]::([A-Za-z0-9_]+)(?:\(([^)]*)\))?$)");
    if (std::regex_match(t, m, kDotNetRe)) {
        std::string type = toLower(m[1].str());
        std::string mem = toLower(m[2].str());
        std::string args = m[3].matched ? trimWs(m[3].str()) : "";
        if (type == "math" || type == "system.math") {
            if (mem == "pi") { std::cout << "3.14159265358979\n"; rcOut = 0; return true; }
            double a = std::strtod(args.c_str(), nullptr);
            double res = 0; bool ok = true;
            if (mem == "sqrt") res = std::sqrt(a);
            else if (mem == "abs") res = std::fabs(a);
            else if (mem == "floor") res = std::floor(a);
            else if (mem == "ceiling") res = std::ceil(a);
            else if (mem == "round") res = std::round(a);
            else if (mem == "pow") {
                size_t comma = args.find(',');
                if (comma != std::string::npos) res = std::pow(a, std::strtod(args.c_str() + comma + 1, nullptr));
                else ok = false;
            } else ok = false;
            if (ok) {
                if (std::floor(res) == res && std::fabs(res) < 1e15) std::cout << (long long)res << "\n";
                else std::cout << res << "\n";
                rcOut = 0; return true;
            }
        }
        if ((type == "guid" || type == "system.guid") && mem == "newguid") {
            rcOut = cmdNewGuid(); return true;
        }
        if (type == "environment" || type == "system.environment") {
            if (mem == "machinename") { char h[256]{}; gethostname(h, sizeof(h) - 1); std::cout << h << "\n"; rcOut = 0; return true; }
            if (mem == "username") { const char* u = getenv("USER"); std::cout << (u ? u : "") << "\n"; rcOut = 0; return true; }
            if (mem == "currentdirectory") { std::cout << state.cwd << "\n"; rcOut = 0; return true; }
        }
    }

    // 4. Format operator: `"Hello {0}, {1}" -f "A", "B"`
    static const std::regex kFmtRe(R"(^(\"[^\"]*\"|'[^']*')\s+-f\s+(.+)$)", std::regex::icase);
    if (std::regex_match(t, m, kFmtRe)) {
        std::string fmt = evalNativePsAtom(m[1].str(), state);
        std::string rhs = m[2].str();
        std::vector<std::string> vals;
        std::string cur; bool inQ = false; char qc = 0;
        for (char c : rhs) {
            if (!inQ && (c == '\'' || c == '"')) { inQ = true; qc = c; cur += c; }
            else if (inQ && c == qc) { inQ = false; cur += c; }
            else if (!inQ && c == ',') { vals.push_back(evalNativePsAtom(cur, state)); cur.clear(); }
            else cur += c;
        }
        if (!trimWs(cur).empty()) vals.push_back(evalNativePsAtom(cur, state));
        for (size_t idx = 0; idx < vals.size(); idx++) {
            std::string tok = "{" + std::to_string(idx) + "}";
            size_t p = 0;
            while ((p = fmt.find(tok, p)) != std::string::npos) {
                fmt.replace(p, tok.size(), vals[idx]);
                p += vals[idx].size();
            }
        }
        std::cout << fmt << "\n";
        rcOut = 0;
        return true;
    }

    // 5. Hashtable literal `@{ k = v; ... }` (optionally `| ConvertTo-Json`)
    static const std::regex kHashRe(R"(^@\{([^}]*)\}(?:\s*\|\s*(ConvertTo-Json.*))?$)", std::regex::icase);
    if (std::regex_match(t, m, kHashRe)) {
        std::string body = m[1].str();
        Value rec = Value::record();
        size_t pos = 0;
        while (pos <= body.size()) {
            size_t semi = body.find(';', pos);
            std::string pair = trimWs(semi == std::string::npos ? body.substr(pos) : body.substr(pos, semi - pos));
            size_t eq = pair.find('=');
            if (eq != std::string::npos) {
                std::string k = stripQuotes(pair.substr(0, eq));
                std::string vs = evalNativePsAtom(pair.substr(eq + 1), state);
                char* end = nullptr;
                long long iv = std::strtoll(vs.c_str(), &end, 10);
                if (!vs.empty() && end && *end == '\0') rec.set(k, Value::integer(iv));
                else rec.set(k, Value::str(vs));
            }
            if (semi == std::string::npos) break;
            pos = semi + 1;
        }
        if (m[2].matched) {
            bool compress = toLower(m[2].str()).find("-compress") != std::string::npos;
            std::cout << toJson(rec, !compress) << "\n";
        } else {
            std::cout << renderText(rec) << "\n";
        }
        rcOut = 0;
        return true;
    }

    // 6. Simple `if (LHS -op RHS) { BODY } [else { ELSEBODY }]`
    static const std::regex kIfRe(R"(^if\s*\(\s*([^)]+?)\s+(-[A-Za-z]+)\s+([^)]+?)\s*\)\s*\{([^}]*)\}(?:\s*else\s*\{([^}]*)\})?$)", std::regex::icase);
    if (std::regex_match(t, m, kIfRe)) {
        std::string lv = evalNativePsAtom(m[1].str(), state);
        std::string rv = evalNativePsAtom(m[3].str(), state);
        bool cond = evalPsComparison(lv, m[2].str(), rv);
        std::string branch = cond ? trimWs(m[4].str()) : (m[5].matched ? trimWs(m[5].str()) : "");
        rcOut = branch.empty() ? 0 : execPwshSource(branch, state);
        return true;
    }

    // 7. Simple `foreach ($var in A..B) { BODY }` or `foreach ($var in a, b, c) { BODY }`
    static const std::regex kForeachRe(R"(^foreach\s*\(\s*\$([A-Za-z_][A-Za-z0-9_]*)\s+in\s+([^)]+)\)\s*\{([^}]*)\}$)", std::regex::icase);
    if (std::regex_match(t, m, kForeachRe)) {
        std::string varName = m[1].str();
        std::string listRaw = trimWs(m[2].str());
        std::string body = trimWs(m[3].str());
        std::vector<std::string> elems;
        static const std::regex kRng(R"(^(-?\d+)\.\.(-?\d+)$)");
        std::smatch rm;
        if (std::regex_match(listRaw, rm, kRng)) {
            long long a = std::strtoll(rm[1].str().c_str(), nullptr, 10);
            long long b = std::strtoll(rm[2].str().c_str(), nullptr, 10);
            long long step = (a <= b) ? 1 : -1;
            for (long long v = a; ; v += step) {
                elems.push_back(std::to_string(v));
                if (v == b) break;
            }
        } else {
            if (listRaw.size() >= 3 && listRaw[0] == '@' && listRaw[1] == '(' && listRaw.back() == ')')
                listRaw = listRaw.substr(2, listRaw.size() - 3);
            size_t pos = 0;
            while (pos <= listRaw.size()) {
                size_t cm = listRaw.find(',', pos);
                std::string it = trimWs(cm == std::string::npos ? listRaw.substr(pos) : listRaw.substr(pos, cm - pos));
                if (!it.empty()) elems.push_back(evalNativePsAtom(it, state));
                if (cm == std::string::npos) break;
                pos = cm + 1;
            }
        }
        int lastRc = 0;
#ifdef _WIN32
        int baseCtrlC = platform::ctrlCCount();
#else
        ScopedPwshSigint sigGuard;
#endif
        for (const auto& el : elems) {
#ifdef _WIN32
            if (platform::ctrlCCount() != baseCtrlC) { std::cout << "\n" << std::flush; rcOut = 130; return true; }
#else
            if (sigGuard.hit()) { std::cout << "\n" << std::flush; rcOut = 130; return true; }
#endif
            state.vars[varName] = el;
            lastRc = execSourceInState(body, state, false);
            if (lastRc == 130) break;
        }
        rcOut = lastRc;
        return true;
    }

    // 8. Standalone comparison expression `$a -eq $b` -> prints True/False
    static const std::regex kCmpRe(R"(^(\$[A-Za-z_][A-Za-z0-9_:]*|\"[^\"]*\"|'[^']*'|-?\d+(?:\.\d+)?)\s+(-(?:eq|ne|gt|ge|lt|le|like|notlike|match|notmatch))\s+(.+)$)", std::regex::icase);
    if (std::regex_match(t, m, kCmpRe)) {
        bool ok = evalPsComparison(evalNativePsAtom(m[1].str(), state), m[2].str(), evalNativePsAtom(m[3].str(), state));
        std::cout << (ok ? "True\n" : "False\n");
        rcOut = ok ? 0 : 1;
        return true;
    }

    return false;
}

} // namespace

bool looksLikePwshSyntax(const std::string& src) {
    std::string trimmed = trimWs(src);
    if (trimmed.empty() || trimmed[0] == '#') return false;

    std::string masked = maskQuotedContent(trimmed);
    std::string w0 = firstWordOf(trimmed);
    std::string w0low = toLower(w0);

    // Never hijack unambiguous POSIX/Bash/Zsh/Fish syntax constructs.
    static const std::unordered_set<std::string> kPosixLeaders = {
        "[[", "[", "test", "case", "select", "until", "coproc",
        "setopt", "unsetopt", "shopt", "declare", "typeset", "local",
        "export", "unset", "alias", "unalias", "bindkey", "zstyle",
        "autoload", "emulate", "zle", "complete", "compdef", "compctl",
        "abbr", "status", "string", "begin", "source", ".", "eval",
        "ark-plugin", "ark-bridge", "ark-completions", "ark-config", "ark-settings", "ark-reload",
        "pwsh-eval", "ps-run",
    };
    if (kPosixLeaders.count(w0low) > 0) return false;
    if (hasWordToken(masked, "then") || hasWordToken(masked, "fi") ||
        hasWordToken(masked, "done") || hasWordToken(masked, "esac"))
        return false;
    // POSIX `name() { ... }` function definition (never valid in PowerShell without `function`).
    static const std::regex kPosixFuncDef(R"((?:^|\n)[ \t]*[A-Za-z_][A-Za-z0-9_]*[ \t]*\(\)[ \t]*\{)");
    if (std::regex_search(masked, kPosixFuncDef)) return false;
    if (w0low == "for" && masked.find("((") != std::string::npos) return false;
    if (w0low == "set" && trimmed.size() > 4 && trimmed[3] == ' ' && trimmed[4] == '-') return false;

    // 1. PowerShell control flow blocks:
    //    `foreach ($x in ...) {`, `if (...) {`, `while (...) {`, `for ($i = ...) {`,
    //    `try { ... } catch|finally`, `switch (...) {`, `function Verb-Noun {`
    static const std::regex kPsForeach(R"(^\s*foreach\s*\(\s*\$[A-Za-z_])", std::regex::icase);
    static const std::regex kPsIfWhile(R"(^\s*(?:if|while)\s*\([^)]*\)\s*\{)", std::regex::icase);
    static const std::regex kPsFor(R"(^\s*for\s*\(\s*\$[A-Za-z_][A-Za-z0-9_]*\s*=)", std::regex::icase);
    static const std::regex kPsTry(R"(^\s*try\s*\{[\s\S]*\}\s*(?:catch|finally)\b)", std::regex::icase);
    static const std::regex kPsSwitch(R"(^\s*switch\s+(?:-[A-Za-z]+\s+)*\([^)]*\)\s*\{)", std::regex::icase);
    static const std::regex kPsFunc(R"(^\s*function\s+[A-Za-z]+-[A-Za-z][A-Za-z0-9_-]*\s*(?:\([^)]*\)\s*)?\{)", std::regex::icase);
    static const std::regex kPsParam(R"(^\s*param\s*\()", std::regex::icase);
    if (std::regex_search(masked, kPsForeach) ||
        std::regex_search(masked, kPsIfWhile) ||
        std::regex_search(masked, kPsFor) ||
        std::regex_search(masked, kPsTry) ||
        std::regex_search(masked, kPsSwitch) ||
        std::regex_search(masked, kPsFunc) ||
        std::regex_search(masked, kPsParam))
        return true;

    // 2. Hashtable literal `@{ ... }` or PowerShell here-string (`@"\n` / `@'\n`
    //    at token start — never matching POSIX `"$@"\n`!).
    if (masked.find("@{") != std::string::npos) return true;
    static const std::regex kPsHereStr(R"((?:^|[\s=(,;+])@(?:"|')\r?\n)");
    if (std::regex_search(trimmed, kPsHereStr)) return true;

    // 3. Static .NET call `[Type]::Member` or PowerShell type cast at start/RHS
    if (masked.find("::") != std::string::npos) {
        static const std::regex kStaticDotNet(R"(\[[A-Za-z_][A-Za-z0-9_.]*\]::[A-Za-z_])");
        if (std::regex_search(masked, kStaticDotNet)) return true;
    }

    // 4. PowerShell pipeline variables `$_.Prop` / `$PSItem` or scriptblock `{ $_ ... }`
    if (masked.find("$_.") != std::string::npos || masked.find("$PSItem") != std::string::npos ||
        masked.find("$psitem") != std::string::npos)
        return true;
    static const std::regex kPipeScriptBlock(R"(\|\s*(?:Where-Object|ForEach-Object|\?|%|where|foreach)\s*(?:-[A-Za-z]+\s+)*\{)", std::regex::icase);
    if (std::regex_search(masked, kPipeScriptBlock)) return true;

    // 5. PowerShell object-pipeline cmdlets after `|`
    static const std::regex kPipeObjCmdlet(
        R"(\|\s*(?:Where-Object|ForEach-Object|Format-Table|Format-List|Format-Wide|Group-Object|Get-Member|ConvertTo-Json|ConvertFrom-Json|ConvertTo-Csv|ConvertFrom-Csv|Export-Csv|Out-String|Out-GridView|Select-Object\s+-(?:Property|ExpandProperty|ExcludeProperty)|Sort-Object\s+[A-Za-z_]|ft|fl|gm)\b)",
        std::regex::icase);
    if (std::regex_search(masked, kPipeObjCmdlet)) return true;

    // 6. Multi-stage pipeline starting with a non-native PowerShell Verb-Noun cmdlet
    //    (e.g. `Get-Process | Select-Object -First 5` needs real PS object pipeline!)
    if (masked.find('|') != std::string::npos && looksLikeCmdletOrDotNet(w0) && !isNativeCmdlet(w0))
        return true;
    if (masked.find('|') != std::string::npos && (ieq(w0, "get-process") || ieq(w0, "gps") || ieq(w0, "get-service") || ieq(w0, "gsv")))
        return true;

    // 7. Method calls on strings, variables, or subexpressions (standalone or RHS of `$var = ...`):
    //    `"hello".ToUpper()`, `$x.Split(',')`, `$v = "hello".ToUpper()`
    static const std::regex kMethodCall(
        R"((?:^\s*|\=\s*)(?:\"[^\"]*\"|'[^']*'|\$[A-Za-z_][A-Za-z0-9_:]*|\([^)]+\))\.[A-Za-z_][A-Za-z0-9_]*\s*\()");
    if (std::regex_search(trimmed, kMethodCall)) return true;

    // 8. Format operator `"..." -f ...`
    static const std::regex kFormatOp(R"(^\s*(?:\"[^\"]*\"|'[^']*')\s+-f\s+)", std::regex::icase);
    if (std::regex_search(trimmed, kFormatOp)) return true;

    // 9. Range expression at line start: `1..10` or `1..10 | ...`
    static const std::regex kRangeStart(R"(^\s*-?\d+\.\.-?\d+\s*(?:\||$))");
    if (std::regex_search(masked, kRangeStart)) return true;

    // 10. Top-level PowerShell comparison / string operator expression: `$x -eq 1`, `"a" -match "b"`
    static const std::regex kPsExprOp(
        R"(^\s*(?:\$[A-Za-z_][A-Za-z0-9_:]*|\"[^\"]*\"|'[^']*'|-?\d+(?:\.\d+)?)\s+-(?:eq|ne|gt|ge|lt|le|ceq|ieq|like|notlike|match|notmatch|replace|split|join|contains|in|notin|is|as)\b)",
        std::regex::icase);
    if (std::regex_search(trimmed, kPsExprOp)) return true;

    return false;
}

bool shouldRunAsPwsh(const std::string& src, const ShellState& /*state*/) {
    if (!arkcompat::pwshEnabled()) return false;
    arkcompat::SyntaxMode mode = arkcompat::syntaxPwshMode();
    if (mode == arkcompat::SyntaxMode::Off) return false;
    if (mode == arkcompat::SyntaxMode::Auto) return looksLikePwshSyntax(src);

    // SyntaxMode::Always (`ARK_SYNTAX_PWSH=1` / `always`):
    // Route everything through PowerShell syntax EXCEPT Ark shell-control
    // builtins so the user can always `exit`, `export ARK_SYNTAX_PWSH=0`,
    // `ark-settings`, `ark-reload`, `ark-plugin`, etc.
    std::string trimmed = trimWs(src);
    if (trimmed.empty() || trimmed[0] == '#') return false;
    std::string w0 = toLower(firstWordOf(trimmed));
    static const std::unordered_set<std::string> kArkControl = {
        "exit", "logout", "export", "unset", "source", ".",
        "bind", "bindkey", "zle",
        "ark-config", "ark-settings", "ark-reload", "ark-reindex", "ark-plugin",
        "ark-bridge", "ark-completions", "private", "uvar",
        "jobs", "fg", "bg", "history", "pwsh-eval", "ps-run",
    };
    if (kArkControl.count(w0) > 0) return false;
    // Keep bare `ARK_*=...` env assignments in Ark so settings can be toggled live.
    if (w0.rfind("ark_", 0) == 0 && w0.find('=') != std::string::npos) return false;
    return true;
}

bool isIncompletePwsh(const std::string& src) {
    bool inSq = false, inDq = false;
    bool inHereSq = false, inHereDq = false;
    int braceDepth = 0, parenDepth = 0, bracketDepth = 0;
    for (size_t i = 0; i < src.size(); ) {
        if (inHereSq) {
            if ((i == 0 || src[i - 1] == '\n') && src.compare(i, 2, "'@") == 0) {
                inHereSq = false; i += 2; continue;
            }
            i++; continue;
        }
        if (inHereDq) {
            if ((i == 0 || src[i - 1] == '\n') && src.compare(i, 2, "\"@") == 0) {
                inHereDq = false; i += 2; continue;
            }
            i++; continue;
        }
        char c = src[i];
        if (inSq) {
            if (c == '\'') {
                if (i + 1 < src.size() && src[i + 1] == '\'') { i += 2; continue; }
                inSq = false;
            }
            i++; continue;
        }
        if (inDq) {
            if (c == '`' && i + 1 < src.size()) { i += 2; continue; }
            if (c == '"') inDq = false;
            i++; continue;
        }
        if (c == '#') {
            while (i < src.size() && src[i] != '\n') i++;
            continue;
        }
        if (c == '@' && i + 1 < src.size() && (src[i + 1] == '"' || src[i + 1] == '\'')) {
            size_t j = i + 2;
            if (j < src.size() && src[j] == '\r') j++;
            if (j < src.size() && src[j] == '\n') {
                if (src[i + 1] == '\'') inHereSq = true; else inHereDq = true;
                i = j + 1; continue;
            }
        }
        if (c == '\'') { inSq = true; i++; continue; }
        if (c == '"')  { inDq = true; i++; continue; }
        if (c == '`' && i + 1 < src.size()) { i += 2; continue; }
        if (c == '{') braceDepth++;
        else if (c == '}' && braceDepth > 0) braceDepth--;
        else if (c == '(') parenDepth++;
        else if (c == ')' && parenDepth > 0) parenDepth--;
        else if (c == '[') bracketDepth++;
        else if (c == ']' && bracketDepth > 0) bracketDepth--;
        i++;
    }
    if (inSq || inDq || inHereSq || inHereDq || braceDepth > 0 || parenDepth > 0 || bracketDepth > 0)
        return true;

    // Trim trailing spaces/tabs/CR (NOT newlines) to check line-continuation chars.
    size_t end = src.size();
    while (end > 0 && (src[end - 1] == ' ' || src[end - 1] == '\t' || src[end - 1] == '\r')) end--;
    if (end == 0) return false;
    char last = src[end - 1];
    // PowerShell backtick line continuation (odd number of trailing backticks).
    if (last == '`') {
        size_t cnt = 0;
        while (end > cnt && src[end - 1 - cnt] == '`') cnt++;
        if (cnt % 2 == 1) return true;
    }
    // Trailing pipe operator (`|`).
    if (last == '|') return true;
    // Trailing POSIX-style backslash (`ark -h\`) when not part of a Windows path (`C:\`, `.\dir\`).
    if (last == '\\') {
        size_t cnt = 0;
        while (end > cnt && src[end - 1 - cnt] == '\\') cnt++;
        if (cnt % 2 == 1) {
            size_t tokStart = end - 1;
            while (tokStart > 0 && !std::isspace((unsigned char)src[tokStart - 1])) tokStart--;
            std::string tok = src.substr(tokStart, end - 1 - tokStart);
            bool looksWinPath = (tok.find(':') != std::string::npos ||
                                 tok.find('\\') != std::string::npos ||
                                 tok == "." || tok == "..");
            if (!looksWinPath) return true;
        }
    }
    return false;
}

int execPwshSource(const std::string& src, ShellState& state,
                   const std::string& scriptPath,
                   const std::vector<std::string>& scriptArgs) {
    if (!arkcompat::pwshEnabled()) {
        std::cerr << "ark: PowerShell syntax disabled (set ARK_SYNTAX_PWSH=auto)\n";
        return 1;
    }

    // Run Ark's native in-process PowerShell evaluator FIRST (0ms native speed,
    // instant Ctrl-C, no subprocess overhead for expressions, pipelines, and native cmdlets).
    if (scriptPath.empty()) {
        int nativeRc = 0;
        if (tryEvalNativePwshFallback(src, state, nativeRc)) return nativeRc;
        // If every line starts with an Ark native cmdlet or standard shell command
        // (no external .NET APIs or PowerShell control flow needing the CLR), execute natively.
        if (!looksLikePwshSyntax(src)) {
            return execSourceInState(quotePsScriptBlocksForArk(src), state, false);
        }
    }

    std::string psExe = findPwshExecutable();
    if (psExe.empty()) {
        return execSourceInState(quotePsScriptBlocksForArk(src), state, false);
    }

    // Write the PowerShell snippet into a temporary `.ps1` file and execute via
    // ark's stateful PowerShell bridge so CWD, `$env:*`, scalar `$vars`, aliases,
    // and functions sync bidirectionally between Ark and PowerShell!
    std::string psBody;
    // Inject Ark scalar variables (safe identifier names, non-readonly PS automatic vars)
    static const std::unordered_set<std::string> kPsReservedVars = {
        "true", "false", "null", "pid", "home", "pwd", "host", "args", "input",
        "psversiontable", "pshome", "psedition", "profile", "error", "executioncontext",
        "lastexitcode", "iswindows", "ismacos", "islinux", "iscoreclr", "ofs", "shellid",
        "psscriptroot", "pscommandpath", "myinvocation", "foreach", "switch", "matches",
        "_", "psitem", "?", "^", "$"
    };
    for (const auto& [k, v] : state.vars) {
        if (k.empty() || k.rfind("ARK_", 0) == 0 || k.rfind("_", 0) == 0) continue;
        bool validId = (std::isalpha((unsigned char)k[0]) || k[0] == '_');
        for (char c : k) if (!(std::isalnum((unsigned char)c) || c == '_')) { validId = false; break; }
        if (!validId || kPsReservedVars.count(toLower(k)) > 0) continue;
        if (v.size() > 8192) continue;
        psBody += "$" + k + " = " + psSingleQuote(v) + "\n";
    }
    psBody += src;
    if (psBody.empty() || psBody.back() != '\n') psBody += "\n";

    if (!scriptPath.empty()) {
        std::string call = "& " + psSingleQuote(scriptPath);
        return arkplugins::runForeignBridge("pwsh", call, scriptPath, scriptArgs, state);
    }
    return arkplugins::runForeignBridge("pwsh", psBody, "", scriptArgs, state);
}

int b_pwsh_eval(const std::vector<std::string>& argv, ShellState& state) {
    if (!arkcompat::pwshEnabled()) {
        std::cerr << "pwsh-eval: PowerShell syntax disabled (set ARK_SYNTAX_PWSH=auto)\n";
        return 1;
    }
    if (argv.size() < 2) {
        std::cerr << "usage: pwsh-eval <PowerShell command...>\n";
        return 2;
    }
    std::string snippet = argv[1];
    for (size_t i = 2; i < argv.size(); i++) snippet += " " + argv[i];
    return execPwshSource(snippet, state);
}

} // namespace arkpwsh
