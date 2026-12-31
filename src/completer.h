#pragma once
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkcomplete {

struct CompletionItem {
    std::string text;
    std::string desc; // optional Fish/Zsh-style description
};

// Complete arguments for `cmd` at token index `wordIdx` with partial `curWord`.
// Queries in precedence order (each individually toggleable via ARK_COMPLETE_*):
//   1. Session-registered `complete` / `compdef` specs + ~/.config/ark/completions/<cmd>.ark
//   2. Native `.fish` completion file parser (Homebrew / system / ~/.config/fish)
//   3. Lazy Bash completion bridge (COMPREPLY)
//   4. Lazy Zsh completion bridge (compadd)
// Sets `suppressFiles=true` when the completer specifies `-f`/`-x` (no default file fallback).
std::vector<CompletionItem> completeCommandArgs(
    const std::string& cmd,
    const std::vector<std::string>& words,
    size_t wordIdx,
    const std::string& curWord,
    ShellState& state,
    bool& suppressFiles);

// Load a `.fish` completion file directly into the native Fish completion table.
bool loadFishCompletionFile(const std::string& path);

// Clear cached external completion files (called by `ark-reindex`).
void clearCache();

// Builtins:
int b_complete(const std::vector<std::string>& argv, ShellState& state);
int b_compgen(const std::vector<std::string>& argv, ShellState& state);
int b_compopt(const std::vector<std::string>& argv, ShellState& state);
int b_compdef(const std::vector<std::string>& argv, ShellState& state);
int b_compadd(const std::vector<std::string>& argv, ShellState& state);
int b_zsh_describe(const std::vector<std::string>& argv, ShellState& state);
int b_zsh_values(const std::vector<std::string>& argv, ShellState& state);
int b_zsh_arguments(const std::vector<std::string>& argv, ShellState& state);
int b_compset(const std::vector<std::string>& argv, ShellState& state);
int b_ark_completions(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkcomplete
