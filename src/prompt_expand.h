#pragma once
#include "shell_state.h"
#include <string>

namespace arkprompt {

// Expand a Zsh/Bash custom prompt string:
// - Zsh `%` escapes: %n %m %M %~ %d %/ %c %C %. %<N>~ %# %? %N %* %T %t %@ %D{fmt}
//   %B/%b %U/%u %S/%s %F{color}/%f %K{color}/%k %{...%} %<N>{...%} %(cond.T.F) %%
// - Bash `\` escapes: \u \h \H \w \W \$ \t \A \T \@ \d \n \r \e \033 \[ \] \\ \s \v
// - Dynamic `$VAR` / `${...}` / `$(...)` expansion (preserving Bash `\$`)
std::string expand(const std::string& raw, ShellState& state, const std::string& home = "");

// Build the active left prompt for full-custom mode (or when `ark_prompt` is defined):
//   ark_prompt() -> fish_prompt() -> $PROMPT -> $PS1 -> clean fallback
std::string buildLeftPrompt(ShellState& state, const std::string& home);

// Build the active right prompt (RPROMPT / RPS1 / ark_rprompt() / fish_right_prompt()).
std::string buildRightPrompt(ShellState& state, const std::string& home);

// Build continuation prompt (PS2 / PROMPT2), or "" if not customized.
std::string buildContinuationPrompt(ShellState& state, const std::string& home);

} // namespace arkprompt
