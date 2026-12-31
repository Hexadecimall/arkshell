#pragma once
#include "shell_state.h"
#include <functional>
#include <string>
#include <utility>
#include <vector>

std::string expandWord(const std::string& word, const ShellState& state);
std::string expandWordMut(const std::string& word, ShellState& state);
std::vector<std::string> expandWords(const std::vector<std::string>& words, ShellState& state,
                                     bool disableGlob = false, bool allowDeclNoSplit = false);

// Expands ONE word to a single string with full expansion (parameters,
// command substitution, tilde, arithmetic) and quote handling, but WITHOUT
// word-splitting or globbing. Strips quote sentinels cleanly.
std::string expandNoSplit(const std::string& word, ShellState& state);

// Parses the inner body of an array literal `(...)` (the text following '\x1c')
// into expanded elements for an indexed array.
std::vector<std::string> parseArrayLiteral(const std::string& rawBody, ShellState& state);
SparseArray parseSparseArrayLiteral(const std::string& rawBody, ShellState& state);

// Parses the inner body of an associative array literal `([k1]=v1 [k2]="v 2")`
// into key-value pairs.
std::vector<std::pair<std::string, std::string>> parseAssocLiteral(const std::string& rawBody, ShellState& state);

// Resolve a variable name through nameref chains (declare -n).
std::string resolveNameref(const std::string& name, const ShellState& state);

// Read a scalar variable value (checks special dynamic vars like RANDOM/SECONDS/status,
// arrays element 0, vars map, and process env).
std::string getScalarVar(const std::string& name, const ShellState& state);

// The executor provides the real implementation: run `cmd` in a subshell using
// the active `state` (updating `mutState`'s lastCmdSubStatus when non-null).
using CaptureHook = std::function<std::string(const std::string&, const ShellState&, ShellState*)>;
void setCaptureHook(CaptureHook hook);
inline void setCaptureHook(std::nullptr_t) { setCaptureHook(CaptureHook{}); }
inline void setCaptureHook(std::function<std::string(const std::string&)> simpleHook) {
    if (!simpleHook) { setCaptureHook(CaptureHook{}); return; }
    setCaptureHook(CaptureHook([fn = std::move(simpleHook)](const std::string& cmd, const ShellState&, ShellState*) {
        return fn(cmd);
    }));
}

// Zsh-extended glob matcher: supports standard fnmatch plus Zsh `<->` / `<M-N>`
// numeric ranges, `(#i)` case-insensitive prefix, and `(a|b)` alternation.
bool zshGlobMatch(const std::string& pattern, const std::string& text);

// Sync tied scalar <-> array pairs (`PATH` <-> `path`, `FPATH` <-> `fpath`, `typeset -T`).
void syncTiedScalarToArray(const std::string& scalarName, ShellState& state);
void syncTiedArrayToScalar(const std::string& arrayName, ShellState& state);
void dedupArrayIfUnique(const std::string& arrayName, ShellState& state);

// The executor owns the inherited pipe endpoints (and `=(cmd)` temp files) for the enclosing command.
using ProcessSubstitutionHook = std::function<std::string(const std::string&, char, const ShellState&)>;
void setProcessSubstitutionHook(ProcessSubstitutionHook hook);
