#pragma once
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkfish {

// Heuristic check for Fish-only syntax (switch/case/end, begin/end, Fish function flags,
// Fish if/for/while ... end blocks, leading `and`/`or`/`not` chains) so interactive
// commands, `eval`, and `source -` can seamlessly run Fish without colliding with Bash/Zsh.
bool looksLikeFishSyntax(const std::string& src);

// Detect and execute Fish-style `set` invocations (`set -gx VAR val`, `set -q VAR`,
// `set -a arr item`, `set -e VAR`, `set arr[2] val`, `set -U VAR val`, bare `set VAR val`
// inside Fish mode, etc.) when ARK_SYNTAX_FISH is enabled.
// Returns >= 0 (exit code) if handled as Fish `set`, or -1 if caller should run POSIX `set`.
int tryFishSet(const std::vector<std::string>& argv, ShellState& state);

// Transpile a Fish 3.x/4.x script into Ark script syntax.
std::string transpileFishToArk(const std::string& fishSrc);

// Execute a `.fish` script natively inside `state` with `state.fishMode = true`.
int execFishSource(const std::string& fishSrc, const std::string& filename, ShellState& state);

// Fish-compatible builtins (usable both inside .fish scripts/plugins and interactively):
int b_string(const std::vector<std::string>& argv, ShellState& state);
int b_status(const std::vector<std::string>& argv, ShellState& state);
int b_math(const std::vector<std::string>& argv, ShellState& state);
int b_contains(const std::vector<std::string>& argv, ShellState& state);
int b_count(const std::vector<std::string>& argv, ShellState& state);
int b_emit(const std::vector<std::string>& argv, ShellState& state);
int b_functions(const std::vector<std::string>& argv, ShellState& state);
int b_fish_add_path(const std::vector<std::string>& argv, ShellState& state);
int b_abbr(const std::vector<std::string>& argv, ShellState& state);
int b_path(const std::vector<std::string>& argv, ShellState& state);
int b_argparse(const std::vector<std::string>& argv, ShellState& state);
int b_fish_opt(const std::vector<std::string>& argv, ShellState& state);
int b_random(const std::vector<std::string>& argv, ShellState& state);
int b_set_color(const std::vector<std::string>& argv, ShellState& state);
int b_block(const std::vector<std::string>& argv, ShellState& state);
int b_psub(const std::vector<std::string>& argv, ShellState& state);
int b_isatty(const std::vector<std::string>& argv, ShellState& state);
int b_prevd(const std::vector<std::string>& argv, ShellState& state);
int b_nextd(const std::vector<std::string>& argv, ShellState& state);
int b_dirh(const std::vector<std::string>& argv, ShellState& state);
int b_prompt_pwd(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkfish
