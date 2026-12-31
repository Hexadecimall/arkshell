#pragma once
#include "shell_state.h"
#include <string>
#include <vector>

namespace arkpwsh {

// Case-insensitive lookup for $env:VAR (checks live state.vars and process env).
std::string lookupEnvCaseInsensitive(const std::string& name, const ShellState& state,
                                     bool* foundOut = nullptr);

// Default PowerShell $PROFILE path for the current platform/user.
std::string defaultProfilePath();

// Resolve the host PowerShell executable (`pwsh` preferred, fallback `powershell`).
std::string findPwshExecutable();

// Handle PowerShell-style assignments at command level before word expansion:
//   $env:NAME = value   /  $env:NAME += value  /  $env:NAME = $null
//   $var = value        /  $var += value       /  $var = $null
bool tryHandleAssignment(const std::vector<std::string>& rawWords, ShellState& state, int& rcOut);

// True if `name` is an unambiguous native PowerShell cmdlet / alias handled in-process.
bool isNativeCmdlet(const std::string& name);

// Execute a native PowerShell cmdlet in-process (returns shell exit code).
int runNativeCmdlet(const std::vector<std::string>& argv, ShellState& state);

// True if `cmd` looks like a PowerShell Verb-Noun cmdlet or [Type]::Method call.
bool looksLikeCmdletOrDotNet(const std::string& cmd);

// Fallback for unknown PowerShell cmdlets / .NET static calls / deferred cmdlets:
// delegates transparently to `pwsh -NoProfile -Command ...` (or `powershell`).
bool tryRunPwshFallback(const std::vector<std::string>& argv, ShellState& state, int& rcOut);

// High-precision detector for PowerShell syntax (control blocks, object pipelines,
// @{...} hashtables, [Type]::Method, $x.Method(), -eq/-match/-f operators, 1..N).
bool looksLikePwshSyntax(const std::string& src);

// True when `src` should execute in PowerShell syntax mode given ARK_SYNTAX_PWSH
// (`auto` -> looksLikePwshSyntax; `always`/`1` -> almost all commands except Ark
// control builtins like `exit`/`export ARK_*`/`ark-*`).
bool shouldRunAsPwsh(const std::string& src, const ShellState& state);

// True when a PowerShell snippet is syntactically incomplete (trailing backtick
// line continuation, unclosed braces/parens/brackets/quotes/here-strings, or
// trailing pipe) and the interactive REPL should prompt for continuation input.
bool isIncompletePwsh(const std::string& src);

// Execute a PowerShell snippet/script with live CWD, env, and variable sync back
// into `state`. Uses `pwsh`/`powershell` when available, with a built-in native
// C++ PowerShell evaluator fallback when no external PowerShell binary is installed.
int execPwshSource(const std::string& src, ShellState& state,
                   const std::string& scriptPath = "",
                   const std::vector<std::string>& scriptArgs = {});

// Builtin `pwsh-eval` / `ps-run`: execute an arbitrary PowerShell snippet directly.
int b_pwsh_eval(const std::vector<std::string>& argv, ShellState& state);

} // namespace arkpwsh
