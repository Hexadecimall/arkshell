#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Group is `{ list; }` -- a brace group. Same grouping/redirect behaviour as
// Subshell, but it runs in the CURRENT shell (no fork), so `cd`, variable
// assignments and `return` inside it affect the caller.
enum class NodeKind {
    Command, Pipeline, If, While, Until, For, Select, Case, FunctionDef, List, Subshell, Group,
    AnonFunc, TryAlways, Repeat, Time, Coproc
};
enum class JoinOp { None, And, Or, Seq };
enum class CaseTerm { Break, Fallthrough, TestNext }; // `;;`, `;&`, `;;&`

struct Redirect {
    enum class Kind { In, InOut, Out, Append, ErrOut, BothOut, BothAppend, HereDoc, HereString, DupFd } kind;
    std::string target;       // filename for file redirects; BODY for HereDoc; word for HereString
    bool heredocExpand = true; // HereDoc: expand $vars in the body (false for <<'EOF')
    int fd = -1;              // source fd being redirected; -1 = default per kind
    int dupFd = -1;           // DupFd: the fd to duplicate FROM (e.g. `2>&1` -> fd=2, dupFd=1)
    std::string fdVar{};      // Zsh/Bash dynamic fd variable (`{fd}<`, `{fd}>`, `{fd}<&-`)
    std::string dupFdExpr{};  // dynamic dup target (`<&$fd`, `>&"$fd"`)
    bool clobber = false;     // `>|` / `>!` bypasses `set -C` noclobber
    bool moveFd = false;      // `N>&M-` / `N<&M-` dup then close M
};

struct Node {
    NodeKind kind;

    // Command
    std::vector<std::string> words;
    std::vector<Redirect> redirects;

    // Pipeline / List / If (cond,then,else) / While|Until (cond,body) / Subshell|Group(body)
    std::vector<std::unique_ptr<Node>> children;
    std::vector<bool> pipeErr; // Pipeline: pipeErr[i] true when stage i uses `|&`
    bool background = false;
    bool negate = false; // leading `!` -- invert the exit status
    JoinOp joinOp = JoinOp::None;

    // For / Select
    std::string forVar;
    std::vector<std::string> extraForVars; // Zsh multi-var `for k v (a 1 b 2)`
    std::vector<std::string> forWords;

    // Case
    std::string caseWord;
    std::vector<std::pair<std::string, std::unique_ptr<Node>>> caseClauses;
    std::vector<CaseTerm> caseTerms; // parallel to caseClauses

    // FunctionDef / Time / Coproc
    std::string funcName;
    std::vector<std::string> extraFuncNames; // Zsh `function a b c { ... }`
    std::string funcRawBody;                 // raw source text of body for `declare -f`
    std::unique_ptr<Node> funcBody;
    bool timePosix = false;                  // `time -p`
    std::string coprocName;                  // `coproc [NAME] cmd`
    int line = 0;
};
