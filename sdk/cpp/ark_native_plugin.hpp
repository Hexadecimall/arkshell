#pragma once
//
// ark_native_plugin.hpp -- Ergonomic C++20 wrapper for in-process native Ark
// plugins (.dylib on macOS, .so on Linux, .dll on Windows).
//
// Uses the stable C ABI in ark_plugin_abi.h underneath, so no STL types ever
// cross the shared-library boundary.
//
// Example:
//   #include "ark_native_plugin.hpp"
//
//   ARK_DEFINE_NATIVE_PLUGIN("my-cpp", "0.8.0", "Fast native C++ plugin", [](ark::native::Plugin& p) {
//       p.command("cpp-hi", "Greet from C++", [](ark::native::Context& ctx, const std::vector<std::string>& args) {
//           std::string who = args.size() > 1 ? args[1] : "ark";
//           ctx.writeStdout("Hello from native C++, " + who + "!\n");
//           return 0;
//       });
//   })
//

#include "ark_plugin_abi.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ark::native {

struct Completion {
    std::string text;
    std::string desc;
};

struct CompleteResult {
    std::vector<Completion> items;
    bool suppressFiles = false;
};

struct HistoryEntry {
    std::string line;
    std::string cwd;
};

class Context {
    const ArkHostApi* host_;
    ArkContext* raw_;
public:
    Context(const ArkHostApi* h, ArkContext* c) : host_(h), raw_(c) {}

    const char* arkVersion() const { return (host_ && host_->ark_version) ? host_->ark_version : ""; }

    void writeStdout(std::string_view s) const {
        if (host_ && host_->write_stdout) host_->write_stdout(raw_, s.data(), s.size());
    }
    void writeStderr(std::string_view s) const {
        if (host_ && host_->write_stderr) host_->write_stderr(raw_, s.data(), s.size());
    }
    bool printJsonTable(const std::string& jsonUtf8) const {
        return host_ && host_->print_json_table && host_->print_json_table(raw_, jsonUtf8.c_str()) == 0;
    }
    std::string cwd() const {
        if (!host_ || !host_->get_cwd) return "";
        const char* p = host_->get_cwd(raw_);
        return p ? std::string(p) : "";
    }
    bool chdir(const std::string& path) const {
        return host_ && host_->chdir && host_->chdir(raw_, path.c_str()) == 0;
    }
    std::string env(const std::string& name) const {
        if (!host_ || !host_->get_env) return "";
        const char* v = host_->get_env(raw_, name.c_str());
        return v ? std::string(v) : "";
    }
    bool setEnv(const std::string& name, const std::string& value) const {
        return host_ && host_->set_env && host_->set_env(raw_, name.c_str(), value.c_str()) == 0;
    }
    bool unsetEnv(const std::string& name) const {
        return host_ && host_->unset_env && host_->unset_env(raw_, name.c_str()) == 0;
    }
    int eval(const std::string& arkCode) const {
        return (host_ && host_->eval_ark) ? host_->eval_ark(raw_, arkCode.c_str()) : -1;
    }

    // ── ABI v1.2+ extended capabilities ─────────────────────────────────────
    std::pair<int, std::string> evalCapture(const std::string& arkCode) const {
        if (!ARK_HOST_HAS(host_, eval_capture)) return {-1, ""};
        char* out = nullptr;
        size_t len = 0;
        int rc = host_->eval_capture(raw_, arkCode.c_str(), &out, &len);
        std::string text;
        if (out) {
            text.assign(out, len);
            if (ARK_HOST_HAS(host_, free_string)) host_->free_string(out);
        }
        return {rc, std::move(text)};
    }

    std::string readStdin(size_t maxBytes = 4u * 1024u * 1024u) const {
        if (!ARK_HOST_HAS(host_, read_stdin)) return "";
        std::string out;
        char buf[8192];
        while (out.size() < maxBytes) {
            size_t want = sizeof(buf);
            if (maxBytes - out.size() < want) want = maxBytes - out.size();
            long n = host_->read_stdin(raw_, buf, want);
            if (n <= 0) break;
            out.append(buf, (size_t)n);
        }
        return out;
    }
    bool stdinIsTty() const {
        return ARK_HOST_HAS(host_, stdin_is_tty) ? (host_->stdin_is_tty(raw_) != 0) : true;
    }
    bool stdoutIsTty() const {
        return ARK_HOST_HAS(host_, stdout_is_tty) ? (host_->stdout_is_tty(raw_) != 0) : true;
    }

