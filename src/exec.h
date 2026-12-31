#pragma once
#include "ast.h"
#include "shell_state.h"
#include <string>
#include <vector>

// Thrown by `exit` when running inside an in-process subshell (Windows) so
// `( exit 42 )` and `$(exit 7)` unwind only the subshell, not the parent shell.
struct SubshellExit {
    int code = 0;
};

int execNode(Node* node, ShellState& state);

// Lex, parse, and execute `source` inside `state`. Retains the parsed AST for
// the session whenever `retainAst` is true and the AST contains a FunctionDef.
int execSourceInState(const std::string& source, ShellState& state, bool retainAst = true);

// Invoke a named shell function (if defined or autoloadable) with `args` ($1..).
// Returns exit status (127 if not found).
int callNamedFunction(const std::string& name, const std::vector<std::string>& args, ShellState& state);

// Execute a command bypassing functions (`command`) or requiring a builtin (`builtin`).
int execCommandBypass(const std::vector<std::string>& argv, ShellState& state,
                      bool bypassFunctions, bool onlyBuiltin);

// Runs `cmd` for command substitution ($(...)): forks, lexes/parses/execs it
// through ark's OWN grammar in the child with stdout captured via a pipe.
std::string captureCommandOutput(const std::string& cmd, ShellState& state);

// The ONE sanctioned way for a builtin to run an external program.
int runProgramForBuiltin(const std::vector<std::string>& argv, ShellState& state, bool interactive);

// The `let` builtin: evaluates each argument as an arithmetic expression.
int builtinLet(const std::vector<std::string>& argv, ShellState& state);

// Evaluates an arithmetic expression directly (with side effects) without shell re-expansion.
long long evalArithExpr(const std::string& expr, ShellState& state);
