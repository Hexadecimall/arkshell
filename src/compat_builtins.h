#pragma once
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkbuiltins {

// Core POSIX / Bash builtins
int b_colon(const std::vector<std::string>& argv, ShellState& state);
int b_true(const std::vector<std::string>& argv, ShellState& state);
int b_false(const std::vector<std::string>& argv, ShellState& state);
int b_eval(const std::vector<std::string>& argv, ShellState& state);
int b_command(const std::vector<std::string>& argv, ShellState& state);
int b_builtin(const std::vector<std::string>& argv, ShellState& state);
int b_shift(const std::vector<std::string>& argv, ShellState& state);
int b_printf(const std::vector<std::string>& argv, ShellState& state);
int b_trap(const std::vector<std::string>& argv, ShellState& state);
int b_declare(const std::vector<std::string>& argv, ShellState& state);
int b_readonly(const std::vector<std::string>& argv, ShellState& state);
int b_shopt(const std::vector<std::string>& argv, ShellState& state);
int b_umask(const std::vector<std::string>& argv, ShellState& state);
int b_getopts(const std::vector<std::string>& argv, ShellState& state);
int b_hash(const std::vector<std::string>& argv, ShellState& state);
int b_wait(const std::vector<std::string>& argv, ShellState& state);
int b_kill(const std::vector<std::string>& argv, ShellState& state);
int b_mapfile(const std::vector<std::string>& argv, ShellState& state);
int b_time(const std::vector<std::string>& argv, ShellState& state);
int b_fc(const std::vector<std::string>& argv, ShellState& state);
int b_disown(const std::vector<std::string>& argv, ShellState& state);
int b_caller(const std::vector<std::string>& argv, ShellState& state);
int b_ulimit(const std::vector<std::string>& argv, ShellState& state);
int b_times(const std::vector<std::string>& argv, ShellState& state);
int b_help(const std::vector<std::string>& argv, ShellState& state);
int b_vared(const std::vector<std::string>& argv, ShellState& state);
int b_strftime(const std::vector<std::string>& argv, ShellState& state);

// Zsh compatibility builtins
int b_setopt(const std::vector<std::string>& argv, ShellState& state);
int b_unsetopt(const std::vector<std::string>& argv, ShellState& state);
int b_emulate(const std::vector<std::string>& argv, ShellState& state);
int b_autoload(const std::vector<std::string>& argv, ShellState& state);
int b_zstyle(const std::vector<std::string>& argv, ShellState& state);
int b_add_zsh_hook(const std::vector<std::string>& argv, ShellState& state);
int b_print(const std::vector<std::string>& argv, ShellState& state);
int b_zmodload(const std::vector<std::string>& argv, ShellState& state);
int b_colors(const std::vector<std::string>& argv, ShellState& state);
int b_compinit(const std::vector<std::string>& argv, ShellState& state);
int b_compaudit(const std::vector<std::string>& argv, ShellState& state);
int b_zrecompile(const std::vector<std::string>& argv, ShellState& state);
int b_is_at_least(const std::vector<std::string>& argv, ShellState& state);
int b_vcs_info(const std::vector<std::string>& argv, ShellState& state);
int b_whence(const std::vector<std::string>& argv, ShellState& state);
int b_where(const std::vector<std::string>& argv, ShellState& state);
int b_which(const std::vector<std::string>& argv, ShellState& state);
int b_unfunction(const std::vector<std::string>& argv, ShellState& state);
int b_rehash(const std::vector<std::string>& argv, ShellState& state);
int b_integer(const std::vector<std::string>& argv, ShellState& state);
int b_disable(const std::vector<std::string>& argv, ShellState& state);
int b_enable(const std::vector<std::string>& argv, ShellState& state);
int b_zparseopts(const std::vector<std::string>& argv, ShellState& state);
int b_zstat(const std::vector<std::string>& argv, ShellState& state);

// Helper shared by `local` and `declare` to save a variable in the current local scope.
void saveLocalVar(const std::string& name, ShellState& state);

} // namespace arkbuiltins