    int runProgram(const std::vector<std::string>& argv, bool interactive = false) const {
        if (!ARK_HOST_HAS(host_, run_program) || argv.empty()) return -1;
        std::vector<const char*> cargv;
        cargv.reserve(argv.size());
        for (const auto& a : argv) cargv.push_back(a.c_str());
        return host_->run_program(raw_, (int)cargv.size(), cargv.data(), interactive ? 1 : 0);
    }
    int runInteractive(const std::vector<std::string>& argv) const {
        return runProgram(argv, true);
    }

    std::pair<int, int> terminalSize() const {
        int r = 24, c = 80;
        if (ARK_HOST_HAS(host_, get_terminal_size)) host_->get_terminal_size(raw_, &r, &c);
        return {r, c};
    }
    int lastStatus() const {
        return ARK_HOST_HAS(host_, get_last_status) ? host_->get_last_status(raw_) : 0;
    }
    long lastDurationMs() const {
        return ARK_HOST_HAS(host_, get_last_duration_ms) ? host_->get_last_duration_ms(raw_) : 0;
    }
    std::string configDir() const {
        if (!ARK_HOST_HAS(host_, get_config_dir)) return "";
        const char* p = host_->get_config_dir(raw_);
        return p ? std::string(p) : "";
    }
    std::string pluginDataDir(const std::string& pluginName) const {
        if (!ARK_HOST_HAS(host_, get_plugin_data_dir)) return "";
        const char* p = host_->get_plugin_data_dir(raw_, pluginName.c_str());
        return p ? std::string(p) : "";
    }

    std::string uvar(const std::string& name) const {
        if (!ARK_HOST_HAS(host_, get_uvar)) return "";
        const char* v = host_->get_uvar(raw_, name.c_str());
        return v ? std::string(v) : "";
    }
    bool setUvar(const std::string& name, const std::string& value) const {
        return ARK_HOST_HAS(host_, set_uvar) && host_->set_uvar(raw_, name.c_str(), value.c_str()) == 0;
    }
    bool unsetUvar(const std::string& name) const {
        return ARK_HOST_HAS(host_, unset_uvar) && host_->unset_uvar(raw_, name.c_str()) == 0;
    }

    bool setAlias(const std::string& name, const std::string& value) const {
        return ARK_HOST_HAS(host_, set_alias) && host_->set_alias(raw_, name.c_str(), value.c_str()) == 0;
    }
    bool unsetAlias(const std::string& name) const {
        return ARK_HOST_HAS(host_, unset_alias) && host_->unset_alias(raw_, name.c_str()) == 0;
    }

    std::vector<HistoryEntry> history(size_t maxEntries = 100) const {
        std::vector<HistoryEntry> out;
        if (!ARK_HOST_HAS(host_, for_each_history)) return out;
        auto cb = [](const char* line, const char* cwd, void* ud) {
            auto* vec = static_cast<std::vector<HistoryEntry>*>(ud);
            vec->push_back(HistoryEntry{line ? line : "", cwd ? cwd : ""});
        };
        host_->for_each_history(raw_, maxEntries, cb, &out);
        return out;
    }

    void addChromePill(const std::string& slot, const std::string& id,
                       const std::string& text, const std::string& color = "cyan") const {
        if (host_ && host_->add_chrome_pill)
            host_->add_chrome_pill(slot.c_str(), id.c_str(), text.c_str(), color.c_str());
    }
    bool setChromePill(const std::string& id, const std::string& text) const {
        return host_ && host_->set_chrome_pill && host_->set_chrome_pill(id.c_str(), text.c_str()) == 0;
    }
    bool removeChromePill(const std::string& id) const {
        return host_ && host_->remove_chrome_pill && host_->remove_chrome_pill(id.c_str()) == 0;
    }

    std::string editorBuffer() const {
        if (!host_ || !host_->editor_get_buffer) return "";
        const char* b = host_->editor_get_buffer(raw_);
        return b ? std::string(b) : "";
    }
    size_t editorCursor() const {
        return (host_ && host_->editor_get_cursor) ? host_->editor_get_cursor(raw_) : 0;
    }
    void editorSetBuffer(const std::string& text, size_t cursor) const {
        if (host_ && host_->editor_set_buffer) host_->editor_set_buffer(raw_, text.c_str(), cursor);
    }
    void editorSetBuffer(const std::string& text) const {
        editorSetBuffer(text, text.size());
    }
    void editorInsertText(const std::string& text) const {
        if (host_ && host_->editor_insert_text) host_->editor_insert_text(raw_, text.c_str());
    }
    void editorSetPostDisplay(const std::string& text) const {
        if (host_ && host_->editor_set_post_display) host_->editor_set_post_display(raw_, text.c_str());
    }
    void editorRedraw() const { if (host_ && host_->editor_request_redraw) host_->editor_request_redraw(raw_); }
    void editorAcceptLine() const { if (host_ && host_->editor_request_accept_line) host_->editor_request_accept_line(raw_); }
    void editorClearScreen() const { if (host_ && host_->editor_request_clear_screen) host_->editor_request_clear_screen(raw_); }
    void editorResetPrompt() const { if (host_ && host_->editor_request_reset_prompt) host_->editor_request_reset_prompt(raw_); }
    void repaintChrome() const { if (ARK_HOST_HAS(host_, repaint_chrome)) host_->repaint_chrome(); }
};

struct BarContext {
    int cols = 80;
    int rows = 24;
    std::string cwd;
    std::string gitBranch;
    int runningJobs = 0;
    int stoppedJobs = 0;
    double cpuPercent = 0.0;
    double memUsedGb = 0.0;
    double memTotalGb = 0.0;
    double gpuPercent = -1.0;
    double sessionSeconds = 0.0;
    bool isSsh = false;
};

struct ScrollBarContext {
    int cols = 80;
    int rows = 24;
    int pendingBelow = 0;
    int totalRows = 0;
    int scrolledRows = 0;
    bool hasSelection = false;
};

struct FailedPromptContext {
    int exitCode = 1;
    int cols = 80;
    long durationMs = 0;
    std::string command;
    std::string offerName;
    std::string cwd;
    std::string clock;
};

struct CompletionMenuItem {
    std::string text;
    std::string desc;
    bool isDir = false;
    bool isExec = false;
};

struct CompletionMenuContext {
    int cols = 80;
    int rows = 24;
    int maxLines = 10;
    std::vector<CompletionMenuItem> items;
    int selected = 0;
    int scrollOffset = 0;
    std::string filter;
    std::string word;
    bool isCommand = false;
    bool hasDescs = false;
    int gridCols = 1;
};

class Plugin {
public:
    using CommandHandler   = std::function<int(Context&, const std::vector<std::string>&)>;
    using HookHandler      = std::function<int(Context&, const std::string&, const std::vector<std::string>&)>;
    using CompleteHandler  = std::function<CompleteResult(Context&, const std::string&, const std::vector<std::string>&, int, const std::string&)>;
    using KeybindHandler   = std::function<int(Context&, const std::string&)>;
    using BarHandler       = std::function<std::string(const BarContext&)>;
    using BannerHandler    = std::function<bool(int, int)>;
    using ScrollBarHandler      = std::function<std::string(const ScrollBarContext&)>;
    using FailedPromptHandler   = std::function<std::string(const FailedPromptContext&)>;
    using CompletionMenuHandler = std::function<std::string(const CompletionMenuContext&)>;

private:
    struct CmdBox            { const ArkHostApi* host; CommandHandler fn; };
    struct HookBox           { const ArkHostApi* host; HookHandler fn; };
    struct CompBox           { const ArkHostApi* host; CompleteHandler fn; };
    struct KeyBox            { const ArkHostApi* host; KeybindHandler fn; };
    struct BarBox            { BarHandler fn; };
    struct BannerBox         { BannerHandler fn; };
    struct ScrollBarBox      { ScrollBarHandler fn; };
    struct FailedPromptBox   { FailedPromptHandler fn; };
    struct CompletionMenuBox { CompletionMenuHandler fn; };

    const ArkHostApi* host_;
    std::vector<std::unique_ptr<CmdBox>>            cmdBoxes_;
    std::vector<std::unique_ptr<HookBox>>           hookBoxes_;
    std::vector<std::unique_ptr<CompBox>>           compBoxes_;
    std::vector<std::unique_ptr<KeyBox>>            keyBoxes_;
    std::vector<std::unique_ptr<BarBox>>            barBoxes_;
    std::vector<std::unique_ptr<BannerBox>>         bannerBoxes_;
    std::vector<std::unique_ptr<ScrollBarBox>>      scrollBarBoxes_;
    std::vector<std::unique_ptr<FailedPromptBox>>   failedPromptBoxes_;
    std::vector<std::unique_ptr<CompletionMenuBox>> completionMenuBoxes_;

