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
//   ARK_DEFINE_NATIVE_PLUGIN("my-cpp", "0.1.0", "Fast native C++ plugin", [](ark::native::Plugin& p) {
//       p.command("cpp-hi", "Greet from C++", [](ark::native::Context& ctx, const std::vector<std::string>& args) {
//           std::string who = args.size() > 1 ? args[1] : "ark";
//           ctx.writeStdout("Hello from native C++, " + who + "!\n");
//           return 0;
//       });
//   })
//

#include "ark_plugin_abi.h"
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

class Context {
    const ArkHostApi* host_;
    ArkContext* raw_;
public:
    Context(const ArkHostApi* h, ArkContext* c) : host_(h), raw_(c) {}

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
};

class Plugin {
public:
    using CommandHandler  = std::function<int(Context&, const std::vector<std::string>&)>;
    using HookHandler     = std::function<int(Context&, const std::string&, const std::vector<std::string>&)>;
    using CompleteHandler = std::function<CompleteResult(Context&, const std::string&, const std::vector<std::string>&, int, const std::string&)>;
    using KeybindHandler  = std::function<int(Context&, const std::string&)>;

private:
    struct CmdBox  { const ArkHostApi* host; CommandHandler fn; };
    struct HookBox { const ArkHostApi* host; HookHandler fn; };
    struct CompBox { const ArkHostApi* host; CompleteHandler fn; };
    struct KeyBox  { const ArkHostApi* host; KeybindHandler fn; };

    const ArkHostApi* host_;
    std::vector<std::unique_ptr<CmdBox>>  cmdBoxes_;
    std::vector<std::unique_ptr<HookBox>> hookBoxes_;
    std::vector<std::unique_ptr<CompBox>> compBoxes_;
    std::vector<std::unique_ptr<KeyBox>>  keyBoxes_;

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
