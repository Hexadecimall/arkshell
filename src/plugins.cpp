#include "plugins.h"
#include "plugin_dev.h"
#include "plugin_registry.h"
#include "ark_plugin_abi.h"
#include "arkfeatures.h"
#include "chrome.h"
#include "scrollback_session.h"
#include "compat.h"
#include "complete.h"
#include "completer.h"
#include "exec.h"
#include "expand.h"
#include "fish_compat.h"
#include "history.h"
#include "hooks.h"
#include "jobs.h"
#include "platform.h"
#include "pwsh_compat.h"
#include "value.h"
#include "version.h"
#include "win_compat.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>
#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

struct ArkContext {
    ShellState* state = nullptr;
    std::string envBuf;
    std::string bufCopy;
    std::string pathBuf;
    std::string uvarBuf;
};

struct ArkCompletionList {
    std::vector<arkcomplete::CompletionItem> items;
};

namespace arkplugins {
namespace {

struct LoadedPlugin {
    std::string name;
    std::string path;
    std::string kind;        // "ark" | "bash" | "zsh" | "fish" | "rpc" | "native-lib"
    std::string mode;        // "native" | "bridge" | "rpc" | "abi"
    bool active = true;
    std::string version;
    std::string description;
};

struct RpcPlugin {
    std::string name;
    std::string version;
    std::string description;
    std::string execPath;
    pid_t pid = -1;
    int toChild = -1;
    int fromChild = -1;
    int nextId = 1;
    int timeoutMs = 5000;
    std::vector<std::string> commands;
    std::vector<std::string> hooks;
    std::vector<std::pair<std::string, std::string>> hookActions; // (event, registered action)
    std::vector<std::string> completions; // command names (or "*")
    std::vector<std::pair<std::string, std::string>> keybinds; // (key, action)
    std::vector<std::string> pillIds;
    std::unordered_map<std::string, int> commandTimeouts;
};

struct NativeCommandEntry {
    std::string name;
    std::string desc;
    ArkCommandFn fn = nullptr;
    void* userdata = nullptr;
};

struct NativeHookEntry {
    std::string event;
    std::string registeredAction;
    ArkHookFn fn = nullptr;
    void* userdata = nullptr;
};

struct NativeCompleterEntry {
    std::string cmd;
    ArkCompleteFn fn = nullptr;
    void* userdata = nullptr;
};

struct NativeKeybindEntry {
    std::string key;
    ArkKeybindFn fn = nullptr;
    void* userdata = nullptr;
};

struct NativeLibPlugin {
    std::string name;
    std::string version;
    std::string description;
    std::string libPath;
    std::string shadowPath; // temp copy loaded via dlOpen so live rebuild + hot-reload works on Windows/macOS
    void* handle = nullptr;
    ArkPluginShutdownFn shutdownFn = nullptr;
    std::unordered_map<std::string, NativeCommandEntry> commands;
    std::vector<NativeHookEntry> hooks;
    std::vector<NativeCompleterEntry> completers;
    std::unordered_map<std::string, NativeKeybindEntry> keybinds;
    std::vector<std::string> pillIds;
    bool ownsTopBar = false;
    bool ownsBottomBar = false;
    bool ownsBanner = false;
    bool ownsScrollBar = false;
    bool ownsFailedPrompt = false;
    bool ownsCompletionMenu = false;
};

using FailedPromptFn = std::function<std::string(
    int, int, long, const std::string&, const std::string&, const std::string&, const std::string&)>;
using CompletionMenuFn = std::function<std::string(
    int, int, int, const std::vector<CompletionMenuEntry>&, int, int,
    const std::string&, const std::string&, bool, bool, int, int&)>;

FailedPromptFn g_failedPromptRenderer;
CompletionMenuFn g_completionMenuRenderer;

std::vector<LoadedPlugin> g_loaded;
std::unordered_map<std::string, std::string> g_bridgeSources; // proxyId -> source file / init snippet
std::unordered_map<std::string, RpcPlugin> g_rpcPlugins;
std::unordered_map<std::string, NativeLibPlugin> g_nativePlugins;
pid_t g_rpcOwnerPid = 0;
std::atomic<uint64_t> g_shadowSeq{1};

void cleanupNativePlugin(NativeLibPlugin& np, ShellState* state) {
    if (np.shutdownFn) {
        try { np.shutdownFn(); } catch (...) {}
        np.shutdownFn = nullptr;
    }
    if (state) {
        for (const auto& kv : np.commands) state->functions.erase(kv.first);
    }
    for (const auto& h : np.hooks) {
        if (!h.registeredAction.empty() && h.event != "ghost_provider")
            arkhooks::remove(h.event, h.registeredAction);
    }
    for (const auto& kb : np.keybinds) arkedit::unbindKey(kb.first);
    for (const auto& pid : np.pillIds) arkchrome::removePill(pid);
    if (np.ownsTopBar) { chromeSetTopBarRenderer(nullptr); np.ownsTopBar = false; }
    if (np.ownsBottomBar) { chromeSetBottomBarRenderer(nullptr); np.ownsBottomBar = false; }
    if (np.ownsBanner) { chromeSetBannerRenderer(nullptr); np.ownsBanner = false; }
    if (np.ownsScrollBar) { scrollback::setScrollBarRenderer(nullptr); np.ownsScrollBar = false; }
    if (np.ownsFailedPrompt) { g_failedPromptRenderer = nullptr; np.ownsFailedPrompt = false; }
    if (np.ownsCompletionMenu) { g_completionMenuRenderer = nullptr; np.ownsCompletionMenu = false; }
    if (np.handle) {
        platform::dlClose(np.handle);
        np.handle = nullptr;
    }
    if (!np.shadowPath.empty()) {
        std::remove(np.shadowPath.c_str());
        np.shadowPath.clear();
    }
}

void cleanupRpcPlugin(RpcPlugin& p, ShellState* state) {
    BlockSigchld guard;
    if (p.toChild >= 0) { close(p.toChild); p.toChild = -1; }
    if (p.fromChild >= 0) { close(p.fromChild); p.fromChild = -1; }
    if (p.pid > 0) {
        kill(p.pid, SIGTERM);
        int st = 0;
        if (waitpid(p.pid, &st, WNOHANG) == 0) {
            usleep(20000);
            if (waitpid(p.pid, &st, WNOHANG) == 0) {
                kill(p.pid, SIGKILL);
                waitpidRetry(p.pid, &st, 0);
            }
        }
        p.pid = -1;
    }
    if (state) {
        for (const auto& c : p.commands) state->functions.erase(c);
    }
    for (const auto& ha : p.hookActions) {
        if (ha.first != "ghost_provider") arkhooks::remove(ha.first, ha.second);
    }
    for (const auto& kb : p.keybinds) arkedit::unbindKey(kb.first);
    for (const auto& pid : p.pillIds) arkchrome::removePill(pid);
}

void shutdownAllNativePlugins() {
    if (g_rpcOwnerPid != 0 && getpid() != g_rpcOwnerPid) return;
    for (auto& kv : g_nativePlugins) cleanupNativePlugin(kv.second, nullptr);
    g_nativePlugins.clear();
}

void shutdownAllRpcPlugins() {
    if (g_rpcOwnerPid != 0 && getpid() != g_rpcOwnerPid) return;
    for (auto& kv : g_rpcPlugins) cleanupRpcPlugin(kv.second, nullptr);
    g_rpcPlugins.clear();
    shutdownAllNativePlugins();
}

void ensureRpcAtExit() {
    static bool registered = false;
    if (!registered) {
        registered = true;
        g_rpcOwnerPid = getpid();
        std::atexit(shutdownAllRpcPlugins);
    }
}

std::string fishSingleQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\'') out += "\\'";
        else out += c;
    }
    out += "'";
    return out;
}

bool isSafePluginName(const std::string& n) {
    if (n.empty() || n == "." || n == "..") return false;
    for (unsigned char c : n) {
        if (c == '/' || c == '\\' || c == '|' || c == '\n' || c == '\r' || c < 0x20) return false;
    }
    return true;
}

bool isDir(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
bool isFile(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }
bool isExec(const std::string& p) { return platform::isExecutablePath(p); }

bool endsWith(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

std::string readFileStr(const std::string& p) {
    std::ifstream f(p);
    if (!f.is_open()) return "";
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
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

std::string baseNameOf(const std::string& p) {
    std::string s = p;
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    size_t sl = s.find_last_of('/');
    return sl == std::string::npos ? s : s.substr(sl + 1);
}

std::string configRoot() {
    const char* h = getenv("HOME");
    return std::string(h ? h : "") + "/.config/ark";
}

void mkdirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            std::string pre = path.substr(0, i);
            if (!pre.empty()) ::mkdir(pre.c_str(), 0755);
        }
    }
}

void recordLoaded(const LoadedPlugin& lp) {
    for (auto& e : g_loaded) {
        if (e.name == lp.name && e.path == lp.path) { e = lp; return; }
    }
    g_loaded.push_back(lp);
}

// Parse fd-3 protocol records emitted by the foreign-shell bridge:
//   CWD\t<path>
//   ENV_SET\t<KEY>\t<VALUE>       (newlines escaped as \n, tabs as \t, \\ as \\)
//   ENV_UNSET\t<KEY>
//   ALIAS\t<NAME>\t<VALUE>
//   FUNC\t<NAME>
static std::string unescapeBridge(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            if (n == 'n') out += '\n';
            else if (n == 'r') out += '\r';
            else if (n == 't') out += '\t';
            else if (n == '\\') out += '\\';
            else { out += '\\'; out += n; }
        } else {
            out += s[i];
        }
    }
    return out;
}

static bool isValidFnIdent(const std::string& n) {
    if (n.empty()) return false;
    if (!(std::isalpha((unsigned char)n[0]) || n[0] == '_')) return false;
    for (char c : n) if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-')) return false;
    return true;
}

static void applyBridgeDelta(const std::string& delta,
                             const std::string& shellKind,
                             const std::string& sourceFileForProxies,
                             ShellState& state) {
    std::istringstream is(delta);
    std::string line;
    std::string proxyKey;
    if (!sourceFileForProxies.empty()) {
        proxyKey = shellKind + ":" + sourceFileForProxies;
        g_bridgeSources[proxyKey] = sourceFileForProxies;
    }
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        std::string kind = line.substr(0, t1);
        std::string rest = line.substr(t1 + 1);

        if (kind == "CWD") {
            std::string newDir = unescapeBridge(rest);
            if (!newDir.empty() && newDir != state.cwd && ::chdir(newDir.c_str()) == 0) {
                std::string old = state.cwd;
                state.cwd = newDir;
                state.vars["OLDPWD"] = old;
                state.vars["PWD"] = newDir;
                ::setenv("OLDPWD", old.c_str(), 1);
                ::setenv("PWD", newDir.c_str(), 1);
                arkhooks::runChpwd(newDir, old, state);
            }
        } else if (kind == "ENV_SET") {
            size_t t2 = rest.find('\t');
            if (t2 == std::string::npos) continue;
            std::string k = rest.substr(0, t2);
            std::string v = unescapeBridge(rest.substr(t2 + 1));
            // Never clobber shell-private/transient vars from the child probe
            if (k == "_" || k == "SHLVL" || k == "OLDPWD" || k == "PWD" ||
                k == "PIPESTATUS" || k == "RANDOM" || k == "SECONDS" || k == "LINENO") continue;
            state.vars[k] = v;
            state.exportedVars.insert(k);
            ::setenv(k.c_str(), v.c_str(), 1);
        } else if (kind == "ENV_UNSET") {
            if (rest == "_" || rest == "SHLVL" || rest == "PWD") continue;
            state.vars.erase(rest);
            state.exportedVars.erase(rest);
            ::unsetenv(rest.c_str());
        } else if (kind == "VAR_SET") {
            size_t t2 = rest.find('\t');
            if (t2 == std::string::npos) continue;
            std::string k = rest.substr(0, t2);
            std::string v = unescapeBridge(rest.substr(t2 + 1));
            if (k.empty() || k.rfind("__ark_", 0) == 0 || k == "_" || k == "PWD" || k == "OLDPWD") continue;
            state.vars[k] = v;
        } else if (kind == "ALIAS") {
            size_t t2 = rest.find('\t');
            if (t2 == std::string::npos) continue;
            std::string k = rest.substr(0, t2);
            std::string v = unescapeBridge(rest.substr(t2 + 1));
            if (!k.empty()) state.aliases[k] = v;
        } else if (kind == "FUNC") {
            std::string fn = rest;
            // Register an Ark proxy function that invokes `fn "$@"` inside the
            // foreign shell (re-sourcing its plugin file first) and syncs env/cwd back!
            if (!proxyKey.empty() && isValidFnIdent(fn) && fn.rfind("__ark_br_", 0) != 0) {
                std::string def = fn + "() { ark-bridge " + shellKind + " --proxy " +
                                  shellSingleQuote(proxyKey) + " " + shellSingleQuote(fn) + " \"$@\"; }";
                execSourceInState(def, state, /*retainAst=*/true);
            }
        }
    }
}

// ── JSON-RPC 2.0 External Binary Plugin Host ─────────────────────────────────
bool rpcWriteLine(int fd, const std::string& line) {
    std::string data = line + "\n";
    size_t off = 0;
    while (off < data.size()) {
        ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        off += (size_t)w;
    }
    return true;
}

bool rpcReadLine(int fd, std::string& out, int timeoutMs) {
    out.clear();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) return false;
        struct pollfd p { fd, POLLIN, 0 };
        int r = poll(&p, 1, (int)std::min<long long>(rem, 50));
        if (r > 0) {
            char c = 0;
            ssize_t n = ::read(fd, &c, 1);
            if (n == 1) {
                if (c == '\n') return true;
                if (c != '\r') out += c;
                if (out.size() > 2 * 1024 * 1024) return false;
                continue;
            }
            if (n == 0) return !out.empty();
            if (errno != EAGAIN && errno != EINTR) return false;
        } else if (r < 0 && errno != EINTR) {
            return false;
        }
    }
}

bool rpcCall(RpcPlugin& plug, const std::string& method, const Value& params, Value& resultOut, int timeoutMs = 5000) {
    if (plug.pid <= 0 || plug.toChild < 0 || plug.fromChild < 0) return false;
    if (timeoutMs <= 0) timeoutMs = plug.timeoutMs > 0 ? plug.timeoutMs : 5000;
    int reqId = plug.nextId++;
    Value req = Value::record();
    req.set("jsonrpc", Value::str("2.0"));
    req.set("id", Value::integer(reqId));
    req.set("method", Value::str(method));
    req.set("params", params);
    if (!rpcWriteLine(plug.toChild, toJson(req, false))) return false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - std::chrono::steady_clock::now()).count();
        if (rem <= 0) return false;
        std::string line;
        if (!rpcReadLine(plug.fromChild, line, (int)rem)) return false;
        Value resp;
        if (!fromJson(line, resp) || !resp.isRecord()) continue;
        // Handle streaming / live notifications (no "id" field) before the final result
        if (!resp.find("id")) {
            if (const Value* m = resp.find("method")) {
                std::string nm = m->asString();
                const Value* np = resp.find("params");
                if (nm == "stream" && np && np->isRecord()) {
                    if (const Value* so = np->find("stdout")) {
                        std::string s = so->asString();
                        if (!s.empty()) { std::cout << s; std::cout.flush(); }
                    }
                    if (const Value* se = np->find("stderr")) {
                        std::string s = se->asString();
                        if (!s.empty()) { std::cerr << s; std::cerr.flush(); }
                    }
                    // Reset idle deadline on active streaming output
                    deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
                } else if (nm == "chrome" && np && np->isRecord()) {
                    const Value* pid = np->find("id");
                    const Value* txt = np->find("text");
                    if (pid && txt) arkchrome::setPillText(pid->asString(), txt->asString());
                }
            }
            continue;
        }
        if (const Value* idVal = resp.find("id")) {
            if ((int)idVal->asNumber() != reqId) continue;
        }
        if (const Value* res = resp.find("result")) {
            resultOut = *res;
            return true;
        }
        if (const Value* err = resp.find("error"); err && err->isRecord()) {
            if (const Value* msg = err->find("message"))
                std::cerr << "ark-plugin (" << plug.name << "): " << msg->asString() << "\n";
        }
        return false;
    }
}

void applyRpcEditorMutations(const Value& res) {
    arkedit::LiveEditorContext* ed = arkedit::liveContext();
    if (!ed || !ed->buf || !ed->cursor) return;
    if (const Value* sb = res.find("set_buffer")) {
        *ed->buf = sb->asString();
        *ed->cursor = ed->buf->size();
        ed->needsRedraw = true;
    }
    if (const Value* ins = res.find("insert_text")) {
        std::string t = ins->asString();
        size_t pos = std::min(*ed->cursor, ed->buf->size());
        ed->buf->insert(pos, t);
        *ed->cursor = pos + t.size();
        ed->needsRedraw = true;
    }
    if (const Value* sc = res.find("set_cursor")) {
        long long c = (long long)sc->asNumber();
        if (c < 0) c = 0;
        *ed->cursor = std::min((size_t)c, ed->buf->size());
        ed->needsRedraw = true;
    }
    if (const Value* pd = res.find("post_display")) {
        ed->postDisplay = pd->asString();
        ed->needsRedraw = true;
    }
    if (const Value* al = res.find("accept_line"); al && al->truthy()) ed->acceptLine = true;
    if (const Value* cl = res.find("cancel_line"); cl && cl->truthy()) ed->cancelLine = true;
    if (const Value* cs = res.find("clear_screen"); cs && cs->truthy()) ed->clearScreen = true;
    if (const Value* rp = res.find("reset_prompt"); rp && rp->truthy()) ed->resetPrompt = true;
}

int applyRpcResult(const Value& res, ShellState& state) {
    if (!res.isRecord()) return 0;
    if (const Value* out = res.find("stdout")) {
        std::string s = out->asString();
        if (!s.empty()) { std::cout << s; std::cout.flush(); }
    }
    if (const Value* sug = res.find("suggestion")) {
        std::string s = sug->asString();
        if (!s.empty()) { std::cout << s << "\n"; std::cout.flush(); }
    }
    if (const Value* tbl = res.find("table")) {
        std::string rendered = renderText(*tbl);
        if (!rendered.empty()) {
            std::cout << rendered;
            if (rendered.back() != '\n') std::cout << "\n";
            std::cout.flush();
        }
    } else if (const Value* val = res.find("value")) {
        std::string rendered = renderText(*val);
        if (!rendered.empty()) {
            std::cout << rendered;
            if (rendered.back() != '\n') std::cout << "\n";
            std::cout.flush();
        }
    }
    if (const Value* err = res.find("stderr")) {
        std::string s = err->asString();
        if (!s.empty()) { std::cerr << s; std::cerr.flush(); }
    }
    if (const Value* envSet = res.find("set_env"); envSet && envSet->isRecord()) {
        for (size_t k = 0; k < envSet->recSize(); k++) {
            const std::string& ek = envSet->recKeys[k];
            std::string ev = envSet->recVals[k].asString();
            state.vars[ek] = ev;
            state.exportedVars.insert(ek);
            ::setenv(ek.c_str(), ev.c_str(), 1);
        }
    }
    if (const Value* envUnset = res.find("unset_env"); envUnset && envUnset->isList()) {
        for (const auto& u : envUnset->list) {
            std::string uk = u.asString();
            state.vars.erase(uk);
            state.exportedVars.erase(uk);
            ::unsetenv(uk.c_str());
        }
    }
    if (const Value* chd = res.find("chdir")) {
        std::string dir = chd->asString();
        if (!dir.empty() && ::chdir(dir.c_str()) == 0) {
            std::string old = state.cwd;
            state.cwd = dir;
            state.vars["OLDPWD"] = old;
            state.vars["PWD"] = dir;
            ::setenv("OLDPWD", old.c_str(), 1);
            ::setenv("PWD", dir.c_str(), 1);
            arkhooks::runChpwd(dir, old, state);
        }
    }
    if (const Value* ch = res.find("chrome"); ch && ch->isRecord()) {
        for (size_t k = 0; k < ch->recSize(); k++) {
            arkchrome::setPillText(ch->recKeys[k], ch->recVals[k].asString());
        }
    }
    if (const Value* chAdd = res.find("chrome_add"); chAdd && chAdd->isList()) {
        for (const auto& p : chAdd->list) {
            if (!p.isRecord()) continue;
            std::string id = p.find("id") ? p.find("id")->asString() : "";
            std::string slot = p.find("slot") ? p.find("slot")->asString() : "top";
            std::string text = p.find("text") ? p.find("text")->asString() : "";
            std::string color = p.find("color") ? p.find("color")->asString() : "cyan";
            if (!id.empty()) arkchrome::addPill(slot, id, text, color, false);
        }
    }
    if (const Value* chRm = res.find("chrome_remove"); chRm && chRm->isList()) {
        for (const auto& id : chRm->list) arkchrome::removePill(id.asString());
    }
    if (const Value* hl = res.find("highlight_rules"); hl && hl->isList()) {
        for (const auto& r : hl->list) {
            if (!r.isRecord()) continue;
            std::string pat = r.find("pattern") ? r.find("pattern")->asString() : "";
            std::string col = r.find("color") ? r.find("color")->asString() : "yellow";
            if (!pat.empty()) arkedit::addHighlightRule(pat, col);
        }
    }
    if (const Value* uvSet = res.find("set_uvar"); uvSet && uvSet->isRecord()) {
        for (size_t k = 0; k < uvSet->recSize(); k++) {
            const std::string& uk = uvSet->recKeys[k];
            std::string uv = uvSet->recVals[k].asString();
            uvar::set(uk, uv);
            state.vars[uk] = uv;
            state.exportedVars.insert(uk);
        }
    }
    if (const Value* uvUnset = res.find("unset_uvar"); uvUnset && uvUnset->isList()) {
        for (const auto& u : uvUnset->list) {
            std::string uk = u.asString();
            uvar::unset(uk);
            state.vars.erase(uk);
            state.exportedVars.erase(uk);
        }
    }
    if (const Value* alSet = res.find("set_alias"); alSet && alSet->isRecord()) {
        for (size_t k = 0; k < alSet->recSize(); k++) {
            state.aliases[alSet->recKeys[k]] = alSet->recVals[k].asString();
        }
    }
    if (const Value* alUnset = res.find("unset_alias"); alUnset && alUnset->isList()) {
        for (const auto& a : alUnset->list) state.aliases.erase(a.asString());
    }
    applyRpcEditorMutations(res);
    if (const Value* runInt = res.find("run_interactive"); runInt && runInt->isList() && !runInt->list.empty()) {
        std::vector<std::string> rargv;
        for (const auto& x : runInt->list) rargv.push_back(x.asString());
        int rc = runProgramForBuiltin(rargv, state, /*interactive=*/true);
        if (!res.find("status")) return rc;
    }
    if (const Value* evCode = res.find("eval")) {
        std::string code = evCode->asString();
        if (!code.empty()) execSourceInState(code, state, /*retainAst=*/true);
    }
    if (const Value* st = res.find("status")) return (int)st->asNumber();
    return 0;
}

int loadRpcPlugin(const std::string& execPath, const std::string& name, ShellState& state) {
    if (!arkcompat::rpcPluginsEnabled()) {
        recordLoaded({name, execPath, "rpc", "rpc", false, "", ""});
        return 0;
    }
    if (!isExec(execPath)) {
        std::cerr << "ark-plugin: rpc plugin not executable: " << execPath << "\n";
        return 1;
    }
    // Close any prior instance of same plugin cleanly
    if (auto it = g_rpcPlugins.find(name); it != g_rpcPlugins.end()) {
        BlockSigchld guard;
        if (it->second.toChild >= 0) close(it->second.toChild);
        if (it->second.fromChild >= 0) close(it->second.fromChild);
        if (it->second.pid > 0) {
            kill(it->second.pid, SIGTERM);
            int st = 0;
            if (waitpid(it->second.pid, &st, WNOHANG) == 0) {
                usleep(20000);
                if (waitpid(it->second.pid, &st, WNOHANG) == 0) {
                    kill(it->second.pid, SIGKILL);
                    waitpidRetry(it->second.pid, &st, 0);
                }
            }
        }
        g_rpcPlugins.erase(it);
    }

    ensureRpcAtExit();
#ifdef _WIN32
    platform::PipeProcess pp;
    if (!platform::spawnPipe({execPath}, pp, /*muteStderr=*/false)) return 1;
    pid_t pid = pp.pid;
    RpcPlugin plug;
    plug.name = name;
    plug.execPath = execPath;
    plug.pid = pid;
    plug.toChild = pp.toChild;
    plug.fromChild = pp.fromChild;
#else
    int inPipe[2], outPipe[2];
    if (pipe(inPipe) != 0) return 1;
    if (pipe(outPipe) != 0) { close(inPipe[0]); close(inPipe[1]); return 1; }
    fcntl(inPipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(outPipe[0], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(inPipe[0]); close(inPipe[1]); close(outPipe[0]); close(outPipe[1]);
        return 1;
    }
    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        close(inPipe[1]);
        close(outPipe[0]);
        dup2(inPipe[0], STDIN_FILENO);
        dup2(outPipe[1], STDOUT_FILENO);
        close(inPipe[0]);
        close(outPipe[1]);
        execl(execPath.c_str(), execPath.c_str(), nullptr);
        _exit(127);
    }
    close(inPipe[0]);
    close(outPipe[1]);

    RpcPlugin plug;
    plug.name = name;
    plug.execPath = execPath;
    plug.pid = pid;
    plug.toChild = inPipe[1];
    plug.fromChild = outPipe[0];
#endif

    Value params = Value::record();
    params.set("ark_version", Value::str(ARK_VERSION));
    params.set("protocol_version", Value::integer(2));
    params.set("cwd", Value::str(state.cwd));
    params.set("config_dir", Value::str(configRoot()));
    {
        std::string ddir = configRoot() + "/plugin-data/" + name;
        mkdirs(ddir);
        params.set("data_dir", Value::str(ddir));
    }
    {
        int rows = 24, cols = 80;
        platform::terminalSize(rows, cols);
        params.set("rows", Value::integer(rows));
        params.set("cols", Value::integer(cols));
    }
    params.set("interactive", Value::boolean(state.inInteractive));
    Value res;
    if (!rpcCall(plug, "init", params, res, 3000)) {
        BlockSigchld guard;
        close(plug.toChild); close(plug.fromChild);
        kill(pid, SIGKILL);
        int st = 0;
        waitpidRetry(pid, &st, 0);
        std::cerr << "ark-plugin: rpc handshake failed for " << execPath << "\n";
        return 1;
    }

    if (const Value* v = res.find("version")) plug.version = v->asString();
    if (const Value* d = res.find("description")) plug.description = d->asString();
    if (const Value* t = res.find("timeout_ms")) {
        int tm = (int)t->asNumber();
        if (tm >= 100 && tm <= 300000) plug.timeoutMs = tm;
    }

    // Register declared commands as Ark proxy functions (supports plain string or {name, desc, timeout_ms})
    if (const Value* cmds = res.find("commands"); cmds && cmds->isList()) {
        for (const auto& c : cmds->list) {
            std::string cname;
            int cmdTimeout = 0;
            if (c.isRecord()) {
                if (const Value* nv = c.find("name")) cname = nv->asString();
                if (const Value* tv = c.find("timeout_ms")) cmdTimeout = (int)tv->asNumber();
            } else {
                cname = c.asString();
            }
            if (!isValidFnIdent(cname)) continue;
            plug.commands.push_back(cname);
            if (cmdTimeout >= 100 && cmdTimeout <= 300000) plug.commandTimeouts[cname] = cmdTimeout;
            std::string def = cname + "() { ark-plugin rpc-call " +
                              shellSingleQuote(name) + " " + shellSingleQuote(cname) + " \"$@\"; }";
            execSourceInState(def, state, /*retainAst=*/true);
        }
    }
    // Register declared hooks
    if (const Value* hooks = res.find("hooks"); hooks && hooks->isList()) {
        for (const auto& h : hooks->list) {
            std::string ev = h.asString();
            if (ev.empty()) continue;
            plug.hooks.push_back(ev);
            std::string act = "ark-plugin rpc-hook " + shellSingleQuote(name) + " " + shellSingleQuote(ev);
            plug.hookActions.emplace_back(ev, act);
            if (ev == "ghost_provider") {
                arkedit::addGhostProvider("ark-plugin rpc-hook " + shellSingleQuote(name) + " ghost_provider");
            } else {
                arkhooks::add(ev, act);
            }
        }
    }
    // Register declared Tab-completion targets (list of command names or "*")
    if (const Value* comps = res.find("completions"); comps && comps->isList()) {
        for (const auto& c : comps->list) {
            std::string cn = c.asString();
            if (!cn.empty()) plug.completions.push_back(cn);
        }
    }
    // Register declared keybinds ([{key: "ctrl-g", action: "picker"}])
    if (const Value* kbs = res.find("keybinds"); kbs && kbs->isList()) {
        for (const auto& kb : kbs->list) {
            if (!kb.isRecord()) continue;
            std::string key = kb.find("key") ? kb.find("key")->asString() : "";
            std::string act = kb.find("action") ? kb.find("action")->asString() : key;
            if (key.empty() || act.empty()) continue;
            plug.keybinds.push_back({key, act});
            std::string shellAction = "ark-plugin rpc-keybind " + shellSingleQuote(name) + " " +
                                      shellSingleQuote(act) + " " + shellSingleQuote(key);
            arkedit::bindKey(key, shellAction, /*isMacro=*/false, /*isShellCmd=*/true);
        }
    }
    // Register declared syntax highlight rules ([{pattern: "...", color: "..."}])
    if (const Value* hl = res.find("highlight_rules"); hl && hl->isList()) {
        for (const auto& r : hl->list) {
            if (!r.isRecord()) continue;
            std::string pat = r.find("pattern") ? r.find("pattern")->asString() : "";
            std::string col = r.find("color") ? r.find("color")->asString() : "yellow";
            if (!pat.empty()) arkedit::addHighlightRule(pat, col);
        }
    }
    // Register declared chrome pills
    if (const Value* pills = res.find("chrome_pills"); pills && pills->isList()) {
        for (const auto& p : pills->list) {
            if (!p.isRecord()) continue;
            std::string id = p.find("id") ? p.find("id")->asString() : "";
            std::string slot = p.find("slot") ? p.find("slot")->asString() : "top";
            std::string text = p.find("text") ? p.find("text")->asString() : "";
            std::string color = p.find("color") ? p.find("color")->asString() : "cyan";
            if (!id.empty()) {
                arkchrome::addPill(slot, id, text, color, false);
                plug.pillIds.push_back(id);
            }
        }
    }

    if (auto prev = g_rpcPlugins.find(name); prev != g_rpcPlugins.end()) {
        cleanupRpcPlugin(prev->second, &state);
        g_rpcPlugins.erase(prev);
    }
    std::string ver = plug.version;
    std::string desc = plug.description;
    g_rpcPlugins[name] = std::move(plug);
    recordLoaded({name, execPath, "rpc", "rpc", true, ver, desc});
    return 0;
}