    static size_t barTrampoline(const ArkBarContext* raw, char* out, size_t maxLen, void* ud) {
        if (!raw || !out || maxLen == 0 || !ud) return 0;
        auto* b = static_cast<BarBox*>(ud);
        BarContext bc;
        bc.cols = raw->cols; bc.rows = raw->rows;
        bc.cwd = raw->cwd ? raw->cwd : "";
        bc.gitBranch = raw->git_branch ? raw->git_branch : "";
        bc.runningJobs = raw->running_jobs; bc.stoppedJobs = raw->stopped_jobs;
        bc.cpuPercent = raw->cpu_percent;
        bc.memUsedGb = raw->mem_used_gb; bc.memTotalGb = raw->mem_total_gb;
        bc.gpuPercent = raw->gpu_percent;
        bc.sessionSeconds = raw->session_seconds;
        bc.isSsh = raw->is_ssh != 0;
        std::string s = b->fn(bc);
        if (s.empty()) return 0;
        size_t n = s.size() < maxLen - 1 ? s.size() : maxLen - 1;
        std::memcpy(out, s.data(), n);
        out[n] = '\0';
        return n;
    }

    static int bannerTrampoline(int cols, int rows, void* ud) {
        if (!ud) return 0;
        auto* b = static_cast<BannerBox*>(ud);
        return b->fn(cols, rows) ? 1 : 0;
    }

    static size_t scrollBarTrampoline(const ArkScrollBarContext* raw, char* out, size_t maxLen, void* ud) {
        if (!raw || !out || maxLen == 0 || !ud) return 0;
        auto* b = static_cast<ScrollBarBox*>(ud);
        ScrollBarContext sc;
        sc.cols = raw->cols;
        sc.rows = raw->rows;
        sc.pendingBelow = raw->pending_below;
        sc.totalRows = raw->total_rows;
        sc.scrolledRows = raw->scrolled_rows;
        sc.hasSelection = raw->has_selection != 0;
        std::string s = b->fn(sc);
        if (s.empty()) return 0;
        size_t n = s.size() < maxLen - 1 ? s.size() : maxLen - 1;
        std::memcpy(out, s.data(), n);
        out[n] = '\0';
        return n;
    }

    static size_t failedPromptTrampoline(const ArkFailedPromptContext* raw, char* out, size_t maxLen, void* ud) {
        if (!raw || !out || maxLen == 0 || !ud) return 0;
        auto* b = static_cast<FailedPromptBox*>(ud);
        FailedPromptContext fp;
        fp.exitCode = raw->exit_code;
        fp.cols = raw->cols;
        fp.durationMs = raw->duration_ms;
        fp.command = raw->command ? raw->command : "";
        fp.offerName = raw->offer_name ? raw->offer_name : "";
        fp.cwd = raw->cwd ? raw->cwd : "";
        fp.clock = raw->clock ? raw->clock : "";
        std::string s = b->fn(fp);
        if (s.empty()) return 0;
        size_t n = s.size() < maxLen - 1 ? s.size() : maxLen - 1;
        std::memcpy(out, s.data(), n);
        out[n] = '\0';
        return n;
    }

    static size_t completionMenuTrampoline(const ArkCompletionMenuContext* raw, char* out, size_t maxLen, int* outLines, void* ud) {
        if (!raw || !out || maxLen == 0 || !ud) return 0;
        auto* b = static_cast<CompletionMenuBox*>(ud);
        CompletionMenuContext mc;
        mc.cols = raw->cols;
        mc.rows = raw->rows;
        mc.maxLines = raw->max_lines;
        mc.selected = raw->selected;
        mc.scrollOffset = raw->scroll_offset;
        mc.filter = raw->filter ? raw->filter : "";
        mc.word = raw->word ? raw->word : "";
        mc.isCommand = raw->is_command != 0;
        mc.hasDescs = raw->has_descs != 0;
        mc.gridCols = raw->grid_cols > 0 ? raw->grid_cols : 1;
        if (raw->items && raw->item_count > 0) {
            mc.items.reserve((size_t)raw->item_count);
            for (int i = 0; i < raw->item_count; i++) {
                mc.items.push_back(CompletionMenuItem{
                    raw->items[i].text ? raw->items[i].text : "",
                    raw->items[i].desc ? raw->items[i].desc : "",
                    raw->items[i].is_dir != 0,
                    raw->items[i].is_exec != 0,
                });
            }
        }
        std::string s = b->fn(mc);
        if (s.empty()) return 0;
        size_t n = s.size() < maxLen - 1 ? s.size() : maxLen - 1;
        std::memcpy(out, s.data(), n);
        out[n] = '\0';
        if (outLines) {
            int cnt = 0;
            for (size_t i = 0; i < n; i++) if (out[i] == '\n') cnt++;
            if (n > 0 && out[n - 1] != '\n') cnt++;
            *outLines = cnt;
        }
        return n;
    }

