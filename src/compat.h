#pragma once
#include <string>
#include <vector>

// Native multi-language syntax, plugin, and completion toggles.
// Bash, Zsh, Fish, and PowerShell are implemented natively inside ark — each
// language defaults to `auto` (detect and activate syntax on demand), and can
// be locked always-on (`1`/`always`) or turned off (`0`/`off`) independently
// via ~/.config/ark/ark.config or CLI flags (`--syntax-zsh=1`, `--syntax-pwsh=auto`).
namespace arkcompat {

bool bashEnabled();
bool zshEnabled();
bool fishEnabled();
bool pwshEnabled();
bool pluginsEnabled();
bool rpcPluginsEnabled();

// Per-language native syntax activation mode:
//   Off    (0/off/false)   -- disable this language's syntax & builtins
//   Auto   (auto)          -- auto-detect & switch on syntax when seen (default)
//   Always (1/on/always)   -- always keep this language's syntax toggled on
enum class SyntaxMode { Off, Auto, Always };

SyntaxMode syntaxBashMode(); // ARK_SYNTAX_BASH (default: auto)
SyntaxMode syntaxZshMode();  // ARK_SYNTAX_ZSH  (default: auto)
SyntaxMode syntaxFishMode(); // ARK_SYNTAX_FISH (default: auto)
SyntaxMode syntaxPwshMode(); // ARK_SYNTAX_PWSH (default: auto)
const char* syntaxModeName(SyntaxMode m);

// High-precision syntax auto-detectors used when ARK_SYNTAX_BASH=auto or
// ARK_SYNTAX_ZSH=auto (mirrors arkfish::looksLikeFishSyntax and
// arkpwsh::looksLikePwshSyntax so all 4 languages support `auto` seamlessly).
bool looksLikeBashSyntax(const std::string& src);
bool looksLikeZshSyntax(const std::string& src);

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

// Primary active config path for this session: first path from ARK_CUSTOM_CONFIG
// when set, otherwise ~/.config/ark/ark.config. Exported as $CONFIG and opened
// by `ark-config` (and its `ark-settings` alias).
std::string activeConfigPath();

// Human-readable one-line summary of active compatibility & completion sets.
std::string summary();

} // namespace arkcompat
