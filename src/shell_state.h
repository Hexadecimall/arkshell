#pragma once
#include <chrono>
#include <initializer_list>
#include <map>
#include <string>
#include <sys/types.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include "win_compat.h"
#endif
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct Node; // forward-declared; ast.h isn't included here to avoid a cycle
class JobTable; // forward-declared; introduced in Task 17
class History; // forward-declared; owned by main.cpp, used by the `history` builtin

// Sparse ordered indexed array (Bash/Zsh compatible): stores only set integer
// keys in sorted order so `arr[0x0400003f]=1` uses O(1) memory instead of
// allocating 67M empty slots, while keeping dense vector operations ergonomic.
struct SparseArray {
    std::map<long long, std::string> elems;

    SparseArray() = default;
    SparseArray(std::initializer_list<std::string> il) { assignVec(std::vector<std::string>(il)); }
    SparseArray(const std::vector<std::string>& v) { assignVec(v); }
    SparseArray& operator=(const std::vector<std::string>& v) { assignVec(v); return *this; }

    void assignVec(const std::vector<std::string>& v) {
        elems.clear();
        for (size_t i = 0; i < v.size(); i++) elems[(long long)i] = v[i];
    }
    bool empty() const { return elems.empty(); }
    size_t size() const { return elems.size(); }
    void clear() { elems.clear(); }
    long long maxKey() const { return elems.empty() ? -1 : elems.rbegin()->first; }
    long long nextIndex() const { return elems.empty() ? 0 : elems.rbegin()->first + 1; }
    void push_back(std::string v) { elems[nextIndex()] = std::move(v); }
    void append(const std::vector<std::string>& v) { for (const auto& s : v) push_back(s); }
    void append(const SparseArray& other) { for (const auto& [_, s] : other.elems) push_back(s); }
    bool has(long long idx) const { return elems.count(idx) > 0; }
    std::string get(long long idx, bool* found = nullptr) const {
        auto it = elems.find(idx);
        if (it == elems.end()) { if (found) *found = false; return ""; }
        if (found) *found = true;
        return it->second;
    }
    void set(long long idx, std::string v) { elems[idx] = std::move(v); }
    void eraseKey(long long idx) { elems.erase(idx); }
    std::string firstVal() const { return elems.empty() ? std::string() : elems.begin()->second; }
    long long resolveBashIndex(long long idx) const { return idx < 0 ? (maxKey() + 1 + idx) : idx; }
    std::vector<std::string> values() const {
        std::vector<std::string> out;
        out.reserve(elems.size());
        for (const auto& [_, v] : elems) out.push_back(v);
        return out;
    }
    std::vector<long long> indices() const {
        std::vector<long long> out;
        out.reserve(elems.size());
        for (const auto& [k, _] : elems) out.push_back(k);
        return out;
    }
};

struct ShellState {
    std::unordered_map<std::string, std::string> vars;
    std::unordered_map<std::string, SparseArray> arrays; // sparse indexed arrays: a=(x y z) / a[100]=v
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> assocArrays; // declare -A
    std::unordered_set<std::string> readonlyVars;
    std::unordered_set<std::string> exportedVars;
    std::unordered_set<std::string> integerVars;
    std::unordered_set<std::string> lowerVars;     // declare -l (persistent lowercase)
    std::unordered_set<std::string> upperVars;     // declare -u (persistent uppercase)
    std::unordered_set<std::string> unsetLocalVars; // local-declared-but-unset vars in active scope
    std::unordered_map<std::string, std::string> namerefs; // declare -n ref=target

    std::unordered_map<std::string, std::string> aliases;       // name -> replacement text
    std::unordered_map<std::string, std::string> globalAliases; // zsh `alias -g`
    std::unordered_map<std::string, std::string> suffixAliases; // zsh `alias -s`
    std::unordered_map<std::string, std::string> abbrs;         // fish-style live abbreviations
    struct FishAbbr {
        std::string expansion;
        std::string position = "command"; // "command" or "anywhere"
        std::string regexPat;             // optional --regex pattern
        std::string setCursor;            // optional --set-cursor marker (e.g. "%")
        std::string funcName;             // optional --function handler
    };
    std::unordered_map<std::string, FishAbbr> fishAbbrs;
    std::unordered_set<std::string> uniqueArrays;               // zsh `typeset -U`
    std::unordered_map<std::string, std::pair<std::string, std::string>> tiedScalars; // SCALAR -> {arr, sep}
    std::unordered_map<std::string, std::pair<std::string, std::string>> tiedArrays;  // arr -> {SCALAR, sep}
    std::unordered_set<std::string> disabledBuiltins;           // zsh `disable`
    std::unordered_map<std::string, Node*> functions; // non-owning; owner lives in AST-root list
    std::unordered_map<std::string, Node*> funcDefNodes; // FunctionDef nodes (redirects + raw body)
    std::unordered_map<std::string, std::string> funcSources; // formatted/raw body for `declare -f`
    std::unordered_map<std::string, std::string> funcDescriptions; // fish `function -d`
    std::unordered_map<std::string, std::string> funcWraps;        // fish `function -w`
    std::unordered_set<std::string> zshFuncs;         // functions defined in Zsh compat scope (1-indexed arrays)
    std::unordered_set<std::string> fishFuncs;        // functions defined in Fish compat scope (Fish list/set semantics)
    std::unordered_set<std::string> emptyLists;       // fish 0-element lists (`set var` with no values)
    std::unordered_set<std::string> autoloadFuncs;    // zsh `autoload` stubs resolved via fpath
    std::vector<std::string> fpath;                   // zsh autoload search directories
    std::unordered_map<std::string, std::string> zstyles; // zsh `zstyle` key -> value
    std::unordered_map<std::string, std::string> traps;   // signal/event name -> command string
    std::unordered_map<std::string, bool> shellOpts;      // shopt / setopt flags (lowercased)

    struct LocalOptFrame {
        bool active = false;
        bool zshIndexMode = false;
        bool pipefail = false;
        bool errexit = false;
        bool nounset = false;
        bool xtrace = false;
        std::unordered_map<std::string, bool> shellOpts;
    };
    std::vector<LocalOptFrame> localOptScopes;

    std::vector<std::vector<std::string>> argStack;    // positional params per call frame
    std::vector<std::string> funcNameStack;            // Bash FUNCNAME stack (innermost = back())
    std::vector<std::string> sourceStack;              // Bash BASH_SOURCE stack (innermost = back())
    std::vector<int> lineStack;                        // Bash BASH_LINENO stack (innermost = back())
    std::vector<std::string> dirStack;                 // pushd/popd directory stack (top = back())
    std::vector<std::string> fishDirPrev;              // fish prevd history
    std::vector<std::string> fishDirNext;              // fish nextd history
    std::vector<int> pipestatus;                       // last pipeline stage exit statuses

    // `return` control flow: the return builtin sets returnFlag+returnStatus;
    // runList and the loop/if executors stop when it's set, and callFunction
    // consumes it (converting it back into the call's status).
    bool returnFlag = false;
    int returnStatus = 0;

    // Shell option flags (`set -o pipefail`, `set -e`, `set -u`, `set -x`, etc.).
    bool pipefail = false;
    bool errexit = false;
    bool nounset = false;
    bool xtrace = false;
    bool optNoglob = false;      // set -f / noglob
    bool optNoclobber = false;   // set -C / noclobber
    bool optAllexport = false;   // set -a / allexport
    bool optErrtrace = false;    // set -E / errtrace
    bool optFunctrace = false;   // set -T / functrace
    bool optBraceexpand = true;  // set -B / braceexpand (default on)
    bool optMonitor = false;     // set -m / monitor
    bool optHashall = true;      // set -h / hashall (default on)
    bool optEmacs = true;        // set -o emacs (default on)
    bool optVi = false;          // set -o vi
    bool optHistory = false;     // set -o history (default on in interactive shells)
    bool optPosix = false;       // set -o posix
    bool zshIndexMode = false;   // 1-indexed array lookup when in zsh emulation scope
    bool fishMode = false;       // active inside Fish script / Fish function / Fish eval
    bool inInteractive = false;
    bool isLoginShell = false;
    bool inCmdSubst = false;
    int fishBlockEventsDepth = 0; // fish `block -l` / `block -g`
    long lastCmdDurationMs = 0;   // fish $CMD_DURATION

    std::string formatOptionFlags() const {
        std::string flags;
        if (optAllexport) flags += 'a';
        if (optBraceexpand) flags += 'B';
        if (optNoclobber) flags += 'C';
        if (errexit) flags += 'e';
        if (optErrtrace) flags += 'E';
        if (optNoglob) flags += 'f';
        if (optHashall) flags += 'h';
        if (inInteractive) flags += 'i';
        if (optMonitor || inInteractive) flags += 'm';
        if (optFunctrace) flags += 'T';
        if (nounset) flags += 'u';
        if (xtrace) flags += 'x';
        if (inInteractive) flags += 's';
        return flags;
    }

    // `break` / `continue` loop control: the builtins set this; runList stops
    // the current statement list when it's non-None, and the while/for
    // executors consume it (Break exits the loop, Continue skips to the next
    // iteration). loopCtlLevels supports `break N` / `continue N`.
    enum class LoopCtl { None, Break, Continue } loopCtl = LoopCtl::None;
    int loopCtlLevels = 0;
    int loopDepth = 0; // active for/while/until/select nesting; break/continue no-op at 0

    // `local` variable scopes -- one per active function call. Each records a
    // name's prior scalar/array/assoc state so the variable is restored on return.
    struct SavedVar {
        bool existed = false;
        std::string value;
        bool hadEnv = false;
        std::string envValue;
        bool hadArray = false;
        SparseArray arrayVal;
        bool hadAssoc = false;
        std::unordered_map<std::string, std::string> assocVal;
        bool wasExported = false;
        bool wasReadonly = false;
        bool wasInteger = false;
        bool wasLower = false;
        bool wasUpper = false;
        bool wasUnsetLocal = false;
        bool wasEmptyList = false;
        bool wasUnique = false;
        bool hadNameref = false;
        std::string namerefVal;
        bool unlocaled = false; // set when `unset` exposes outer scope inside a function (`ble/util/unlocal`)
    };
    std::vector<std::unordered_map<std::string, SavedVar>> localScopes;

    size_t getoptsCharPos = 1;
    long getoptsLastOptind = -1;
    bool hasCmdSubStatus = false;
    int lastCmdSubStatus = 0;
    bool nounsetTriggered = false;
    int subshellDepth = 0;
    int currentLine = 1;
    std::string bashCommand;
    std::string lastArg;
    std::string bashExecString;

    int lastStatus = 0;
    pid_t lastBgPid = 0;
    std::unordered_map<pid_t, int> reapedChildStatus;
    pid_t rootPid = ::getpid();
    std::string scriptName = "ark";
    std::string cwd;
    JobTable* jobs = nullptr;       // non-owning; owned by main.cpp
    History* history = nullptr;     // non-owning; owned by main.cpp (for `history`)
    std::string histPath;           // path to the shared history file
    std::chrono::steady_clock::time_point startTime = std::chrono::steady_clock::now();
};
