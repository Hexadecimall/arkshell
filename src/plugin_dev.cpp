#include "plugin_dev.h"
#include "exec.h"
#include "platform.h"
#include "plugins.h"
#include "sdk_embed.h"
#include "version.h"
#include "win_compat.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>

namespace arkplugindev {
namespace {

struct SourceRecord {
    std::string sourcePath;
    std::string installedPath;
    std::string kind;
};

std::unordered_map<std::string, SourceRecord> g_sessionSources;

bool isDir(const std::string& p) { struct stat st{}; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
bool isFile(const std::string& p) { struct stat st{}; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }
time_t fileMtime(const std::string& p) { struct stat st{}; return stat(p.c_str(), &st) == 0 ? st.st_mtime : 0; }

bool endsWith(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

std::string toForwardSlashes(std::string s) {
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) a++;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

std::string configRoot() {
    const char* h = getenv("HOME");
    return toForwardSlashes(std::string(h ? h : "")) + "/.config/ark";
}

std::string expandHome(const std::string& p) {
    if (p.empty() || p[0] != '~') return p;
    const char* h = getenv("HOME");
    if (!h || !*h) return p;
    if (p.size() == 1 || p[1] == '/' || p[1] == '\\')
        return toForwardSlashes(std::string(h)) + toForwardSlashes(p.substr(1));
    return p;
}

void mkdirs(const std::string& path) {
    std::string p = toForwardSlashes(path);
    for (size_t i = 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') {
            std::string pre = p.substr(0, i);
            if (!pre.empty() && !(pre.size() == 2 && pre[1] == ':')) {
                ::mkdir(pre.c_str(), 0755);
            }
        }
    }
}

std::string baseNameOf(const std::string& p) {
    std::string s = toForwardSlashes(p);
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    size_t sl = s.find_last_of('/');
    return sl == std::string::npos ? s : s.substr(sl + 1);
}

std::string parentDirOf(const std::string& p) {
    std::string s = toForwardSlashes(p);
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    size_t sl = s.find_last_of('/');
    return sl == std::string::npos ? "." : s.substr(0, sl);
}

std::string stripExt(const std::string& name) {
    size_t dot = name.rfind('.');
    return (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
}

std::string resolveAbsPath(const std::string& raw, const ShellState& state) {
    std::string p = toForwardSlashes(expandHome(raw));
    if (p.empty() || p == ".") p = toForwardSlashes(state.cwd);
    else if (!platform::isPathAbsolute(p)) p = toForwardSlashes(state.cwd) + "/" + p;
    char resolved[PATH_MAX];
    if (::realpath(p.c_str(), resolved)) return toForwardSlashes(resolved);
    return p;
}

std::string readFileText(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return "";
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool writeFileBytes(const std::string& path, const void* data, size_t size) {
    mkdirs(parentDirOf(path));
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    if (size > 0) f.write(static_cast<const char*>(data), (std::streamsize)size);
    return f.good();
}

bool writeFileText(const std::string& path, const std::string& text) {
    return writeFileBytes(path, text.data(), text.size());
}

bool copyBinaryFile(const std::string& src, const std::string& dst) {
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) return false;
    mkdirs(parentDirOf(dst));
    std::string tmp = dst + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out << in.rdbuf();
    out.close();
    if (!out) { std::remove(tmp.c_str()); return false; }
#ifndef _WIN32
    ::chmod(tmp.c_str(), 0755);
#endif
    std::remove(dst.c_str());
    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

std::string sharedLibExt() {
#if defined(__APPLE__)
    return ".dylib";
#elif defined(_WIN32)
    return ".dll";
#else
    return ".so";
#endif
}

std::string sharedLibPrefix() {
#if defined(_WIN32)
    return "";
#else
    return "lib";
#endif
}

std::string exeExt() {
#if defined(_WIN32)
    return ".exe";
#else
    return "";
#endif
}

bool isValidProjectName(const std::string& n) {
    if (n.empty()) return false;
    if (!(std::isalpha((unsigned char)n[0]) || n[0] == '_')) return false;
    for (char c : n) {
        if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-')) return false;
    }
    return true;
}

std::string toSnakeCase(std::string s) {
    for (char& c : s) if (c == '-') c = '_';
    return s;
}

std::string sanitizeCmdName(std::string s) {
    std::string out;
    for (char c : s) {
        if (std::isalnum((unsigned char)c) || c == '_' || c == '-') out += (char)std::tolower((unsigned char)c);
        else out += '-';
    }
    if (out.empty() || !(std::isalpha((unsigned char)out[0]) || out[0] == '_')) out = "p-" + out;
    return out;
}

// Minimal TOML subset parser for ark-plugin.toml and Cargo.toml.
struct Manifest {
    std::string name;
    std::string version;
    std::string description;
    std::string lang;        // rust | rust-native | cpp | cpp-rpc | c
    std::string kind;        // rpc | native-lib
    std::string entry;
    std::string crateName;
    std::string binary;
    std::vector<std::string> sources;
    std::vector<std::string> cflags;
    std::vector<std::string> ldflags;
    bool cargoHasCdylib = false;
};

std::string unquoteTomlStr(std::string v) {
    v = trim(v);
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
        std::string inner = v.substr(1, v.size() - 2);
        std::string out;
        for (size_t i = 0; i < inner.size(); i++) {
            if (v.front() == '"' && inner[i] == '\\' && i + 1 < inner.size()) {
                char n = inner[++i];
                if (n == 'n') out += '\n';
                else if (n == 't') out += '\t';
                else out += n;
            } else {
                out += inner[i];
            }
        }
        return out;
    }
    return v;
}

std::vector<std::string> parseTomlStrArray(const std::string& raw) {
    std::vector<std::string> out;
    size_t l = raw.find('[');
    size_t r = raw.rfind(']');
    if (l == std::string::npos || r == std::string::npos || r <= l) return out;
    std::string body = raw.substr(l + 1, r - l - 1);
    size_t i = 0;
    while (i < body.size()) {
        while (i < body.size() && (std::isspace((unsigned char)body[i]) || body[i] == ',')) i++;
        if (i >= body.size()) break;
        if (body[i] == '"' || body[i] == '\'') {
            char q = body[i++];
            std::string item;
            while (i < body.size() && body[i] != q) {
                if (q == '"' && body[i] == '\\' && i + 1 < body.size()) item += body[++i];
                else item += body[i];
                i++;
            }
            if (i < body.size() && body[i] == q) i++;
            if (!item.empty()) out.push_back(std::move(item));
        } else {
            size_t st = i;
            while (i < body.size() && body[i] != ',') i++;
            std::string item = trim(body.substr(st, i - st));
            if (!item.empty()) out.push_back(std::move(item));
        }
    }
    return out;
}

void stripTomlComment(std::string& line) {
    bool inD = false, inS = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (c == '"' && !inS && (i == 0 || line[i - 1] != '\\')) inD = !inD;
        else if (c == '\'' && !inD) inS = !inS;
        else if (c == '#' && !inD && !inS) { line.resize(i); break; }
    }
}

void parseArkManifest(const std::string& path, Manifest& m) {
    std::ifstream in(path);
    if (!in.is_open()) return;
    std::string sec, line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        stripTomlComment(line);
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            sec = trim(line.substr(1, line.size() - 2));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (sec == "plugin" || sec.empty()) {
            if (k == "name") m.name = unquoteTomlStr(v);
            else if (k == "version") m.version = unquoteTomlStr(v);
            else if (k == "description") m.description = unquoteTomlStr(v);
            else if (k == "lang") m.lang = unquoteTomlStr(v);
            else if (k == "kind") m.kind = unquoteTomlStr(v);
            else if (k == "entry") m.entry = unquoteTomlStr(v);
            else if (k == "crate_name") m.crateName = unquoteTomlStr(v);
            else if (k == "binary") m.binary = unquoteTomlStr(v);
        } else if (sec == "build") {
            if (k == "sources") m.sources = parseTomlStrArray(v);
            else if (k == "cflags") m.cflags = parseTomlStrArray(v);
            else if (k == "ldflags") m.ldflags = parseTomlStrArray(v);
        }
    }
}

void parseCargoToml(const std::string& path, Manifest& m) {
    std::ifstream in(path);
    if (!in.is_open()) return;
    std::string sec, line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        stripTomlComment(line);
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            sec = trim(line.substr(1, line.size() - 2));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (sec == "package") {
            if (k == "name" && m.name.empty()) m.name = unquoteTomlStr(v);
            if (k == "name" && m.crateName.empty()) m.crateName = unquoteTomlStr(v);
            if (k == "version" && m.version.empty()) m.version = unquoteTomlStr(v);
            if (k == "description" && m.description.empty()) m.description = unquoteTomlStr(v);
        } else if (sec == "lib") {
            if (k == "name") m.crateName = unquoteTomlStr(v);
            if (k == "crate-type" && v.find("cdylib") != std::string::npos) m.cargoHasCdylib = true;
        } else if (sec == "[bin]") {
            if (k == "name" && m.binary.empty()) m.binary = unquoteTomlStr(v);
        }
    }
}

bool isCppSourceFile(const std::string& p) {
    return endsWith(p, ".cpp") || endsWith(p, ".cc") || endsWith(p, ".cxx");
}
bool isCSourceFile(const std::string& p) {
    return endsWith(p, ".c");
}

bool detectRpcSource(const std::string& filePath) {
    std::string src = readFileText(filePath);
    if (src.find("ark_plugin.hpp") != std::string::npos || src.find("ark::rpc") != std::string::npos)
        return true;
    return false;
}

struct CompilerChoice {
    std::vector<std::string> argv;
    bool isMsvc = false;
    std::string vcvarsPath;
};

#ifdef _WIN32
std::string findWindowsVcvars64(const std::string& clResolved = "") {
    // 1. Walk up from resolved cl.exe (e.g. .../VC/Tools/MSVC/<ver>/bin/HostX64/x64/cl.exe)
    if (!clResolved.empty()) {
        std::string cur = parentDirOf(toForwardSlashes(clResolved));
        for (int depth = 0; depth < 8 && !cur.empty(); depth++) {
            std::string cand = cur + "/Auxiliary/Build/vcvars64.bat";
            if (isFile(cand)) return cand;
            std::string up = parentDirOf(cur);
            if (up == cur) break;
            cur = up;
        }
    }
    // 2. Standard Visual Studio install locations (VS 18 / 2022 / 2019)
    static const char* kRoots[] = {
        "C:/Program Files/Microsoft Visual Studio",
        "C:/Program Files (x86)/Microsoft Visual Studio",
    };
    static const char* kVers[] = {"18", "2022", "2019"};
    static const char* kEds[] = {"Community", "Professional", "Enterprise", "BuildTools", "Preview"};
    for (const char* root : kRoots) {
        for (const char* ver : kVers) {
            for (const char* ed : kEds) {
                std::string cand = std::string(root) + "/" + ver + "/" + ed + "/VC/Auxiliary/Build/vcvars64.bat";
                if (isFile(cand)) return cand;
            }
        }
    }
    return "";
}
#endif

bool probeCompiler(const std::vector<std::string>& cmd, bool isMsvc) {
    if (cmd.empty() || platform::resolveExecutable(cmd[0]).empty()) return false;
    std::vector<std::string> test = cmd;
    if (cmd[0] == "zig") test = {"zig", "version"};
    else if (isMsvc) test = {cmd[0]};
    else test.push_back("--version");
    std::string out;
    int rc = 1;
    bool ok = platform::runCapture(test, 2000, out, &rc, /*mergeStderr=*/true);
    if (!ok) return false;
    if (isMsvc) return out.find("Microsoft") != std::string::npos || rc == 0;
    return rc == 0;
}

CompilerChoice pickCompiler(bool isC) {
    auto tryCand = [](std::vector<std::string> c, bool isMsvc = false) -> CompilerChoice {
        if (probeCompiler(c, isMsvc)) return CompilerChoice{std::move(c), isMsvc, ""};
        return {};
    };
#ifdef _WIN32
    auto tryMsvc = [&]() -> CompilerChoice {
        std::string resolved = platform::resolveExecutable("cl");
        std::string vcvars = findWindowsVcvars64(resolved);
        if (!resolved.empty() && probeCompiler({"cl"}, true)) {
            return CompilerChoice{{"cl"}, true, vcvars};
        }
        if (!vcvars.empty()) {
            return CompilerChoice{{"cl.exe"}, true, vcvars};
        }
        return {};
    };
#endif
    if (isC) {
        if (const char* cc = getenv("CC"); cc && *cc) {
            auto r = tryCand({cc}, false);
            if (!r.argv.empty()) return r;
        }
#ifdef _WIN32
        for (const char* cand : {"gcc", "clang", "cc"}) {
#else
        for (const char* cand : {"clang", "gcc", "cc"}) {
#endif
            auto r = tryCand({cand}, false);
            if (!r.argv.empty()) return r;
        }
#ifdef _WIN32
        if (auto r = tryCand({"zig", "cc", "-target", "x86_64-windows-gnu"}, false); !r.argv.empty()) return r;
        if (auto r = tryMsvc(); !r.argv.empty()) return r;
#else
        if (auto r = tryCand({"zig", "cc"}, false); !r.argv.empty()) return r;
#endif
    } else {
        if (const char* cxx = getenv("CXX"); cxx && *cxx) {
            auto r = tryCand({cxx}, false);
            if (!r.argv.empty()) return r;
        }
#ifdef _WIN32
        for (const char* cand : {"g++", "clang++", "c++"}) {
#else
        for (const char* cand : {"clang++", "g++", "c++"}) {
#endif
            auto r = tryCand({cand}, false);
            if (!r.argv.empty()) return r;
        }
#ifdef _WIN32
        if (auto r = tryCand({"zig", "c++", "-target", "x86_64-windows-gnu"}, false); !r.argv.empty()) return r;
        if (auto r = tryMsvc(); !r.argv.empty()) return r;
#else
        if (auto r = tryCand({"zig", "c++"}, false); !r.argv.empty()) return r;
#endif
    }
    return {};
}

std::vector<std::string> buildCompilerCommand(const CompilerChoice& cc,
                                              bool isC,
                                              bool isRpc,
                                              bool debugMode,
                                              const std::string& sdkCpp,
                                              const std::vector<std::string>& extraIncludes,
                                              const std::vector<std::string>& cflags,
                                              const std::vector<std::string>& srcs,
                                              const std::string& outFile,
                                              const std::vector<std::string>& ldflags) {
    std::vector<std::string> cmd = cc.argv;
    if (cc.isMsvc) {
        cmd.push_back("/nologo");
        cmd.push_back(isC ? "/std:c11" : "/std:c++20");
        if (!isC) cmd.push_back("/EHsc");
        if (debugMode) { cmd.push_back("/Od"); cmd.push_back("/Zi"); }
        else { cmd.push_back("/O2"); }
        if (!isRpc) cmd.push_back("/LD");
        cmd.push_back("/I" + sdkCpp);
        for (const auto& inc : extraIncludes) cmd.push_back("/I" + inc);
        for (const auto& f : cflags) cmd.push_back(f);
        std::string objDir = parentDirOf(outFile);
        if (!objDir.empty()) cmd.push_back("/Fo" + objDir + "/");
        for (const auto& s : srcs) cmd.push_back(s);
        cmd.push_back("/Fe:" + outFile);
        if (!ldflags.empty()) {
            cmd.push_back("/link");
            for (const auto& f : ldflags) cmd.push_back(f);
        }
        return cmd;
    }
    cmd.push_back(isC ? "-std=c11" : "-std=c++20");
#ifdef _WIN32
    if (!isC && !cc.argv.empty() && cc.argv[0].find("clang") != std::string::npos) {
        cmd.push_back("-D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH");
    }
#endif
    if (debugMode) { cmd.push_back("-O0"); cmd.push_back("-g"); }
    else { cmd.push_back("-O2"); }
    if (!isRpc) {
        cmd.push_back("-shared");
#ifndef _WIN32
        cmd.push_back("-fPIC");
#endif
    }
    cmd.push_back("-I" + sdkCpp);
    for (const auto& inc : extraIncludes) cmd.push_back("-I" + inc);
    for (const auto& f : cflags) cmd.push_back(f);
    for (const auto& s : srcs) cmd.push_back(s);
    cmd.push_back("-o");
    cmd.push_back(outFile);
    for (const auto& f : ldflags) cmd.push_back(f);
    return cmd;
}

int runCompilerCommand(const CompilerChoice& cc,
                       const std::vector<std::string>& cmd,
                       const std::string& outFile,
                       ShellState& state) {
#ifdef _WIN32
    auto hasStandardCrtInInclude = []() -> bool {
        const char* inc = getenv("INCLUDE");
        if (!inc || !*inc) return false;
        std::string s(inc);
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t sep = s.find(';', pos);
            std::string dir = trim(sep == std::string::npos ? s.substr(pos) : s.substr(pos, sep - pos));
            if (!dir.empty() && (isFile(dir + "/stddef.h") || isFile(dir + "\\stddef.h"))) return true;
            if (sep == std::string::npos) break;
            pos = sep + 1;
        }
        return false;
    };
    if (cc.isMsvc && !hasStandardCrtInInclude() && !cc.vcvarsPath.empty()) {
        auto toWinSlashes = [](std::string s) {
            for (char& c : s) if (c == '/') c = '\\';
            return s;
        };
        auto quoteCmd = [](const std::string& arg) {
            bool need = arg.empty() || arg.find_first_of(" \t&()[]{}^=;!'+,`~") != std::string::npos;
            if (!need) return arg;
            std::string q = "\"";
            for (char c : arg) {
                if (c == '"') q += "\\\"";
                else q += c;
            }
            q += "\"";
            return q;
        };
        std::string batchDir = parentDirOf(outFile);
        if (batchDir.empty()) batchDir = ".";
        std::string batchPath = batchDir + "/_ark_msvc_build.cmd";
        std::string bat = "@echo off\r\ncall \"" + toWinSlashes(cc.vcvarsPath) + "\" >nul 2>&1\r\n";
        for (size_t i = 0; i < cmd.size(); i++) {
            if (i > 0) bat += " ";
            bat += quoteCmd(cmd[i]);
        }
        bat += "\r\n";
        writeFileText(batchPath, bat);
        int rc = runProgramForBuiltin({"cmd.exe", "/d", "/c", toWinSlashes(batchPath)}, state, /*interactive=*/false);
        ::unlink(batchPath.c_str());
        return rc;
    }
#else
    (void)cc; (void)outFile;
#endif
    return runProgramForBuiltin(cmd, state, /*interactive=*/false);
}

std::string sourcesDbPath() {
    return configRoot() + "/plugins.sources";
}

} // namespace

std::string sdkRoot() {
    if (const char* env = getenv("ARK_SDK_DIR"); env && *env) {
        return toForwardSlashes(expandHome(env));
    }
    return configRoot() + "/sdk";
}

bool ensureSdkSynced(bool force) {
    std::string root = sdkRoot();
    std::string stampPath = root + "/.version";
    std::string wantStamp = std::string(ARK_VERSION) + ":abi1.5";
    if (!force && isFile(stampPath) && isFile(root + "/cpp/ark_plugin_abi.h") &&
        isFile(root + "/rust/ark-plugin-sdk/Cargo.toml") &&
        isFile(root + "/rust/ark-plugin-sdk/src/native.rs")) {
        if (trim(readFileText(stampPath)) == wantStamp) return true;
    }
    mkdirs(root);
    for (size_t i = 0; i < kEmbeddedSdkFileCount; i++) {
        const auto& f = kEmbeddedSdkFiles[i];
        std::string dst = root + "/" + f.relPath;
        if (!writeFileBytes(dst, f.data, f.size)) return false;
    }
    return writeFileText(stampPath, wantStamp + "\n");
}

bool isBuildablePluginPath(const std::string& path) {
    if (isFile(path)) return isCppSourceFile(path) || isCSourceFile(path);
    if (isDir(path)) {
        if (isFile(path + "/ark-plugin.toml")) return true;
        if (isFile(path + "/Cargo.toml")) return true;
        if (isFile(path + "/src/plugin.cpp") || isFile(path + "/plugin.cpp") ||
            isFile(path + "/src/plugin.c") || isFile(path + "/plugin.c"))
            return true;
    }
    return false;
}

BuildOutcome buildPluginProject(const std::string& rawPath,
                                ShellState& state,
                                bool debugMode,
                                bool useCache) {
    BuildOutcome out;
    if (!ensureSdkSynced(false)) {
        std::cerr << "ark-plugin: failed to sync SDK into " << sdkRoot() << "\n";
        return out;
    }
    std::string absPath = resolveAbsPath(rawPath, state);
    std::string sdkCpp = sdkRoot() + "/cpp";

    // Case 1: Single .cpp / .cc / .cxx / .c source file
    if (isFile(absPath) && (isCppSourceFile(absPath) || isCSourceFile(absPath))) {
        bool isC = isCSourceFile(absPath);
        bool isRpc = !isC && detectRpcSource(absPath);
        std::string base = stripExt(baseNameOf(absPath));
        out.name = base;
        out.lang = isC ? "c" : (isRpc ? "cpp-rpc" : "cpp");
        out.kind = isRpc ? "rpc" : "native-lib";
        out.sourcePath = absPath;

        std::string outDir = useCache ? (configRoot() + "/cache") : parentDirOf(absPath);
        mkdirs(outDir);
        std::string artifact = outDir + "/" + base + (isRpc ? exeExt() : sharedLibExt());
        out.artifactPath = artifact;

        if (useCache && isFile(artifact)) {
            time_t artT = fileMtime(artifact);
            time_t srcT = fileMtime(absPath);
            time_t abiT = fileMtime(sdkCpp + "/ark_plugin_abi.h");
            if (artT >= srcT && artT >= abiT) {
                out.ok = true;
                return out;
            }
        }

        auto compiler = pickCompiler(isC);
        if (compiler.argv.empty()) {
            std::cerr << "ark-plugin: no working " << (isC ? "C" : "C++")
                      << " compiler found (need clang++, g++, cl, or zig)\n";
            return out;
        }
        auto cmd = buildCompilerCommand(compiler, isC, isRpc, debugMode, sdkCpp, {}, {}, {absPath}, artifact, {});

        int rc = runCompilerCommand(compiler, cmd, artifact, state);
        if (rc != 0 || !isFile(artifact)) {
            std::cerr << "ark-plugin: compile failed (rc=" << rc << ") for " << absPath << "\n";
            return out;
        }
        out.ok = true;
        return out;
    }

    if (!isDir(absPath)) {
        std::cerr << "ark-plugin: not a buildable plugin file or directory: " << absPath << "\n";
        return out;
    }

    Manifest m;
    if (isFile(absPath + "/ark-plugin.toml")) parseArkManifest(absPath + "/ark-plugin.toml", m);
    if (isFile(absPath + "/Cargo.toml")) parseCargoToml(absPath + "/Cargo.toml", m);
    if (m.name.empty()) m.name = baseNameOf(absPath);

    // Infer language & kind if not explicitly declared in ark-plugin.toml
    if (m.lang.empty()) {
        if (isFile(absPath + "/Cargo.toml")) {
            m.lang = m.cargoHasCdylib ? "rust-native" : "rust";
        } else if (isFile(absPath + "/src/plugin.cpp") || isFile(absPath + "/plugin.cpp")) {
            m.lang = "cpp";
        } else if (isFile(absPath + "/src/main.cpp") || isFile(absPath + "/main.cpp")) {
            std::string cand = isFile(absPath + "/src/main.cpp") ? (absPath + "/src/main.cpp") : (absPath + "/main.cpp");
            m.lang = detectRpcSource(cand) ? "cpp-rpc" : "cpp";
        } else if (isFile(absPath + "/src/plugin.c") || isFile(absPath + "/plugin.c")) {
            m.lang = "c";
        }
    }
    if (m.kind.empty()) {
        if (m.lang == "rust-native" || m.lang == "cpp" || m.lang == "c") m.kind = "native-lib";
        else m.kind = "rpc";
    }

    out.name = m.name;
    out.lang = m.lang;
    out.kind = m.kind;
    out.sourcePath = absPath;

    // Case 2: Rust project (JSON-RPC binary OR native cdylib)
    if (m.lang == "rust" || m.lang == "rust-native") {
        if (platform::resolveExecutable("cargo").empty()) {
            std::cerr << "ark-plugin: `cargo` not found on PATH (install Rust via https://rustup.rs)\n";
            return out;
        }
        std::vector<std::string> cmd = {"cargo", "build", "--manifest-path", absPath + "/Cargo.toml"};
        if (!debugMode) cmd.push_back("--release");
        int rc = runProgramForBuiltin(cmd, state, /*interactive=*/false);
        if (rc != 0) {
            std::cerr << "ark-plugin: cargo build failed (rc=" << rc << ")\n";
            return out;
        }
        std::string targetRoot = absPath + "/target";
        if (const char* td = getenv("CARGO_TARGET_DIR"); td && *td) targetRoot = toForwardSlashes(td);
        std::string profileDir = targetRoot + "/" + (debugMode ? "debug" : "release");
        std::string crateOrBin = !m.binary.empty() ? m.binary : (!m.crateName.empty() ? m.crateName : m.name);

        std::vector<std::string> candidates;
        if (m.kind == "native-lib" || m.cargoHasCdylib) {
            std::string snake = toSnakeCase(crateOrBin);
            candidates.push_back(profileDir + "/" + sharedLibPrefix() + snake + sharedLibExt());
            candidates.push_back(profileDir + "/" + snake + sharedLibExt());
            out.kind = "native-lib";
        } else {
            candidates.push_back(profileDir + "/" + crateOrBin + exeExt());
            candidates.push_back(profileDir + "/" + toSnakeCase(crateOrBin) + exeExt());
            out.kind = "rpc";
        }
        for (const auto& c : candidates) {
            if (isFile(c)) {
                out.artifactPath = c;
                out.ok = true;
                return out;
            }
        }
        std::cerr << "ark-plugin: build succeeded, but could not find output artifact in " << profileDir << "\n";
        return out;
    }

    // Case 3: C++ or C project directory
    if (m.lang == "cpp" || m.lang == "cpp-rpc" || m.lang == "c") {
        bool isC = (m.lang == "c");
        bool isRpc = (m.kind == "rpc" || m.lang == "cpp-rpc");
        auto compiler = pickCompiler(isC);
        if (compiler.argv.empty()) {
            std::cerr << "ark-plugin: no working " << (isC ? "C" : "C++")
                      << " compiler found (need clang++, g++, cl, or zig)\n";
            return out;
        }

        std::vector<std::string> srcs;
        if (!m.sources.empty()) {
            for (const auto& s : m.sources) {
                srcs.push_back(platform::isPathAbsolute(s) ? s : (absPath + "/" + s));
            }
        } else if (!m.entry.empty()) {
            srcs.push_back(platform::isPathAbsolute(m.entry) ? m.entry : (absPath + "/" + m.entry));
        } else {
            for (const char* cand : {"src/plugin.cpp", "plugin.cpp", "src/main.cpp", "main.cpp",
                                     "src/plugin.c", "plugin.c", "src/main.c"}) {
                if (isFile(absPath + "/" + cand)) { srcs.push_back(absPath + "/" + cand); break; }
            }
        }
        if (srcs.empty()) {
            std::cerr << "ark-plugin: no source files found in " << absPath << "\n";
            return out;
        }

        std::string buildDir = absPath + "/build";
        mkdirs(buildDir);
        std::string outFile = buildDir + "/" + m.name + (isRpc ? exeExt() : sharedLibExt());

        std::vector<std::string> extraInc;
        if (isDir(absPath + "/include")) extraInc.push_back(absPath + "/include");
        if (isDir(absPath + "/src")) extraInc.push_back(absPath + "/src");
        auto cmd = buildCompilerCommand(compiler, isC, isRpc, debugMode, sdkCpp, extraInc, m.cflags, srcs, outFile, m.ldflags);

        int rc = runCompilerCommand(compiler, cmd, outFile, state);
        if (rc != 0 || !isFile(outFile)) {
            std::cerr << "ark-plugin: compile failed (rc=" << rc << ")\n";
            return out;
        }
        out.artifactPath = outFile;
        out.ok = true;
        return out;
    }

    std::cerr << "ark-plugin: could not determine build language for " << absPath << "\n";
    return out;
}

void rememberPluginSource(const std::string& name, const std::string& sourcePath,
                          const std::string& installedPath, const std::string& kind,
                          bool persist) {
    if (name.empty()) return;
    g_sessionSources[name] = SourceRecord{sourcePath, installedPath, kind};
    if (!persist) return;
    std::string db = sourcesDbPath();
    mkdirs(parentDirOf(db));
    std::vector<std::string> lines;
    {
        std::ifstream in(db);
        std::string ln;
        while (std::getline(in, ln)) {
            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
            size_t b = ln.find('|');
            if (b != std::string::npos && ln.substr(0, b) == name) continue;
            if (!ln.empty()) lines.push_back(ln);
        }
    }
    lines.push_back(name + "|" + sourcePath + "|" + installedPath + "|" + kind);
    std::ofstream out(db, std::ios::trunc);
    for (const auto& ln : lines) out << ln << "\n";
}

bool lookupPluginSource(const std::string& name, std::string& sourcePathOut,
                        std::string& installedPathOut, std::string& kindOut) {
    if (auto it = g_sessionSources.find(name); it != g_sessionSources.end()) {
        sourcePathOut = it->second.sourcePath;
        installedPathOut = it->second.installedPath;
        kindOut = it->second.kind;
        return true;
    }
    std::ifstream in(sourcesDbPath());
    std::string ln;
    while (std::getline(in, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        std::vector<std::string> cols;
        size_t p = 0;
        while (p <= ln.size()) {
            size_t b = ln.find('|', p);
            cols.push_back(b == std::string::npos ? ln.substr(p) : ln.substr(p, b - p));
            if (b == std::string::npos) break;
            p = b + 1;
        }
        if (cols.size() >= 4 && cols[0] == name) {
            sourcePathOut = cols[1];
            installedPathOut = cols[2];
            kindOut = cols[3];
            return true;
        }
    }
    return false;
}

std::string installBuiltArtifact(const BuildOutcome& outcome, const std::string& overrideName) {
    if (!outcome.ok || outcome.artifactPath.empty()) return "";
    std::string pname = overrideName.empty() ? outcome.name : overrideName;
    bool isNative = (outcome.kind == "native-lib");
    std::string targetDir = configRoot() + (isNative ? "/native-plugins" : "/rpc-plugins");
    mkdirs(targetDir);
    std::string dest = targetDir + "/" + pname + (isNative ? sharedLibExt() : exeExt());
    if (!copyBinaryFile(outcome.artifactPath, dest)) {
        std::cerr << "ark-plugin: failed to install artifact to " << dest << "\n";
        return "";
    }
    rememberPluginSource(pname, outcome.sourcePath, dest, outcome.kind, /*persist=*/true);
    return dest;
}

int cmdSdk(const std::vector<std::string>& args) {
    std::string sub = args.empty() ? "path" : args[0];
    bool force = false;
    for (const auto& a : args) if (a == "--force" || a == "-f") force = true;

    if (sub == "sync") {
        if (!ensureSdkSynced(true)) {
            std::cerr << "ark-plugin sdk: failed to write SDK to " << sdkRoot() << "\n";
            return 1;
        }
        std::cout << "synced Ark " ARK_VERSION " C/C++ & Rust SDK -> " << sdkRoot() << "\n";
        return 0;
    }
    if (!ensureSdkSynced(force)) {
        std::cerr << "ark-plugin sdk: failed to sync SDK to " << sdkRoot() << "\n";
        return 1;
    }
    std::string root = sdkRoot();
    if (sub == "path") {
        std::cout << root << "\n";
        return 0;
    }
    if (sub == "cflags" || sub == "cpp-flags") {
        std::string inc = root + "/cpp";
        if (inc.find(' ') != std::string::npos) std::cout << "-std=c++20 -I\"" << inc << "\"\n";
        else std::cout << "-std=c++20 -I" << inc << "\n";
        return 0;
    }
    if (sub == "cpp-path" || sub == "include") {
        std::cout << root << "/cpp\n";
        return 0;
    }
    if (sub == "rust-path") {
        std::cout << root << "/rust/ark-plugin-sdk\n";
        return 0;
    }
    std::cerr << "usage: ark-plugin sdk [path|sync [--force]|cflags|cpp-path|rust-path]\n";
    return 2;
}

int cmdNew(const std::vector<std::string>& args, ShellState& state) {
    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        std::cout <<
            "usage: ark-plugin new <name> [--rust | --rust-native | --cpp | --cpp-rpc | --c] [--dir <path>]\n\n"
            "Templates:\n"
            "  --rust         Rust JSON-RPC 2.0 crate (default; full crates.io support, crash-isolated)\n"
            "  --rust-native  Rust native in-process cdylib (.dylib/.so/.dll, C ABI v1.2)\n"
            "  --cpp          C++20 native in-process shared library (.dylib/.so/.dll)\n"
            "  --cpp-rpc      C++20 JSON-RPC 2.0 executable\n"
            "  --c            C11 native in-process shared library (.dylib/.so/.dll)\n";
        return args.empty() ? 2 : 0;
    }
    std::string name;
    std::string lang = "rust";
    std::string dirOverride;
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        if (a == "--rust") lang = "rust";
        else if (a == "--rust-native") lang = "rust-native";
        else if (a == "--cpp" || a == "--c++") lang = "cpp";
        else if (a == "--cpp-rpc" || a == "--c++-rpc") lang = "cpp-rpc";
        else if (a == "--c") lang = "c";
        else if (a == "--dir" && i + 1 < args.size()) dirOverride = args[++i];
        else if (a.rfind("--dir=", 0) == 0) dirOverride = a.substr(6);
        else if (a[0] != '-' && name.empty()) name = a;
        else {
            std::cerr << "ark-plugin new: unknown option '" << a << "'\n";
            return 2;
        }
    }
    if (!isValidProjectName(name)) {
        std::cerr << "ark-plugin new: invalid plugin name '" << name
                  << "' (use letters, digits, '-' or '_', starting with a letter)\n";
        return 2;
    }
    if (!ensureSdkSynced(false)) {
        std::cerr << "ark-plugin new: failed to sync SDK into " << sdkRoot() << "\n";
        return 1;
    }
    std::string dest = dirOverride.empty()
        ? (toForwardSlashes(state.cwd) + "/" + name)
        : resolveAbsPath(dirOverride, state);
    if (isDir(dest) || isFile(dest)) {
        std::cerr << "ark-plugin new: destination already exists: " << dest << "\n";
        return 1;
    }
    mkdirs(dest + "/src");
    std::string cmdName = sanitizeCmdName(name);
    std::string rustSdk = toForwardSlashes(sdkRoot() + "/rust/ark-plugin-sdk");

    if (lang == "rust") {
        std::string manifest =
            "[plugin]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "description = \"Ark Shell Rust plugin\"\n"
            "lang = \"rust\"\n"
            "kind = \"rpc\"\n"
            "entry = \"src/main.rs\"\n";
        std::string cargo =
            "[package]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "edition = \"2021\"\n\n"
            "[dependencies]\n"
            "ark-plugin-sdk = { path = \"" + rustSdk + "\" }\n"
            "# Add any crates.io dependencies below (serde, tokio, git2, ratatui, rusqlite, reqwest, ...)\n";
        std::string mainRs =
            "use ark_plugin_sdk::json::JsonValue;\n"
            "use ark_plugin_sdk::{CompleteResponse, Completion, Plugin, Response};\n\n"
            "fn main() {\n"
            "    Plugin::builder(\"" + name + "\", \"0.1.0\")\n"
            "        .description(\"Ark Shell Rust plugin\")\n"
            "        .command(\"" + cmdName + "\", |ctx| {\n"
            "            match ctx.args().first().map(String::as_str) {\n"
            "                Some(\"table\") => {\n"
            "                    let mut row = JsonValue::object();\n"
            "                    row.set(\"plugin\", JsonValue::from(\"" + name + "\"));\n"
            "                    row.set(\"cwd\", JsonValue::from(ctx.cwd()));\n"
            "                    row.set(\"data_dir\", JsonValue::from(ctx.data_dir()));\n"
            "                    Response::table(JsonValue::array(vec![row]))\n"
            "                }\n"
            "                Some(\"pipe\") => {\n"
            "                    Response::text(format!(\"stdin({} bytes): {}\\n\", ctx.stdin().len(), ctx.stdin()))\n"
            "                }\n"
            "                _ => {\n"
            "                    let who = ctx.args().first().map(String::as_str).unwrap_or(\"ark\");\n"
            "                    Response::text(format!(\"hello from Rust (" + name + "), {who}!\\n\"))\n"
            "                }\n"
            "            }\n"
            "        })\n"
            "        .completer(\"" + cmdName + "\", |_ctx| {\n"
            "            CompleteResponse::items(vec![\n"
            "                Completion::new(\"table\", \"Render a structured Nu-style table\"),\n"
            "                Completion::new(\"pipe\", \"Inspect piped stdin\"),\n"
            "            ])\n"
            "            .suppress_files(true)\n"
            "        })\n"
            "        .run();\n"
            "}\n";
        writeFileText(dest + "/ark-plugin.toml", manifest);
        writeFileText(dest + "/Cargo.toml", cargo);
        writeFileText(dest + "/src/main.rs", mainRs);
    } else if (lang == "rust-native") {
        std::string snake = toSnakeCase(name);
        std::string manifest =
            "[plugin]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "description = \"Ark Shell native in-process Rust plugin\"\n"
            "lang = \"rust-native\"\n"
            "kind = \"native-lib\"\n"
            "crate_name = \"" + snake + "\"\n"
            "entry = \"src/lib.rs\"\n";
        std::string cargo =
            "[package]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "edition = \"2021\"\n\n"
            "[lib]\n"
            "name = \"" + snake + "\"\n"
            "crate-type = [\"cdylib\"]\n\n"
            "[dependencies]\n"
            "ark-plugin-sdk = { path = \"" + rustSdk + "\" }\n"
            "# Add any crates.io dependencies below!\n";
        std::string libRs =
            "use ark_plugin_sdk::native::{CompleteResult, Completion};\n\n"
            "ark_plugin_sdk::export_native_plugin!(\n"
            "    \"" + name + "\",\n"
            "    \"0.1.0\",\n"
            "    \"Ark Shell native in-process Rust plugin\",\n"
            "    |p| {\n"
            "        p.command(\"" + cmdName + "\", \"Run native Rust command\", |ctx, args| {\n"
            "            match args.get(1).map(String::as_str) {\n"
            "                Some(\"eval\") => {\n"
            "                    let (rc, out) = ctx.eval_capture(\"echo native-rust-eval-ok\");\n"
            "                    ctx.write_stdout(format!(\"rc={rc} out={out}\"));\n"
            "                    0\n"
            "                }\n"
            "                Some(\"table\") => {\n"
            "                    ctx.print_json_table(r#\"[{\"plugin\":\"" + name + "\",\"mode\":\"rust-native\"}]\"#);\n"
            "                    0\n"
            "                }\n"
            "                _ => {\n"
            "                    let who = args.get(1).map(String::as_str).unwrap_or(\"ark\");\n"
            "                    ctx.write_stdout(format!(\"hello from native Rust (" + name + "), {who}!\\n\"));\n"
            "                    0\n"
            "                }\n"
            "            }\n"
            "        });\n"
            "        p.completer(\"" + cmdName + "\", |_ctx, _cmd, _words, _idx, _cur| {\n"
            "            CompleteResult::items(vec![\n"
            "                Completion::new(\"table\", \"Render a Nu-style table\"),\n"
            "                Completion::new(\"eval\", \"Run eval_capture inside Ark\"),\n"
            "            ])\n"
            "            .suppress_files(true)\n"
            "        });\n"
            "    }\n"
            ");\n";
        writeFileText(dest + "/ark-plugin.toml", manifest);
        writeFileText(dest + "/Cargo.toml", cargo);
        writeFileText(dest + "/src/lib.rs", libRs);
    } else if (lang == "cpp") {
        std::string manifest =
            "[plugin]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "description = \"Ark Shell native C++20 plugin\"\n"
            "lang = \"cpp\"\n"
            "kind = \"native-lib\"\n"
            "entry = \"src/plugin.cpp\"\n\n"
            "[build]\n"
            "sources = [\"src/plugin.cpp\"]\n"
            "cflags = []\n"
            "ldflags = []\n";
        std::string cpp =
            "#include \"ark_native_plugin.hpp\"\n\n"
            "ARK_DEFINE_NATIVE_PLUGIN(\"" + name + "\", \"0.1.0\", \"Ark Shell native C++20 plugin\", [](ark::native::Plugin& p) {\n"
            "    p.command(\"" + cmdName + "\", \"Run native C++ command\", [](ark::native::Context& ctx, const std::vector<std::string>& args) {\n"
            "        if (args.size() > 1 && args[1] == \"table\") {\n"
            "            ctx.printJsonTable(R\"([{\"plugin\":\"" + name + "\",\"mode\":\"cpp-native\"}])\");\n"
            "            return 0;\n"
            "        }\n"
            "        if (args.size() > 1 && args[1] == \"eval\") {\n"
            "            auto [rc, out] = ctx.evalCapture(\"echo native-cpp-eval-ok\");\n"
            "            ctx.writeStdout(\"rc=\" + std::to_string(rc) + \" out=\" + out);\n"
            "            return 0;\n"
            "        }\n"
            "        std::string who = args.size() > 1 ? args[1] : \"ark\";\n"
            "        ctx.writeStdout(\"hello from native C++ (" + name + "), \" + who + \"!\\n\");\n"
            "        return 0;\n"
            "    });\n"
            "    p.completer(\"" + cmdName + "\", [](ark::native::Context&, const std::string&, const std::vector<std::string>&, int, const std::string&) {\n"
            "        return ark::native::CompleteResult{\n"
            "            {{\"table\", \"Render a Nu-style table\"}, {\"eval\", \"Capture Ark command output\"}},\n"
            "            true\n"
            "        };\n"
            "    });\n"
            "})\n";
        writeFileText(dest + "/ark-plugin.toml", manifest);
        writeFileText(dest + "/src/plugin.cpp", cpp);
    } else if (lang == "cpp-rpc") {
        std::string manifest =
            "[plugin]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "description = \"Ark Shell C++20 JSON-RPC plugin\"\n"
            "lang = \"cpp-rpc\"\n"
            "kind = \"rpc\"\n"
            "entry = \"src/main.cpp\"\n\n"
            "[build]\n"
            "sources = [\"src/main.cpp\"]\n"
            "cflags = []\n"
            "ldflags = []\n";
        std::string cpp =
            "#include \"ark_plugin.hpp\"\n\n"
            "int main() {\n"
            "    using namespace ark::rpc;\n"
            "    return Plugin(\"" + name + "\", \"0.1.0\")\n"
            "        .description(\"Ark Shell C++20 JSON-RPC plugin\")\n"
            "        .command(\"" + cmdName + "\", [](const CommandCtx& ctx) {\n"
            "            std::string who = ctx.argv.empty() ? \"ark\" : ctx.argv[0];\n"
            "            return Response::text(\"hello from C++ RPC (" + name + "), \" + who + \"!\\n\");\n"
            "        })\n"
            "        .run();\n"
            "}\n";
        writeFileText(dest + "/ark-plugin.toml", manifest);
        writeFileText(dest + "/src/main.cpp", cpp);
    } else if (lang == "c") {
        std::string manifest =
            "[plugin]\n"
            "name = \"" + name + "\"\n"
            "version = \"0.1.0\"\n"
            "description = \"Ark Shell native C11 plugin\"\n"
            "lang = \"c\"\n"
            "kind = \"native-lib\"\n"
            "entry = \"src/plugin.c\"\n\n"
            "[build]\n"
            "sources = [\"src/plugin.c\"]\n"
            "cflags = []\n"
            "ldflags = []\n";
        std::string csrc =
            "#include \"ark_plugin_abi.h\"\n"
            "#include <string.h>\n\n"
            "static const ArkHostApi* g_host = NULL;\n\n"
            "static int cmd_run(ArkContext* ctx, int argc, const char* const* argv, void* ud) {\n"
            "    (void)ud;\n"
            "    const char* who = (argc > 1 && argv[1]) ? argv[1] : \"ark\";\n"
            "    const char* prefix = \"hello from C (" + name + "), \";\n"
            "    g_host->write_stdout(ctx, prefix, strlen(prefix));\n"
            "    g_host->write_stdout(ctx, who, strlen(who));\n"
            "    g_host->write_stdout(ctx, \"!\\n\", 2);\n"
            "    return 0;\n"
            "}\n\n"
            "ARK_PLUGIN_EXPORT int ark_plugin_init(const ArkHostApi* host, ArkPluginInfo* info) {\n"
            "    if (!host || !info || host->abi_version != ARK_PLUGIN_ABI_VERSION) return -1;\n"
            "    g_host = host;\n"
            "    info->abi_version = ARK_PLUGIN_ABI_VERSION;\n"
            "    info->name = \"" + name + "\";\n"
            "    info->version = \"0.1.0\";\n"
            "    info->description = \"Ark Shell native C11 plugin\";\n"
            "    host->register_command(\"" + cmdName + "\", \"Run native C command\", cmd_run, NULL);\n"
            "    return 0;\n"
            "}\n";
        writeFileText(dest + "/ark-plugin.toml", manifest);
        writeFileText(dest + "/src/plugin.c", csrc);
    }

    std::cout << "created " << lang << " plugin project -> " << dest << "\n"
              << "  build & load live:  ark-plugin build " << name << " --load\n"
              << "  install on startup: ark-plugin build " << name << " --install\n";
    return 0;
}

int cmdBuild(const std::vector<std::string>& args, ShellState& state) {
    std::string target = ".";
    bool debugMode = false;
    bool doLoad = false;
    bool doInstall = false;
    std::string asName;

    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        if (a == "--debug" || a == "-d") debugMode = true;
        else if (a == "--release" || a == "-r") debugMode = false;
        else if (a == "--load" || a == "-l") doLoad = true;
        else if (a == "--install" || a == "-i") { doInstall = true; doLoad = true; }
        else if (a == "--as" && i + 1 < args.size()) asName = args[++i];
        else if (a.rfind("--as=", 0) == 0) asName = a.substr(5);
        else if (a[0] != '-') target = a;
        else {
            std::cerr << "ark-plugin build: unknown option '" << a << "'\n";
            return 2;
        }
    }

    BuildOutcome res = buildPluginProject(target, state, debugMode, /*useCache=*/false);
    if (!res.ok) return 1;
    std::string loadName = asName.empty() ? res.name : asName;
    std::cout << "built " << loadName << " [" << res.lang << "/" << res.kind << "] -> " << res.artifactPath << "\n";

    std::string loadTarget = res.artifactPath;
    if (doInstall) {
        std::string installed = installBuiltArtifact(res, loadName);
        if (installed.empty()) return 1;
        loadTarget = installed;
        std::cout << "installed -> " << installed << "\n";
    } else {
        rememberPluginSource(loadName, res.sourcePath, "", res.kind, /*persist=*/false);
    }

    if (doLoad) {
        return arkplugins::loadPlugin(loadTarget, res.kind, state, loadName);
    }
    return 0;
}