int invokeRpcCommand(const std::string& plugName, const std::string& method,
                     const std::string& cmdOrEvent, const std::vector<std::string>& args,
                     ShellState& state) {
    auto it = g_rpcPlugins.find(plugName);
    if (it == g_rpcPlugins.end()) {
        std::cerr << "ark-plugin: rpc plugin not loaded: " << plugName << "\n";
        return 1;
    }
    Value params = Value::record();
    params.set("name", Value::str(cmdOrEvent));
    params.set("cwd", Value::str(state.cwd));
    params.set("last_status", Value::integer(state.lastStatus));
    params.set("last_duration_ms", Value::integer(state.lastCmdDurationMs));
    {
        int rows = 24, cols = 80;
        platform::terminalSize(rows, cols);
        params.set("rows", Value::integer(rows));
        params.set("cols", Value::integer(cols));
    }
    bool inTty = platform::isTerminalFd(STDIN_FILENO);
    bool outTty = platform::isTerminalFd(STDOUT_FILENO);
    params.set("stdin_is_tty", Value::boolean(inTty));
    params.set("stdout_is_tty", Value::boolean(outTty));
    {
        std::string ddir = configRoot() + "/plugin-data/" + plugName;
        mkdirs(ddir);
        params.set("data_dir", Value::str(ddir));
    }
    // Forward piped stdin to RPC commands (`cat file | my-rust-plugin`) WITHOUT
    // blocking indefinitely on an open idle stdin pipe (e.g. non-TTY `ssh host "ark -c ..."`).
    if (method == "exec" && !inTty) {
        std::string piped;
        char buf[8192];
        constexpr size_t kMaxStdin = 4u * 1024u * 1024u;
        struct pollfd pfd{};
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 25) > 0 && (pfd.revents & POLLIN)) {
            while (piped.size() < kMaxStdin) {
                ssize_t n = ::read(STDIN_FILENO, buf, std::min(sizeof(buf), kMaxStdin - piped.size()));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                piped.append(buf, (size_t)n);
                pfd.revents = 0;
                if (::poll(&pfd, 1, 10) <= 0 || !(pfd.revents & POLLIN)) break;
            }
        }
        if (!piped.empty()) params.set("stdin", Value::str(std::move(piped)));
    }
    std::vector<Value> vargs;
    for (const auto& a : args) vargs.push_back(Value::str(a));
    params.set("argv", Value::makeList(std::move(vargs)));
    if (auto git = state.vars.find("ARK_GHOST_BUFFER"); git != state.vars.end())
        params.set("buffer", Value::str(git->second));
    if (auto gcur = state.vars.find("ARK_GHOST_CURSOR"); gcur != state.vars.end())
        params.set("cursor", Value::integer(std::strtoll(gcur->second.c_str(), nullptr, 10)));
    if (method == "keybind") {
        params.set("action", Value::str(cmdOrEvent));
        if (!args.empty()) params.set("key", Value::str(args[0]));
        if (arkedit::LiveEditorContext* ed = arkedit::liveContext(); ed && ed->buf && ed->cursor) {
            params.set("buffer", Value::str(*ed->buf));
            params.set("cursor", Value::integer((long long)*ed->cursor));
        }
    }

    int timeoutMs = it->second.timeoutMs;
    if (method == "exec") {
        if (auto tit = it->second.commandTimeouts.find(cmdOrEvent); tit != it->second.commandTimeouts.end())
            timeoutMs = tit->second;
    } else if (method == "hook" && cmdOrEvent == "ghost_provider") {
        timeoutMs = std::min(timeoutMs, 1000);
    }

    Value res;
    if (!rpcCall(it->second, method, params, res, timeoutMs)) return 1;
    return applyRpcResult(res, state);
}

// ── Native In-Process C/C++/Rust Shared Library Plugin Host (.dylib/.so/.dll) ──
static NativeLibPlugin* g_initNativePlugin = nullptr;
static ShellState* g_initNativeState = nullptr;

static int abiRegisterCommand(const char* name, const char* desc, ArkCommandFn fn, void* userdata) {
    if (!g_initNativePlugin || !g_initNativeState || !name || !fn) return -1;
    std::string cname(name);
    if (!isValidFnIdent(cname)) return -2;
    g_initNativePlugin->commands[cname] = NativeCommandEntry{cname, desc ? desc : "", fn, userdata};
    std::string def = cname + "() { ark-plugin native-call " +
                      shellSingleQuote(g_initNativePlugin->name) + " " + shellSingleQuote(cname) + " \"$@\"; }";
    execSourceInState(def, *g_initNativeState, /*retainAst=*/true);
    return 0;
}

static int abiRegisterHook(const char* event, ArkHookFn fn, void* userdata) {
    if (!g_initNativePlugin || !event || !fn) return -1;
    std::string ev(event);
    if (ev.empty()) return -2;
    size_t idx = g_initNativePlugin->hooks.size();
    std::string act = "ark-plugin native-hook " + shellSingleQuote(g_initNativePlugin->name) + " " +
                      std::to_string(idx) + " " + shellSingleQuote(ev);
    g_initNativePlugin->hooks.push_back(NativeHookEntry{ev, act, fn, userdata});
    if (ev == "ghost_provider") arkedit::addGhostProvider(act);
    else arkhooks::add(ev, act);
    return 0;
}

static int abiRegisterCompleter(const char* command, ArkCompleteFn fn, void* userdata) {
    if (!g_initNativePlugin || !command || !fn) return -1;
    std::string cmd(command);
    if (cmd.empty()) return -2;
    g_initNativePlugin->completers.push_back(NativeCompleterEntry{cmd, fn, userdata});
    return 0;
}

static int abiRegisterKeybind(const char* keySpec, ArkKeybindFn fn, void* userdata) {
    if (!g_initNativePlugin || !keySpec || !fn) return -1;
    std::string k(keySpec);
    if (k.empty()) return -2;
    g_initNativePlugin->keybinds[k] = NativeKeybindEntry{k, fn, userdata};
    std::string act = "ark-plugin native-keybind " + shellSingleQuote(g_initNativePlugin->name) + " " + shellSingleQuote(k);
    arkedit::bindKey(k, act, /*isMacro=*/false, /*isShellCmd=*/true);
    return 0;
}

static void abiAddHighlightRule(const char* pattern, const char* colorSpec) {
    if (!pattern || !*pattern) return;
    arkedit::addHighlightRule(pattern, colorSpec ? colorSpec : "yellow");
}

static void abiAddChromePill(const char* slot, const char* id, const char* text, const char* colorSpec) {
    if (!id || !*id) return;
    arkchrome::addPill(slot ? slot : "top", id, text ? text : "", colorSpec ? colorSpec : "cyan", false);
    if (g_initNativePlugin) g_initNativePlugin->pillIds.push_back(id);
}

static int abiSetChromePill(const char* id, const char* text) {
    if (!id) return -1;
    return arkchrome::setPillText(id, text ? text : "") ? 0 : -1;
}

static int abiRemoveChromePill(const char* id) {
    if (!id) return -1;
    return arkchrome::removePill(id) ? 0 : -1;
}

static void abiAddCompletion(ArkCompletionList* list, const char* text, const char* desc) {
    if (!list || !text || !*text) return;
    list->items.push_back(arkcomplete::CompletionItem{text, desc ? desc : ""});
}

static void abiWriteStdout(ArkContext*, const char* data, size_t len) {
    if (!data || len == 0) return;
    std::cout.write(data, (std::streamsize)len);
    std::cout.flush();
}

static void abiWriteStderr(ArkContext*, const char* data, size_t len) {
    if (!data || len == 0) return;
    std::cerr.write(data, (std::streamsize)len);
    std::cerr.flush();
}

static int abiPrintJsonTable(ArkContext*, const char* jsonUtf8) {
    if (!jsonUtf8) return -1;
    Value v;
    if (!fromJson(jsonUtf8, v)) return -1;
    std::string rendered = renderText(v);
    std::cout << rendered;
    if (!rendered.empty() && rendered.back() != '\n') std::cout << "\n";
    std::cout.flush();
    return 0;
}

static const char* abiGetCwd(ArkContext* ctx) {
    return (ctx && ctx->state) ? ctx->state->cwd.c_str() : "";
}

static int abiChdir(ArkContext* ctx, const char* path) {
    if (!ctx || !ctx->state || !path || !*path) return -1;
    if (::chdir(path) != 0) return -1;
    char buf[PATH_MAX];
    std::string newDir = ::getcwd(buf, sizeof(buf)) ? std::string(buf) : std::string(path);
    std::string old = ctx->state->cwd;
    ctx->state->cwd = newDir;
    ctx->state->vars["OLDPWD"] = old;
    ctx->state->vars["PWD"] = newDir;
    ::setenv("OLDPWD", old.c_str(), 1);
    ::setenv("PWD", newDir.c_str(), 1);
    arkhooks::runChpwd(newDir, old, *ctx->state);
    return 0;
}

static const char* abiGetEnv(ArkContext* ctx, const char* name) {
    if (!name || !*name) return nullptr;
    if (ctx && ctx->state) {
        if (auto it = ctx->state->vars.find(name); it != ctx->state->vars.end()) {
            ctx->envBuf = it->second;
            return ctx->envBuf.c_str();
        }
    }
    return ::getenv(name);
}

static int abiSetEnv(ArkContext* ctx, const char* name, const char* value) {
    if (!ctx || !ctx->state || !name || !*name) return -1;
    std::string v = value ? value : "";
    ctx->state->vars[name] = v;
    ctx->state->exportedVars.insert(name);
    return ::setenv(name, v.c_str(), 1);
}

static int abiUnsetEnv(ArkContext* ctx, const char* name) {
    if (!ctx || !ctx->state || !name || !*name) return -1;
    ctx->state->vars.erase(name);
    ctx->state->exportedVars.erase(name);
    return ::unsetenv(name);
}

static int abiEvalArk(ArkContext* ctx, const char* code) {
    if (!ctx || !ctx->state || !code) return -1;
    return execSourceInState(code, *ctx->state, /*retainAst=*/true);
}

static const char* abiEditorGetBuffer(ArkContext* ctx) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext(); ed && ed->buf) {
        if (ctx) { ctx->bufCopy = *ed->buf; return ctx->bufCopy.c_str(); }
        return ed->buf->c_str();
    }
    if (ctx && ctx->state) {
        if (auto it = ctx->state->vars.find("ARK_GHOST_BUFFER"); it != ctx->state->vars.end()) {
            ctx->bufCopy = it->second;
            return ctx->bufCopy.c_str();
        }
    }
    return "";
}

static size_t abiEditorGetCursor(ArkContext* ctx) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext(); ed && ed->cursor)
        return *ed->cursor;
    if (ctx && ctx->state) {
        if (auto it = ctx->state->vars.find("ARK_GHOST_CURSOR"); it != ctx->state->vars.end())
            return (size_t)std::strtoull(it->second.c_str(), nullptr, 10);
    }
    return 0;
}

static void abiEditorSetBuffer(ArkContext*, const char* text, size_t cursor) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext(); ed && ed->buf && ed->cursor) {
        *ed->buf = text ? text : "";
        *ed->cursor = std::min(cursor, ed->buf->size());
        ed->needsRedraw = true;
    }
}

static void abiEditorInsertText(ArkContext*, const char* text) {
    if (!text) return;
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext(); ed && ed->buf && ed->cursor) {
        std::string t(text);
        size_t pos = std::min(*ed->cursor, ed->buf->size());
        ed->buf->insert(pos, t);
        *ed->cursor = pos + t.size();
        ed->needsRedraw = true;
    }
}

static void abiEditorSetPostDisplay(ArkContext*, const char* text) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext()) {
        ed->postDisplay = text ? text : "";
        ed->needsRedraw = true;
    }
}

static void abiEditorRequestRedraw(ArkContext*) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext()) ed->needsRedraw = true;
}
static void abiEditorRequestAcceptLine(ArkContext*) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext()) ed->acceptLine = true;
}
static void abiEditorRequestClearScreen(ArkContext*) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext()) ed->clearScreen = true;
}
static void abiEditorRequestResetPrompt(ArkContext*) {
    if (arkedit::LiveEditorContext* ed = arkedit::liveContext()) ed->resetPrompt = true;
}

static int abiEvalCapture(ArkContext* ctx, const char* code, char** outStdout, size_t* outLen) {
    if (!ctx || !ctx->state || !code) return -1;
    std::string captured = captureCommandOutput(code, *ctx->state);
    if (outStdout) {
        char* buf = static_cast<char*>(std::malloc(captured.size() + 1));
        if (!buf) return -1;
        std::memcpy(buf, captured.data(), captured.size());
        buf[captured.size()] = '\0';
        *outStdout = buf;
    }
    if (outLen) *outLen = captured.size();
    return ctx->state->lastStatus;
}

static void abiFreeString(char* ptr) {
    std::free(ptr);
}

static long abiReadStdin(ArkContext*, char* buf, size_t maxLen) {
    if (!buf || maxLen == 0) return 0;
    if (platform::isTerminalFd(STDIN_FILENO)) return 0;
    ssize_t n;
    do {
        n = ::read(STDIN_FILENO, buf, maxLen);
    } while (n < 0 && errno == EINTR);
    return (long)n;
}

static int abiStdinIsTty(ArkContext*) {
    return platform::isTerminalFd(STDIN_FILENO) ? 1 : 0;
}

static int abiStdoutIsTty(ArkContext*) {
    return platform::isTerminalFd(STDOUT_FILENO) ? 1 : 0;
}

static int abiRunProgram(ArkContext* ctx, int argc, const char* const* argv, int interactive) {
    if (!ctx || !ctx->state || argc <= 0 || !argv) return -1;
    std::vector<std::string> vec;
    vec.reserve((size_t)argc);
    for (int i = 0; i < argc; i++) vec.emplace_back(argv[i] ? argv[i] : "");
    return runProgramForBuiltin(vec, *ctx->state, interactive != 0);
}

static int abiGetTerminalSize(ArkContext*, int* rows, int* cols) {
    int r = 24, c = 80;
    bool ok = platform::terminalSize(r, c);
    if (rows) *rows = r;
    if (cols) *cols = c;
    return ok ? 0 : -1;
}

static int abiGetLastStatus(ArkContext* ctx) {
    return (ctx && ctx->state) ? ctx->state->lastStatus : 0;
}

static long abiGetLastDurationMs(ArkContext* ctx) {
    return (ctx && ctx->state) ? ctx->state->lastCmdDurationMs : 0;
}

static const char* abiGetConfigDir(ArkContext* ctx) {
    std::string dir = configRoot();
    if (ctx) { ctx->pathBuf = std::move(dir); return ctx->pathBuf.c_str(); }
    static std::string sDir;
    sDir = std::move(dir);
    return sDir.c_str();
}

static const char* abiGetPluginDataDir(ArkContext* ctx, const char* pluginName) {
    std::string safe = (pluginName && *pluginName && isSafePluginName(pluginName)) ? std::string(pluginName) : "default";
    std::string dir = configRoot() + "/plugin-data/" + safe;
    mkdirs(dir);
    if (ctx) { ctx->pathBuf = std::move(dir); return ctx->pathBuf.c_str(); }
    static std::string sDir;
    sDir = std::move(dir);
    return sDir.c_str();
}

static const char* abiGetUvar(ArkContext* ctx, const char* name) {
    if (!name || !*name) return nullptr;
    auto all = uvar::all();
    auto it = all.find(name);
    if (it == all.end()) return nullptr;
    if (ctx) { ctx->uvarBuf = it->second; return ctx->uvarBuf.c_str(); }
    static std::string sVal;
    sVal = it->second;
    return sVal.c_str();
}

static int abiSetUvar(ArkContext* ctx, const char* name, const char* value) {
    if (!name || !*name) return -1;
    std::string v = value ? value : "";
    uvar::set(name, v);
    if (ctx && ctx->state) {
        ctx->state->vars[name] = v;
        ctx->state->exportedVars.insert(name);
    }
    return 0;
}

static int abiUnsetUvar(ArkContext* ctx, const char* name) {
    if (!name || !*name) return -1;
    uvar::unset(name);
    if (ctx && ctx->state) {
        ctx->state->vars.erase(name);
        ctx->state->exportedVars.erase(name);
    }
    return 0;
}

static int abiSetAlias(ArkContext* ctx, const char* name, const char* value) {
    if (!ctx || !ctx->state || !name || !*name) return -1;
    ctx->state->aliases[name] = value ? value : "";
    return 0;
}

static int abiUnsetAlias(ArkContext* ctx, const char* name) {
    if (!ctx || !ctx->state || !name || !*name) return -1;
    ctx->state->aliases.erase(name);
    return 0;
}

static int abiForEachHistory(ArkContext* ctx, size_t maxEntries, ArkHistoryItemFn cb, void* userdata) {
    if (!ctx || !ctx->state || !ctx->state->history || !cb) return -1;
    const auto& lines = ctx->state->history->lines();
    const auto& cwds = ctx->state->history->cwds();
    size_t n = lines.size();
    size_t start = (maxEntries > 0 && n > maxEntries) ? (n - maxEntries) : 0;
    for (size_t i = start; i < n; i++) {
        const char* cwd = (i < cwds.size()) ? cwds[i].c_str() : "";
        cb(lines[i].c_str(), cwd, userdata);
    }
    return (int)(n - start);
}

struct NativePluginSigchldGuard {
#ifndef _WIN32
    struct sigaction prev_{};
    bool active_ = false;
    NativePluginSigchldGuard() {
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        if (sigaction(SIGCHLD, &dfl, &prev_) == 0) active_ = true;
    }
    ~NativePluginSigchldGuard() {
        if (active_) sigaction(SIGCHLD, &prev_, nullptr);
    }
#else
    NativePluginSigchldGuard() {}
    ~NativePluginSigchldGuard() {}
#endif
};

static int abiSetBarRenderer(bool isTop, ArkBarRenderFn fn, void* userdata) {
    if (!fn) {
        if (isTop) chromeSetTopBarRenderer(nullptr);
        else chromeSetBottomBarRenderer(nullptr);
        return 0;
    }
    auto cb = [fn, userdata](int cols, int rows, const std::string& cwd, const std::string& gitBranch,
                             int runJobs, int stopJobs, const HwStats& hw, double sessSecs, bool ssh) -> std::string {
        ArkBarContext bc{};
        bc.cols = cols;
        bc.rows = rows;
        bc.cwd = cwd.c_str();
        bc.git_branch = gitBranch.c_str();
        bc.running_jobs = runJobs;
        bc.stopped_jobs = stopJobs;
        bc.cpu_percent = hw.cpuPercent;
        bc.mem_used_gb = hw.memUsedGB;
        bc.mem_total_gb = hw.memTotalGB;
        bc.gpu_percent = hw.gpuPercent;
        bc.session_seconds = sessSecs;
        bc.is_ssh = ssh ? 1 : 0;
        char buf[16384];
        NativePluginSigchldGuard sigGuard;
        size_t n = fn(&bc, buf, sizeof(buf), userdata);
        if (n == 0) return "";
        if (n >= sizeof(buf)) n = sizeof(buf) - 1;
        return std::string(buf, n);
    };
    if (isTop) {
        chromeSetTopBarRenderer(std::move(cb));
        if (g_initNativePlugin) g_initNativePlugin->ownsTopBar = true;
    } else {
        chromeSetBottomBarRenderer(std::move(cb));
        if (g_initNativePlugin) g_initNativePlugin->ownsBottomBar = true;
    }
    return 0;
}

static int abiSetTopBarRenderer(ArkBarRenderFn fn, void* userdata) {
    return abiSetBarRenderer(true, fn, userdata);
}

static int abiSetBottomBarRenderer(ArkBarRenderFn fn, void* userdata) {
    return abiSetBarRenderer(false, fn, userdata);
}

static int abiSetBannerRenderer(ArkBannerRenderFn fn, void* userdata) {
    if (!fn) {
        chromeSetBannerRenderer(nullptr);
        return 0;
    }
    chromeSetBannerRenderer([fn, userdata](int cols, int rows) -> bool {
        NativePluginSigchldGuard sigGuard;
        return fn(cols, rows, userdata) != 0;
    });
    if (g_initNativePlugin) g_initNativePlugin->ownsBanner = true;
    return 0;
}

static int abiSetScrollBarRenderer(ArkScrollBarRenderFn fn, void* userdata) {
    if (!fn) {
        scrollback::setScrollBarRenderer(nullptr);
        return 0;
    }
    scrollback::setScrollBarRenderer(
        [fn, userdata](int cols, int rows, int pendingBelow, int totalRows,
                       int scrolledRows, bool hasSel) -> std::string {
            ArkScrollBarContext sc{};
            sc.cols = cols;
            sc.rows = rows;
            sc.pending_below = pendingBelow;
            sc.total_rows = totalRows;
            sc.scrolled_rows = scrolledRows;
            sc.has_selection = hasSel ? 1 : 0;
            char buf[16384];
            NativePluginSigchldGuard sigGuard;
            size_t n = fn(&sc, buf, sizeof(buf), userdata);
            if (n == 0) return "";
            if (n >= sizeof(buf)) n = sizeof(buf) - 1;
            return std::string(buf, n);
        });
    if (g_initNativePlugin) g_initNativePlugin->ownsScrollBar = true;
    return 0;
}

static int abiSetFailedPromptRenderer(ArkFailedPromptRenderFn fn, void* userdata) {
    if (!fn) {
        g_failedPromptRenderer = nullptr;
        return 0;
    }
    g_failedPromptRenderer =
        [fn, userdata](int exitCode, int cols, long durationMs, const std::string& command,
                       const std::string& offerName, const std::string& cwd,
                       const std::string& clock) -> std::string {
            ArkFailedPromptContext fp{};
            fp.exit_code = exitCode;
            fp.cols = cols;
            fp.duration_ms = durationMs;
            fp.command = command.c_str();
            fp.offer_name = offerName.c_str();
            fp.cwd = cwd.c_str();
            fp.clock = clock.c_str();
            char buf[16384];
            NativePluginSigchldGuard sigGuard;
            size_t n = fn(&fp, buf, sizeof(buf), userdata);
            if (n == 0) return "";
            if (n >= sizeof(buf)) n = sizeof(buf) - 1;
            return std::string(buf, n);
        };
    if (g_initNativePlugin) g_initNativePlugin->ownsFailedPrompt = true;
    return 0;
}

static int abiSetCompletionMenuRenderer(ArkCompletionMenuRenderFn fn, void* userdata) {
    if (!fn) {
        g_completionMenuRenderer = nullptr;
        return 0;
    }
    g_completionMenuRenderer =
        [fn, userdata](int cols, int rows, int maxLines,
                       const std::vector<CompletionMenuEntry>& items,
                       int selected, int scrollOffset,
                       const std::string& filter, const std::string& word,
                       bool isCommand, bool hasDescs, int gridCols,
                       int& outLineCount) -> std::string {
            std::vector<ArkCompletionMenuItem> rawItems;
            rawItems.reserve(items.size());
            for (const auto& it : items) {
                rawItems.push_back(ArkCompletionMenuItem{
                    it.text.c_str(),
                    it.desc.c_str(),
                    it.isDir ? 1 : 0,
                    it.isExec ? 1 : 0,
                });
            }
            ArkCompletionMenuContext mc{};
            mc.cols = cols;
            mc.rows = rows;
            mc.max_lines = maxLines;
            mc.item_count = (int)rawItems.size();
            mc.items = rawItems.empty() ? nullptr : rawItems.data();
            mc.selected = selected;
            mc.scroll_offset = scrollOffset;
            mc.filter = filter.c_str();
            mc.word = word.c_str();
            mc.is_command = isCommand ? 1 : 0;
            mc.has_descs = hasDescs ? 1 : 0;
            mc.grid_cols = gridCols > 0 ? gridCols : 1;
            std::vector<char> buf(65536, 0);
            int lines = 0;
            NativePluginSigchldGuard sigGuard;
            size_t n = fn(&mc, buf.data(), buf.size(), &lines, userdata);
            if (n == 0) { outLineCount = 0; return ""; }
            if (n >= buf.size()) n = buf.size() - 1;
            if (lines <= 0) {
                for (size_t i = 0; i < n; i++) if (buf[i] == '\n') lines++;
                if (n > 0 && buf[n - 1] != '\n') lines++;
            }
            outLineCount = lines;
            return std::string(buf.data(), n);
        };
    if (g_initNativePlugin) g_initNativePlugin->ownsCompletionMenu = true;
    return 0;
}

static void abiRepaintChrome(void) {
    chromeTriggerRepaint();
}

static const ArkHostApi& getHostAbi() {
    static const ArkHostApi kApi = {
        ARK_PLUGIN_ABI_VERSION,
        (uint32_t)sizeof(ArkHostApi),
        ARK_VERSION,
        abiRegisterCommand,
        abiRegisterHook,
        abiRegisterCompleter,
        abiRegisterKeybind,
        abiAddHighlightRule,
        abiAddChromePill,
        abiSetChromePill,
        abiRemoveChromePill,
        abiAddCompletion,
        abiWriteStdout,
        abiWriteStderr,
        abiPrintJsonTable,
        abiGetCwd,
        abiChdir,
        abiGetEnv,
        abiSetEnv,
        abiUnsetEnv,
        abiEvalArk,
        abiEditorGetBuffer,
        abiEditorGetCursor,
        abiEditorSetBuffer,
        abiEditorInsertText,
        abiEditorSetPostDisplay,
        abiEditorRequestRedraw,
        abiEditorRequestAcceptLine,
        abiEditorRequestClearScreen,
        abiEditorRequestResetPrompt,
        abiEvalCapture,
        abiFreeString,
        abiReadStdin,
        abiStdinIsTty,
        abiStdoutIsTty,
        abiRunProgram,
        abiGetTerminalSize,
        abiGetLastStatus,
        abiGetLastDurationMs,
        abiGetConfigDir,
        abiGetPluginDataDir,
        abiGetUvar,
        abiSetUvar,
        abiUnsetUvar,
        abiSetAlias,
        abiUnsetAlias,
        abiForEachHistory,
        abiSetTopBarRenderer,
        abiSetBottomBarRenderer,
        abiSetBannerRenderer,
        abiRepaintChrome,
        abiSetScrollBarRenderer,
        abiSetFailedPromptRenderer,
        abiSetCompletionMenuRenderer,
    };
    return kApi;
}

static std::string makeShadowLibCopy(const std::string& libPath) {
    std::ifstream in(libPath, std::ios::binary);
    if (!in.is_open()) return "";
    std::string ext = ".so";
    if (endsWith(libPath, ".dylib")) ext = ".dylib";
    else if (endsWith(libPath, ".dll")) ext = ".dll";
    std::string dir = platform::tempDir() + "/ark-native-shadow";
    mkdirs(dir);
    uint64_t seq = g_shadowSeq.fetch_add(1, std::memory_order_relaxed);
    std::string dst = dir + "/p_" + std::to_string((long)getpid()) + "_" + std::to_string(seq) + ext;
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return "";
    out << in.rdbuf();
    out.close();
    if (!out) { std::remove(dst.c_str()); return ""; }
#ifndef _WIN32
    ::chmod(dst.c_str(), 0755);
#endif
    return dst;
}

int loadNativeLibPlugin(const std::string& libPath, const std::string& displayName, ShellState& state) {
    ensureRpcAtExit();
    // Copy to a unique temp shadow file before dlopen/LoadLibrary so live
    // rebuild + hot-reload never hits Windows file locks or macOS dlopen caching.
    std::string shadow = makeShadowLibCopy(libPath);
    std::string loadTarget = shadow.empty() ? libPath : shadow;
    std::string err;
    void* handle = platform::dlOpen(loadTarget, err);
    if (!handle) {
        if (!shadow.empty()) std::remove(shadow.c_str());
        std::cerr << "ark-plugin: failed to load native library '" << libPath << "': " << err << "\n";
        return 1;
    }
    auto initFn = reinterpret_cast<ArkPluginInitFn>(platform::dlSym(handle, "ark_plugin_init"));
    if (!initFn) {
        std::cerr << "ark-plugin: missing exported symbol 'ark_plugin_init' in " << libPath << "\n";
        platform::dlClose(handle);
        if (!shadow.empty()) std::remove(shadow.c_str());
        return 1;
    }
    auto shutdownFn = reinterpret_cast<ArkPluginShutdownFn>(platform::dlSym(handle, "ark_plugin_shutdown"));

    // Unload any prior instance of the same name first
    if (auto it = g_nativePlugins.find(displayName); it != g_nativePlugins.end()) {
        cleanupNativePlugin(it->second, &state);
        g_nativePlugins.erase(it);
    }

    NativeLibPlugin plug;
    plug.name = displayName;
    plug.libPath = libPath;
    plug.shadowPath = shadow;
    plug.handle = handle;
    plug.shutdownFn = shutdownFn;

    ArkPluginInfo info{};
    info.abi_version = ARK_PLUGIN_ABI_VERSION;
    g_initNativePlugin = &plug;
    g_initNativeState = &state;
    int rc = 0;
    try {
        NativePluginSigchldGuard sigGuard;
        rc = initFn(&getHostAbi(), &info);
    } catch (const std::exception& ex) {
        std::cerr << "ark-plugin: exception in ark_plugin_init: " << ex.what() << "\n";
        rc = 1;
    } catch (...) {
        std::cerr << "ark-plugin: unknown exception in ark_plugin_init\n";
        rc = 1;
    }
    g_initNativePlugin = nullptr;
    g_initNativeState = nullptr;

    if (rc != 0 || info.abi_version != ARK_PLUGIN_ABI_VERSION) {
        std::cerr << "ark-plugin: native plugin init failed (rc=" << rc
                  << ", abi=" << info.abi_version << ") for " << libPath << "\n";
        cleanupNativePlugin(plug, &state);
        return rc != 0 ? rc : 1;
    }

    if (info.name && *info.name && displayName == baseNameOf(libPath)) {
        // Keep plugin lookup key matching proxy definitions created during init
    }
    if (info.version) plug.version = info.version;
    if (info.description) plug.description = info.description;

    std::string ver = plug.version;
    std::string desc = plug.description;
    g_nativePlugins[plug.name] = std::move(plug);
    recordLoaded({displayName, libPath, "native-lib", "abi", true, ver, desc});
    return 0;
}

int invokeNativeCommand(const std::string& plugName, const std::string& cmdName,
                        const std::vector<std::string>& args, ShellState& state) {
    auto it = g_nativePlugins.find(plugName);
    if (it == g_nativePlugins.end()) {
        std::cerr << "ark-plugin: native plugin not loaded: " << plugName << "\n";
        return 1;
    }
    auto cit = it->second.commands.find(cmdName);
    if (cit == it->second.commands.end() || !cit->second.fn) {
        std::cerr << "ark-plugin: unknown native command '" << cmdName << "' in " << plugName << "\n";
        return 127;
    }
    ArkContext ctx;
    ctx.state = &state;
    std::vector<const char*> cargv;
    cargv.reserve(args.size() + 1);
    cargv.push_back(cmdName.c_str());
    for (const auto& a : args) cargv.push_back(a.c_str());
    NativePluginSigchldGuard sigGuard;
    return cit->second.fn(&ctx, (int)cargv.size(), cargv.data(), cit->second.userdata);
}

int invokeNativeHook(const std::string& plugName, size_t hookIdx, const std::string& event,
                     const std::vector<std::string>& args, ShellState& state) {
    auto it = g_nativePlugins.find(plugName);
    if (it == g_nativePlugins.end() || hookIdx >= it->second.hooks.size()) return 0;
    auto& h = it->second.hooks[hookIdx];
    if (!h.fn) return 0;
    ArkContext ctx;
    ctx.state = &state;
    std::vector<const char*> cargv;
    cargv.reserve(args.size());
    for (const auto& a : args) cargv.push_back(a.c_str());
    NativePluginSigchldGuard sigGuard;
    return h.fn(&ctx, event.c_str(), (int)cargv.size(), cargv.data(), h.userdata);
}

int invokeNativeKeybind(const std::string& plugName, const std::string& key, ShellState& state) {
    auto it = g_nativePlugins.find(plugName);
    if (it == g_nativePlugins.end()) return 1;
    auto kit = it->second.keybinds.find(key);
    if (kit == it->second.keybinds.end() || !kit->second.fn) return 1;
    ArkContext ctx;
    ctx.state = &state;
    NativePluginSigchldGuard sigGuard;
    return kit->second.fn(&ctx, key.c_str(), kit->second.userdata);
}

bool isNativeSharedLib(const std::string& path) {
    return endsWith(path, ".dylib") || endsWith(path, ".so") || endsWith(path, ".dll");
}

std::string detectPluginMode(const std::string& path) {
    if (isFile(path)) {
        if (isNativeSharedLib(path)) return "native-lib";
        if (endsWith(path, ".cpp") || endsWith(path, ".cc") || endsWith(path, ".cxx") || endsWith(path, ".c"))
            return "source-build";
        if (endsWith(path, ".ark")) return "ark";
        if (endsWith(path, ".fish")) return "fish";
        if (endsWith(path, ".zsh")) return "zsh";
        if (endsWith(path, ".ps1") || endsWith(path, ".psm1")) return "pwsh-bridge";
        if (endsWith(path, ".bash") || endsWith(path, ".sh")) return "bash";
        if (isExec(path)) return "rpc";
        return "ark";
    }
    if (isDir(path)) {
        if (isFile(path + "/ark-plugin.toml") || isFile(path + "/Cargo.toml")) return "source-build";
        if (isFile(path + "/init.ark") || isFile(path + "/plugin.ark")) return "ark";
        if (isFile(path + "/ark-plugin.dylib") || isFile(path + "/ark-plugin.so") || isFile(path + "/ark-plugin.dll"))
            return "native-lib";
        if (isExec(path + "/ark-plugin") || isExec(path + "/ark-plugin.exe")) return "rpc";
        for (const char* sub : {"conf.d", "functions", "completions"}) {
            if (isDir(path + "/" + sub)) {
                DIR* d = opendir((path + "/" + sub).c_str());
                if (d) {
                    struct dirent* e;
                    while ((e = readdir(d)) != nullptr) {
                        if (endsWith(e->d_name, ".fish")) { closedir(d); return "fish"; }
                    }
                    closedir(d);
                }
            }
        }
        // Scan top-level files for *.plugin.zsh, *.zsh, *.plugin.bash, *.bash, *.fish, *.sh
        DIR* d = opendir(path.c_str());
        if (d) {
            bool hasZsh = false, hasBash = false, hasFish = false, hasArk = false;
            struct dirent* e;
            while ((e = readdir(d)) != nullptr) {
                std::string n = e->d_name;
                if (endsWith(n, ".ark")) hasArk = true;
                else if (endsWith(n, ".plugin.zsh") || endsWith(n, ".zsh")) hasZsh = true;
                else if (endsWith(n, ".plugin.bash") || endsWith(n, ".bash") || endsWith(n, ".sh")) hasBash = true;
                else if (endsWith(n, ".fish")) hasFish = true;
            }
            closedir(d);
            if (hasArk) return "ark";
            if (hasZsh) return "zsh";
            if (hasFish) return "fish";
            if (hasBash) return "bash";
        }
    }
    return "ark";
}

std::vector<std::string> listFilesWithExt(const std::string& dir, const std::string& ext) {
    std::vector<std::string> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        if (ext.empty() || endsWith(n, ext)) {
            std::string full = dir + "/" + n;
            if (isFile(full)) out.push_back(full);
        }
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

int runForeignBridge(const std::string& shellKind, const std::string& snippet,
                     const std::string& sourceFileForProxies,
                     const std::vector<std::string>& extraArgs,
                     ShellState& state) {
    if (shellKind == "bash" && !arkcompat::bashEnabled()) {
        std::cerr << "ark-bridge: bash syntax disabled (set ARK_SYNTAX_BASH=auto)\n";
        return 1;
    }
    if (shellKind == "zsh" && !arkcompat::zshEnabled()) {
        std::cerr << "ark-bridge: zsh syntax disabled (set ARK_SYNTAX_ZSH=auto)\n";
        return 1;
    }
    if (shellKind == "fish" && !arkcompat::fishEnabled()) {
        std::cerr << "ark-bridge: fish syntax disabled (set ARK_SYNTAX_FISH=auto)\n";
        return 1;
    }
    if ((shellKind == "pwsh" || shellKind == "powershell") && !arkcompat::pwshEnabled()) {
        std::cerr << "ark-bridge: PowerShell syntax disabled (set ARK_SYNTAX_PWSH=auto)\n";
        return 1;
    }

    // Native execution for Bash, Zsh, and Fish: external shell emulation is
    // deprecated because Ark implements Bash, Zsh, and Fish natively in-process!
    if (shellKind == "bash" || shellKind == "zsh" || shellKind == "fish") {
        if (shellKind == "fish") {
            return arkfish::execFishSource(snippet, sourceFileForProxies.empty() ? "ark-bridge" : sourceFileForProxies, state);
        }
        bool prevZshIdx = state.zshIndexMode;
        bool prevKsh = state.shellOpts.count("ksharrays") ? state.shellOpts["ksharrays"] : false;
        if (shellKind == "zsh") {
            state.zshIndexMode = true;
            state.shellOpts["ksharrays"] = false;
        } else {
            state.zshIndexMode = false;
            state.shellOpts["ksharrays"] = true;
        }
        int rc = execSourceInState(snippet, state, /*retainAst=*/true);
        state.zshIndexMode = prevZshIdx;
        state.shellOpts["ksharrays"] = prevKsh;
        return rc;
    }

    // PowerShell bridge (`ark-bridge pwsh "<snippet>"`): runs in `pwsh` (or Windows `powershell`),
    // syncing CWD, env changes, aliases, and newly defined functions back into Ark via a temp delta file.
    if (shellKind == "pwsh" || shellKind == "powershell") {
        std::string psExe = arkpwsh::findPwshExecutable();
        if (psExe.empty()) {
            std::cerr << "ark-bridge: neither 'pwsh' nor 'powershell' is installed on $PATH\n";
            return 127;
        }
        std::string tmpPath = platform::tempDir() + "/ark_psbr_XXXXXX";
        int tfd = mkstemp(tmpPath.data());
        if (tfd < 0) return 1;
        close(tfd);
        std::string psScript = R"PS(
$ProgressPreference = 'SilentlyContinue'
function __ark_br_esc([string]$s) {
  if ($null -eq $s) { return '' }
  return $s.Replace('\', '\\').Replace("`t", '\t').Replace("`r", '\r').Replace("`n", '\n')
}
$__e0 = @{}; Get-ChildItem Env: | ForEach-Object { $__e0[$_.Name] = $_.Value }
$__f0 = @{}; Get-ChildItem Function: | ForEach-Object { $__f0[$_.Name] = $true }
$__a0 = @{}; Get-Alias | ForEach-Object { $__a0[$_.Name] = $_.Definition }
$__v0 = @{}; Get-Variable -Scope Global | ForEach-Object {
  if ($_.Value -is [string] -or $_.Value -is [int] -or $_.Value -is [long] -or $_.Value -is [double] -or $_.Value -is [bool]) {
    $__v0[$_.Name] = [string]$_.Value
  }
}
$__rc = 0
try {
  $global:LASTEXITCODE = 0
  Invoke-Expression $env:ARK_BRIDGE_SNIPPET
  if ($null -ne $global:LASTEXITCODE -and $global:LASTEXITCODE -ne 0) { $__rc = [int]$global:LASTEXITCODE }
} catch {
  [Console]::Error.WriteLine($_.ToString())
  $__rc = 1
}
$__out = New-Object System.Collections.Generic.List[string]
$__out.Add("CWD`t" + (__ark_br_esc (Get-Location).Path))
$__e1 = @{}; Get-ChildItem Env: | ForEach-Object { $__e1[$_.Name] = $_.Value }
foreach ($k in $__e1.Keys) {
  if ($k -eq 'ARK_BRIDGE_DELTA' -or $k -eq 'ARK_BRIDGE_SNIPPET') { continue }
  if (-not $__e0.ContainsKey($k) -or $__e0[$k] -ne $__e1[$k]) {
    $__out.Add("ENV_SET`t$k`t" + (__ark_br_esc $__e1[$k]))
  }
}
foreach ($k in $__e0.Keys) {
  if ($k -eq 'ARK_BRIDGE_DELTA' -or $k -eq 'ARK_BRIDGE_SNIPPET') { continue }
  if (-not $__e1.ContainsKey($k)) { $__out.Add("ENV_UNSET`t$k") }
}
Get-Variable -Scope Global | ForEach-Object {
  $vn = $_.Name
  if ($vn -match '^[A-Za-z_][A-Za-z0-9_]*$' -and -not $vn.StartsWith('__') -and $vn -ne 'LASTEXITCODE' -and $vn -ne 'PWD' -and $vn -ne 'HOME' -and $vn -ne 'PID') {
    if ($_.Value -is [string] -or $_.Value -is [int] -or $_.Value -is [long] -or $_.Value -is [double] -or $_.Value -is [bool]) {
      $sv = [string]$_.Value
      if ($sv.Length -le 8192 -and (-not $__v0.ContainsKey($vn) -or $__v0[$vn] -ne $sv)) {
        $__out.Add("VAR_SET`t$vn`t" + (__ark_br_esc $sv))
      }
    }
  }
}
Get-ChildItem Function: | ForEach-Object {
  if (-not $__f0.ContainsKey($_.Name) -and -not $_.Name.StartsWith('__ark_br_')) {
    $__out.Add("FUNC`t" + $_.Name)
  }
}
Get-Alias | ForEach-Object {
  if (-not $__a0.ContainsKey($_.Name)) {
    $__out.Add("ALIAS`t" + $_.Name + "`t" + (__ark_br_esc $_.Definition))
  }
}
[System.IO.File]::WriteAllLines($env:ARK_BRIDGE_DELTA, $__out)
exit $__rc
)PS";
        std::string fullSnip = snippet;
        if (!extraArgs.empty()) {
            for (const auto& a : extraArgs) {
                fullSnip += " '";
                for (char c : a) fullSnip += (c == '\'') ? "''" : std::string(1, c);
                fullSnip += "'";
            }
        }
        ::setenv("ARK_BRIDGE_DELTA", tmpPath.c_str(), 1);
        ::setenv("ARK_BRIDGE_SNIPPET", fullSnip.c_str(), 1);
        std::cout.flush();
        std::cerr.flush();
        int rc = 1;
        int err = platform::spawnWait({psExe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", psScript}, {}, rc);
        ::unsetenv("ARK_BRIDGE_DELTA");
        ::unsetenv("ARK_BRIDGE_SNIPPET");
        if (isatty(STDOUT_FILENO)) platform::restoreTerminal();
        std::string delta;
        {
            std::ifstream in(tmpPath, std::ios::binary);
            if (in.is_open()) delta.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }
        ::unlink(tmpPath.c_str());
        if (err != 0) return 127;
        if (rc == 130) return 130;
        applyBridgeDelta(delta, "pwsh",
                         sourceFileForProxies.empty() ? ("inline:" + snippet) : sourceFileForProxies,
                         state);
        return rc;
    }

    int deltaPipe[2];
    if (pipe(deltaPipe) != 0) return 1;
    fcntl(deltaPipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(deltaPipe[1], F_SETFD, FD_CLOEXEC);

    // Build a probe wrapper for bash, zsh, or fish that:
    //  1. Snapshots initial env/aliases/functions into temp state
    //  2. Runs the requested snippet (with stdout=fd1, stderr=fd2 untouched!)
    //  3. Writes exact env/cwd/alias/function diffs to fd 3
    std::string script;
    std::string shellBin = shellKind;
    std::vector<std::string> shellArgs;

    if (shellKind == "bash") {
        // Bash bridge probe using python3? No -- pure POSIX/bash built-ins + env -0, ZERO extra deps!
        script = R"SH(
__ark_br_esc() {
  local s="$1"
  s="${s//\\/\\\\}"
  s="${s//$'\t'/\\t}"
  s="${s//$'\r'/\\r}"
  s="${s//$'\n'/\\n}"
  printf '%s' "$s"
}
declare -A __ark_br_env0 __ark_br_fn0 __ark_br_al0
while IFS= read -r -d '' __kv; do
  __ark_br_env0["${__kv%%=*}"]="${__kv#*=}"
done < <(env -0)
while IFS= read -r __fn; do
  __ark_br_fn0["$__fn"]=1
done < <(declare -F | awk '{print $3}')
while IFS= read -r __al; do
  __ark_br_al0["$__al"]=1
done < <(alias -p | sed -n 's/^alias \([^=]*\)=.*/\1/p')
__ark_br_snippet="$1"
shift
eval "$__ark_br_snippet"
__ark_br_rc=$?
printf 'CWD\t%s\n' "$(__ark_br_esc "$PWD")" >&3
declare -A __ark_br_env1
while IFS= read -r -d '' __kv; do
  __k="${__kv%%=*}"
  __v="${__kv#*=}"
  __ark_br_env1["$__k"]="$__v"
  if [[ -z "${__ark_br_env0[$__k]+x}" || "${__ark_br_env0[$__k]}" != "$__v" ]]; then
    printf 'ENV_SET\t%s\t%s\n' "$__k" "$(__ark_br_esc "$__v")" >&3
  fi
done < <(env -0)
for __k in "${!__ark_br_env0[@]}"; do
  if [[ -z "${__ark_br_env1[$__k]+x}" ]]; then
    printf 'ENV_UNSET\t%s\n' "$__k" >&3
  fi
done
while IFS= read -r __fn; do
  if [[ -z "${__ark_br_fn0[$__fn]+x}" ]]; then
    printf 'FUNC\t%s\n' "$__fn" >&3
  fi
done < <(declare -F | awk '{print $3}')
while IFS= read -r __line; do
  __name="${__line#alias }"
  __name="${__name%%=*}"
  __val="${__line#*=}"
  __val="${__val#\'}"
  __val="${__val%\'}"
  if [[ -z "${__ark_br_al0[$__name]+x}" ]]; then
    printf 'ALIAS\t%s\t%s\n' "$__name" "$(__ark_br_esc "$__val")" >&3
  fi
done < <(alias -p)
exit $__ark_br_rc
)SH";
        // Prefer Homebrew bash 5+ if present (macOS /bin/bash is 3.2 without `declare -A`)!
        if (access("/opt/homebrew/bin/bash", X_OK) == 0) shellBin = "/opt/homebrew/bin/bash";
        else if (access("/usr/local/bin/bash", X_OK) == 0) shellBin = "/usr/local/bin/bash";
        else {
            // Fallback pure-bash 3.2 compatible probe (no associative arrays needed!)
            script = R"SH(
__ark_br_t0=$(mktemp /tmp/ark_br0_XXXXXX)
__ark_br_f0=$(mktemp /tmp/ark_brf0_XXXXXX)
__ark_br_a0=$(mktemp /tmp/ark_bra0_XXXXXX)
env | sort > "$__ark_br_t0"
declare -F | awk '{print $3}' | sort > "$__ark_br_f0"
alias -p | sort > "$__ark_br_a0"
__ark_br_snippet="$1"
shift
eval "$__ark_br_snippet"
__ark_br_rc=$?
printf 'CWD\t%s\n' "$PWD" >&3
env | sort | comm -13 "$__ark_br_t0" - | while IFS='=' read -r __k __v; do
  [ -n "$__k" ] && printf 'ENV_SET\t%s\t%s\n' "$__k" "$__v" >&3
done
declare -F | awk '{print $3}' | sort | comm -13 "$__ark_br_f0" - | while IFS= read -r __fn; do
  [ -n "$__fn" ] && printf 'FUNC\t%s\n' "$__fn" >&3
done
alias -p | sort | comm -13 "$__ark_br_a0" - | while IFS= read -r __line; do
  __n="${__line#alias }"; __n="${__n%%=*}"; __v="${__line#*=}"; __v="${__v#\'}"; __v="${__v%\'}"
  [ -n "$__n" ] && printf 'ALIAS\t%s\t%s\n' "$__n" "$__v" >&3
done
rm -f "$__ark_br_t0" "$__ark_br_f0" "$__ark_br_a0"
exit $__ark_br_rc
)SH";
        }
        shellArgs = {shellBin, "--noprofile", "--norc", "-c", script, "ark-bridge", snippet};
        for (const auto& a : extraArgs) shellArgs.push_back(a);
    } else if (shellKind == "zsh") {
        script = R"ZSH(
__ark_br_esc() {
  local s="$1"
  s="${s//\\/\\\\}"
  s="${s//$'\t'/\\t}"
  s="${s//$'\r'/\\r}"
  s="${s//$'\n'/\\n}"
  print -rn -- "$s"
}
typeset -A __ark_br_env0 __ark_br_fn0 __ark_br_al0
for __k in ${(k)parameters[(R)*export*]}; do __ark_br_env0[$__k]="${(P)__k}"; done
for __fn in ${(k)functions}; do __ark_br_fn0[$__fn]=1; done
for __al in ${(k)aliases}; do __ark_br_al0[$__al]=1; done
__ark_br_snippet="$1"
shift
eval "$__ark_br_snippet"
__ark_br_rc=$?
print -r -- "CWD	$(__ark_br_esc "$PWD")" >&3
typeset -A __ark_br_env1
for __k in ${(k)parameters[(R)*export*]}; do
  __v="${(P)__k}"
  __ark_br_env1[$__k]="$__v"
  if [[ -z "${__ark_br_env0[$__k]+x}" || "${__ark_br_env0[$__k]}" != "$__v" ]]; then
    print -r -- "ENV_SET	${__k}	$(__ark_br_esc "$__v")" >&3
  fi
done
for __k in ${(k)__ark_br_env0}; do
  [[ -z "${__ark_br_env1[$__k]+x}" ]] && print -r -- "ENV_UNSET	${__k}" >&3
done
for __fn in ${(k)functions}; do
  [[ -z "${__ark_br_fn0[$__fn]+x}" ]] && print -r -- "FUNC	${__fn}" >&3
done
for __al in ${(k)aliases}; do
  [[ -z "${__ark_br_al0[$__al]+x}" ]] && print -r -- "ALIAS	${__al}	$(__ark_br_esc "${aliases[$__al]}")" >&3
done
exit $__ark_br_rc
)ZSH";
        shellArgs = {"zsh", "--no-rcs", "-c", script, "ark-bridge", snippet};
        for (const auto& a : extraArgs) shellArgs.push_back(a);
    } else if (shellKind == "fish") {
        script = R"FISH(
set -l __ark_env0 (set -nx)
set -l __ark_fn0 (functions -n)
set -l __ark_snip $argv[1]
set -e argv[1]
eval $__ark_snip
set -l __ark_rc $status
printf 'CWD\t%s\n' "$PWD" >&3
for k in (set -nx)
  set -l v (string join ':' $$k)
  set -l esc (string replace -a '\\' '\\\\' -- $v | string replace -a \t '\\t' | string replace -a \n '\\n')
  printf 'ENV_SET\t%s\t%s\n' "$k" "$esc" >&3
end
for fn in (functions -n)
  if not contains -- $fn $__ark_fn0
    printf 'FUNC\t%s\n' "$fn" >&3
  end
end
exit $__ark_rc
)FISH";
        shellArgs = {"fish", "--no-config", "-c", script, "--", snippet};
        for (const auto& a : extraArgs) shellArgs.push_back(a);
    } else {
        close(deltaPipe[0]); close(deltaPipe[1]);
        std::cerr << "ark-bridge: unknown shell '" << shellKind << "' (expected bash, zsh, or fish)\n";
        return 2;
    }

    std::cout.flush();
    std::cerr.flush();
#ifdef _WIN32
    close(deltaPipe[0]); close(deltaPipe[1]);
    std::string tmpPath = platform::tempDir() + "/ark_bridge_XXXXXX";
    int tfd = mkstemp(tmpPath.data());
    if (tfd < 0) return 1;
    close(tfd);
    ::setenv("ARK_BRIDGE_DELTA", tmpPath.c_str(), 1);
    if (shellKind == "bash" || shellKind == "zsh") {
        shellArgs[3] = "exec 3>\"$ARK_BRIDGE_DELTA\"\n" + shellArgs[3];
    } else if (shellKind == "fish") {
        // Redirect fish >&3 writes to the delta file path.
        std::string& fscript = shellArgs[3];
        size_t pos = 0;
        while ((pos = fscript.find(">&3", pos)) != std::string::npos) {
            fscript.replace(pos, 3, ">> \"$ARK_BRIDGE_DELTA\"");
            pos += 22;
        }
    }
    int rc = 1;
    int err = platform::spawnWait(shellArgs, {}, rc);
    ::unsetenv("ARK_BRIDGE_DELTA");
    std::string delta;
    {
        std::ifstream in(tmpPath, std::ios::binary);
        if (in.is_open()) delta.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    ::unlink(tmpPath.c_str());
    if (err != 0) {
        std::cerr << "ark-bridge: '" << shellKind << "' is not installed on $PATH\n";
        return 127;
    }
    applyBridgeDelta(delta, shellKind, sourceFileForProxies, state);
    return rc;
#else
    BlockSigchld sigchldGuard;
    pid_t pid = fork();
    if (pid < 0) { close(deltaPipe[0]); close(deltaPipe[1]); return 1; }
    if (pid == 0) {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        close(deltaPipe[0]);
        if (deltaPipe[1] != 3) { dup2(deltaPipe[1], 3); close(deltaPipe[1]); }
        else fcntl(3, F_SETFD, 0); // keep fd 3 open across exec when pipe landed on fd 3
        std::vector<char*> cargv;
        for (auto& a : shellArgs) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    close(deltaPipe[1]);
    std::string delta;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(deltaPipe[0], buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        delta.append(buf, (size_t)n);
    }
    close(deltaPipe[0]);
    int st = 0;
    waitpidRetry(pid, &st, 0);
    int rc = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
    if (rc == 127 && delta.empty()) {
        std::cerr << "ark-bridge: '" << shellKind << "' is not installed on $PATH\n";
        return 127;
    }
    applyBridgeDelta(delta, shellKind, sourceFileForProxies, state);
    return rc;
#endif
}

int loadPlugin(const std::string& path, const std::string& reqMode, ShellState& state,
               const std::string& displayName) {
    if (!arkcompat::pluginsEnabled()) return 0;
    std::string fullPath = expandHome(path);
    if (!isFile(fullPath) && !isDir(fullPath)) {
        std::cerr << "ark-plugin: path not found: " << fullPath << "\n";
        return 1;
    }
    std::string name = displayName.empty() ? baseNameOf(fullPath) : displayName;
    std::string mode = (reqMode.empty() || reqMode == "auto") ? detectPluginMode(fullPath) : reqMode;

    // Respect per-shell compat toggles!
    if ((mode == "bash" || mode == "bash-bridge") && !arkcompat::bashEnabled()) {
        recordLoaded({name, fullPath, "bash", mode, false, "", ""});
        return 0;
    }
    if ((mode == "zsh" || mode == "zsh-bridge") && !arkcompat::zshEnabled()) {
        recordLoaded({name, fullPath, "zsh", mode, false, "", ""});
        return 0;
    }
    if ((mode == "fish" || mode == "fish-bridge") && !arkcompat::fishEnabled()) {
        recordLoaded({name, fullPath, "fish", mode, false, "", ""});
        return 0;
    }
    if ((mode == "pwsh" || mode == "pwsh-bridge" || mode == "powershell") && !arkcompat::pwshEnabled()) {
        recordLoaded({name, fullPath, "pwsh", mode, false, "", ""});
        return 0;
    }
    if (mode == "source-build") {
        bool singleSrc = isFile(fullPath);
        auto res = arkplugindev::buildPluginProject(fullPath, state, /*debugMode=*/false, /*useCache=*/singleSrc);
        if (!res.ok) return 1;
        std::string loadName = displayName.empty() ? res.name : displayName;
        arkplugindev::rememberPluginSource(loadName, res.sourcePath, "", res.kind, /*persist=*/false);
        if (res.kind == "native-lib") return loadNativeLibPlugin(res.artifactPath, loadName, state);
        return loadRpcPlugin(res.artifactPath, loadName, state);
    }
    if (mode == "rpc") {
        std::string bin = fullPath;
        if (isDir(fullPath)) {
            bin = isExec(fullPath + "/ark-plugin.exe") ? (fullPath + "/ark-plugin.exe") : (fullPath + "/ark-plugin");
        }
        return loadRpcPlugin(bin, name, state);
    }
    if (mode == "native-lib" || mode == "abi" || mode == "cpp" || mode == "c") {
        std::string lib = fullPath;
        if (isDir(fullPath)) {
            if (isFile(fullPath + "/ark-plugin.dylib")) lib = fullPath + "/ark-plugin.dylib";
            else if (isFile(fullPath + "/ark-plugin.so")) lib = fullPath + "/ark-plugin.so";
            else if (isFile(fullPath + "/ark-plugin.dll")) lib = fullPath + "/ark-plugin.dll";
        }
        return loadNativeLibPlugin(lib, name, state);
    }

    // Deprecated `*-bridge` modes for Bash/Zsh/Fish now route straight to Ark's
    // native plugin loaders (only PowerShell external `.ps1`/`.psm1` uses pwsh fallback).
    if (mode == "bash-bridge") mode = "bash";
    else if (mode == "zsh-bridge") mode = "zsh";
    else if (mode == "fish-bridge") mode = "fish";

    if (mode == "pwsh" || mode == "pwsh-bridge" || mode == "powershell") {
        std::string sh = "pwsh";
        std::string entry = fullPath;
        if (isDir(fullPath)) {
            auto files = listFilesWithExt(fullPath, ".ps1");
            if (files.empty()) files = listFilesWithExt(fullPath, ".psm1");
            if (!files.empty()) entry = files[0];
        }
        std::string q = "'";
        for (char c : entry) q += (c == '\'') ? "''" : std::string(1, c);
        q += "'";
        std::string srcCmd = endsWith(entry, ".psm1") ? ("Import-Module " + q) : (". " + q);
        int rc = runForeignBridge(sh, srcCmd, entry, {}, state);
        recordLoaded({name, entry, sh, "native+pwsh", rc == 0, "", ""});
        return rc;
    }

    // Native Fish plugin (single .fish file OR Fisher-style directory with conf.d/, functions/, completions/)
    if (mode == "fish") {
        int rc = 0;
        if (isFile(fullPath)) {
            rc = arkfish::execFishSource(readFileStr(fullPath), fullPath, state);
        } else if (isDir(fullPath)) {
            for (const auto& f : listFilesWithExt(fullPath + "/functions", ".fish"))
                arkfish::execFishSource(readFileStr(f), f, state);
            for (const auto& f : listFilesWithExt(fullPath + "/conf.d", ".fish"))
                rc = arkfish::execFishSource(readFileStr(f), f, state);
            for (const auto& f : listFilesWithExt(fullPath + "/completions", ".fish"))
                arkcomplete::loadFishCompletionFile(f);
            for (const auto& f : listFilesWithExt(fullPath, ".fish"))
                rc = arkfish::execFishSource(readFileStr(f), f, state);
        }
        recordLoaded({name, fullPath, "fish", "native", rc == 0, "", ""});
        return rc;
    }

    // Native Ark / Bash / Zsh plugin (with Zsh 1-based index mode scoped cleanly for .zsh plugins!)
    std::vector<std::string> entryFiles;
    if (isFile(fullPath)) {
        entryFiles.push_back(fullPath);
    } else if (isDir(fullPath)) {
        if (isFile(fullPath + "/init.ark")) entryFiles.push_back(fullPath + "/init.ark");
        else if (isFile(fullPath + "/plugin.ark")) entryFiles.push_back(fullPath + "/plugin.ark");
        else {
            auto arkF = listFilesWithExt(fullPath, ".ark");
            auto zshP = listFilesWithExt(fullPath, ".plugin.zsh");
            auto zshF = listFilesWithExt(fullPath, ".zsh");
            auto bashP = listFilesWithExt(fullPath, ".plugin.bash");
            auto shF = listFilesWithExt(fullPath, ".sh");
            if (!arkF.empty()) entryFiles = arkF;
            else if (!zshP.empty()) entryFiles = zshP;
            else if (!bashP.empty()) entryFiles = bashP;
            else if (!zshF.empty()) entryFiles = zshF;
            else if (!shF.empty()) entryFiles = shF;
        }
        // Also auto-load bundled completions if present!
        if (isDir(fullPath + "/completions")) {
            for (const auto& f : listFilesWithExt(fullPath + "/completions", ".fish"))
                arkcomplete::loadFishCompletionFile(f);
        }
        // Add directory to fpath for zsh autoloading
        if (mode == "zsh") state.fpath.push_back(fullPath);
    }

    int rc = 0;
    for (const auto& f : entryFiles) {
        std::string src = readFileStr(f);
        std::string prevScript = state.scriptName;
        bool prevZshIdx = state.zshIndexMode;
        state.scriptName = f;
        if (mode == "zsh") state.zshIndexMode = true;
        rc = execSourceInState(src, state, /*retainAst=*/true);
        state.zshIndexMode = prevZshIdx;
        state.scriptName = prevScript;
    }
    recordLoaded({name, fullPath, mode, "native", rc == 0, "", ""});
    return rc;
}

void loadStartup(ShellState& state) {
    if (!arkcompat::pluginsEnabled()) return;
    std::string root = configRoot();

    // 1. Auto-source ~/.config/ark/conf.d/*.{ark,sh,bash,zsh,fish}
    std::string confDir = root + "/conf.d";
    if (isDir(confDir)) {
        for (const auto& f : listFilesWithExt(confDir, "")) {
            if (endsWith(f, ".ark")) loadPlugin(f, "ark", state);
            else if (endsWith(f, ".bash") || endsWith(f, ".sh")) loadPlugin(f, "bash", state);
            else if (endsWith(f, ".zsh")) loadPlugin(f, "zsh", state);
            else if (endsWith(f, ".fish")) loadPlugin(f, "fish", state);
        }
    }

    // 2. Auto-load enabled entries in ~/.config/ark/plugins.list
    // Format per line: name|path|mode|enabled(0/1)
    std::string manifest = root + "/plugins.list";
    if (isFile(manifest)) {
        std::ifstream f(manifest);
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> cols;
            size_t p = 0;
            while (p <= line.size()) {
                size_t bar = line.find('|', p);
                cols.push_back(bar == std::string::npos ? line.substr(p) : line.substr(p, bar - p));
                if (bar == std::string::npos) break;
                p = bar + 1;
            }
            if (cols.size() >= 4 && cols[3] == "1") {
                loadPlugin(cols[1], cols[2], state, cols[0]);
            }
        }
    }

    // 3. Auto-load executable JSON-RPC plugins in ~/.config/ark/rpc-plugins/
    std::string rpcDir = root + "/rpc-plugins";
    if (arkcompat::rpcPluginsEnabled() && isDir(rpcDir)) {
        for (const auto& f : listFilesWithExt(rpcDir, "")) {
            if (isExec(f) && !isNativeSharedLib(f)) loadRpcPlugin(f, baseNameOf(f), state);
        }
    }

    // 4. Auto-load native shared-library plugins (.dylib/.so/.dll) in ~/.config/ark/native-plugins/
    std::string nativeDir = root + "/native-plugins";
    if (isDir(nativeDir)) {
        for (const auto& f : listFilesWithExt(nativeDir, "")) {
            if (isNativeSharedLib(f)) loadNativeLibPlugin(f, baseNameOf(f), state);
        }
    }
}

std::vector<arkcomplete::CompletionItem> queryPluginCompletions(
    const std::string& cmd,
    const std::vector<std::string>& words,
    size_t wordIdx,
    const std::string& curWord,
    ShellState& state,
    bool& suppressFiles) {
    std::vector<arkcomplete::CompletionItem> out;
    if (cmd.empty()) return out;

    // 1. Native in-process C/C++/Rust library completers (nanosecond dispatch)
    if (!g_nativePlugins.empty()) {
        NativePluginSigchldGuard sigGuard;
        ArkContext ctx;
        ctx.state = &state;
        std::vector<const char*> cwords;
        cwords.reserve(words.size());
        for (const auto& w : words) cwords.push_back(w.c_str());
        for (auto& kv : g_nativePlugins) {
            for (auto& c : kv.second.completers) {
                if (c.cmd != cmd && c.cmd != "*") continue;
                ArkCompletionList clist;
                int sup = 0;
                c.fn(&ctx, cmd.c_str(), (int)cwords.size(), cwords.data(),
                     (int)wordIdx, curWord.c_str(), &clist, &sup, c.userdata);
                if (sup) suppressFiles = true;
                for (auto& item : clist.items) {
                    if (curWord.empty() || item.text.rfind(curWord, 0) == 0)
                        out.push_back(std::move(item));
                }
            }
        }
    }

    // 2. Out-of-process JSON-RPC plugin completers
    for (auto& kv : g_rpcPlugins) {
        auto& plug = kv.second;
        bool matches = false;
        for (const auto& target : plug.completions) {
            if (target == cmd || target == "*") { matches = true; break; }
        }
        if (!matches) continue;
        Value params = Value::record();
        params.set("command", Value::str(cmd));
        std::vector<Value> wlist;
        for (const auto& w : words) wlist.push_back(Value::str(w));
        params.set("words", Value::makeList(std::move(wlist)));
        params.set("word_index", Value::integer((long long)wordIdx));
        params.set("current_word", Value::str(curWord));
        params.set("cwd", Value::str(state.cwd));
        Value res;
        if (!rpcCall(plug, "complete", params, res, std::min(plug.timeoutMs, 1500))) continue;
        if (const Value* sup = res.find("suppress_files"); sup && sup->truthy()) suppressFiles = true;
        if (const Value* items = res.find("items"); items && items->isList()) {
            for (const auto& it : items->list) {
                std::string text, desc;
                if (it.isRecord()) {
                    if (const Value* tv = it.find("text")) text = tv->asString();
                    if (const Value* dv = it.find("desc")) desc = dv->asString();
                } else {
                    text = it.asString();
                }
                if (!text.empty() && (curWord.empty() || text.rfind(curWord, 0) == 0))
                    out.push_back(arkcomplete::CompletionItem{std::move(text), std::move(desc)});
            }
        }
    }
    return out;
}

int b_ark_bridge(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 3) {
        std::cerr << "usage: ark-bridge <bash|zsh|fish> <command...>\n";
        return 2;
    }
    const std::string& shellKind = argv[1];
    // Internal proxy callback form: `ark-bridge <shell> --proxy <proxyKey> <fnName> [args...]`
    if (argv.size() >= 5 && argv[2] == "--proxy") {
        std::string key = argv[3];
        std::string fn = argv[4];
        if (!isValidFnIdent(fn)) {
            std::cerr << "ark-bridge: invalid proxy function name: " << fn << "\n";
            return 2;
        }
        auto it = g_bridgeSources.find(key);
        if (it == g_bridgeSources.end()) {
            std::cerr << "ark-bridge: missing proxy source for " << fn << "\n";
            return 1;
        }
        std::vector<std::string> callArgs(argv.begin() + 5, argv.end());
        std::string snippet = "source " + shellSingleQuote(it->second) + " >/dev/null 2>&1; " + fn + " \"$@\"";
        if (shellKind == "fish")
            snippet = "source " + fishSingleQuote(it->second) + " >/dev/null 2>&1; " + fn + " $argv";
        else if (shellKind == "pwsh" || shellKind == "powershell") {
            if (it->second.rfind("inline:", 0) == 0) {
                snippet = it->second.substr(7) + "; " + fn;
            } else {
                std::string q = "'";
                for (char c : it->second) q += (c == '\'') ? "''" : std::string(1, c);
                q += "'";
                snippet = (endsWith(it->second, ".psm1") ? "Import-Module " : ". ") + q + " | Out-Null; " + fn;
            }
        }
        return runForeignBridge(shellKind, snippet, "", callArgs, state);
    }

    // User form: `ark-bridge bash "source ~/.nvm/nvm.sh"` or `ark-bridge zsh source /path/to/plugin.zsh`
    std::string snippet = argv[2];
    for (size_t i = 3; i < argv.size(); i++) snippet += " " + argv[i];
    std::string proxyFile;
    auto stripOuterQuotes = [](std::string s) {
        if (s.size() >= 2 && ((s.front() == '\'' && s.back() == '\'') || (s.front() == '"' && s.back() == '"')))
            return s.substr(1, s.size() - 2);
        return s;
    };
    if (argv[2] == "source" && argv.size() >= 4) proxyFile = expandHome(stripOuterQuotes(argv[3]));
    else if (snippet.rfind("source ", 0) == 0) {
        std::string rest = snippet.substr(7);
        size_t sp = rest.find_first_of(" \t;");
        proxyFile = expandHome(stripOuterQuotes(sp == std::string::npos ? rest : rest.substr(0, sp)));
    }
    return runForeignBridge(shellKind, snippet, proxyFile, {}, state);
}

int b_ark_plugin(const std::vector<std::string>& argv, ShellState& state) {
    if (argv.size() < 2 || argv[1] == "list") {
        std::cout << arkcompat::summary() << "\n";
        if (g_loaded.empty()) {
            std::cout << "(no plugins loaded)\n";
            return 0;
        }
        for (const auto& p : g_loaded) {
            std::cout << (p.active ? "● " : "○ ") << p.name;
            if (!p.version.empty()) std::cout << " v" << p.version;
            std::cout << "  [" << p.kind << "/" << p.mode << "]  " << p.path;
            if (!p.description.empty()) std::cout << "  — " << p.description;
            std::cout << "\n";
        }
        return 0;
    }
    const std::string& sub = argv[1];
    if (sub == "compat" || sub == "status" || sub == "syntax") {
        std::cout << arkcompat::summary() << "\n";
        return 0;
    }
    if (sub == "info" && argv.size() >= 3) {
        const std::string& pname = argv[2];
        if (auto it = g_rpcPlugins.find(pname); it != g_rpcPlugins.end()) {
            const auto& p = it->second;
            std::cout << "name: " << p.name << "\nkind: rpc (JSON-RPC 2.0)\npath: " << p.execPath << "\n";
            if (!p.version.empty()) std::cout << "version: " << p.version << "\n";
            if (!p.description.empty()) std::cout << "description: " << p.description << "\n";
            std::cout << "pid: " << p.pid << "\ntimeout_ms: " << p.timeoutMs << "\n";
            std::cout << "commands:"; for (const auto& c : p.commands) std::cout << " " << c; std::cout << "\n";
            std::cout << "hooks:"; for (const auto& h : p.hooks) std::cout << " " << h; std::cout << "\n";
            std::cout << "completions:"; for (const auto& c : p.completions) std::cout << " " << c; std::cout << "\n";
            return 0;
        }
        if (auto it = g_nativePlugins.find(pname); it != g_nativePlugins.end()) {
            const auto& p = it->second;
            std::cout << "name: " << p.name << "\nkind: native-lib (C/C++ ABI v" << ARK_PLUGIN_ABI_VERSION
                      << ")\npath: " << p.libPath << "\n";
            if (!p.version.empty()) std::cout << "version: " << p.version << "\n";
            if (!p.description.empty()) std::cout << "description: " << p.description << "\n";
            std::cout << "commands:"; for (const auto& kv : p.commands) std::cout << " " << kv.first; std::cout << "\n";
            std::cout << "hooks:"; for (const auto& h : p.hooks) std::cout << " " << h.event; std::cout << "\n";
            std::cout << "completions:"; for (const auto& c : p.completers) std::cout << " " << c.cmd; std::cout << "\n";
            return 0;
        }
        for (const auto& lp : g_loaded) {
            if (lp.name == pname) {
                std::cout << "name: " << lp.name << "\nkind: " << lp.kind << "/" << lp.mode << "\npath: " << lp.path << "\n";
                return 0;
            }
        }
        if (arkregistry::showPluginCard(pname, /*forceRefresh=*/false)) return 0;
        std::cerr << "ark-plugin: not loaded and not found in registry: " << pname << "\n";
        return 1;
    }
    if (sub == "unload" && argv.size() >= 3) {
        const std::string& pname = argv[2];
        bool quiet = (argv.size() >= 4 && (argv[3] == "--quiet" || argv[3] == "-q"));
        bool removed = false;
        if (auto it = g_rpcPlugins.find(pname); it != g_rpcPlugins.end()) {
            cleanupRpcPlugin(it->second, &state);
            g_rpcPlugins.erase(it);
            removed = true;
        }
        if (auto it = g_nativePlugins.find(pname); it != g_nativePlugins.end()) {
            cleanupNativePlugin(it->second, &state);
            g_nativePlugins.erase(it);
            removed = true;
        }
        g_loaded.erase(std::remove_if(g_loaded.begin(), g_loaded.end(),
                                      [&](const LoadedPlugin& lp) { return lp.name == pname; }),
                       g_loaded.end());
        if (!removed) {
            if (!quiet)
                std::cerr << "ark-plugin: not loaded (or script plugin cannot be unloaded): " << pname << "\n";
            return 1;
        }
        return 0;
    }
    if (sub == "load" && argv.size() >= 3) {
        std::string path = argv[2], mode = "auto", name;
        for (size_t i = 3; i < argv.size(); i++) {
            if (argv[i].rfind("--mode=", 0) == 0) mode = argv[i].substr(7);
            else if (argv[i] == "--mode" && i + 1 < argv.size()) mode = argv[++i];
            else if (argv[i].rfind("--as=", 0) == 0) name = argv[i].substr(5);
            else if (argv[i] == "--as" && i + 1 < argv.size()) name = argv[++i];
        }
        return loadPlugin(path, mode, state, name);
    }
    if (sub == "bridge" && argv.size() >= 4) {
        std::vector<std::string> bargs{"ark-bridge"};
        bargs.insert(bargs.end(), argv.begin() + 2, argv.end());
        return b_ark_bridge(bargs, state);
    }
    if (sub == "rpc-call" && argv.size() >= 4) {
        std::vector<std::string> args(argv.begin() + 4, argv.end());
        return invokeRpcCommand(argv[2], "exec", argv[3], args, state);
    }
    if (sub == "rpc-hook" && argv.size() >= 4) {
        std::vector<std::string> args(argv.begin() + 4, argv.end());
        return invokeRpcCommand(argv[2], "hook", argv[3], args, state);
    }
    if (sub == "rpc-keybind" && argv.size() >= 5) {
        return invokeRpcCommand(argv[2], "keybind", argv[3], {argv[4]}, state);
    }
    if (sub == "native-call" && argv.size() >= 4) {
        std::vector<std::string> args(argv.begin() + 4, argv.end());
        return invokeNativeCommand(argv[2], argv[3], args, state);
    }
    if (sub == "native-hook" && argv.size() >= 5) {
        size_t idx = (size_t)std::strtoull(argv[3].c_str(), nullptr, 10);
        std::vector<std::string> args(argv.begin() + 5, argv.end());
        return invokeNativeHook(argv[2], idx, argv[4], args, state);
    }
    if (sub == "native-keybind" && argv.size() >= 4) {
        return invokeNativeKeybind(argv[2], argv[3], state);
    }
    if (sub == "sdk") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkplugindev::cmdSdk(rest);
    }
    if (sub == "new" || sub == "init") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkplugindev::cmdNew(rest, state);
    }
    if (sub == "build") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkplugindev::cmdBuild(rest, state);
    }
    if (sub == "rebuild") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkplugindev::cmdRebuild(rest, state);
    }
    if (sub == "search" || sub == "find") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdSearch(rest);
    }
    if (sub == "show") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdShow(rest);
    }
    if (sub == "uninstall" || sub == "remove" || sub == "rm") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdUninstall(rest, state);
    }
    if (sub == "update" || sub == "upgrade") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdUpdate(rest, state);
    }
    if (sub == "outdated") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdOutdated(rest);
    }
    if (sub == "registry" || sub == "registries") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdRegistry(rest);
    }
    if (sub == "publish" || sub == "validate") {
        std::vector<std::string> rest(argv.begin() + 2, argv.end());
        return arkregistry::cmdPublish(rest, state);
    }
    if (sub == "install" && argv.size() >= 3) {
        std::string src, mode = "auto", name, fromRegistry;
        bool force = false, fromSource = false;
        for (size_t i = 2; i < argv.size(); i++) {
            if (argv[i].rfind("--mode=", 0) == 0) mode = argv[i].substr(7);
            else if (argv[i] == "--mode" && i + 1 < argv.size()) mode = argv[++i];
            else if (argv[i].rfind("--as=", 0) == 0) name = argv[i].substr(5);
            else if (argv[i] == "--as" && i + 1 < argv.size()) name = argv[++i];
            else if (argv[i].rfind("--from=", 0) == 0) fromRegistry = argv[i].substr(7);
            else if ((argv[i] == "--from" || argv[i] == "--registry") && i + 1 < argv.size()) fromRegistry = argv[++i];
            else if (argv[i] == "--from-source" || argv[i] == "--source") fromSource = true;
            else if (argv[i] == "--force" || argv[i] == "-f") force = true;
            else if (src.empty() && argv[i].rfind("-", 0) != 0) src = argv[i];
        }
        if (src.empty()) {
            std::cerr << "usage: ark-plugin install <name|owner/repo|url|path> [--as <name>] [--mode <mode>] [--from <registry>] [--from-source] [--force]\n";
            return 2;
        }

        std::string local = expandHome(src);
        bool existsLocally = isFile(local) || isDir(local);
        bool looksLikeUrlOrRepo = (src.find("://") != std::string::npos || src.rfind("git@", 0) == 0 ||
                                   src.find('/') != std::string::npos || src.find('\\') != std::string::npos);

        // Bare plugin name (not a local path or URL/owner/repo) or explicit `--from <registry>`:
        // resolve & install from configured Ark plugin registries!
        if (!fromRegistry.empty() || (!existsLocally && !looksLikeUrlOrRepo)) {
            return arkregistry::installFromRegistry(src, name, mode, fromRegistry, force, state, fromSource);
        }

        if (name.empty()) {
            name = baseNameOf(src);
            if (endsWith(name, ".git")) name = name.substr(0, name.size() - 4);
        }
        if (!isSafePluginName(name)) {
            std::cerr << "ark-plugin: invalid plugin name '" << name << "'\n";
            return 2;
        }
        std::string plugDir = configRoot() + "/plugins";
        mkdirs(plugDir);
        std::string dest = plugDir + "/" + name;

        if (!force && (isFile(dest) || isDir(dest))) {
            std::cerr << "ark-plugin: '" << name << "' is already installed at " << dest << " (use --force to reinstall)\n";
            return 1;
        }
        if (force) {
            (void)b_ark_plugin({"ark-plugin", "unload", name, "--quiet"}, state);
            std::error_code rmEc;
            std::filesystem::remove_all(dest, rmEc);
        }

        if (existsLocally) {
            std::error_code cpEc;
            if (isFile(local)) {
                std::filesystem::copy_file(local, dest, std::filesystem::copy_options::overwrite_existing, cpEc);
            } else {
                std::filesystem::copy(local, dest,
                                      std::filesystem::copy_options::recursive |
                                          std::filesystem::copy_options::overwrite_existing,
                                      cpEc);
            }
            if (cpEc) {
                std::cerr << "ark-plugin: failed to copy '" << local << "' -> '" << dest << "': " << cpEc.message() << "\n";
                return 1;
            }
        } else {
            // Repo spec (`owner/repo`) or standard Git URL: clone via `git clone`.
            std::string cloneUrl = src;
            if (src.find("://") == std::string::npos && src.rfind("git@", 0) != 0) {
                size_t sl = src.find('/');
                if (sl != std::string::npos && sl > 0 && sl + 1 < src.size() &&
                    src.find('/', sl + 1) == std::string::npos &&
                    src.find("..") == std::string::npos && src[0] != '-') {
                    cloneUrl = "https://github.com/" + src + ".git";
                }
            }
            int rc = runProgramForBuiltin({"git", "clone", "--depth", "1", "--", cloneUrl, dest}, state, false);
            if (rc != 0) {
                std::cerr << "ark-plugin: install failed for '" << src << "'\n";
                return rc;
            }
        }
        // If the installed project is a Rust / C++ / C plugin, build it automatically
        // with Ark's embedded SDK and install the compiled artifact into native-plugins/ or rpc-plugins/.
        if (mode == "auto" && arkplugindev::isBuildablePluginPath(dest)) {
            auto built = arkplugindev::buildPluginProject(dest, state, /*debugMode=*/false, /*useCache=*/false);
            if (!built.ok) return 1;
            std::string installed = arkplugindev::installBuiltArtifact(built, name);
            if (installed.empty()) return 1;
            std::cout << "installed " << name << " [" << built.lang << "/" << built.kind << "] -> " << installed << "\n";
            return loadPlugin(installed, built.kind, state, name);
        }
        // Record in plugins.list (avoiding duplicate entries for the same name)
        std::string manifestPath = configRoot() + "/plugins.list";
        std::vector<std::string> lines;
        {
            std::ifstream in(manifestPath);
            std::string ln;
            while (std::getline(in, ln)) {
                size_t bar = ln.find('|');
                if (bar != std::string::npos && ln.substr(0, bar) == name) continue;
                lines.push_back(ln);
            }
        }
        lines.push_back(name + "|" + dest + "|" + mode + "|1");
        std::ofstream mf(manifestPath, std::ios::trunc);
        if (mf) for (const auto& ln : lines) mf << ln << "\n";
        return loadPlugin(dest, mode, state, name);
    }
    if (sub == "reload") {
        if (argv.size() >= 3) {
            const std::string& pname = argv[2];
            std::string srcPath, instPath, kind;
            if (arkplugindev::lookupPluginSource(pname, srcPath, instPath, kind)) {
                return arkplugindev::cmdRebuild({pname}, state);
            }
            if (auto it = g_nativePlugins.find(pname); it != g_nativePlugins.end()) {
                std::string p = it->second.libPath;
                return loadNativeLibPlugin(p, pname, state);
            }
            if (auto it = g_rpcPlugins.find(pname); it != g_rpcPlugins.end()) {
                std::string p = it->second.execPath;
                cleanupRpcPlugin(it->second, &state);
                g_rpcPlugins.erase(it);
                return loadRpcPlugin(p, pname, state);
            }
            std::cerr << "ark-plugin: cannot hot-reload unknown plugin '" << pname << "'\n";
            return 1;
        }
        shutdownAllRpcPlugins();
        g_loaded.clear();
        loadStartup(state);
        return 0;
    }
    std::cerr << "usage: ark-plugin <search|show|install|uninstall|update|outdated|registry|publish|list|status|info|new|build|rebuild|sdk|load|unload|bridge|reload> ...\n";
    return 2;
}

bool hasFailedPromptRenderer() {
    return (bool)g_failedPromptRenderer;
}

std::string renderFailedPrompt(int exitCode, int cols, long durationMs,
                               const std::string& command, const std::string& offerName,
                               const std::string& cwd, const std::string& clock) {
    if (!g_failedPromptRenderer) return "";
    try {
        return g_failedPromptRenderer(exitCode, cols, durationMs, command, offerName, cwd, clock);
    } catch (...) {
        return "";
    }
}

bool hasCompletionMenuRenderer() {
    return (bool)g_completionMenuRenderer;
}

std::string renderCompletionMenu(int cols, int rows, int maxLines,
                                 const std::vector<CompletionMenuEntry>& items,
                                 int selected, int scrollOffset,
                                 const std::string& filter, const std::string& word,
                                 bool isCommand, bool hasDescs, int gridCols,
                                 int& outLineCount) {
    if (!g_completionMenuRenderer) { outLineCount = 0; return ""; }
    try {
        return g_completionMenuRenderer(cols, rows, maxLines, items, selected, scrollOffset,
                                        filter, word, isCommand, hasDescs, gridCols, outLineCount);
    } catch (...) {
        outLineCount = 0;
        return "";
    }
}

} // namespace arkplugins
