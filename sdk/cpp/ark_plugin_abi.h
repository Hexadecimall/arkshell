#pragma once
/*
 * ark_plugin_abi.h -- Stable C ABI for native in-process Ark plugins
 * (.dylib on macOS, .so on Linux, .dll on Windows).
 *
 * Usable from C, C++ (see ark_native_plugin.hpp), Zig, or Rust (`cdylib`).
 * Zero standard-library types cross the ABI boundary so plugins compiled with
 * any compiler or runtime version load safely into Ark.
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

#if defined(_WIN32)
  #define ARK_PLUGIN_EXPORT __declspec(dllexport)
#else
  #define ARK_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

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

typedef struct ArkPluginInfo {
    uint32_t abi_version;      /* Must equal ARK_PLUGIN_ABI_VERSION */
    const char* name;          /* Plugin identifier (static or heap-lived until shutdown) */
    const char* version;       /* Semver string, e.g. "0.1.0" */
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
} ArkHostApi;

typedef int (*ArkPluginInitFn)(const ArkHostApi* host, ArkPluginInfo* info);
typedef void (*ArkPluginShutdownFn)(void);

#ifdef __cplusplus
}
#endif