    static int cmdTrampoline(ArkContext* raw, int argc, const char* const* argv, void* ud) {
        auto* b = static_cast<CmdBox*>(ud);
        Context ctx(b->host, raw);
        std::vector<std::string> args;
        args.reserve((size_t)(argc > 0 ? argc : 0));
        for (int i = 0; i < argc; i++) args.emplace_back(argv[i] ? argv[i] : "");
        return b->fn(ctx, args);
    }

    static int hookTrampoline(ArkContext* raw, const char* ev, int argc, const char* const* argv, void* ud) {
        auto* b = static_cast<HookBox*>(ud);
        Context ctx(b->host, raw);
        std::vector<std::string> args;
        args.reserve((size_t)(argc > 0 ? argc : 0));
        for (int i = 0; i < argc; i++) args.emplace_back(argv[i] ? argv[i] : "");
        return b->fn(ctx, ev ? ev : "", args);
    }

    static void compTrampoline(ArkContext* raw, const char* cmd, int wc, const char* const* words,
                               int widx, const char* cur, ArkCompletionList* list, int* sup, void* ud) {
        auto* b = static_cast<CompBox*>(ud);
        Context ctx(b->host, raw);
        std::vector<std::string> wvec;
        wvec.reserve((size_t)(wc > 0 ? wc : 0));
        for (int i = 0; i < wc; i++) wvec.emplace_back(words[i] ? words[i] : "");
        CompleteResult res = b->fn(ctx, cmd ? cmd : "", wvec, widx, cur ? cur : "");
        if (sup && res.suppressFiles) *sup = 1;
        if (b->host && b->host->add_completion) {
            for (const auto& it : res.items)
                b->host->add_completion(list, it.text.c_str(), it.desc.c_str());
        }
    }

    static int keyTrampoline(ArkContext* raw, const char* key, void* ud) {
        auto* b = static_cast<KeyBox*>(ud);
        Context ctx(b->host, raw);
        return b->fn(ctx, key ? key : "");
    }

public:
    explicit Plugin(const ArkHostApi* host) : host_(host) {}

    Plugin& command(const std::string& name, const std::string& desc, CommandHandler fn) {
        auto box = std::make_unique<CmdBox>(CmdBox{host_, std::move(fn)});
        void* ud = box.get();
        cmdBoxes_.push_back(std::move(box));
        if (host_ && host_->register_command)
            host_->register_command(name.c_str(), desc.c_str(), &cmdTrampoline, ud);
        return *this;
    }

    Plugin& hook(const std::string& event, HookHandler fn) {
        auto box = std::make_unique<HookBox>(HookBox{host_, std::move(fn)});
        void* ud = box.get();
        hookBoxes_.push_back(std::move(box));
        if (host_ && host_->register_hook)
            host_->register_hook(event.c_str(), &hookTrampoline, ud);
        return *this;
    }

    Plugin& completer(const std::string& cmd, CompleteHandler fn) {
        auto box = std::make_unique<CompBox>(CompBox{host_, std::move(fn)});
        void* ud = box.get();
        compBoxes_.push_back(std::move(box));
        if (host_ && host_->register_completer)
            host_->register_completer(cmd.c_str(), &compTrampoline, ud);
        return *this;
    }

    Plugin& keybind(const std::string& keySpec, KeybindHandler fn) {
        auto box = std::make_unique<KeyBox>(KeyBox{host_, std::move(fn)});
        void* ud = box.get();
        keyBoxes_.push_back(std::move(box));
        if (host_ && host_->register_keybind)
            host_->register_keybind(keySpec.c_str(), &keyTrampoline, ud);
        return *this;
    }

