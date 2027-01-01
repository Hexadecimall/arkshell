#pragma once
//
// ark_plugin.hpp -- Zero-dependency single-header C++20 SDK for out-of-process
// Ark Shell JSON-RPC 2.0 plugins (macOS, Linux including static musl, Windows).
//
// Crash-isolated, ABI-independent, supports commands, streaming stdout/stderr,
// structured Nu-style JSON tables, hooks, Tab completions, keybinds, syntax
// highlight rules, and chrome status-bar pills.
//

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ark::rpc {

namespace json {

struct Value {
    enum class Type { Null, Bool, Int, Float, Str, Array, Object };
    Type type = Type::Null;
    bool b = false;
    long long i = 0;
    double f = 0.0;
    std::string s;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    static Value null() { return {}; }
    static Value boolean(bool v) { Value x; x.type = Type::Bool; x.b = v; return x; }
    static Value integer(long long v) { Value x; x.type = Type::Int; x.i = v; return x; }
    static Value number(double v) { Value x; x.type = Type::Float; x.f = v; return x; }
    static Value str(std::string v) { Value x; x.type = Type::Str; x.s = std::move(v); return x; }
    static Value array(std::vector<Value> v = {}) { Value x; x.type = Type::Array; x.arr = std::move(v); return x; }
    static Value object() { Value x; x.type = Type::Object; return x; }

    void set(const std::string& k, Value v) {
        type = Type::Object;
        for (auto& kv : obj) { if (kv.first == k) { kv.second = std::move(v); return; } }
        obj.emplace_back(k, std::move(v));
    }

    const Value* get(const std::string& k) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }

    std::string asStr(const std::string& def = "") const { return type == Type::Str ? s : def; }
    long long asInt(long long def = 0) const {
        if (type == Type::Int) return i;
        if (type == Type::Float) return (long long)f;
        return def;
    }

    static void appendEscaped(const std::string& in, std::string& out) {
        out += '"';
        for (unsigned char c : in) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)c);
                        out += buf;
                    } else {
                        out += (char)c;
                    }
            }
        }
        out += '"';
    }

    void writeTo(std::string& out) const {
        switch (type) {
            case Type::Null:  out += "null"; break;
            case Type::Bool:  out += (b ? "true" : "false"); break;
            case Type::Int:   out += std::to_string(i); break;
            case Type::Float: out += std::to_string(f); break;
            case Type::Str:   appendEscaped(s, out); break;
            case Type::Array:
                out += '[';
                for (size_t k = 0; k < arr.size(); k++) {
                    if (k) out += ',';
                    arr[k].writeTo(out);
                }
                out += ']';
                break;
            case Type::Object:
                out += '{';
                for (size_t k = 0; k < obj.size(); k++) {
                    if (k) out += ',';
                    appendEscaped(obj[k].first, out);
                    out += ':';
                    obj[k].second.writeTo(out);
                }
                out += '}';
                break;
        }
    }

    std::string dump() const {
        std::string out;
        writeTo(out);
        return out;
    }
};

class Parser {
    const std::string& src_;
    size_t pos_ = 0;

    void skipWs() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\r' || src_[pos_] == '\n'))
            pos_++;
    }

    bool parseHex4(uint32_t& out) {
        if (pos_ + 4 > src_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; i++) {
            char c = src_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') out |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= (uint32_t)(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    static void appendUtf8(uint32_t cp, std::string& out) {
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
    }

    bool parseStr(std::string& out) {
        if (pos_ >= src_.size() || src_[pos_] != '"') return false;
        pos_++;
        out.clear();
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= src_.size()) return false;
                char e = src_[pos_++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parseHex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= src_.size() &&
                            src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t lo = 0;
                            if (parseHex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF)
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        appendUtf8(cp, out);
                        break;
                    }
                    default: return false;
                }
            } else {
                out += c;
            }
        }
        return false;
    }

    bool parseVal(Value& out) {
        skipWs();
        if (pos_ >= src_.size()) return false;
        char c = src_[pos_];
        if (c == 'n' && src_.compare(pos_, 4, "null") == 0) { pos_ += 4; out = Value::null(); return true; }
        if (c == 't' && src_.compare(pos_, 4, "true") == 0) { pos_ += 4; out = Value::boolean(true); return true; }
        if (c == 'f' && src_.compare(pos_, 5, "false") == 0) { pos_ += 5; out = Value::boolean(false); return true; }
        if (c == '"') { std::string s; if (!parseStr(s)) return false; out = Value::str(std::move(s)); return true; }
        if (c == '[') {
            pos_++;
            out = Value::array();
            skipWs();
            if (pos_ < src_.size() && src_[pos_] == ']') { pos_++; return true; }
            for (;;) {
                Value item;
                if (!parseVal(item)) return false;
                out.arr.push_back(std::move(item));
                skipWs();
                if (pos_ < src_.size() && src_[pos_] == ',') { pos_++; continue; }
                if (pos_ < src_.size() && src_[pos_] == ']') { pos_++; return true; }
                return false;
            }
        }
        if (c == '{') {
            pos_++;
            out = Value::object();
            skipWs();
            if (pos_ < src_.size() && src_[pos_] == '}') { pos_++; return true; }
            for (;;) {
                skipWs();
                std::string k;
                if (!parseStr(k)) return false;
                skipWs();
                if (pos_ >= src_.size() || src_[pos_] != ':') return false;
                pos_++;
                Value v;
                if (!parseVal(v)) return false;
                out.obj.emplace_back(std::move(k), std::move(v));
                skipWs();
                if (pos_ < src_.size() && src_[pos_] == ',') { pos_++; continue; }
                if (pos_ < src_.size() && src_[pos_] == '}') { pos_++; return true; }
                return false;
            }
        }
        if (c == '-' || std::isdigit((unsigned char)c)) {
            size_t st = pos_;
            bool isFloat = false;
            if (src_[pos_] == '-') pos_++;
            while (pos_ < src_.size() && std::isdigit((unsigned char)src_[pos_])) pos_++;
            if (pos_ < src_.size() && src_[pos_] == '.') {
                isFloat = true; pos_++;
                while (pos_ < src_.size() && std::isdigit((unsigned char)src_[pos_])) pos_++;
            }
            if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
                isFloat = true; pos_++;
                if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) pos_++;
                while (pos_ < src_.size() && std::isdigit((unsigned char)src_[pos_])) pos_++;
            }
            std::string num = src_.substr(st, pos_ - st);
            if (!isFloat) out = Value::integer(std::strtoll(num.c_str(), nullptr, 10));
            else out = Value::number(std::strtod(num.c_str(), nullptr));
            return true;
        }
        return false;
    }

public:
    explicit Parser(const std::string& s) : src_(s) {}
    bool parse(Value& out) {
        if (!parseVal(out)) return false;
        skipWs();
        return pos_ == src_.size();
    }
};

inline bool parse(const std::string& s, Value& out) { return Parser(s).parse(out); }

} // namespace json

struct Stream {
    static void notify(const std::string& method, const json::Value& params) {
        json::Value m = json::Value::object();
        m.set("jsonrpc", json::Value::str("2.0"));
        m.set("method", json::Value::str(method));
        m.set("params", params);
        std::cout << m.dump() << "\n" << std::flush;
    }
    static void stdoutText(const std::string& s) {
        json::Value p = json::Value::object();
        p.set("stdout", json::Value::str(s));
        notify("stream", p);
    }
    static void stderrText(const std::string& s) {
        json::Value p = json::Value::object();
        p.set("stderr", json::Value::str(s));
        notify("stream", p);
    }
    static void updateChromePill(const std::string& id, const std::string& text) {
        json::Value p = json::Value::object();
        p.set("id", json::Value::str(id));
        p.set("text", json::Value::str(text));
        notify("chrome", p);
    }
};

