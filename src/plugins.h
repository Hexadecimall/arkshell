#pragma once
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkplugins {

// Load startup drop-ins (~/.config/ark/conf.d/*.{ark,sh,bash,zsh,fish}) and
// enabled plugins (~/.config/ark/plugins.list + ~/.config/ark/rpc-plugins/*),
// honoring the active ARK_COMPAT_* toggles.
void loadStartup(ShellState& state);

// Load a single plugin file or directory (auto-detecting Ark, Bash, Zsh, Fish,
// or executable JSON-RPC plugin; or forced via `mode`).
int loadPlugin(const std::string& path, const std::string& mode, ShellState& state,
               const std::string& displayName = "");

// Run a snippet inside a real foreign shell (`bash`, `zsh`, or `fish`),
// preserving live stdout/stderr while syncing env, cwd, aliases, and newly
// defined functions back into the running Ark session via fd 3.
int runForeignBridge(const std::string& shellKind, const std::string& snippet,
                     const std::string& sourceFileForProxies,
                     const std::vector<std::string>& extraArgs,
                     ShellState& state);

// Builtins:
int b_ark_plugin(const std::vector<std::string>& argv, ShellState& state);
int b_ark_bridge(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkplugins
