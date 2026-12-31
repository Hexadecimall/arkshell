#pragma once
#include <string>
#include <vector>

// Compatibility & extension feature toggles.
// Users can enable ANY combination of Bash, Zsh, Fish, native Ark plugins,
// RPC plugins, and completion engines at the same time in ~/.config/ark/ark.config
// or via CLI flags (`--compat=bash,zsh,fish`, `--compat-zsh=0`, etc.).
namespace arkcompat {

bool bashEnabled();
bool zshEnabled();
bool fishEnabled();
bool pwshEnabled();
bool pluginsEnabled();
bool rpcPluginsEnabled();

// Per-shell syntax activation mode:
//   Off    (0/off/false)   -- disable syntax auto-switching / forced syntax
//   Auto   (auto)          -- auto-detect & switch on syntax when seen
//   Always (1/on/always)   -- always keep that shell's syntax toggled on
enum class SyntaxMode { Off, Auto, Always };

SyntaxMode syntaxBashMode(); // ARK_SYNTAX_BASH (default: auto)
SyntaxMode syntaxZshMode();  // ARK_SYNTAX_ZSH  (default: auto)
SyntaxMode syntaxFishMode(); // ARK_SYNTAX_FISH (default: auto when compat-fish=1)
SyntaxMode syntaxPwshMode(); // ARK_SYNTAX_PWSH (default: auto when compat-pwsh=1)
const char* syntaxModeName(SyntaxMode m);

bool completeNativeEnabled();
bool completeFishEnabled();
bool completeBashEnabled();
bool completeZshEnabled();
bool completeExternalDirsEnabled();

// Primary user completions folder (ARK_COMPLETIONS_DIR, default ~/.config/ark/completions).
std::string primaryCompletionsDir();

// Extra user-configured completion folders (colon-separated ARK_COMPLETION_DIRS).
std::vector<std::string> extraCompletionDirs();

// Full-custom mode (ARK_FULL_CUSTOM=1): ditches all Ark chrome/HUD/banner/prompt
// so the user's config (Oh My Zsh, custom prompt, plugins, etc.) owns the shell.
bool fullCustomEnabled();

// Optional custom startup config path(s) (colon-separated ARK_CUSTOM_CONFIG).
std::vector<std::string> customConfigPaths();

// Human-readable one-line summary of active compatibility & completion sets.
std::string summary();

} // namespace arkcompat