struct InitCtx {
    std::string arkVersion;
    std::string cwd;
    std::string configDir;
    std::string dataDir;
    int rows = 24;
    int cols = 80;
    bool interactive = false;
};

struct CommandCtx {
    std::string name;
    std::string cwd;
    std::vector<std::string> argv;
    std::string stdinText;
    std::string dataDir;
    int rows = 24;
    int cols = 80;
    int lastStatus = 0;
    long long lastDurationMs = 0;
    bool stdinIsTty = true;
    bool stdoutIsTty = true;
    Stream stream;
};

struct HookCtx {
    std::string event;
    std::string cwd;
    std::vector<std::string> argv;
    std::string buffer;
    size_t cursor = 0;
    Stream stream;
};

struct CompleteCtx {
    std::string command;
    std::vector<std::string> words;
    size_t wordIndex = 0;
    std::string currentWord;
    std::string cwd;
};

struct KeybindCtx {
    std::string action;
    std::string key;
    std::string buffer;
    size_t cursor = 0;
    std::string cwd;
};

struct Completion {
    std::string text;
    std::string desc;
};

struct CompleteResponse {
    std::vector<Completion> items;
    bool suppressFiles = false;

    json::Value toJson() const {
        json::Value o = json::Value::object();
        json::Value arr = json::Value::array();
        for (const auto& it : items) {
            json::Value x = json::Value::object();
            x.set("text", json::Value::str(it.text));
            if (!it.desc.empty()) x.set("desc", json::Value::str(it.desc));
            arr.arr.push_back(std::move(x));
        }
        o.set("items", std::move(arr));
        if (suppressFiles) o.set("suppress_files", json::Value::boolean(true));
        return o;
    }
};

class Response {
    json::Value o_ = json::Value::object();
    json::Value setEnv_ = json::Value::object();
    json::Value unsetEnv_ = json::Value::array();
    json::Value setUvar_ = json::Value::object();
    json::Value unsetUvar_ = json::Value::array();
    json::Value setAlias_ = json::Value::object();
    json::Value unsetAlias_ = json::Value::array();
    json::Value chrome_ = json::Value::object();
    std::string out_, err_;
    int status_ = 0;

public:
    static Response ok() { return {}; }
    static Response text(std::string s) { Response r; r.out_ = std::move(s); return r; }
    static Response error(int code, std::string msg) { Response r; r.status_ = code; r.err_ = std::move(msg); return r; }
    static Response table(json::Value v) { Response r; r.o_.set("table", std::move(v)); return r; }
    static Response suggestion(std::string s) { Response r; r.o_.set("suggestion", json::Value::str(std::move(s))); return r; }

    Response& stdoutText(const std::string& s) { out_ += s; return *this; }
    Response& stderrText(const std::string& s) { err_ += s; return *this; }
    Response& status(int c) { status_ = c; return *this; }
    Response& setEnv(const std::string& k, const std::string& v) { setEnv_.set(k, json::Value::str(v)); return *this; }
    Response& unsetEnv(const std::string& k) { unsetEnv_.arr.push_back(json::Value::str(k)); return *this; }
    Response& setUvar(const std::string& k, const std::string& v) { setUvar_.set(k, json::Value::str(v)); return *this; }
    Response& unsetUvar(const std::string& k) { unsetUvar_.arr.push_back(json::Value::str(k)); return *this; }
    Response& setAlias(const std::string& k, const std::string& v) { setAlias_.set(k, json::Value::str(v)); return *this; }
    Response& unsetAlias(const std::string& k) { unsetAlias_.arr.push_back(json::Value::str(k)); return *this; }
    Response& runInteractive(const std::vector<std::string>& argv) {
        json::Value arr = json::Value::array();
        for (const auto& a : argv) arr.arr.push_back(json::Value::str(a));
        o_.set("run_interactive", std::move(arr));
        return *this;
    }
    Response& chdir(const std::string& d) { o_.set("chdir", json::Value::str(d)); return *this; }
    Response& chrome(const std::string& id, const std::string& t) { chrome_.set(id, json::Value::str(t)); return *this; }
    Response& eval(const std::string& code) { o_.set("eval", json::Value::str(code)); return *this; }
    Response& setBuffer(const std::string& b) { o_.set("set_buffer", json::Value::str(b)); return *this; }
    Response& setCursor(size_t c) { o_.set("set_cursor", json::Value::integer((long long)c)); return *this; }
    Response& insertText(const std::string& t) { o_.set("insert_text", json::Value::str(t)); return *this; }
    Response& postDisplay(const std::string& t) { o_.set("post_display", json::Value::str(t)); return *this; }
    Response& acceptLine() { o_.set("accept_line", json::Value::boolean(true)); return *this; }
    Response& clearScreen() { o_.set("clear_screen", json::Value::boolean(true)); return *this; }
    Response& resetPrompt() { o_.set("reset_prompt", json::Value::boolean(true)); return *this; }

    json::Value toJson() const {
        json::Value r = o_;
        r.set("status", json::Value::integer(status_));
        if (!out_.empty()) r.set("stdout", json::Value::str(out_));
        if (!err_.empty()) r.set("stderr", json::Value::str(err_));
        if (!setEnv_.obj.empty()) r.set("set_env", setEnv_);
        if (!unsetEnv_.arr.empty()) r.set("unset_env", unsetEnv_);
        if (!setUvar_.obj.empty()) r.set("set_uvar", setUvar_);
        if (!unsetUvar_.arr.empty()) r.set("unset_uvar", unsetUvar_);
        if (!setAlias_.obj.empty()) r.set("set_alias", setAlias_);
        if (!unsetAlias_.arr.empty()) r.set("unset_alias", unsetAlias_);
        if (!chrome_.obj.empty()) r.set("chrome", chrome_);
        return r;
    }
};

class Plugin {
    struct Cmd { std::string name; int timeoutMs = 0; std::function<Response(const CommandCtx&)> fn; };
    struct Kb  { std::string key, action; std::function<Response(const KeybindCtx&)> fn; };
    struct Pill { std::string slot, id, text, color; };

    std::string name_, version_, desc_;
    int timeoutMs_ = 5000;
    std::vector<Cmd> cmds_;
    std::unordered_map<std::string, std::function<Response(const HookCtx&)>> hooks_;
    std::vector<std::string> hookOrder_;
    std::unordered_map<std::string, std::function<CompleteResponse(const CompleteCtx&)>> comps_;
    std::vector<std::string> compOrder_;
    std::vector<Kb> kbs_;
    std::vector<std::pair<std::string, std::string>> hl_;
    std::vector<Pill> pills_;
    std::function<void(const InitCtx&)> onInit_;

    static std::vector<std::string> strList(const json::Value* v) {
        std::vector<std::string> out;
        if (v && v->type == json::Value::Type::Array) {
            for (const auto& x : v->arr) out.push_back(x.asStr());
        }
        return out;
    }

    json::Value buildInit() const {
        json::Value r = json::Value::object();
        r.set("name", json::Value::str(name_));
        r.set("version", json::Value::str(version_));
        if (!desc_.empty()) r.set("description", json::Value::str(desc_));
        r.set("timeout_ms", json::Value::integer(timeoutMs_));

        json::Value cs = json::Value::array();
        for (const auto& c : cmds_) {
            if (c.timeoutMs > 0) {
                json::Value o = json::Value::object();
                o.set("name", json::Value::str(c.name));
                o.set("timeout_ms", json::Value::integer(c.timeoutMs));
                cs.arr.push_back(std::move(o));
            } else {
                cs.arr.push_back(json::Value::str(c.name));
            }
        }
        r.set("commands", std::move(cs));

        json::Value hs = json::Value::array();
        for (const auto& h : hookOrder_) hs.arr.push_back(json::Value::str(h));
        r.set("hooks", std::move(hs));

        json::Value cp = json::Value::array();
        for (const auto& c : compOrder_) cp.arr.push_back(json::Value::str(c));
        r.set("completions", std::move(cp));

        json::Value ks = json::Value::array();
        for (const auto& k : kbs_) {
            json::Value o = json::Value::object();
            o.set("key", json::Value::str(k.key));
            o.set("action", json::Value::str(k.action));
            ks.arr.push_back(std::move(o));
        }
        r.set("keybinds", std::move(ks));

        json::Value hls = json::Value::array();
        for (const auto& h : hl_) {
            json::Value o = json::Value::object();
            o.set("pattern", json::Value::str(h.first));
            o.set("color", json::Value::str(h.second));
            hls.arr.push_back(std::move(o));
        }
        r.set("highlight_rules", std::move(hls));

        json::Value ps = json::Value::array();
        for (const auto& p : pills_) {
            json::Value o = json::Value::object();
            o.set("slot", json::Value::str(p.slot));
            o.set("id", json::Value::str(p.id));
            o.set("text", json::Value::str(p.text));
            o.set("color", json::Value::str(p.color));
            ps.arr.push_back(std::move(o));
        }
        r.set("chrome_pills", std::move(ps));
        return r;
    }

public:
    Plugin(std::string name, std::string version) : name_(std::move(name)), version_(std::move(version)) {}

    Plugin& description(std::string d) { desc_ = std::move(d); return *this; }
    Plugin& timeoutMs(int ms) { timeoutMs_ = ms; return *this; }

    Plugin& command(std::string name, std::function<Response(const CommandCtx&)> fn, int timeoutMs = 0) {
        cmds_.push_back(Cmd{std::move(name), timeoutMs, std::move(fn)});
        return *this;
    }
    Plugin& hook(const std::string& event, std::function<Response(const HookCtx&)> fn) {
        if (!hooks_.count(event)) hookOrder_.push_back(event);
        hooks_[event] = std::move(fn);
        return *this;
    }
    Plugin& completer(const std::string& cmd, std::function<CompleteResponse(const CompleteCtx&)> fn) {
        if (!comps_.count(cmd)) compOrder_.push_back(cmd);
        comps_[cmd] = std::move(fn);
        return *this;
    }
    Plugin& keybind(std::string key, std::string action, std::function<Response(const KeybindCtx&)> fn) {
        kbs_.push_back(Kb{std::move(key), std::move(action), std::move(fn)});
        return *this;
    }
    Plugin& highlightRule(std::string pat, std::string col) {
        hl_.emplace_back(std::move(pat), std::move(col));
        return *this;
    }
    Plugin& chromePill(std::string slot, std::string id, std::string text, std::string color = "cyan") {
        pills_.push_back(Pill{std::move(slot), std::move(id), std::move(text), std::move(color)});
        return *this;
    }
    Plugin& onInit(std::function<void(const InitCtx&)> fn) {
        onInit_ = std::move(fn);
        return *this;
    }

    int run() {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            json::Value req;
            if (!json::parse(line, req)) continue;
            json::Value id = req.get("id") ? *req.get("id") : json::Value::null();
            std::string method = req.get("method") ? req.get("method")->asStr() : "";
            const json::Value* p = req.get("params");

            json::Value result = json::Value::object();
            if (method == "init") {
                if (onInit_) {
                    InitCtx ic;
                    if (p) {
                        if (auto* v = p->get("ark_version")) ic.arkVersion = v->asStr();
                        if (auto* v = p->get("cwd")) ic.cwd = v->asStr();
                        if (auto* v = p->get("config_dir")) ic.configDir = v->asStr();
                        if (auto* v = p->get("data_dir")) ic.dataDir = v->asStr();
                        if (auto* v = p->get("rows")) ic.rows = (int)v->asInt(24);
                        if (auto* v = p->get("cols")) ic.cols = (int)v->asInt(80);
                        if (auto* v = p->get("interactive")) ic.interactive = (v->type == json::Value::Type::Bool && v->b);
                    }
                    onInit_(ic);
                }
                result = buildInit();
            } else if (method == "exec") {
                CommandCtx ctx;
                if (p) {
                    if (auto* v = p->get("name")) ctx.name = v->asStr();
                    if (auto* v = p->get("cwd")) ctx.cwd = v->asStr();
                    if (auto* v = p->get("stdin")) ctx.stdinText = v->asStr();
                    if (auto* v = p->get("data_dir")) ctx.dataDir = v->asStr();
                    if (auto* v = p->get("rows")) ctx.rows = (int)v->asInt(24);
                    if (auto* v = p->get("cols")) ctx.cols = (int)v->asInt(80);
                    if (auto* v = p->get("last_status")) ctx.lastStatus = (int)v->asInt(0);
                    if (auto* v = p->get("last_duration_ms")) ctx.lastDurationMs = v->asInt(0);
                    if (auto* v = p->get("stdin_is_tty")) ctx.stdinIsTty = (v->type == json::Value::Type::Bool ? v->b : true);
                    if (auto* v = p->get("stdout_is_tty")) ctx.stdoutIsTty = (v->type == json::Value::Type::Bool ? v->b : true);
                    ctx.argv = strList(p->get("argv"));
                }
                bool found = false;
                for (auto& c : cmds_) {
                    if (c.name == ctx.name) { result = c.fn(ctx).toJson(); found = true; break; }
                }
                if (!found) result = Response::error(127, "unknown command: " + ctx.name + "\n").toJson();
            } else if (method == "hook") {
                HookCtx ctx;
                if (p) {
                    if (auto* v = p->get("name")) ctx.event = v->asStr();
                    if (auto* v = p->get("cwd")) ctx.cwd = v->asStr();
                    if (auto* v = p->get("buffer")) ctx.buffer = v->asStr();
                    if (auto* v = p->get("cursor")) ctx.cursor = (size_t)std::max(0LL, v->asInt());
                    ctx.argv = strList(p->get("argv"));
                }
                if (auto it = hooks_.find(ctx.event); it != hooks_.end())
                    result = it->second(ctx).toJson();
            } else if (method == "complete") {
                CompleteCtx ctx;
                if (p) {
                    if (auto* v = p->get("command")) ctx.command = v->asStr();
                    if (auto* v = p->get("current_word")) ctx.currentWord = v->asStr();
                    if (auto* v = p->get("cwd")) ctx.cwd = v->asStr();
                    if (auto* v = p->get("word_index")) ctx.wordIndex = (size_t)std::max(0LL, v->asInt());
                    ctx.words = strList(p->get("words"));
                }
                if (auto it = comps_.find(ctx.command); it != comps_.end())
                    result = it->second(ctx).toJson();
                else if (auto it2 = comps_.find("*"); it2 != comps_.end())
                    result = it2->second(ctx).toJson();
            } else if (method == "keybind") {
                KeybindCtx ctx;
                if (p) {
                    if (auto* v = p->get("action")) ctx.action = v->asStr();
                    else if (auto* v2 = p->get("name")) ctx.action = v2->asStr();
                    if (auto* v = p->get("key")) ctx.key = v->asStr();
                    if (auto* v = p->get("buffer")) ctx.buffer = v->asStr();
                    if (auto* v = p->get("cursor")) ctx.cursor = (size_t)std::max(0LL, v->asInt());
                    if (auto* v = p->get("cwd")) ctx.cwd = v->asStr();
                }
                for (auto& kb : kbs_) {
                    if (kb.action == ctx.action) { result = kb.fn(ctx).toJson(); break; }
                }
            }
            json::Value resp = json::Value::object();
            resp.set("jsonrpc", json::Value::str("2.0"));
            resp.set("id", std::move(id));
            resp.set("result", std::move(result));
            std::cout << resp.dump() << "\n" << std::flush;
        }
        return 0;
    }
};

} // namespace ark::rpc
