#include "plugin_registry.h"
#include "exec.h"
#include "platform.h"
#include "plugin_dev.h"
#include "plugins.h"
#include "value.h"
#include "version.h"
#include "win_compat.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

namespace fs = std::filesystem;

namespace arkregistry {

namespace {

std::string toForwardSlashes(std::string s) {
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}

std::string toLower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) a++;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

bool startsWith(const std::string& s, const std::string& pfx) {
    return s.size() >= pfx.size() && s.compare(0, pfx.size(), pfx) == 0;
}

bool endsWith(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

bool isSafeName(const std::string& s) {
    if (s.empty() || s.size() > 64 || s[0] == '-' || s[0] == '.') return false;
    if (s.find("..") != std::string::npos) return false;
    for (char c : s) {
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

bool isSafeRelSubdir(const std::string& s) {
    if (s.empty()) return true;
    if (s[0] == '/' || s[0] == '\\') return false;
    if (s.find("..") != std::string::npos || s.find(':') != std::string::npos) return false;
    return true;
}

std::string configRoot() {
    const char* h = getenv("HOME");
#ifdef _WIN32
    if (!h || !*h) h = getenv("USERPROFILE");
#endif
    return toForwardSlashes(std::string(h ? h : "")) + "/.config/ark";
}

std::string expandHome(const std::string& p) {
    if (p.empty() || p[0] != '~') return p;
    const char* h = getenv("HOME");
#ifdef _WIN32
    if (!h || !*h) h = getenv("USERPROFILE");
#endif
    if (!h || !*h) return p;
    if (p.size() == 1 || p[1] == '/' || p[1] == '\\')
        return toForwardSlashes(std::string(h)) + toForwardSlashes(p.substr(1));
    return p;
}

bool isFile(const std::string& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

bool isDir(const std::string& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

std::string readFileText(const std::string& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return "";
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeFileText(const std::string& p, const std::string& data) {
    std::error_code ec;
    fs::path fp(p);
    if (fp.has_parent_path()) fs::create_directories(fp.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;
    out.write(data.data(), (std::streamsize)data.size());
    return out.good();
}

time_t fileMtime(const std::string& p) {
    struct stat st{};
    return stat(p.c_str(), &st) == 0 ? st.st_mtime : 0;
}

std::string isoTimestampNow() {
    time_t now = std::time(nullptr);
    struct tm tmb{};
#ifdef _WIN32
    gmtime_s(&tmb, &now);
#else
    gmtime_r(&now, &tmb);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tmb.tm_year + 1900, tmb.tm_mon + 1, tmb.tm_mday,
                  tmb.tm_hour, tmb.tm_min, tmb.tm_sec);
    return buf;
}

long registryTtlSeconds() {
    const char* env = getenv("ARK_PLUGIN_REGISTRY_TTL");
    if (env && *env) {
        long v = std::atol(env);
        if (v >= 0) return v;
    }
    return 3600;
}

bool isFileUrl(const std::string& url, std::string& localPathOut) {
    if (startsWith(url, "file://")) {
        std::string p = url.substr(7);
#ifdef _WIN32
        // file:///C:/foo -> C:/foo
        if (p.size() >= 3 && p[0] == '/' && std::isalpha((unsigned char)p[1]) && p[2] == ':')
            p.erase(0, 1);
#endif
        localPathOut = p;
        return true;
    }
    if (url.find("://") == std::string::npos && !startsWith(url, "git@")) {
        std::string exp = expandHome(url);
        if (isFile(exp) || isDir(exp) || startsWith(url, "/") || startsWith(url, "./") ||
            startsWith(url, "../") || startsWith(url, "~/") ||
            (url.size() >= 2 && std::isalpha((unsigned char)url[0]) && url[1] == ':')) {
            localPathOut = exp;
            return true;
        }
    }
    return false;
}

bool hasExecutable(const std::string& tool) {
    return !platform::resolveExecutable(tool).empty();
}

// Run a short external command silently and return its exit code.
int runSilentCommand(const std::vector<std::string>& argv) {
    int nullFd = ::open(platform::nullDevice().c_str(), O_WRONLY);
    std::vector<platform::SpawnRedirect> redirs;
    if (nullFd >= 0) {
        redirs.push_back({1, nullFd});
        redirs.push_back({2, nullFd});
    }
    int exitStatus = 1;
    int launchErr = platform::spawnWait(argv, redirs, exitStatus);
    if (nullFd >= 0) ::close(nullFd);
    return launchErr == 0 ? exitStatus : -1;
}

// Fetch a remote URL (or local file:// path) to `destPath`.
bool downloadUrlToFile(const std::string& url, const std::string& destPath, std::string& errOut) {
    if (!isAllowedRegistryUrl(url)) {
        errOut = "disallowed URL scheme (only https://, file://, or localhost allowed; set ARK_PLUGIN_ALLOW_INSECURE_HTTP=1 to allow http://): " + url;
        return false;
    }
    std::string localPath;
    if (isFileUrl(url, localPath)) {
        if (!isFile(localPath)) {
            errOut = "local file not found: " + localPath;
            return false;
        }
        std::error_code ec;
        fs::path dp(destPath);
        if (dp.has_parent_path()) fs::create_directories(dp.parent_path(), ec);
        fs::copy_file(localPath, destPath, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            errOut = "failed to read local file " + localPath + ": " + ec.message();
            return false;
        }
        return true;
    }

    std::error_code ec;
    fs::path dp(destPath);
    if (dp.has_parent_path()) fs::create_directories(dp.parent_path(), ec);
    std::string tmpPath = destPath + ".part." + std::to_string((long)getpid());
    fs::remove(tmpPath, ec);

    int rc = -1;
    if (hasExecutable("curl")) {
        rc = runSilentCommand({
            "curl", "-fsSL", "--connect-timeout", "8", "--max-time", "30",
            "-A", std::string("ark-shell/") + ARK_VERSION,
            "-o", tmpPath, "--", url
        });
    } else if (hasExecutable("wget")) {
        rc = runSilentCommand({
            "wget", "-q", "-T", "15", "-O", tmpPath, "--", url
        });
    } else {
        errOut = "neither `curl` nor `wget` found on PATH";
        return false;
    }

    if (rc != 0 || !isFile(tmpPath)) {
        fs::remove(tmpPath, ec);
        errOut = "download failed (rc=" + std::to_string(rc) + ") for " + url;
        return false;
    }
    fs::remove(destPath, ec);
    fs::rename(tmpPath, destPath, ec);
    if (ec) {
        fs::copy_file(tmpPath, destPath, fs::copy_options::overwrite_existing, ec);
        fs::remove(tmpPath, ec);
        if (ec) {
            errOut = "failed to finalize download to " + destPath;
            return false;
        }
    }
    return true;
}

std::string makeTempStageDir(const std::string& tag) {
    std::string base = configRoot() + "/cache/stage";
    std::error_code ec;
    fs::create_directories(base, ec);
    static int seq = 0;
    std::string dir = base + "/" + tag + "-" + std::to_string((long)getpid()) + "-" + std::to_string(++seq);
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string registriesListPath() { return configRoot() + "/registries.list"; }
std::string registryCacheDir()   { return configRoot() + "/cache/registry"; }
std::string installedJsonPath()  { return configRoot() + "/registry-installed.json"; }

bool copyTree(const std::string& src, const std::string& dst, std::string& errOut) {
    std::error_code ec;
    if (fs::is_regular_file(src, ec)) {
        fs::path dp(dst);
        if (dp.has_parent_path()) fs::create_directories(dp.parent_path(), ec);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if (ec) { errOut = ec.message(); return false; }
        return true;
    }
    if (!fs::is_directory(src, ec)) {
        errOut = "source does not exist: " + src;
        return false;
    }
    fs::create_directories(dst, ec);
    fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) { errOut = ec.message(); return false; }
    return true;
}

void removeFromPluginsList(const std::string& name) {
    std::string manifestPath = configRoot() + "/plugins.list";
    if (!isFile(manifestPath)) return;
    std::vector<std::string> keep;
    std::ifstream in(manifestPath);
    std::string ln;
    while (std::getline(in, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        size_t bar = ln.find('|');
        if (bar != std::string::npos && ln.substr(0, bar) == name) continue;
        keep.push_back(ln);
    }
    std::ofstream out(manifestPath, std::ios::trunc);
    if (out.is_open()) for (const auto& k : keep) out << k << "\n";
}

void removeFromPluginsSources(const std::string& name) {
    std::string path = configRoot() + "/plugins.sources";
    if (!isFile(path)) return;
    std::vector<std::string> keep;
    std::ifstream in(path);
    std::string ln;
    while (std::getline(in, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        size_t bar = ln.find('|');
        if (bar != std::string::npos && ln.substr(0, bar) == name) continue;
        keep.push_back(ln);
    }
    std::ofstream out(path, std::ios::trunc);
    if (out.is_open()) for (const auto& k : keep) out << k << "\n";
}

bool supportsCurrentPlatform(const RegistryPlugin& p) {
    if (p.platforms.empty()) return true;
    std::string os = hostOs();
    std::string full = hostPlatformKey();
    for (const auto& pl : p.platforms) {
        std::string lo = toLower(pl);
        if (lo == "all" || lo == "*" || lo == os || lo == full) return true;
        if (os == "macos" && (lo == "darwin" || lo == "osx")) return true;
        if (os == "windows" && lo == "win32") return true;
    }
    return false;
}

const ArtifactSpec* findPlatformArtifact(const RegistryPlugin& p) {
    std::string want = hostPlatformKey();
    for (const auto& kv : p.artifacts) {
        if (toLower(kv.first) == want && !kv.second.url.empty()) return &kv.second;
    }
    std::string os = hostOs();
    for (const auto& kv : p.artifacts) {
        if (toLower(kv.first) == os && !kv.second.url.empty()) return &kv.second;
    }
    return nullptr;
}

std::string nativeLibExt() {
#if defined(_WIN32)
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}

std::string urlFileName(const std::string& url) {
    std::string clean = url;
    if (auto q = clean.find('?'); q != std::string::npos) clean.resize(q);
    if (auto h = clean.find('#'); h != std::string::npos) clean.resize(h);
    while (!clean.empty() && (clean.back() == '/' || clean.back() == '\\')) clean.pop_back();
    auto sl = clean.find_last_of("/\\");
    return sl == std::string::npos ? clean : clean.substr(sl + 1);
}

void addToPluginsList(const std::string& name, const std::string& dest, const std::string& mode) {
    std::string manifestPath = configRoot() + "/plugins.list";
    std::vector<std::string> lines;
    {
        std::ifstream in(manifestPath);
        std::string ln;
        while (std::getline(in, ln)) {
            if (!ln.empty() && ln.back() == '\r') ln.pop_back();
            size_t bar = ln.find('|');
            if (bar != std::string::npos && ln.substr(0, bar) == name) continue;
            if (!ln.empty()) lines.push_back(ln);
        }
    }
    lines.push_back(name + "|" + dest + "|" + mode + "|1");
    std::error_code ec;
    fs::create_directories(configRoot(), ec);
    std::ofstream mf(manifestPath, std::ios::trunc);
    if (mf.is_open()) for (const auto& ln : lines) mf << ln << "\n";
}

} // namespace

// ── Built-in Pure-C++20 SHA-256 (FIPS 180-4) ────────────────────────────────

std::string sha256Hex(const uint8_t* data, size_t len) {
    static constexpr uint32_t kK[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t h[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    auto rotr = [](uint32_t x, uint32_t n) -> uint32_t { return (x >> n) | (x << (32 - n)); };
    auto processBlock = [&](const uint8_t* blk) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
                   ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    size_t full = (len / 64) * 64;
    for (size_t off = 0; off < full; off += 64) processBlock(data + off);

    uint8_t tail[128] = {0};
    size_t rem = len - full;
    if (rem > 0) std::memcpy(tail, data + full, rem);
    tail[rem] = 0x80;
    size_t padTotal = (rem < 56) ? 64 : 128;
    uint64_t bitLen = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++) tail[padTotal - 1 - i] = (uint8_t)((bitLen >> (i * 8)) & 0xFF);
    processBlock(tail);
    if (padTotal == 128) processBlock(tail + 64);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; i++) {
        for (int shift = 28; shift >= 0; shift -= 4)
            out += kHex[(h[i] >> shift) & 0xF];
    }
    return out;
}

std::string sha256Hex(const std::string& data) {
    return sha256Hex(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

std::string sha256File(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return "";
    std::ostringstream ss;
    ss << in.rdbuf();
    return sha256Hex(ss.str());
}

// ── Semver & Platform Helpers ───────────────────────────────────────────────

static std::array<int, 3> parseSemverTriplet(const std::string& v) {
    std::array<int, 3> out{0, 0, 0};
    size_t i = 0;
    if (i < v.size() && (v[i] == 'v' || v[i] == 'V')) i++;
    for (int k = 0; k < 3 && i < v.size(); k++) {
        int num = 0;
        while (i < v.size() && std::isdigit((unsigned char)v[i])) {
            num = num * 10 + (v[i] - '0');
            i++;
        }
        out[k] = num;
        if (i < v.size() && v[i] == '.') i++;
        else break;
    }
    return out;
}

int compareSemver(const std::string& a, const std::string& b) {
    auto ta = parseSemverTriplet(a);
    auto tb = parseSemverTriplet(b);
    for (int k = 0; k < 3; k++) {
        if (ta[k] != tb[k]) return ta[k] < tb[k] ? -1 : 1;
    }
    return 0;
}

bool satisfiesMinVersion(const std::string& current, const std::string& minReq) {
    if (minReq.empty()) return true;
    return compareSemver(current, minReq) >= 0;
}

std::string hostOs() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

std::string hostArch() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
}

std::string hostPlatformKey() {
    return hostOs() + "-" + hostArch();
}

std::string defaultRegistryUrl() {
    if (const char* env = getenv("ARK_PLUGIN_REGISTRY"); env && *env) {
        return trim(env);
    }
    return "https://raw.githubusercontent.com/Hexadecimall/arkshell/main/registry/plugins.json";
}

bool isAllowedRegistryUrl(const std::string& url) {
    std::string u = trim(url);
    if (u.empty()) return false;
    std::string low = toLower(u);
    if (startsWith(low, "https://") || startsWith(low, "file://")) return true;
    if (startsWith(low, "http://localhost") || startsWith(low, "http://127.0.0.1") ||
        startsWith(low, "http://[::1]"))
        return true;
    if (startsWith(low, "http://")) {
        const char* allow = getenv("ARK_PLUGIN_ALLOW_INSECURE_HTTP");
        return allow && std::string(allow) == "1";
    }
    // Plain local filesystem path (no scheme)
    if (u.find("://") == std::string::npos && !startsWith(low, "git@")) return true;
    return false;
}

// ── Registry JSON Parsing & Search Ranking ──────────────────────────────────

bool parseRegistryJson(const std::string& jsonText,
                       const std::string& registryName,
                       std::vector<RegistryPlugin>& outPlugins,
                       std::string& errOut) {
    Value root;
    if (!fromJson(jsonText, root)) {
        errOut = "invalid JSON in registry '" + registryName + "'";
        return false;
    }
    const Value* arr = nullptr;
    if (root.isRecord()) {
        arr = root.find("plugins");
    } else if (root.isList()) {
        arr = &root;
    }
    if (!arr || !arr->isList()) {
        errOut = "registry '" + registryName + "' missing \"plugins\" array";
        return false;
    }

    auto getStr = [](const Value& rec, const char* key) -> std::string {
        const Value* v = rec.find(key);
        return v ? v->asString() : "";
    };

    for (const auto& item : arr->list) {
        if (!item.isRecord()) continue;
        RegistryPlugin p;
        p.name = getStr(item, "name");
        if (!isSafeName(p.name)) continue;
        p.version = getStr(item, "version");
        p.author = getStr(item, "author");
        p.description = getStr(item, "description");
        p.kind = getStr(item, "kind");
        p.lang = getStr(item, "lang");
        if (p.lang.empty()) p.lang = p.kind.empty() ? "ark" : p.kind;
        if (p.kind.empty()) p.kind = "auto";
        p.repo = getStr(item, "repo");
        p.subdir = getStr(item, "subdir");
        if (!isSafeRelSubdir(p.subdir)) continue;
        p.ref = getStr(item, "ref");
        p.url = getStr(item, "url");
        p.sha256 = toLower(getStr(item, "sha256"));
        p.minArk = getStr(item, "min_ark");
        p.abi = getStr(item, "abi");
        p.homepage = getStr(item, "homepage");
        p.license = getStr(item, "license");
        p.registryName = registryName;

        if (const Value* pls = item.find("platforms"); pls && pls->isList()) {
            for (const auto& e : pls->list) {
                std::string s = e.asString();
                if (!s.empty()) p.platforms.push_back(s);
            }
        }
        if (const Value* tgs = item.find("tags"); tgs && tgs->isList()) {
            for (const auto& e : tgs->list) {
                std::string s = e.asString();
                if (!s.empty()) p.tags.push_back(s);
            }
        }
        const Value* arts = item.find("artifacts");
        if (!arts || !arts->isRecord()) arts = item.find("binaries");
        if (arts && arts->isRecord()) {
            for (size_t i = 0; i < arts->recSize(); i++) {
                const auto& plat = arts->recKeys[i];
                const auto& val = arts->recVals[i];
                ArtifactSpec spec;
                if (val.isRecord()) {
                    spec.url = getStr(val, "url");
                    spec.sha256 = toLower(getStr(val, "sha256"));
                } else {
                    spec.url = val.asString();
                }
                if (!spec.url.empty()) p.artifacts.push_back({plat, std::move(spec)});
            }
        }
        outPlugins.push_back(std::move(p));
    }
    return true;
}

int scorePluginMatch(const RegistryPlugin& p, const std::string& query) {
    std::string q = toLower(trim(query));
    if (q.empty()) return 10;
    std::string nm = toLower(p.name);
    if (nm == q) return 1000;
    if (startsWith(nm, q)) return 500;
    if (nm.find(q) != std::string::npos) return 250;
    for (const auto& t : p.tags) {
        std::string lt = toLower(t);
        if (lt == q) return 200;
        if (lt.find(q) != std::string::npos) return 120;
    }
    std::string desc = toLower(p.description);
    if (desc.find(q) != std::string::npos) return 90;
    std::string auth = toLower(p.author);
    if (auth.find(q) != std::string::npos) return 60;
    std::string lg = toLower(p.lang);
    if (lg == q) return 50;
    return 0;
}

// ── Registry Sources & Caching ──────────────────────────────────────────────

std::vector<RegistrySource> listRegistries() {
    std::vector<RegistrySource> out;
    // Allow comma-separated URLs in ARK_PLUGIN_REGISTRY as well.
    std::string def = defaultRegistryUrl();
    size_t pos = 0;
    int idx = 0;
    while (pos <= def.size()) {
        size_t comma = def.find(',', pos);
        std::string u = trim(comma == std::string::npos ? def.substr(pos) : def.substr(pos, comma - pos));
        if (!u.empty()) {
            std::string rname = (idx == 0) ? "official" : ("env-" + std::to_string(idx));
            out.push_back(RegistrySource{rname, u, true});
            idx++;
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }

    // Load user-added registries from ~/.config/ark/registries.list (`name|url`)
    std::ifstream in(registriesListPath());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t bar = line.find('|');
        if (bar == std::string::npos) continue;
        std::string rn = trim(line.substr(0, bar));
        std::string ru = trim(line.substr(bar + 1));
        if (!isSafeName(rn) || ru.empty()) continue;
        bool replaced = false;
        for (auto& existing : out) {
            if (existing.name == rn) { existing.url = ru; replaced = true; break; }
        }
        if (!replaced) out.push_back(RegistrySource{rn, ru, false});
    }
    return out;
}

static bool loadOneRegistry(const RegistrySource& src,
                            bool forceRefresh,
                            std::vector<RegistryPlugin>& out,
                            bool quiet) {
    std::string localPath;
    if (isFileUrl(src.url, localPath)) {
        std::string txt = readFileText(localPath);
        if (txt.empty()) {
            if (!quiet) std::cerr << "ark-plugin registry: cannot read " << localPath << "\n";
            return false;
        }
        std::string err;
        if (!parseRegistryJson(txt, src.name, out, err)) {
            if (!quiet) std::cerr << "ark-plugin registry: " << err << "\n";
            return false;
        }
        // Mirror local registry into cache so Tab completions stay instant too
        writeFileText(registryCacheDir() + "/" + src.name + ".json", txt);
        return true;
    }

    std::string cacheFile = registryCacheDir() + "/" + src.name + ".json";
    long ttl = registryTtlSeconds();
    bool cacheFresh = false;
    if (!forceRefresh && isFile(cacheFile)) {
        time_t age = std::time(nullptr) - fileMtime(cacheFile);
        if (age >= 0 && age <= ttl) cacheFresh = true;
    }

    if (!cacheFresh) {
        std::string err;
        if (!downloadUrlToFile(src.url, cacheFile, err)) {
            if (isFile(cacheFile)) {
                if (!quiet)
                    std::cerr << "ark-plugin registry: refresh failed for '" << src.name
                              << "' (" << err << "); using cached index\n";
            } else {
                if (!quiet)
                    std::cerr << "ark-plugin registry: failed to fetch '" << src.name
                              << "': " << err << "\n";
                return false;
            }
        }
    }

    std::string txt = readFileText(cacheFile);
    if (txt.empty()) return false;
    std::string err;
    if (!parseRegistryJson(txt, src.name, out, err)) {
        if (!quiet) std::cerr << "ark-plugin registry: " << err << "\n";
        return false;
    }
    return true;
}

std::vector<RegistryPlugin> loadCatalog(bool forceRefresh,
                                        const std::string& onlyRegistry,
                                        bool quiet) {
    std::vector<RegistryPlugin> all;
    for (const auto& src : listRegistries()) {
        if (!onlyRegistry.empty() && src.name != onlyRegistry) continue;
        loadOneRegistry(src, forceRefresh, all, quiet);
    }
    // Deduplicate by plugin name (earlier registry wins, e.g. official or override)
    std::vector<RegistryPlugin> uniq;
    for (auto& p : all) {
        bool seen = false;
        for (const auto& u : uniq) if (u.name == p.name) { seen = true; break; }
        if (!seen) uniq.push_back(std::move(p));
    }
    return uniq;
}

// ── Installed Registry Metadata ─────────────────────────────────────────────

std::vector<InstalledRecord> loadInstalledRecords() {
    std::vector<InstalledRecord> out;
    std::string txt = readFileText(installedJsonPath());
    if (txt.empty()) return out;
    Value root;
    if (!fromJson(txt, root) || !root.isList()) return out;
    auto gs = [](const Value& r, const char* k) -> std::string {
        const Value* v = r.find(k);
        return v ? v->asString() : "";
    };
    for (const auto& item : root.list) {
        if (!item.isRecord()) continue;
        InstalledRecord rec;
        rec.name = gs(item, "name");
        if (rec.name.empty()) continue;
        rec.version = gs(item, "version");
        rec.registry = gs(item, "registry");
        rec.source = gs(item, "source");
        rec.kind = gs(item, "kind");
        rec.lang = gs(item, "lang");
        rec.installedPath = gs(item, "installed_path");
        rec.sourceDir = gs(item, "source_dir");
        rec.sha256 = gs(item, "sha256");
        rec.installedAt = gs(item, "installed_at");
        out.push_back(std::move(rec));
    }
    return out;
}

bool saveInstalledRecords(const std::vector<InstalledRecord>& records) {
    std::vector<Value> list;
    list.reserve(records.size());
    for (const auto& r : records) {
        Value rec = Value::record();
        rec.set("name", Value::str(r.name));
        rec.set("version", Value::str(r.version));
        rec.set("registry", Value::str(r.registry));
        rec.set("source", Value::str(r.source));
        rec.set("kind", Value::str(r.kind));
        rec.set("lang", Value::str(r.lang));
        rec.set("installed_path", Value::str(r.installedPath));
        rec.set("source_dir", Value::str(r.sourceDir));
        rec.set("sha256", Value::str(r.sha256));
        rec.set("installed_at", Value::str(r.installedAt));
        list.push_back(std::move(rec));
    }
    return writeFileText(installedJsonPath(), toJson(Value::makeList(std::move(list)), true) + "\n");
}

void upsertInstalledRecord(const InstalledRecord& rec) {
    auto all = loadInstalledRecords();
    bool updated = false;
    for (auto& r : all) {
        if (r.name == rec.name) { r = rec; updated = true; break; }
    }
    if (!updated) all.push_back(rec);
    saveInstalledRecords(all);
}

void removeInstalledRecord(const std::string& name) {
    auto all = loadInstalledRecords();
    size_t before = all.size();
    all.erase(std::remove_if(all.begin(), all.end(),
                             [&](const InstalledRecord& r) { return r.name == name; }),
              all.end());
    if (all.size() != before) saveInstalledRecords(all);
}

// ── Tab Completion Providers (cache-only, zero network latency) ─────────────

std::vector<std::pair<std::string, std::string>> cachedRegistryCompletions() {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& src : listRegistries()) {
        std::string localPath;
        std::string txt;
        if (isFileUrl(src.url, localPath)) {
            txt = readFileText(localPath);
        } else {
            txt = readFileText(registryCacheDir() + "/" + src.name + ".json");
        }
        if (txt.empty()) continue;
        std::vector<RegistryPlugin> parsed;
        std::string err;
        if (!parseRegistryJson(txt, src.name, parsed, err)) continue;
        for (const auto& p : parsed) {
            std::string desc = p.version.empty() ? p.description : ("v" + p.version + " · " + p.description);
            out.push_back({p.name, desc});
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> installedPluginCompletions() {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& r : loadInstalledRecords()) {
        std::string desc = r.version.empty() ? r.kind : ("v" + r.version + " [" + r.lang + "]");
        out.push_back({r.name, desc});
    }
    return out;
}

// ── Subcommand: `ark-plugin search` ─────────────────────────────────────────

int cmdSearch(const std::vector<std::string>& args) {
    std::string query, tagFilter, langFilter, regFilter;
    bool asJson = false, refresh = false;
    for (size_t i = 0; i < args.size(); i++) {
        const auto& a = args[i];
        if (a == "--json") asJson = true;
        else if (a == "--refresh" || a == "-r") refresh = true;
        else if (a == "--tag" && i + 1 < args.size()) tagFilter = toLower(args[++i]);
        else if (startsWith(a, "--tag=")) tagFilter = toLower(a.substr(6));
        else if (a == "--lang" && i + 1 < args.size()) langFilter = toLower(args[++i]);
        else if (startsWith(a, "--lang=")) langFilter = toLower(a.substr(7));
        else if ((a == "--from" || a == "--registry") && i + 1 < args.size()) regFilter = args[++i];
        else if (startsWith(a, "--from=")) regFilter = a.substr(7);
        else if (a == "-h" || a == "--help") {
            std::cout << "usage: ark-plugin search [query] [--tag <tag>] [--lang <lang>] [--from <registry>] [--json] [--refresh]\n";
            return 0;
        } else if (!startsWith(a, "-")) {
            if (!query.empty()) query += " ";
            query += a;
        }
    }

    auto catalog = loadCatalog(refresh, regFilter, false);
    auto installed = loadInstalledRecords();
    auto installedVer = [&](const std::string& nm) -> std::string {
        for (const auto& r : installed) if (r.name == nm) return r.version.empty() ? "yes" : ("v" + r.version);
        return "";
    };

    struct Hit { int score; RegistryPlugin plugin; };
    std::vector<Hit> hits;
    for (const auto& p : catalog) {
        if (!tagFilter.empty()) {
            bool ok = false;
            for (const auto& t : p.tags) if (toLower(t) == tagFilter) { ok = true; break; }
            if (!ok) continue;
        }
        if (!langFilter.empty() && toLower(p.lang) != langFilter && toLower(p.kind) != langFilter) continue;
        int sc = scorePluginMatch(p, query);
        if (sc > 0) hits.push_back({sc, p});
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.plugin.name < b.plugin.name;
    });

    if (asJson) {
        std::vector<Value> rows;
        for (const auto& h : hits) {
            const auto& p = h.plugin;
            Value rec = Value::record();
            rec.set("name", Value::str(p.name));
            rec.set("version", Value::str(p.version));
            rec.set("lang", Value::str(p.lang));
            rec.set("kind", Value::str(p.kind));
            rec.set("author", Value::str(p.author));
            rec.set("registry", Value::str(p.registryName));
            rec.set("installed", Value::str(installedVer(p.name)));
            rec.set("description", Value::str(p.description));
            rows.push_back(std::move(rec));
        }
        std::cout << toJson(Value::makeList(std::move(rows)), true) << "\n";
        return 0;
    }

    if (hits.empty()) {
        std::cout << "(no matching plugins in registry" << (query.empty() ? "" : (" for '" + query + "'")) << ")\n";
        return 0;
    }

    std::vector<Value> rows;
    for (const auto& h : hits) {
        const auto& p = h.plugin;
        Value rec = Value::record();
        rec.set("name", Value::str(p.name));
        rec.set("version", Value::str(p.version.empty() ? "-" : p.version));
        rec.set("lang", Value::str(p.lang));
        std::string inst = installedVer(p.name);
        rec.set("status", Value::str(inst.empty() ? "available" : ("installed " + inst)));
        rec.set("description", Value::str(p.description));
        rows.push_back(std::move(rec));
    }
    std::cout << renderText(Value::makeList(std::move(rows)));
    std::cout << "Install any plugin with: ark-plugin install <name>   (inspect: ark-plugin show <name>)\n";
    return 0;
}

// ── Subcommand: `ark-plugin show <name>` ────────────────────────────────────

bool showPluginCard(const std::string& name, bool forceRefresh) {
    auto catalog = loadCatalog(forceRefresh, "", false);
    const RegistryPlugin* hit = nullptr;
    for (const auto& p : catalog) if (p.name == name) { hit = &p; break; }
    if (!hit) return false;

    auto installed = loadInstalledRecords();
    std::string instState = "not installed";
    for (const auto& r : installed) {
        if (r.name == name) {
            instState = "installed (v" + (r.version.empty() ? "?" : r.version) + ") -> " + r.installedPath;
            break;
        }
    }

    Value rec = Value::record();
    rec.set("name", Value::str(hit->name));
    rec.set("version", Value::str(hit->version.empty() ? "-" : hit->version));
    rec.set("author", Value::str(hit->author.empty() ? "-" : hit->author));
    rec.set("description", Value::str(hit->description));
    rec.set("lang / kind", Value::str(hit->lang + " / " + hit->kind));
    rec.set("registry", Value::str(hit->registryName));
    if (!hit->license.empty()) rec.set("license", Value::str(hit->license));
    if (!hit->minArk.empty()) rec.set("min_ark", Value::str(hit->minArk));
    if (!hit->abi.empty()) rec.set("abi", Value::str("v" + hit->abi));
    if (!hit->platforms.empty()) {
        std::string ps;
        for (size_t i = 0; i < hit->platforms.size(); i++) { if (i) ps += ", "; ps += hit->platforms[i]; }
        rec.set("platforms", Value::str(ps));
    }
    if (!hit->tags.empty()) {
        std::string ts;
        for (size_t i = 0; i < hit->tags.size(); i++) { if (i) ts += ", "; ts += hit->tags[i]; }
        rec.set("tags", Value::str(ts));
    }
    if (!hit->repo.empty()) {
        std::string src = hit->repo;
        if (!hit->subdir.empty()) src += " (" + hit->subdir + ")";
        if (!hit->ref.empty()) src += " @" + hit->ref;
        rec.set("source", Value::str(src));
    } else if (!hit->url.empty()) {
        rec.set("url", Value::str(hit->url));
    }
    if (const auto* art = findPlatformArtifact(*hit)) {
        rec.set("prebuilt (" + hostPlatformKey() + ")", Value::str(art->url));
    }
    if (!hit->homepage.empty()) rec.set("homepage", Value::str(hit->homepage));
    rec.set("status", Value::str(instState));
    rec.set("install", Value::str("ark-plugin install " + hit->name));

    std::cout << renderText(rec);
    return true;
}

int cmdShow(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "usage: ark-plugin show <plugin-name> [--refresh]\n";
        return 2;
    }
    std::string name;
    bool refresh = false;
    for (const auto& a : args) {
        if (a == "--refresh" || a == "-r") refresh = true;
        else if (name.empty()) name = a;
    }
    if (name.empty()) {
        std::cerr << "usage: ark-plugin show <plugin-name> [--refresh]\n";
        return 2;
    }
    if (!showPluginCard(name, refresh)) {
        std::cerr << "ark-plugin show: plugin '" << name << "' not found in configured registries\n";
        return 1;
    }
    return 0;
}

// ── Install From Registry ───────────────────────────────────────────────────

int installFromRegistry(const std::string& pluginName,
                        const std::string& overrideName,
                        const std::string& mode,
                        const std::string& onlyRegistry,
                        bool force,
                        ShellState& state,
                        bool fromSource) {
    auto catalog = loadCatalog(/*forceRefresh=*/false, onlyRegistry, false);
    const RegistryPlugin* found = nullptr;
    for (const auto& p : catalog) if (p.name == pluginName) { found = &p; break; }
    if (!found) {
        // Retry once with a fresh registry sync in case a newly published plugin was added!
        catalog = loadCatalog(/*forceRefresh=*/true, onlyRegistry, true);
        for (const auto& p : catalog) if (p.name == pluginName) { found = &p; break; }
    }
    if (!found) {
        std::cerr << "ark-plugin install: '" << pluginName
                  << "' not found locally or in any configured registry (try `ark-plugin search`)\n";
        return 1;
    }

    const RegistryPlugin p = *found;
    std::string installName = overrideName.empty() ? p.name : overrideName;
    if (!isSafeName(installName)) {
        std::cerr << "ark-plugin install: invalid plugin name '" << installName << "'\n";
        return 2;
    }
    if (!supportsCurrentPlatform(p)) {
        std::cerr << "ark-plugin install: '" << p.name << "' does not support platform " << hostPlatformKey() << "\n";
        return 1;
    }
    if (!p.minArk.empty() && !satisfiesMinVersion(ARK_VERSION, p.minArk)) {
        std::cerr << "ark-plugin install: '" << p.name << "' requires Ark >= " << p.minArk
                  << " (running " << ARK_VERSION << ")\n";
        return 1;
    }

    std::string plugDir = configRoot() + "/plugins";
    std::string destDir = plugDir + "/" + installName;
    std::error_code ec;
    if (!force && (isFile(destDir) || isDir(destDir))) {
        std::cerr << "ark-plugin install: '" << installName << "' is already installed (use --force or `ark-plugin update "
                  << installName << "`)\n";
        return 1;
    }
    if (force) {
        // Unload active instance cleanly before overwriting
        (void)arkplugins::b_ark_plugin({"ark-plugin", "unload", installName, "--quiet"}, state);
        fs::remove_all(destDir, ec);
    }

    std::cout << "installing " << p.name << (p.version.empty() ? "" : (" v" + p.version))
              << " from registry [" << p.registryName << "]...\n";

    // Path 1: Verified prebuilt binary artifact for current OS/arch (unless --from-source)
    if (!fromSource) if (const ArtifactSpec* art = findPlatformArtifact(p)) {
        std::string stage = makeTempStageDir(installName);
        std::string fname = urlFileName(art->url);
        if (fname.empty()) fname = installName + nativeLibExt();
        std::string dlPath = stage + "/" + fname;
        std::string err;
        if (!downloadUrlToFile(art->url, dlPath, err)) {
            fs::remove_all(stage, ec);
            std::cerr << "ark-plugin install: " << err << "\n";
            return 1;
        }
        std::string actualSha = sha256File(dlPath);
        if (!art->sha256.empty() && actualSha != toLower(art->sha256)) {
            fs::remove_all(stage, ec);
            std::cerr << "ark-plugin install: SHA-256 mismatch for " << p.name
                      << "!\n  expected: " << art->sha256 << "\n  actual:   " << actualSha << "\n";
            return 1;
        }
        bool isNativeLib = endsWith(fname, ".dylib") || endsWith(fname, ".so") || endsWith(fname, ".dll");
        std::string targetDir = configRoot() + (isNativeLib ? "/native-plugins" : "/rpc-plugins");
        fs::create_directories(targetDir, ec);
        std::string finalPath = targetDir + "/" + installName + (isNativeLib ? nativeLibExt() : "");
        fs::remove(finalPath, ec);
        fs::copy_file(dlPath, finalPath, fs::copy_options::overwrite_existing, ec);
        fs::remove_all(stage, ec);
        if (ec) {
            std::cerr << "ark-plugin install: failed to copy artifact to " << finalPath << "\n";
            return 1;
        }
#ifndef _WIN32
        ::chmod(finalPath.c_str(), 0755);
#endif
#ifdef __APPLE__
        if (isNativeLib) {
            if (hasExecutable("xattr")) (void)runSilentCommand({"xattr", "-d", "com.apple.quarantine", finalPath});
            if (hasExecutable("codesign") && runSilentCommand({"codesign", "-v", finalPath}) != 0) {
                (void)runSilentCommand({"codesign", "-f", "-s", "-", finalPath});
            }
        }
#endif
        std::string kind = isNativeLib ? "native-lib" : "rpc";
        upsertInstalledRecord({installName, p.version, p.registryName, art->url, kind, p.lang,
                               finalPath, "", actualSha, isoTimestampNow()});
        std::cout << "installed " << installName << " v" << p.version << " [" << kind << ", prebuilt] -> " << finalPath << "\n";
        return arkplugins::loadPlugin(finalPath, kind, state, installName);
    }

    // Path 2: Direct single-file download (`url`)
    if (!p.url.empty()) {
        std::string stage = makeTempStageDir(installName);
        std::string fname = urlFileName(p.url);
        if (fname.empty()) fname = installName + ".ark";
        std::string dlPath = stage + "/" + fname;
        std::string err;
        if (!downloadUrlToFile(p.url, dlPath, err)) {
            fs::remove_all(stage, ec);
            std::cerr << "ark-plugin install: " << err << "\n";
            return 1;
        }
        std::string actualSha = sha256File(dlPath);
        if (!p.sha256.empty() && actualSha != toLower(p.sha256)) {
            fs::remove_all(stage, ec);
            std::cerr << "ark-plugin install: SHA-256 mismatch for " << p.name
                      << "!\n  expected: " << p.sha256 << "\n  actual:   " << actualSha << "\n";
            return 1;
        }
        fs::create_directories(destDir, ec);
        std::string finalFile = destDir + "/" + fname;
        fs::copy_file(dlPath, finalFile, fs::copy_options::overwrite_existing, ec);
        fs::remove_all(stage, ec);
        if (ec) {
            std::cerr << "ark-plugin install: failed to place file into " << finalFile << "\n";
            return 1;
        }
        if (mode == "auto" && arkplugindev::isBuildablePluginPath(finalFile)) {
            auto built = arkplugindev::buildPluginProject(finalFile, state, /*debugMode=*/false, /*useCache=*/false);
            if (!built.ok) return 1;
            std::string installed = arkplugindev::installBuiltArtifact(built, installName);
            if (installed.empty()) return 1;
            upsertInstalledRecord({installName, p.version, p.registryName, p.url, built.kind, built.lang,
                                   installed, destDir, actualSha, isoTimestampNow()});
            std::cout << "installed " << installName << " v" << p.version << " [" << built.lang << "/" << built.kind
                      << "] -> " << installed << "\n";
            return arkplugins::loadPlugin(installed, built.kind, state, installName);
        }
        std::string loadMode = (mode == "auto" && !p.kind.empty()) ? p.kind : mode;
        addToPluginsList(installName, finalFile, loadMode);
        upsertInstalledRecord({installName, p.version, p.registryName, p.url, loadMode, p.lang,
                               finalFile, destDir, actualSha, isoTimestampNow()});
        std::cout << "installed " << installName << " v" << p.version << " [" << p.lang << "] -> " << finalFile << "\n";
        return arkplugins::loadPlugin(finalFile, loadMode, state, installName);
    }

    // Path 3: Repository (local directory / file:// repo / HTTPS git repo + optional subdir & ref)
    if (p.repo.empty()) {
        std::cerr << "ark-plugin install: registry entry '" << p.name << "' has no repo, url, or artifact\n";
        return 1;
    }

    std::string stage = makeTempStageDir(installName);
    std::string localRepo;
    bool fromLocal = isFileUrl(p.repo, localRepo) && isDir(localRepo);
    std::string srcRoot;
    if (fromLocal) {
        srcRoot = localRepo;
    } else {
        std::string cloneUrl = p.repo;
        if (cloneUrl.find("://") == std::string::npos && !startsWith(cloneUrl, "git@")) {
            size_t sl = cloneUrl.find('/');
            if (sl != std::string::npos && sl > 0 && sl + 1 < cloneUrl.size() &&
                cloneUrl.find('/', sl + 1) == std::string::npos) {
                cloneUrl = "https://github.com/" + cloneUrl + ".git";
            }
        }
        if (!startsWith(cloneUrl, "git@") && !isAllowedRegistryUrl(cloneUrl)) {
            fs::remove_all(stage, ec);
            std::cerr << "ark-plugin install: disallowed repo URL: " << cloneUrl << "\n";
            return 1;
        }
        std::string cloneDir = stage + "/repo";
        std::vector<std::string> gitCmd = {"git", "clone", "--depth", "1"};
        if (!p.ref.empty()) {
            gitCmd.push_back("--branch");
            gitCmd.push_back(p.ref);
        }
        gitCmd.push_back("--");
        gitCmd.push_back(cloneUrl);
        gitCmd.push_back(cloneDir);
        int rc = runProgramForBuiltin(gitCmd, state, false);
        if (rc != 0 && !p.ref.empty()) {
            // If `ref` was a commit SHA rather than a branch/tag, fall back to plain clone + checkout
            fs::remove_all(cloneDir, ec);
            rc = runProgramForBuiltin({"git", "clone", "--", cloneUrl, cloneDir}, state, false);
            if (rc == 0) {
                rc = runProgramForBuiltin({"git", "-C", cloneDir, "checkout", "--quiet", p.ref}, state, false);
            }
        }
        if (rc != 0) {
            fs::remove_all(stage, ec);
            std::cerr << "ark-plugin install: failed to clone " << cloneUrl << "\n";
            return 1;
        }
        srcRoot = cloneDir;
    }

    std::string copyFrom = p.subdir.empty() ? srcRoot : (srcRoot + "/" + p.subdir);
    if (!isDir(copyFrom) && !isFile(copyFrom)) {
        fs::remove_all(stage, ec);
        std::cerr << "ark-plugin install: subdir '" << p.subdir << "' not found in " << p.repo << "\n";
        return 1;
    }

    fs::create_directories(plugDir, ec);
    fs::remove_all(destDir, ec);
    std::string copyErr;
    if (!copyTree(copyFrom, destDir, copyErr)) {
        fs::remove_all(stage, ec);
        std::cerr << "ark-plugin install: copy failed: " << copyErr << "\n";
        return 1;
    }
    fs::remove_all(stage, ec);

    // If Rust/C++/C project, compile automatically with Ark's embedded SDK!
    if (mode == "auto" && arkplugindev::isBuildablePluginPath(destDir)) {
        // Rewrite placeholder SDK path in Rust Cargo.toml if it references `ARK_SDK_RUST_PATH`
        // so community Rust crates from the registry link seamlessly against Ark's synced SDK!
        arkplugindev::ensureSdkSynced(false);
        std::string cargoToml = destDir + "/Cargo.toml";
        if (isFile(cargoToml)) {
            std::string ct = readFileText(cargoToml);
            const std::string marker = "@ARK_SDK_RUST_PATH@";
            if (ct.find(marker) != std::string::npos) {
                std::string rustSdk = toForwardSlashes(arkplugindev::sdkRoot() + "/rust/ark-plugin-sdk");
                size_t pos = 0;
                while ((pos = ct.find(marker, pos)) != std::string::npos) {
                    ct.replace(pos, marker.size(), rustSdk);
                    pos += rustSdk.size();
                }
                writeFileText(cargoToml, ct);
            }
        }

        auto built = arkplugindev::buildPluginProject(destDir, state, /*debugMode=*/false, /*useCache=*/false);
        if (!built.ok) return 1;
        std::string installed = arkplugindev::installBuiltArtifact(built, installName);
        if (installed.empty()) return 1;
        std::string artSha = sha256File(installed);
        upsertInstalledRecord({installName, p.version, p.registryName, p.repo, built.kind, built.lang,
                               installed, destDir, artSha, isoTimestampNow()});
        std::cout << "installed " << installName << (p.version.empty() ? "" : (" v" + p.version))
                  << " [" << built.lang << "/" << built.kind << "] -> " << installed << "\n";
        return arkplugins::loadPlugin(installed, built.kind, state, installName);
    }

    std::string loadMode = (mode == "auto" && !p.kind.empty()) ? p.kind : mode;
    addToPluginsList(installName, destDir, loadMode);
    upsertInstalledRecord({installName, p.version, p.registryName, p.repo, loadMode, p.lang,
                           destDir, destDir, "", isoTimestampNow()});
    std::cout << "installed " << installName << (p.version.empty() ? "" : (" v" + p.version))
              << " [" << p.lang << "] -> " << destDir << "\n";
    return arkplugins::loadPlugin(destDir, loadMode, state, installName);
}

// ── Subcommand: `ark-plugin uninstall <name>` ───────────────────────────────

int cmdUninstall(const std::vector<std::string>& args, ShellState& state) {
    if (args.empty()) {
        std::cerr << "usage: ark-plugin uninstall <plugin-name>\n";
        return 2;
    }
    const std::string& name = args[0];
    if (!isSafeName(name)) {
        std::cerr << "ark-plugin uninstall: invalid plugin name '" << name << "'\n";
        return 2;
    }

    // Attempt to unload running native/RPC instance (ignore error if script or not loaded)
    (void)arkplugins::b_ark_plugin({"ark-plugin", "unload", name, "--quiet"}, state);

    bool removedAny = false;
    std::error_code ec;

    auto records = loadInstalledRecords();
    for (const auto& r : records) {
        if (r.name == name) {
            if (!r.installedPath.empty() && (isFile(r.installedPath) || isDir(r.installedPath))) {
                fs::remove_all(r.installedPath, ec);
                removedAny = true;
            }
            if (!r.sourceDir.empty() && (isFile(r.sourceDir) || isDir(r.sourceDir))) {
                fs::remove_all(r.sourceDir, ec);
                removedAny = true;
            }
        }
    }
    removeInstalledRecord(name);

    // Also clean standard install directories & manifests for non-registry installs
    std::vector<std::string> candidates = {
        configRoot() + "/plugins/" + name,
        configRoot() + "/native-plugins/" + name + ".dylib",
        configRoot() + "/native-plugins/" + name + ".so",
        configRoot() + "/native-plugins/" + name + ".dll",
        configRoot() + "/rpc-plugins/" + name,
        configRoot() + "/rpc-plugins/" + name + ".exe",
    };
    for (const auto& c : candidates) {
        if (isFile(c) || isDir(c)) {
            fs::remove_all(c, ec);
            removedAny = true;
        }
    }
    removeFromPluginsList(name);
    removeFromPluginsSources(name);

    if (!removedAny) {
        std::cerr << "ark-plugin uninstall: plugin '" << name << "' is not installed\n";
        return 1;
    }
    std::cout << "uninstalled " << name << "\n";
    return 0;
}

// ── Subcommands: `ark-plugin outdated` & `ark-plugin update` ────────────────

int cmdOutdated(const std::vector<std::string>& args) {
    bool refresh = true;
    for (const auto& a : args) if (a == "--cached") refresh = false;
    auto catalog = loadCatalog(refresh, "", false);
    auto installed = loadInstalledRecords();

    std::vector<Value> rows;
    for (const auto& inst : installed) {
        for (const auto& p : catalog) {
            if (p.name != inst.name) continue;
            if (!p.version.empty() && compareSemver(p.version, inst.version) > 0) {
                Value rec = Value::record();
                rec.set("name", Value::str(inst.name));
                rec.set("installed", Value::str(inst.version.empty() ? "-" : inst.version));
                rec.set("latest", Value::str(p.version));
                rec.set("registry", Value::str(p.registryName));
                rows.push_back(std::move(rec));
            }
            break;
        }
    }
    if (rows.empty()) {
        std::cout << "all installed registry plugins are up to date.\n";
        return 0;
    }
    std::cout << renderText(Value::makeList(std::move(rows)));
    std::cout << "Run `ark-plugin update` to upgrade all outdated plugins.\n";
    return 0;
}

int cmdUpdate(const std::vector<std::string>& args, ShellState& state) {
    std::string target;
    bool checkOnly = false;
    bool forceAll = false;
    for (const auto& a : args) {
        if (a == "--check") checkOnly = true;
        else if (a == "--all" || a == "-a") forceAll = true;
        else if (a == "--force" || a == "-f") forceAll = true;
        else if (a == "-h" || a == "--help") {
            std::cout << "usage: ark-plugin update [plugin-name | --all] [--check]\n";
            return 0;
        } else if (!startsWith(a, "-") && target.empty()) {
            target = a;
        }
    }
    if (checkOnly) return cmdOutdated({});

    auto catalog = loadCatalog(/*forceRefresh=*/true, "", false);
    auto installed = loadInstalledRecords();
    if (installed.empty()) {
        std::cout << "(no registry-installed plugins to update)\n";
        return 0;
    }

    int updated = 0;
    int failures = 0;
    for (const auto& inst : installed) {
        if (!target.empty() && inst.name != target) continue;
        const RegistryPlugin* latest = nullptr;
        for (const auto& p : catalog) if (p.name == inst.name) { latest = &p; break; }
        if (!latest) continue;

        bool newer = latest->version.empty() ? forceAll : (compareSemver(latest->version, inst.version) > 0);
        if (!newer && !forceAll) {
            if (!target.empty()) {
                std::cout << inst.name << " is already up to date (v" << inst.version << ").\n";
            }
            continue;
        }
        std::cout << "updating " << inst.name << " v" << inst.version << " -> v" << latest->version << "...\n";
        int rc = installFromRegistry(latest->name, inst.name, "auto", inst.registry, /*force=*/true, state);
        if (rc == 0) updated++;
        else failures++;
    }
    if (target.empty() && updated == 0 && failures == 0) {
        std::cout << "all installed registry plugins are up to date.\n";
    }
    return failures == 0 ? 0 : 1;
}

// ── Subcommand: `ark-plugin registry` ───────────────────────────────────────

int cmdRegistry(const std::vector<std::string>& args) {
    std::string sub = args.empty() ? "list" : args[0];
    if (sub == "list" || sub == "ls") {
        auto regs = listRegistries();
        std::vector<Value> rows;
        for (const auto& r : regs) {
            std::string cacheFile = registryCacheDir() + "/" + r.name + ".json";
            std::string status = "not synced";
            std::string localPath;
            if (isFileUrl(r.url, localPath)) {
                status = isFile(localPath) ? "local" : "missing";
            } else if (isFile(cacheFile)) {
                long age = (long)(std::time(nullptr) - fileMtime(cacheFile));
                status = "cached (" + std::to_string(std::max(0L, age)) + "s ago)";
            }
            Value rec = Value::record();
            rec.set("name", Value::str(r.name));
            rec.set("source", Value::str(r.builtin ? "default" : "custom"));
            rec.set("status", Value::str(status));
            rec.set("url", Value::str(r.url));
            rows.push_back(std::move(rec));
        }
        std::cout << renderText(Value::makeList(std::move(rows)));
        return 0;
    }
    if (sub == "sync" || sub == "refresh") {
        auto regs = listRegistries();
        int ok = 0;
        for (const auto& r : regs) {
            std::vector<RegistryPlugin> tmp;
            if (loadOneRegistry(r, /*forceRefresh=*/true, tmp, false)) {
                std::cout << "synced registry '" << r.name << "' (" << tmp.size() << " plugins)\n";
                ok++;
            }
        }
        return ok > 0 ? 0 : 1;
    }
    if (sub == "add" && args.size() >= 3) {
        std::string name = args[1], url = args[2];
        if (!isSafeName(name)) {
            std::cerr << "ark-plugin registry add: invalid registry name '" << name << "'\n";
            return 2;
        }
        if (!isAllowedRegistryUrl(url)) {
            std::cerr << "ark-plugin registry add: disallowed URL '" << url << "'\n";
            return 2;
        }
        std::vector<std::string> lines;
        {
            std::ifstream in(registriesListPath());
            std::string ln;
            while (std::getline(in, ln)) {
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                size_t bar = ln.find('|');
                if (bar != std::string::npos && trim(ln.substr(0, bar)) == name) continue;
                if (!ln.empty()) lines.push_back(ln);
            }
        }
        lines.push_back(name + "|" + url);
        std::error_code ec;
        fs::create_directories(configRoot(), ec);
        std::ofstream out(registriesListPath(), std::ios::trunc);
        if (!out.is_open()) {
            std::cerr << "ark-plugin registry add: failed to write " << registriesListPath() << "\n";
            return 1;
        }
        for (const auto& ln : lines) out << ln << "\n";
        std::cout << "added registry '" << name << "' -> " << url << "\n";
        std::vector<RegistryPlugin> tmp;
        if (loadOneRegistry({name, url, false}, true, tmp, false)) {
            std::cout << "synced " << tmp.size() << " plugins from '" << name << "'\n";
        }
        return 0;
    }
    if ((sub == "remove" || sub == "rm") && args.size() >= 2) {
        std::string name = args[1];
        if (name == "official") {
            std::cerr << "ark-plugin registry remove: cannot remove built-in 'official' registry (override via ARK_PLUGIN_REGISTRY)\n";
            return 1;
        }
        std::vector<std::string> keep;
        bool found = false;
        {
            std::ifstream in(registriesListPath());
            std::string ln;
            while (std::getline(in, ln)) {
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                size_t bar = ln.find('|');
                if (bar != std::string::npos && trim(ln.substr(0, bar)) == name) { found = true; continue; }
                if (!ln.empty()) keep.push_back(ln);
            }
        }
        if (!found) {
            std::cerr << "ark-plugin registry remove: unknown custom registry '" << name << "'\n";
            return 1;
        }
        std::ofstream out(registriesListPath(), std::ios::trunc);
        for (const auto& ln : keep) out << ln << "\n";
        std::error_code ec;
        fs::remove(registryCacheDir() + "/" + name + ".json", ec);
        std::cout << "removed registry '" << name << "'\n";
        return 0;
    }
    if (sub == "path") {
        std::cout << registryCacheDir() << "\n";
        return 0;
    }
    std::cerr << "usage: ark-plugin registry [list | sync | add <name> <url> | remove <name> | path]\n";
    return 2;
}

// ── Subcommand: `ark-plugin publish [path]` ─────────────────────────────────

int cmdPublish(const std::vector<std::string>& args, ShellState& state) {
    std::string targetArg;
    std::vector<std::pair<std::string, std::string>> binarySpecs; // platform-arch -> path
    for (size_t i = 0; i < args.size(); i++) {
        if ((args[i] == "--binary" || args[i] == "--artifact") && i + 1 < args.size()) {
            std::string spec = args[++i];
            auto eq = spec.find('=');
            if (eq != std::string::npos && eq > 0 && eq + 1 < spec.size()) {
                binarySpecs.push_back({spec.substr(0, eq), spec.substr(eq + 1)});
            } else {
                binarySpecs.push_back({hostPlatformKey(), spec});
            }
        } else if (startsWith(args[i], "--binary=")) {
            std::string spec = args[i].substr(9);
            auto eq = spec.find('=');
            if (eq != std::string::npos && eq > 0 && eq + 1 < spec.size()) {
                binarySpecs.push_back({spec.substr(0, eq), spec.substr(eq + 1)});
            } else {
                binarySpecs.push_back({hostPlatformKey(), spec});
            }
        } else if (targetArg.empty() && !startsWith(args[i], "-")) {
            targetArg = args[i];
        }
    }
    std::string target = targetArg.empty() ? state.cwd : expandHome(targetArg);
    if (!platform::isPathAbsolute(target)) target = toForwardSlashes(state.cwd) + "/" + target;
    if (!isDir(target) && !isFile(target)) {
        std::cerr << "ark-plugin publish: path not found: " << target << "\n";
        return 1;
    }

    std::string name, version = "0.1.0", description = "Ark Shell plugin", lang = "ark", kind = "auto", license = "MIT";
    std::string sha;
    if (isFile(target)) {
        std::string bn = fs::path(target).filename().string();
        if (auto dot = bn.rfind('.'); dot != std::string::npos && dot > 0) name = bn.substr(0, dot);
        else name = bn;
        if (endsWith(bn, ".cpp") || endsWith(bn, ".cc")) { lang = "cpp"; kind = "native-lib"; }
        else if (endsWith(bn, ".c")) { lang = "c"; kind = "native-lib"; }
        else if (endsWith(bn, ".zsh")) { lang = "zsh"; kind = "zsh"; }
        else if (endsWith(bn, ".bash") || endsWith(bn, ".sh")) { lang = "bash"; kind = "bash"; }
        else if (endsWith(bn, ".fish")) { lang = "fish"; kind = "fish"; }
        else { lang = "ark"; kind = "ark"; }
        sha = sha256File(target);
    } else {
        name = fs::path(target).filename().string();
        std::string manifest = target + "/ark-plugin.toml";
        if (isFile(manifest)) {
            std::ifstream in(manifest);
            std::string ln;
            while (std::getline(in, ln)) {
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                auto eq = ln.find('=');
                if (eq == std::string::npos) continue;
                std::string k = trim(ln.substr(0, eq));
                std::string v = trim(ln.substr(eq + 1));
                if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\'')))
                    v = v.substr(1, v.size() - 2);
                if (k == "name" && !v.empty()) name = v;
                else if (k == "version" && !v.empty()) version = v;
                else if (k == "description" && !v.empty()) description = v;
                else if (k == "lang" && !v.empty()) lang = v;
                else if (k == "kind" && !v.empty()) kind = v;
            }
        } else if (isFile(target + "/Cargo.toml")) {
            lang = "rust-native"; kind = "native-lib";
        }
    }

    if (!isSafeName(name)) {
        std::cerr << "ark-plugin publish: invalid plugin name '" << name << "'\n";
        return 1;
    }

    Value entry = Value::record();
    entry.set("name", Value::str(name));
    entry.set("version", Value::str(version));
    entry.set("author", Value::str("your-github-handle"));
    entry.set("description", Value::str(description));
    entry.set("kind", Value::str(kind));
    entry.set("lang", Value::str(lang));
    if (isFile(target)) {
        entry.set("url", Value::str("https://raw.githubusercontent.com/YOUR_USER/YOUR_REPO/main/" + fs::path(target).filename().string()));
        entry.set("sha256", Value::str(sha));
    } else {
        entry.set("repo", Value::str("https://github.com/YOUR_USER/" + name));
        entry.set("ref", Value::str("main"));
    }
    entry.set("min_ark", Value::str(ARK_VERSION));
    if (kind == "native-lib") entry.set("abi", Value::str("1.5"));
    if (!binarySpecs.empty()) {
        Value arts = Value::record();
        for (const auto& [plat, rawPath] : binarySpecs) {
            std::string p = expandHome(rawPath);
            if (!platform::isPathAbsolute(p)) p = toForwardSlashes(state.cwd) + "/" + p;
            if (!isFile(p)) {
                std::cerr << "ark-plugin publish: binary not found for " << plat << ": " << p << "\n";
                return 1;
            }
            std::string bname = fs::path(p).filename().string();
            Value spec = Value::record();
            spec.set("url", Value::str("https://github.com/YOUR_USER/" + name + "/releases/download/v" + version + "/" + bname));
            spec.set("sha256", Value::str(sha256File(p)));
            arts.set(plat, std::move(spec));
        }
        entry.set("artifacts", std::move(arts));
    }
    entry.set("platforms", Value::makeList({Value::str("macos"), Value::str("linux"), Value::str("windows")}));
    entry.set("tags", Value::makeList({Value::str(lang)}));
    entry.set("license", Value::str(license));

    std::cout << "# Ready-to-PR entry for registry/plugins.json:\n"
              << toJson(entry, true) << "\n";
    return 0;
}

} // namespace arkregistry