    Plugin& highlightRule(const std::string& pattern, const std::string& colorSpec) {
        if (host_ && host_->add_highlight_rule)
            host_->add_highlight_rule(pattern.c_str(), colorSpec.c_str());
        return *this;
    }

    Plugin& chromePill(const std::string& slot, const std::string& id,
                       const std::string& text, const std::string& colorSpec = "cyan") {
        if (host_ && host_->add_chrome_pill)
            host_->add_chrome_pill(slot.c_str(), id.c_str(), text.c_str(), colorSpec.c_str());
        return *this;
    }

    Plugin& topBarRenderer(BarHandler fn) {
        auto box = std::make_unique<BarBox>(BarBox{std::move(fn)});
        void* ud = box.get();
        barBoxes_.push_back(std::move(box));
        if (ARK_HOST_HAS(host_, set_top_bar_renderer))
            host_->set_top_bar_renderer(&barTrampoline, ud);
        return *this;
    }

    Plugin& bottomBarRenderer(BarHandler fn) {
        auto box = std::make_unique<BarBox>(BarBox{std::move(fn)});
        void* ud = box.get();
        barBoxes_.push_back(std::move(box));
        if (ARK_HOST_HAS(host_, set_bottom_bar_renderer))
            host_->set_bottom_bar_renderer(&barTrampoline, ud);
        return *this;
    }

    Plugin& bannerRenderer(BannerHandler fn) {
        auto box = std::make_unique<BannerBox>(BannerBox{std::move(fn)});
        void* ud = box.get();
        bannerBoxes_.push_back(std::move(box));
        if (ARK_HOST_HAS(host_, set_banner_renderer))
            host_->set_banner_renderer(&bannerTrampoline, ud);
        return *this;
    }

    Plugin& scrollBarRenderer(ScrollBarHandler fn) {
        auto box = std::make_unique<ScrollBarBox>(ScrollBarBox{std::move(fn)});
        void* ud = box.get();
        scrollBarBoxes_.push_back(std::move(box));
        if (ARK_HOST_HAS(host_, set_scroll_bar_renderer))
            host_->set_scroll_bar_renderer(&scrollBarTrampoline, ud);
        return *this;
    }

    Plugin& failedPromptRenderer(FailedPromptHandler fn) {
        auto box = std::make_unique<FailedPromptBox>(FailedPromptBox{std::move(fn)});
        void* ud = box.get();
        failedPromptBoxes_.push_back(std::move(box));
        if (ARK_HOST_HAS(host_, set_failed_prompt_renderer))
            host_->set_failed_prompt_renderer(&failedPromptTrampoline, ud);
        return *this;
    }

    Plugin& completionMenuRenderer(CompletionMenuHandler fn) {
        auto box = std::make_unique<CompletionMenuBox>(CompletionMenuBox{std::move(fn)});
        void* ud = box.get();
        completionMenuBoxes_.push_back(std::move(box));
        if (ARK_HOST_HAS(host_, set_completion_menu_renderer))
            host_->set_completion_menu_renderer(&completionMenuTrampoline, ud);
        return *this;
    }
};

} // namespace ark::native

#define ARK_DEFINE_NATIVE_PLUGIN(NAME, VERSION, DESC, SETUP_FN)                           \
    namespace {                                                                           \
    std::unique_ptr<::ark::native::Plugin> g_ark_native_plugin_instance;                  \
    }                                                                                     \
    extern "C" ARK_PLUGIN_EXPORT int ark_plugin_init(const ArkHostApi* host,              \
                                                     ArkPluginInfo* info) {               \
        if (!host || !info || host->abi_version != ARK_PLUGIN_ABI_VERSION) return -1;     \
        info->abi_version = ARK_PLUGIN_ABI_VERSION;                                       \
        info->name = (NAME);                                                              \
        info->version = (VERSION);                                                        \
        info->description = (DESC);                                                       \
        g_ark_native_plugin_instance = std::make_unique<::ark::native::Plugin>(host);     \
        auto setup = (SETUP_FN);                                                          \
        setup(*g_ark_native_plugin_instance);                                             \
        return 0;                                                                         \
    }                                                                                     \
    extern "C" ARK_PLUGIN_EXPORT void ark_plugin_shutdown(void) {                         \
        g_ark_native_plugin_instance.reset();                                             \
    }