int cmdRebuild(const std::vector<std::string>& args, ShellState& state) {
    if (args.empty()) {
        std::cerr << "usage: ark-plugin rebuild <plugin-name|path> [--debug|--release]\n";
        return 2;
    }
    std::string target = args[0];
    bool debugMode = false;
    for (size_t i = 1; i < args.size(); i++) {
        if (args[i] == "--debug" || args[i] == "-d") debugMode = true;
        else if (args[i] == "--release" || args[i] == "-r") debugMode = false;
    }

    std::string srcPath, installedPath, kind;
    std::string name = target;
    bool fromRegistry = lookupPluginSource(target, srcPath, installedPath, kind);
    if (!fromRegistry) {
        srcPath = target;
        name = "";
    }

    BuildOutcome res = buildPluginProject(srcPath, state, debugMode, /*useCache=*/false);
    if (!res.ok) return 1;
    if (name.empty()) name = res.name;

    std::string loadTarget = res.artifactPath;
    if (!installedPath.empty()) {
        std::string updated = installBuiltArtifact(res, name);
        if (updated.empty()) return 1;
        loadTarget = updated;
    } else {
        rememberPluginSource(name, res.sourcePath, "", res.kind, /*persist=*/false);
    }

    int rc = arkplugins::loadPlugin(loadTarget, res.kind, state, name);
    if (rc == 0) std::cout << "rebuilt & hot-reloaded " << name << " (" << loadTarget << ")\n";
    return rc;
}

} // namespace arkplugindev
