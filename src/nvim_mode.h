#pragma once
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct ShellState;

namespace arknvim {

enum class Mode {
    Insert,
    Normal,
    Visual,
    VisualLine,
    Replace,
};

enum class Action {
    None,        // handled internally
    Passthrough, // let Insert-mode line editor process the key
    AcceptLine,  // submit current buffer
    HistPrev,    // k / Up
    HistNext,    // j / Down
    HistFirst,   // gg
    HistLast,    // G
    OpenSearch,  // / or ? -> Ark floating fuzzy history search
    OpenEditor,  // vv / Ctrl-X Ctrl-E -> edit buffer in $VISUAL/$EDITOR/nvim
    CancelLine,  // Ctrl-C
};

struct Snapshot {
    std::string buf;
    size_t cursor = 0;
};

struct Engine {
    Mode mode = Mode::Insert;
    std::string yankReg;
    bool yankLinewise = false;
    size_t visualAnchor = 0;

    // Pending operator / count / multi-key state
    int count = 0;          // 0 means unspecified (effective count = 1)
    char pendingOp = 0;     // 'd', 'c', 'y', 'r', 'g', 'f', 'F', 't', 'T'
    char pendingObj = 0;    // 'i' or 'a'
    char lastFindOp = 0;    // 'f', 'F', 't', 'T'
    char lastFindChar = 0;

    // Dot-repeat buffer (last Normal-mode edit key sequence)
    std::vector<char> curEditKeys;
    std::vector<char> lastEditKeys;
    bool recordingEdit = false;
    bool replayingDot = false;

    // Replace mode restore stack (byte offset, replaced UTF-8 char or "" if appended)
    std::vector<std::pair<size_t, std::string>> replaceHistory;

    // Undo / Redo stacks
    std::vector<Snapshot> undoStack;
    std::vector<Snapshot> redoStack;

    void resetForNewLine();
    void enterNormal(const std::string& buf, size_t& cursor);
    void enterInsert(const std::string& buf, size_t& cursor, bool appendAfter = false);
    void pushUndo(const std::string& buf, size_t cursor);
    bool undo(std::string& buf, size_t& cursor);
    bool redo(std::string& buf, size_t& cursor);

    // Returns true and inclusive byte range [lo, hi] (byte start of last selected char)
    // when in Visual or VisualLine mode and buffer is non-empty.
    bool visualRange(const std::string& buf, size_t cursor, size_t& lo, size_t& hi) const;

    Action handleKey(char c, std::string& buf, size_t& cursor, bool& dirty);
    Action handleArrow(char dir /*'A','B','C','D'*/, std::string& buf, size_t& cursor, bool& dirty);

    const char* modeName() const;
    const char* cursorShapeSeq() const;
    std::string statusBadge() const;

private:
    void clearPending();
    void clampNormalCursor(const std::string& buf, size_t& cursor) const;
    void finishNormalEdit();
    bool applyRangeOp(char op, size_t start, size_t endExcl, std::string& buf, size_t& cursor, bool linewise = false);
    bool resolveMotion(char key, char extra, int cnt, char forOp,
                       const std::string& buf, size_t cursor,
                       size_t& outTarget, bool& outInclusive) const;
    bool resolveTextObject(char scope /*'i'|'a'*/, char obj,
                           const std::string& buf, size_t cursor,
                           size_t& outStart, size_t& outEndExcl) const;
};

// True when Neovim modal editing is enabled via `set -o nvim` / `set -o vi`,
// `setopt nvim|vi`, `bindkey -v`, or `ARK_EDIT_MODE=nvim|vi`.
bool isNvimEditModeEnabled(const ShellState* state);

// Launch $VISUAL / $EDITOR / nvim (falling back to vim/vi/nano/notepad) on a
// temporary file pre-populated with `initialBuf`, returning the edited buffer.
std::optional<std::string> editBufferInExternalEditor(const std::string& initialBuf);

} // namespace arknvim
