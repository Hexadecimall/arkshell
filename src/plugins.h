#pragma once
#include "completer.h"
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkplugins {

// Load startup drop-ins (~/.config/ark/conf.d/*.{ark,sh,bash,zsh,fish}),
// enabled plugins (~/.config/ark/plugins.list), JSON-RPC binary plugins
// (~/.config/ark/rpc-plugins/*), and native shared-library plugins
// (~/.config/ark/native-plugins/*.{dylib,so,dll}).
void loadStartup(ShellState& state);

// Load a single plugin file or directory (auto-detecting Ark, Bash, Zsh, Fish,
// native shared library .dylib/.so/.dll, or executable JSON-RPC plugin; or forced via `mode`).
int loadPlugin(const std::string& path, const std::string& mode, ShellState& state,
               const std::string& displayName = "");

// Query completion items registered by JSON-RPC or native C/C++ plugins for `cmd`.
std::vector<arkcomplete::CompletionItem> queryPluginCompletions(
    const std::string& cmd,
    const std::vector<std::string>& words,
    size_t wordIdx,
    const std::string& curWord,
    ShellState& state,
    bool& suppressFiles);

// Run a snippet inside a real foreign shell (`bash`, `zsh`, `fish`, or `pwsh`),
// preserving live stdout/stderr while syncing env, cwd, aliases, and newly
// defined functions back into the running Ark session.
int runForeignBridge(const std::string& shellKind, const std::string& snippet,
                     const std::string& sourceFileForProxies,
                     const std::vector<std::string>& extraArgs,
                     ShellState& state);

// Builtins:
int b_ark_plugin(const std::vector<std::string>& argv, ShellState& state);
int b_ark_bridge(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkplugins
