#pragma once
/*
 * ark_plugin_abi.h -- Stable C ABI for native in-process Ark plugins
 * (.dylib on macOS, .so on Linux, .dll on Windows).
 *
 * Usable from C, C++ (see ark_native_plugin.hpp), Zig, or Rust (`cdylib`, see
 * `ark_plugin_sdk::native`). Zero standard-library types cross the ABI boundary
 * so plugins compiled with any compiler or runtime version load safely into Ark.
 *
 * Required exported symbol:
 *   ARK_PLUGIN_EXPORT int ark_plugin_init(const ArkHostApi* host, ArkPluginInfo* info);
 *
 * Optional exported symbol (called on unload, reload, or shell exit):
 *   ARK_PLUGIN_EXPORT void ark_plugin_shutdown(void);
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ARK_PLUGIN_ABI_VERSION 1u
#define ARK_PLUGIN_ABI_MINOR   5u

#if defined(_WIN32)
  #define ARK_PLUGIN_EXPORT __declspec(dllexport)
#else
  #define ARK_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

/* Safe feature check for backwards-compatible fields added in minor ABI revisions. */
#define ARK_HOST_HAS(host, field) \
    ((host) != NULL && (host)->struct_size >= (uint32_t)(offsetof(ArkHostApi, field) + sizeof((host)->field)) && (host)->field != NULL)

typedef struct ArkContext ArkContext;
typedef struct ArkCompletionList ArkCompletionList;

/* Command callback: return POSIX exit status (0 = success). */
typedef int (*ArkCommandFn)(ArkContext* ctx, int argc, const char* const* argv, void* userdata);

/* Lifecycle hook callback: event is precmd/preexec/postexec/chpwd/command_not_found/exit/ghost_provider. */
typedef int (*ArkHookFn)(ArkContext* ctx, const char* event, int argc, const char* const* argv, void* userdata);

/* Tab-completion callback: emit suggestions via host->add_completion(). */
typedef void (*ArkCompleteFn)(ArkContext* ctx,
                              const char* cmd,
                              int word_count,
                              const char* const* words,
                              int word_index,
                              const char* current_word,
                              ArkCompletionList* list,
                              int* suppress_files,
                              void* userdata);

/* Keybinding callback: inspect/mutate live line editor via host->editor_* functions. */
typedef int (*ArkKeybindFn)(ArkContext* ctx, const char* key, void* userdata);

/* History iteration callback (used by host->for_each_history). */
typedef void (*ArkHistoryItemFn)(const char* line, const char* cwd, void* userdata);

/* Live telemetry context passed to custom Top/Bottom bar renderers (ABI v1.3+). */
typedef struct ArkBarContext {
    int cols;
    int rows;
    const char* cwd;
    const char* git_branch;
    int running_jobs;
    int stopped_jobs;
    double cpu_percent;
    double mem_used_gb;
    double mem_total_gb;
    double gpu_percent;
    double session_seconds;
    int is_ssh;
} ArkBarContext;

/* Bar renderer callback: write ANSI line into out_buf (up to max_len-1), return bytes written (>0 overrides default bar). */
typedef size_t (*ArkBarRenderFn)(const ArkBarContext* bar, char* out_buf, size_t max_len, void* userdata);

/* Startup banner callback: return 1 if plugin rendered a custom banner (suppresses default banner), 0 to fall back. */
typedef int (*ArkBannerRenderFn)(int cols, int rows, void* userdata);

/* Scroll-mode indicator context passed to custom scroll-bar renderers (ABI v1.4+). */
typedef struct ArkScrollBarContext {
    int cols;
    int rows;
    int pending_below;   /* physical rows below the current scrolled viewport */
    int total_rows;      /* total physical rows in scrollback ring */
    int scrolled_rows;   /* rows scrolled up from live bottom */
    int has_selection;   /* 1 if text selection is currently highlighted */
} ArkScrollBarContext;

/* Scroll-bar renderer callback: write ANSI line into out_buf (up to max_len-1), return bytes written (>0 overrides default "▼ N below"). */
typedef size_t (*ArkScrollBarRenderFn)(const ArkScrollBarContext* sb, char* out_buf, size_t max_len, void* userdata);

/* Transient failed-command prompt context (ABI v1.5+). */
typedef struct ArkFailedPromptContext {
    int exit_code;
    int cols;
    long duration_ms;
    const char* command;
    const char* offer_name;
    const char* cwd;
    const char* clock;
} ArkFailedPromptContext;

/* Failed-prompt renderer callback: write ANSI prompt prefix (single- or multi-line,
 * separated by '\n') into out_buf (up to max_len-1), return bytes written (>0 enables
 * transient failed-command prompt replacement for that command's own prompt lines). */
typedef size_t (*ArkFailedPromptRenderFn)(const ArkFailedPromptContext* fp, char* out_buf, size_t max_len, void* userdata);

/* One candidate item passed to custom Tab-completion menu renderers (ABI v1.5+). */
typedef struct ArkCompletionMenuItem {
    const char* text;
    const char* desc;
    int is_dir;
    int is_exec;
} ArkCompletionMenuItem;

/* Interactive Tab-completion menu context (ABI v1.5+). */
typedef struct ArkCompletionMenuContext {
    int cols;
    int rows;
    int max_lines;
    int item_count;
    const ArkCompletionMenuItem* items;
    int selected;
    int scroll_offset;
    const char* filter;
    const char* word;
    int is_command;
    int has_descs;
    int grid_cols;
} ArkCompletionMenuContext;

/* Completion-menu renderer callback: write ANSI lines (separated by '\n', ending with
 * a single '\n' or no trailing newline) into out_buf (up to max_len-1) and optionally
 * store the exact rendered row count in *out_line_count. Return bytes written (>0
 * overrides Ark's built-in interactive Tab-completion menu). */
typedef size_t (*ArkCompletionMenuRenderFn)(const ArkCompletionMenuContext* menu, char* out_buf, size_t max_len, int* out_line_count, void* userdata);

typedef struct ArkPluginInfo {
    uint32_t abi_version;      /* Must equal ARK_PLUGIN_ABI_VERSION */
    const char* name;          /* Plugin identifier (static or heap-lived until shutdown) */
    const char* version;       /* Semver string, e.g. "0.8.0" */
    const char* description;   /* Optional short description */
} ArkPluginInfo;

typedef struct ArkHostApi {
    uint32_t abi_version;
    uint32_t struct_size;
    const char* ark_version;

    /* Extension registration */
    int  (*register_command)(const char* name, const char* desc, ArkCommandFn fn, void* userdata);
    int  (*register_hook)(const char* event, ArkHookFn fn, void* userdata);
    int  (*register_completer)(const char* command, ArkCompleteFn fn, void* userdata);
    int  (*register_keybind)(const char* key_spec, ArkKeybindFn fn, void* userdata);
    void (*add_highlight_rule)(const char* pattern, const char* color_spec);
    void (*add_chrome_pill)(const char* slot, const char* id, const char* text, const char* color_spec);
    int  (*set_chrome_pill)(const char* id, const char* text);
    int  (*remove_chrome_pill)(const char* id);

    /* Completion builder (use inside ArkCompleteFn) */
    void (*add_completion)(ArkCompletionList* list, const char* text, const char* desc);

    /* Shell I/O and state interaction */
    void        (*write_stdout)(ArkContext* ctx, const char* data, size_t len);
    void        (*write_stderr)(ArkContext* ctx, const char* data, size_t len);
    int         (*print_json_table)(ArkContext* ctx, const char* json_utf8);
    const char* (*get_cwd)(ArkContext* ctx);
    int         (*chdir)(ArkContext* ctx, const char* path);
    const char* (*get_env)(ArkContext* ctx, const char* name);
    int         (*set_env)(ArkContext* ctx, const char* name, const char* value);
    int         (*unset_env)(ArkContext* ctx, const char* name);
    int         (*eval_ark)(ArkContext* ctx, const char* code);

    /* Live line-editor control (valid inside keybind / ghost_provider callbacks) */
    const char* (*editor_get_buffer)(ArkContext* ctx);
    size_t      (*editor_get_cursor)(ArkContext* ctx);
    void        (*editor_set_buffer)(ArkContext* ctx, const char* text, size_t cursor);
    void        (*editor_insert_text)(ArkContext* ctx, const char* text);
    void        (*editor_set_post_display)(ArkContext* ctx, const char* text);
    void        (*editor_request_redraw)(ArkContext* ctx);
    void        (*editor_request_accept_line)(ArkContext* ctx);
    void        (*editor_request_clear_screen)(ArkContext* ctx);
    void        (*editor_request_reset_prompt)(ArkContext* ctx);

    /* ── ABI v1.2+ extended host capabilities (check ARK_HOST_HAS) ───────── */

    /* Evaluate Ark code and capture stdout into a NUL-terminated buffer; free via free_string(). */
    int         (*eval_capture)(ArkContext* ctx, const char* code, char** out_stdout, size_t* out_len);
    void        (*free_string)(char* ptr);

    /* Stdin / TTY inspection (supports piped plugin commands like `cat x | my-plugin`). */
    long        (*read_stdin)(ArkContext* ctx, char* buf, size_t max_len);
    int         (*stdin_is_tty)(ArkContext* ctx);
    int         (*stdout_is_tty)(ArkContext* ctx);

    /* Run an external command or full-screen interactive TUI with clean chrome handoff. */
    int         (*run_program)(ArkContext* ctx, int argc, const char* const* argv, int interactive);

    /* Terminal geometry & shell introspection */
    int         (*get_terminal_size)(ArkContext* ctx, int* rows, int* cols);
    int         (*get_last_status)(ArkContext* ctx);
    long        (*get_last_duration_ms)(ArkContext* ctx);
    const char* (*get_config_dir)(ArkContext* ctx);
    const char* (*get_plugin_data_dir)(ArkContext* ctx, const char* plugin_name);

    /* Universal variables (cross-window & reboot persistent) */
    const char* (*get_uvar)(ArkContext* ctx, const char* name);
    int         (*set_uvar)(ArkContext* ctx, const char* name, const char* value);
    int         (*unset_uvar)(ArkContext* ctx, const char* name);

    /* Shell aliases */
    int         (*set_alias)(ArkContext* ctx, const char* name, const char* value);
    int         (*unset_alias)(ArkContext* ctx, const char* name);

    /* Command history access (iterates up to max_entries most recent entries, oldest-to-newest). */
    int         (*for_each_history)(ArkContext* ctx, size_t max_entries, ArkHistoryItemFn cb, void* userdata);

    /* ── ABI v1.3+ full chrome & startup banner takeover ─────────────────── */
    int         (*set_top_bar_renderer)(ArkBarRenderFn fn, void* userdata);
    int         (*set_bottom_bar_renderer)(ArkBarRenderFn fn, void* userdata);
    int         (*set_banner_renderer)(ArkBannerRenderFn fn, void* userdata);
    void        (*repaint_chrome)(void);

    /* ── ABI v1.4+ custom scroll-mode indicator bar ──────────────────────── */
    int         (*set_scroll_bar_renderer)(ArkScrollBarRenderFn fn, void* userdata);

    /* ── ABI v1.5+ transient failed-prompt & custom completion menu ──────── */
    int         (*set_failed_prompt_renderer)(ArkFailedPromptRenderFn fn, void* userdata);
    int         (*set_completion_menu_renderer)(ArkCompletionMenuRenderFn fn, void* userdata);
} ArkHostApi;

typedef int (*ArkPluginInitFn)(const ArkHostApi* host, ArkPluginInfo* info);
typedef void (*ArkPluginShutdownFn)(void);

#ifdef __cplusplus
}
#endif
