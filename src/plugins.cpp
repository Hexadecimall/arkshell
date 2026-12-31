#include "plugins.h"
#include "compat.h"
#include "complete.h"
#include "completer.h"
#include "exec.h"
#include "expand.h"
#include "fish_compat.h"
#include "hooks.h"
#include "jobs.h"
#include "platform.h"
#include "pwsh_compat.h"
#include "value.h"
#include "version.h"
#include "win_compat.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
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

namespace arkplugins {
namespace {

struct LoadedPlugin {
    std::string name;
    std::string path;
    std::string kind;   // "ark" | "bash" | "zsh" | "fish" | "rpc"
    std::string mode;   // "native" | "bridge" | "rpc"
    bool active = true;
};

struct RpcPlugin {
    std::string name;
    std::string execPath;
    pid_t pid = -1;
    int toChild = -1;
    int fromChild = -1;
    int nextId = 1;
    std::vector<std::string> commands;
};

std::vector<LoadedPlugin> g_loaded;
std::unordered_map<std::string, std::string> g_bridgeSources; // proxyId -> source file / init snippet
std::unordered_map<std::string, RpcPlugin> g_rpcPlugins;
pid_t g_rpcOwnerPid = 0;

void shutdownAllRpcPlugins() {
    if (g_rpcOwnerPid != 0 && getpid() != g_rpcOwnerPid) return;
    BlockSigchld guard;
    for (auto& kv : g_rpcPlugins) {
        auto& p = kv.second;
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
    }
    g_rpcPlugins.clear();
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

bool rpcCall(RpcPlugin& plug, const std::string& method, const Value& params, Value& resultOut, int timeoutMs = 2000) {
    if (plug.pid <= 0 || plug.toChild < 0 || plug.fromChild < 0) return false;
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
        if (const Value* idVal = resp.find("id")) {
            if ((int)idVal->asNumber() != reqId) continue;
        }
        if (const Value* res = resp.find("result")) {
            resultOut = *res;
            return true;
        }
        return false;
    }
}

int loadRpcPlugin(const std::string& execPath, const std::string& name, ShellState& state) {
    if (!arkcompat::rpcPluginsEnabled()) {
        recordLoaded({name, execPath, "rpc", "rpc", false});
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
    params.set("cwd", Value::str(state.cwd));
    Value res;
    if (!rpcCall(plug, "init", params, res, 2500)) {
        BlockSigchld guard;
        close(plug.toChild); close(plug.fromChild);
        kill(pid, SIGKILL);
        int st = 0;
        waitpidRetry(pid, &st, 0);
        std::cerr << "ark-plugin: rpc handshake failed for " << execPath << "\n";
        return 1;
    }

    // Register declared commands as Ark proxy functions
    if (const Value* cmds = res.find("commands"); cmds && cmds->isList()) {
        for (const auto& c : cmds->list) {
            std::string cname = c.asString();
            if (!isValidFnIdent(cname)) continue;
            plug.commands.push_back(cname);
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
            if (ev == "ghost_provider") {
                arkedit::addGhostProvider("ark-plugin rpc-hook " + shellSingleQuote(name) + " ghost_provider");
            } else {
                arkhooks::add(ev, "ark-plugin rpc-hook " + shellSingleQuote(name) + " " + shellSingleQuote(ev));
            }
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
            if (!id.empty()) arkchrome::addPill(slot, id, text, color, false);
        }
    }

    g_rpcPlugins[name] = std::move(plug);
    recordLoaded({name, execPath, "rpc", "rpc", true});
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
    std::vector<Value> vargs;
    for (const auto& a : args) vargs.push_back(Value::str(a));
    params.set("argv", Value::makeList(std::move(vargs)));
    if (auto git = state.vars.find("ARK_GHOST_BUFFER"); git != state.vars.end())
        params.set("buffer", Value::str(git->second));

    Value res;
    if (!rpcCall(it->second, method, params, res, 3000)) return 1;
    if (const Value* out = res.find("stdout")) {
        std::string s = out->asString();
        if (!s.empty()) { std::cout << s; std::cout.flush(); }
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
    if (const Value* st = res.find("status")) return (int)st->asNumber();
    return 0;
}

std::string detectPluginMode(const std::string& path) {
    if (isFile(path)) {
        if (endsWith(path, ".ark")) return "ark";
        if (endsWith(path, ".fish")) return "fish";
        if (endsWith(path, ".zsh")) return "zsh";
        if (endsWith(path, ".ps1") || endsWith(path, ".psm1")) return "pwsh-bridge";
        if (endsWith(path, ".bash") || endsWith(path, ".sh")) return "bash";
        if (isExec(path)) return "rpc";
        return "ark";
    }
    if (isDir(path)) {
        if (isFile(path + "/init.ark") || isFile(path + "/plugin.ark")) return "ark";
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
        recordLoaded({name, fullPath, "bash", mode, false});
        return 0;
    }
    if ((mode == "zsh" || mode == "zsh-bridge") && !arkcompat::zshEnabled()) {
        recordLoaded({name, fullPath, "zsh", mode, false});
        return 0;
    }
    if ((mode == "fish" || mode == "fish-bridge") && !arkcompat::fishEnabled()) {
        recordLoaded({name, fullPath, "fish", mode, false});
        return 0;
    }
    if ((mode == "pwsh" || mode == "pwsh-bridge" || mode == "powershell") && !arkcompat::pwshEnabled()) {
        recordLoaded({name, fullPath, "pwsh", mode, false});
        return 0;
    }
    if (mode == "rpc") {
        std::string bin = fullPath;
        if (isDir(fullPath)) {
            bin = isExec(fullPath + "/ark-plugin.exe") ? (fullPath + "/ark-plugin.exe") : (fullPath + "/ark-plugin");
        }
        return loadRpcPlugin(bin, name, state);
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
        recordLoaded({name, entry, sh, "native+pwsh", rc == 0});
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
        recordLoaded({name, fullPath, "fish", "native", rc == 0});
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
            auto zshP = listFilesWithExt(fullPath, ".plugin.zsh");
            auto zshF = listFilesWithExt(fullPath, ".zsh");
            auto bashP = listFilesWithExt(fullPath, ".plugin.bash");
            auto shF = listFilesWithExt(fullPath, ".sh");
            if (!zshP.empty()) entryFiles = zshP;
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
    recordLoaded({name, fullPath, mode, "native", rc == 0});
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
            if (isExec(f)) loadRpcPlugin(f, baseNameOf(f), state);
        }
    }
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
            std::cout << (p.active ? "● " : "○ ") << p.name
                      << "  [" << p.kind << "/" << p.mode << "]  " << p.path << "\n";
        }
        return 0;
    }
    const std::string& sub = argv[1];
    if (sub == "compat" || sub == "status" || sub == "syntax") {
        std::cout << arkcompat::summary() << "\n";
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
    if (sub == "install" && argv.size() >= 3) {
        std::string src = argv[2], mode = "auto", name;
        for (size_t i = 3; i < argv.size(); i++) {
            if (argv[i].rfind("--mode=", 0) == 0) mode = argv[i].substr(7);
            else if (argv[i] == "--mode" && i + 1 < argv.size()) mode = argv[++i];
            else if (argv[i].rfind("--as=", 0) == 0) name = argv[i].substr(5);
            else if (argv[i] == "--as" && i + 1 < argv.size()) name = argv[++i];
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

        if (isFile(dest) || isDir(dest)) {
            std::cerr << "ark-plugin: '" << name << "' is already installed at " << dest << "\n";
            return 1;
        }

        std::string local = expandHome(src);
        if (isFile(local) || isDir(local)) {
            int rc = runProgramForBuiltin({"cp", "-R", "--", local, dest}, state, false);
            if (rc != 0) return rc;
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
        shutdownAllRpcPlugins();
        g_loaded.clear();
        loadStartup(state);
        return 0;
    }
    std::cerr << "usage: ark-plugin <list|compat|load|install|bridge|reload> ...\n";
    return 2;
}

} // namespace arkplugins
