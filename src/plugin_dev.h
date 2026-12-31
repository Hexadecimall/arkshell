#pragma once
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkplugindev {

struct BuildOutcome {
    bool ok = false;
    std::string name;
    std::string kind;         // "native-lib" | "rpc"
    std::string lang;         // "rust" | "rust-native" | "cpp" | "cpp-rpc" | "c"
    std::string sourcePath;   // project dir or single source file
    std::string artifactPath; // compiled .dylib/.so/.dll or executable
};

// Return the SDK root directory ($ARK_SDK_DIR or ~/.config/ark/sdk).
std::string sdkRoot();

// Materialize/sync the embedded C/C++ & Rust SDK files into sdkRoot().
// Skips rewriting when .version already matches ARK_VERSION unless `force` is true.
bool ensureSdkSynced(bool force = false);

// Detect whether `path` is a buildable C/C++/Rust plugin file or project directory.
bool isBuildablePluginPath(const std::string& path);

// Build a Rust, C++, or C plugin (project dir or single .cpp/.c file).
// `debugMode`: false = release (-O2 / --release), true = debug (-O0 -g).
// `useCache`: for single-file .cpp/.c sources, reuse ~/.config/ark/cache/<name> when up to date.
BuildOutcome buildPluginProject(const std::string& path,
                                ShellState& state,
                                bool debugMode = false,
                                bool useCache = false);

// Install a built artifact into ~/.config/ark/native-plugins/ or rpc-plugins/
// and record its source mapping in ~/.config/ark/plugins.sources.
// Returns the installed destination path, or "" on failure.
std::string installBuiltArtifact(const BuildOutcome& outcome, const std::string& overrideName = "");

// Remember/lookup source project path for `ark-plugin rebuild <name>`.
void rememberPluginSource(const std::string& name, const std::string& sourcePath,
                          const std::string& installedPath, const std::string& kind,
                          bool persist);
bool lookupPluginSource(const std::string& name, std::string& sourcePathOut,
                        std::string& installedPathOut, std::string& kindOut);

// Subcommand handlers delegated from `ark-plugin`:
int cmdSdk(const std::vector<std::string>& args);
int cmdNew(const std::vector<std::string>& args, ShellState& state);
int cmdBuild(const std::vector<std::string>& args, ShellState& state);
int cmdRebuild(const std::vector<std::string>& args, ShellState& state);

} // namespace arkplugindev
