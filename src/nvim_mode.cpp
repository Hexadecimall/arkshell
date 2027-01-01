#include "nvim_mode.h"
#include "platform.h"
#include "shell_state.h"
#include "win_compat.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace arknvim {
namespace {

size_t utf8Prev(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    size_t p = std::min(pos, s.size()) - 1;
    while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80) p--;
    return p;
}

size_t utf8Next(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t p = pos + 1;
    while (p < s.size() && ((unsigned char)s[p] & 0xC0) == 0x80) p++;
    return p;
}

size_t lastCharStart(const std::string& s) {
    if (s.empty()) return 0;
    return utf8Prev(s, s.size());
}

// 0 = whitespace, 1 = keyword [A-Za-z0-9_], 2 = punctuation/symbol
int charClass(unsigned char c, bool bigWord) {
    if (std::isspace(c)) return 0;
    if (bigWord) return 1;
    if (std::isalnum(c) || c == '_' || c >= 0x80) return 1;
    return 2;
}

size_t lineStartOf(const std::string& s, size_t pos) {
    size_t p = std::min(pos, s.size());
    while (p > 0 && s[p - 1] != '\n') p--;
    return p;
}

size_t lineEndOf(const std::string& s, size_t pos) {
    size_t p = std::min(pos, s.size());
    while (p < s.size() && s[p] != '\n') p++;
    return p;
}

size_t moveWordForward(const std::string& s, size_t pos, int count, bool bigWord) {
    size_t p = pos;
    for (int k = 0; k < count && p < s.size(); k++) {
        int cls = charClass((unsigned char)s[p], bigWord);
        if (cls != 0) {
            while (p < s.size() && charClass((unsigned char)s[p], bigWord) == cls) p = utf8Next(s, p);
        }
        while (p < s.size() && charClass((unsigned char)s[p], bigWord) == 0) p = utf8Next(s, p);
    }
    return p;
}

size_t moveWordEnd(const std::string& s, size_t pos, int count, bool bigWord) {
    if (s.empty()) return 0;
    size_t p = std::min(pos, lastCharStart(s));
    for (int k = 0; k < count; k++) {
        size_t nx = utf8Next(s, p);
        if (nx >= s.size()) return lastCharStart(s);
        p = nx;
        while (p < s.size() && charClass((unsigned char)s[p], bigWord) == 0) p = utf8Next(s, p);
        if (p >= s.size()) return lastCharStart(s);
        int cls = charClass((unsigned char)s[p], bigWord);
        while (true) {
            size_t peek = utf8Next(s, p);
            if (peek >= s.size() || charClass((unsigned char)s[peek], bigWord) != cls) break;
            p = peek;
        }
    }
    return p;
}

size_t moveWordBackward(const std::string& s, size_t pos, int count, bool bigWord) {
    size_t p = std::min(pos, s.size());
    for (int k = 0; k < count && p > 0; k++) {
        p = utf8Prev(s, p);
        while (p > 0 && charClass((unsigned char)s[p], bigWord) == 0) p = utf8Prev(s, p);
        int cls = charClass((unsigned char)s[p], bigWord);
        while (p > 0) {
            size_t pr = utf8Prev(s, p);
            if (charClass((unsigned char)s[pr], bigWord) != cls) break;
            p = pr;
        }
    }
    return p;
}

std::optional<size_t> findCharOnLine(const std::string& s, size_t pos, char op, char ch, int count) {
    size_t ls = lineStartOf(s, pos);
    size_t le = lineEndOf(s, pos);
    bool forward = (op == 'f' || op == 't');
    bool till = (op == 't' || op == 'T');
    size_t p = pos;
    for (int k = 0; k < count; k++) {
        bool found = false;
        if (forward) {
            size_t scan = utf8Next(s, p);
            if (till && k == 0 && scan < le && s[scan] == ch) scan = utf8Next(s, scan);
            while (scan < le) {
                if (s[scan] == ch) { p = scan; found = true; break; }
                scan = utf8Next(s, scan);
            }
        } else {
            if (p <= ls) return std::nullopt;
            size_t scan = utf8Prev(s, p);
            if (till && k == 0 && scan > ls && s[scan] == ch) scan = utf8Prev(s, scan);
            while (true) {
                if (s[scan] == ch) { p = scan; found = true; break; }
                if (scan <= ls) break;
                scan = utf8Prev(s, scan);
            }
        }
        if (!found) return std::nullopt;
    }
    if (till) {
        if (forward) p = utf8Prev(s, p);
        else p = utf8Next(s, p);
    }
    return p;
}

std::optional<size_t> findMatchingBracket(const std::string& s, size_t pos) {
    if (s.empty() || pos >= s.size()) return std::nullopt;
    auto isOpen = [](char c) { return c == '(' || c == '[' || c == '{'; };
    auto isClose = [](char c) { return c == ')' || c == ']' || c == '}'; };
    auto pairOf = [](char c) -> char {
        switch (c) {
            case '(': return ')'; case ')': return '(';
            case '[': return ']'; case ']': return '[';
            case '{': return '}'; case '}': return '{';
            default: return 0;
        }
    };
    size_t p = pos;
    size_t le = lineEndOf(s, pos);
    while (p < le && !isOpen(s[p]) && !isClose(s[p])) p++;
    if (p >= le) return std::nullopt;
    char ch = s[p];
    char match = pairOf(ch);
    int depth = 0;
    if (isOpen(ch)) {
        for (size_t i = p; i < s.size(); i++) {
            if (s[i] == ch) depth++;
            else if (s[i] == match && --depth == 0) return i;
        }
    } else {
        for (size_t i = p + 1; i-- > 0; ) {
            if (s[i] == ch) depth++;
            else if (s[i] == match && --depth == 0) return i;
        }
    }
    return std::nullopt;
}

std::string toLowerCopy(std::string s) {
    for (char& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

} // namespace

void Engine::resetForNewLine() {
    mode = Mode::Insert;
    clearPending();
    undoStack.clear();
    redoStack.clear();
    replaceHistory.clear();
    curEditKeys.clear();
    recordingEdit = false;
    replayingDot = false;
    visualAnchor = 0;
}

void Engine::clearPending() {
    count = 0;
    pendingOp = 0;
    pendingObj = 0;
}

void Engine::clampNormalCursor(const std::string& buf, size_t& cursor) const {
    if (buf.empty()) {
        cursor = 0;
        return;
    }
    if (cursor >= buf.size()) cursor = lastCharStart(buf);
}

void Engine::enterNormal(const std::string& buf, size_t& cursor) {
    if (mode == Mode::Insert && cursor > 0) {
        size_t ls = lineStartOf(buf, cursor);
        if (cursor > ls) cursor = utf8Prev(buf, cursor);
    }
    mode = Mode::Normal;
    clearPending();
    replaceHistory.clear();
    clampNormalCursor(buf, cursor);
}

void Engine::enterInsert(const std::string& buf, size_t& cursor, bool appendAfter) {
    mode = Mode::Insert;
    clearPending();
    replaceHistory.clear();
    if (appendAfter && !buf.empty() && cursor < buf.size()) {
        cursor = utf8Next(buf, cursor);
    }
    if (cursor > buf.size()) cursor = buf.size();
}

void Engine::pushUndo(const std::string& buf, size_t cursor) {
    if (!undoStack.empty() && undoStack.back().buf == buf && undoStack.back().cursor == cursor) return;
    undoStack.push_back({buf, cursor});
    if (undoStack.size() > 200) undoStack.erase(undoStack.begin());
    redoStack.clear();
}

bool Engine::undo(std::string& buf, size_t& cursor) {
    if (undoStack.empty()) return false;
    redoStack.push_back({buf, cursor});
    Snapshot s = std::move(undoStack.back());
    undoStack.pop_back();
    buf = std::move(s.buf);
    cursor = s.cursor;
    clampNormalCursor(buf, cursor);
    return true;
}

bool Engine::redo(std::string& buf, size_t& cursor) {
    if (redoStack.empty()) return false;
    undoStack.push_back({buf, cursor});
    Snapshot s = std::move(redoStack.back());
    redoStack.pop_back();
    buf = std::move(s.buf);
    cursor = s.cursor;
    clampNormalCursor(buf, cursor);
    return true;
}

bool Engine::visualRange(const std::string& buf, size_t cursor, size_t& lo, size_t& hi) const {
    if (buf.empty()) return false;
    if (mode == Mode::VisualLine) {
        size_t a = std::min(visualAnchor, lastCharStart(buf));
        size_t b = std::min(cursor, lastCharStart(buf));
        size_t l1 = lineStartOf(buf, std::min(a, b));
        size_t l2 = lineEndOf(buf, std::max(a, b));
        lo = l1;
        hi = (l2 > l1) ? utf8Prev(buf, l2) : l1;
        return true;
    }
    if (mode == Mode::Visual) {
        size_t a = std::min(visualAnchor, lastCharStart(buf));
        size_t b = std::min(cursor, lastCharStart(buf));
        lo = std::min(a, b);
        hi = std::max(a, b);
        return true;
    }
    return false;
}

void Engine::finishNormalEdit() {
    if (recordingEdit && !replayingDot && !curEditKeys.empty()) {
        lastEditKeys = curEditKeys;
    }
    curEditKeys.clear();
    recordingEdit = false;
}

bool Engine::applyRangeOp(char op, size_t start, size_t endExcl, std::string& buf, size_t& cursor, bool linewise) {
    if (start > buf.size()) start = buf.size();
    if (endExcl > buf.size()) endExcl = buf.size();
    if (endExcl < start) std::swap(start, endExcl);
    yankReg = buf.substr(start, endExcl - start);
    yankLinewise = linewise;
    if (op == 'y') {
        cursor = start;
        clampNormalCursor(buf, cursor);
        return true;
    }
    pushUndo(buf, cursor);
    buf.erase(start, endExcl - start);
    cursor = start;
    if (op == 'c') {
        mode = Mode::Insert;
    } else {
        mode = Mode::Normal;
        clampNormalCursor(buf, cursor);
    }
    return true;
}

bool Engine::resolveMotion(char key, char extra, int cnt, char forOp,
                           const std::string& buf, size_t cursor,
                           size_t& outTarget, bool& outInclusive) const {
    outInclusive = false;
    if (buf.empty()) {
        outTarget = 0;
        return true;
    }
    switch (key) {
        case 'h': {
            size_t p = cursor;
            for (int i = 0; i < cnt && p > 0; i++) p = utf8Prev(buf, p);
            outTarget = p;
            return true;
        }
        case 'l': {
            size_t p = cursor;
            size_t lim = (forOp != 0) ? buf.size() : lastCharStart(buf);
            for (int i = 0; i < cnt && p < lim; i++) p = utf8Next(buf, p);
            outTarget = std::min(p, lim);
            return true;
        }
        case '0':
            outTarget = lineStartOf(buf, cursor);
            return true;
        case '^': {
            size_t p = lineStartOf(buf, cursor);
            size_t le = lineEndOf(buf, cursor);
            while (p < le && (buf[p] == ' ' || buf[p] == '\t')) p++;
            outTarget = (p < le) ? p : lineStartOf(buf, cursor);
            return true;
        }
        case '$': {
            size_t le = lineEndOf(buf, cursor);
            outTarget = (le > lineStartOf(buf, cursor)) ? utf8Prev(buf, le) : le;
            outInclusive = true;
            return true;
        }
        case 'w':
        case 'W': {
            bool big = (key == 'W');
            // Neovim/Vim special rule: `cw` / `cW` changes to end of word without eating trailing whitespace
            if (forOp == 'c' && cursor < buf.size() && charClass((unsigned char)buf[cursor], big) != 0) {
                outTarget = moveWordEnd(buf, cursor, cnt, big);
                outInclusive = true;
                return true;
            }
            outTarget = moveWordForward(buf, cursor, cnt, big);
            return true;
        }
        case 'e':
        case 'E':
            outTarget = moveWordEnd(buf, cursor, cnt, key == 'E');
            outInclusive = true;
            return true;
        case 'b':
        case 'B':
            outTarget = moveWordBackward(buf, cursor, cnt, key == 'B');
            return true;
        case 'f':
        case 'F':
        case 't':
        case 'T': {
            auto f = findCharOnLine(buf, cursor, key, extra, cnt);
            if (!f) return false;
            outTarget = *f;
            outInclusive = (key == 'f' || key == 't');
            return true;
        }
        case '%': {
            auto m = findMatchingBracket(buf, cursor);
            if (!m) return false;
            outTarget = *m;
            outInclusive = true;
            return true;
        }
        default:
            return false;
    }
}

bool Engine::resolveTextObject(char scope, char obj,
                               const std::string& buf, size_t cursor,
                               size_t& outStart, size_t& outEndExcl) const {
    if (buf.empty()) return false;
    bool around = (scope == 'a');
    size_t cur = std::min(cursor, lastCharStart(buf));

    if (obj == 'w' || obj == 'W') {
        bool big = (obj == 'W');
        int cls = charClass((unsigned char)buf[cur], big);
        size_t st = cur;
        while (st > 0) {
            size_t pr = utf8Prev(buf, st);
            if (charClass((unsigned char)buf[pr], big) != cls) break;
            st = pr;
        }
        size_t en = utf8Next(buf, cur);
        while (en < buf.size() && charClass((unsigned char)buf[en], big) == cls) en = utf8Next(buf, en);
        if (around && cls != 0) {
            size_t en2 = en;
            while (en2 < buf.size() && charClass((unsigned char)buf[en2], big) == 0 && buf[en2] != '\n')
                en2 = utf8Next(buf, en2);
            if (en2 > en) en = en2;
            else {
                while (st > 0 && charClass((unsigned char)buf[utf8Prev(buf, st)], big) == 0 && buf[utf8Prev(buf, st)] != '\n')
                    st = utf8Prev(buf, st);
            }
        }
        outStart = st;
        outEndExcl = en;
        return outEndExcl > outStart;
    }

    if (obj == '"' || obj == '\'' || obj == '`') {
        size_t ls = lineStartOf(buf, cur);
        size_t le = lineEndOf(buf, cur);
        std::vector<size_t> qs;
        for (size_t i = ls; i < le; i++) {
            if (buf[i] == obj && (i == ls || buf[i - 1] != '\\')) qs.push_back(i);
        }
        for (size_t k = 0; k + 1 < qs.size(); k += 2) {
            size_t q1 = qs[k], q2 = qs[k + 1];
            if ((cur >= q1 && cur <= q2) || q1 >= cur) {
                outStart = around ? q1 : (q1 + 1);
                outEndExcl = around ? (q2 + 1) : q2;
                return true;
            }
        }
        return false;
    }

    char openC = 0, closeC = 0;
    if (obj == '(' || obj == ')' || obj == 'b') { openC = '('; closeC = ')'; }
    else if (obj == '[' || obj == ']') { openC = '['; closeC = ']'; }
    else if (obj == '{' || obj == '}' || obj == 'B') { openC = '{'; closeC = '}'; }
    if (openC) {
        // Find innermost enclosing (openC, closeC) around cur, or next forward pair
        size_t openPos = std::string::npos;
        int depth = 0;
        for (size_t i = cur + 1; i-- > 0; ) {
            if (buf[i] == closeC && i != cur) depth++;
            else if (buf[i] == openC) {
                if (depth == 0) { openPos = i; break; }
                depth--;
            }
        }
        if (openPos == std::string::npos) {
            size_t f = buf.find(openC, cur);
            if (f != std::string::npos) openPos = f;
        }
        if (openPos == std::string::npos) return false;
        depth = 0;
        for (size_t i = openPos; i < buf.size(); i++) {
            if (buf[i] == openC) depth++;
            else if (buf[i] == closeC && --depth == 0) {
                outStart = around ? openPos : (openPos + 1);
                outEndExcl = around ? (i + 1) : i;
                return true;
            }
        }
    }
    return false;
}

Action Engine::handleArrow(char dir, std::string& buf, size_t& cursor, bool& dirty) {
    if (mode == Mode::Insert || mode == Mode::Replace) return Action::Passthrough;
    int cnt = std::max(1, count);
    clearPending();
    if (dir == 'A') return Action::HistPrev;
    if (dir == 'B') return Action::HistNext;
    size_t target = cursor;
    bool inc = false;
    char key = (dir == 'D') ? 'h' : 'l';
    if (resolveMotion(key, 0, cnt, 0, buf, cursor, target, inc)) {
        cursor = target;
        dirty = true;
    }
    return Action::None;
}

Action Engine::handleKey(char c, std::string& buf, size_t& cursor, bool& dirty) {
    // Replace mode
    if (mode == Mode::Replace) {
        if (c == '\x1b') {
            enterNormal(buf, cursor);
            dirty = true;
            return Action::None;
        }
        if (c == '\r' || c == '\n') {
            mode = Mode::Insert;
            return Action::AcceptLine;
        }
        if (c == 3) return Action::CancelLine;
        if (c == 127 || c == 8) {
            if (!replaceHistory.empty()) {
                auto [pos, orig] = replaceHistory.back();
                replaceHistory.pop_back();
                if (pos < buf.size()) {
                    size_t nx = utf8Next(buf, pos);
                    if (orig.empty()) buf.erase(pos, nx - pos);
                    else buf.replace(pos, nx - pos, orig);
                    cursor = pos;
                    dirty = true;
                }
            }
            return Action::None;
        }
        if ((unsigned char)c >= 32) {
            if (replaceHistory.empty()) pushUndo(buf, cursor);
            if (cursor < buf.size() && buf[cursor] != '\n') {
                size_t nx = utf8Next(buf, cursor);
                replaceHistory.push_back({cursor, buf.substr(cursor, nx - cursor)});
                buf.replace(cursor, nx - cursor, 1, c);
                cursor++;
            } else {
                replaceHistory.push_back({cursor, ""});
                buf.insert(cursor, 1, c);
                cursor++;
            }
            dirty = true;
            return Action::None;
        }
        return Action::None;
    }

    if (mode == Mode::Insert) {
        return Action::Passthrough;
    }

    // Normal / Visual / VisualLine mode
    if (c == 3) { // Ctrl-C
        if (mode == Mode::Visual || mode == Mode::VisualLine) {
            mode = Mode::Normal;
            clearPending();
            dirty = true;
            return Action::None;
        }
        return Action::CancelLine;
    }

    if (c == '\x1b') {
        mode = Mode::Normal;
        clearPending();
        clampNormalCursor(buf, cursor);
        dirty = true;
        return Action::None;
    }

    if (c == '\r' || c == '\n') {
        mode = Mode::Insert;
        clearPending();
        return Action::AcceptLine;
    }

    if (recordingEdit && !replayingDot) curEditKeys.push_back(c);

    // 1. Pending single-char argument (`r`, `f`, `F`, `t`, `T`)
    if (pendingOp == 'r') {
        int cnt = std::max(1, count);
        clearPending();
        if (!buf.empty() && (unsigned char)c >= 32) {
            pushUndo(buf, cursor);
            size_t p = cursor;
            for (int k = 0; k < cnt && p < buf.size() && buf[p] != '\n'; k++) {
                size_t nx = utf8Next(buf, p);
                buf.replace(p, nx - p, 1, c);
                p++;
            }
            if (p > cursor) cursor = p - 1;
            dirty = true;
            finishNormalEdit();
        }
        return Action::None;
    }

    if (pendingOp == 'f' || pendingOp == 'F' || pendingOp == 't' || pendingOp == 'T') {
        char fop = pendingOp;
        int cnt = std::max(1, count);
        lastFindOp = fop;
        lastFindChar = c;
        pendingOp = 0;
        count = 0;
        size_t target = cursor;
        bool inc = false;
        if (resolveMotion(fop, c, cnt, 0, buf, cursor, target, inc)) {
            cursor = target;
            dirty = true;
        }
        return Action::None;
    }

    // 2. Pending text-object target after `d`/`c`/`y` + `i`/`a` (or Visual + `i`/`a`)
    if (pendingObj != 0) {
        char scope = pendingObj;
        char op = pendingOp;
        clearPending();
        size_t st = 0, en = 0;
        if (resolveTextObject(scope, c, buf, cursor, st, en)) {
            if (mode == Mode::Visual || mode == Mode::VisualLine) {
                mode = Mode::Visual;
                visualAnchor = st;
                cursor = (en > st) ? utf8Prev(buf, en) : st;
                dirty = true;
            } else if (op != 0) {
                applyRangeOp(op, st, en, buf, cursor);
                dirty = true;
                if (op != 'y') finishNormalEdit();
            }
        }
        return Action::None;
    }

    // 3. Pending `g` prefix (`gg`, `ge`)
    if (pendingOp == 'g') {
        clearPending();
        if (c == 'g') return Action::HistFirst;
        if (c == 'e') {
            cursor = moveWordBackward(buf, cursor, 1, false);
            dirty = true;
        }
        return Action::None;
    }

    // 4. Visual / VisualLine actions
    if (mode == Mode::Visual || mode == Mode::VisualLine) {
        // `vv` right at anchor opens external Neovim editor!
        if (c == 'v' && mode == Mode::Visual && cursor == visualAnchor) {
            mode = Mode::Normal;
            clearPending();
            dirty = true;
            return Action::OpenEditor;
        }
        if ((c == 'v' && mode == Mode::Visual) || (c == 'V' && mode == Mode::VisualLine)) {
            mode = Mode::Normal;
            clearPending();
            dirty = true;
            return Action::None;
        }
        if (c == 'V') { mode = Mode::VisualLine; dirty = true; return Action::None; }
        if (c == 'v') { mode = Mode::Visual; dirty = true; return Action::None; }
        if (c == 'i' || c == 'a') { pendingObj = c; return Action::None; }
        if (c == 'd' || c == 'x' || c == 'c' || c == 's' || c == 'y' || c == '~') {
            size_t lo = 0, hi = 0;
            if (visualRange(buf, cursor, lo, hi)) {
                size_t en = utf8Next(buf, hi);
                if (c == '~') {
                    pushUndo(buf, cursor);
                    for (size_t i = lo; i < en; i++) {
                        unsigned char ch = (unsigned char)buf[i];
                        if (std::islower(ch)) buf[i] = (char)std::toupper(ch);
                        else if (std::isupper(ch)) buf[i] = (char)std::tolower(ch);
                    }
                    mode = Mode::Normal;
                    cursor = lo;
                    dirty = true;
                } else {
                    char op = (c == 'c' || c == 's') ? 'c' : (c == 'y' ? 'y' : 'd');
                    applyRangeOp(op, lo, en, buf, cursor, mode == Mode::VisualLine);
                    dirty = true;
                }
            }
            clearPending();
            return Action::None;
        }
        // Fall through to motions below to extend visual selection!
    }

    // 5. Numeric count prefix (`1`-`9`, or `0` when count already started)
    if (c >= '1' && c <= '9') {
        count = std::min(999, count * 10 + (c - '0'));
        return Action::None;
    }
    if (c == '0' && count > 0) {
        count = std::min(999, count * 10);
        return Action::None;
    }

    int cnt = std::max(1, count);

    // 6. Operator-pending (`d`, `c`, `y`) waiting for motion / doubled-op / text-object
    if (pendingOp == 'd' || pendingOp == 'c' || pendingOp == 'y') {
        char op = pendingOp;
        if (c == 'i' || c == 'a') {
            pendingObj = c;
            return Action::None;
        }
        if (c == op) { // dd, cc, yy -> whole line
            clearPending();
            size_t ls = lineStartOf(buf, cursor);
            size_t le = lineEndOf(buf, cursor);
            if (op == 'd' && le < buf.size() && buf[le] == '\n') le++;
            else if (op == 'd' && ls > 0 && buf[ls - 1] == '\n' && le == buf.size()) ls--;
            applyRangeOp(op, ls, le, buf, cursor, true);
            dirty = true;
            if (op != 'y') finishNormalEdit();
            return Action::None;
        }
        // Operator + f/F/t/T needs next char; handle inline by storing composite op? Keep simple:
        // Handle direct motions right now
        size_t target = cursor;
        bool inc = false;
        if (resolveMotion(c, 0, cnt, op, buf, cursor, target, inc)) {
            clearPending();
            size_t st = std::min(cursor, target);
            size_t en = std::max(cursor, target);
            if (inc && en < buf.size()) en = utf8Next(buf, en);
            applyRangeOp(op, st, en, buf, cursor);
            dirty = true;
            if (op != 'y') finishNormalEdit();
            return Action::None;
        }
        clearPending();
        curEditKeys.clear();
        recordingEdit = false;
        return Action::None;
    }

    // 7. Standalone Normal commands
    switch (c) {
        case 'i':
            clearPending();
            enterInsert(buf, cursor, false);
            dirty = true;
            return Action::None;
        case 'I': {
            clearPending();
            size_t p = lineStartOf(buf, cursor);
            size_t le = lineEndOf(buf, cursor);
            while (p < le && (buf[p] == ' ' || buf[p] == '\t')) p++;
            cursor = p;
            enterInsert(buf, cursor, false);
            dirty = true;
            return Action::None;
        }
        case 'a':
            clearPending();
            enterInsert(buf, cursor, true);
            dirty = true;
            return Action::None;
        case 'A':
            clearPending();
            cursor = lineEndOf(buf, cursor);
            enterInsert(buf, cursor, false);
            dirty = true;
            return Action::None;
        case 'o': {
            clearPending();
            pushUndo(buf, cursor);
            size_t le = lineEndOf(buf, cursor);
            buf.insert(le, 1, '\n');
            cursor = le + 1;
            enterInsert(buf, cursor, false);
            dirty = true;
            return Action::None;
        }
        case 'O': {
            clearPending();
            pushUndo(buf, cursor);
            size_t ls = lineStartOf(buf, cursor);
            buf.insert(ls, 1, '\n');
            cursor = ls;
            enterInsert(buf, cursor, false);
            dirty = true;
            return Action::None;
        }
        case 'R':
            clearPending();
            replaceHistory.clear();
            mode = Mode::Replace;
            dirty = true;
            return Action::None;
        case 'v':
            clearPending();
            mode = Mode::Visual;
            visualAnchor = cursor;
            dirty = true;
            return Action::None;
        case 'V':
            clearPending();
            mode = Mode::VisualLine;
            visualAnchor = cursor;
            dirty = true;
            return Action::None;
        case 'd':
        case 'c':
        case 'y':
            if (c != 'y' && !replayingDot) {
                recordingEdit = true;
                curEditKeys = {c};
            }
            pendingOp = c;
            return Action::None;
        case 'r':
            if (!replayingDot) {
                recordingEdit = true;
                curEditKeys = {'r'};
            }
            pendingOp = 'r';
            return Action::None;
        case 'f':
        case 'F':
        case 't':
        case 'T':
        case 'g':
            pendingOp = c;
            return Action::None;
        case ';':
        case ',': {
            clearPending();
            if (lastFindOp != 0) {
                char op = lastFindOp;
                if (c == ',') {
                    if (op == 'f') op = 'F';
                    else if (op == 'F') op = 'f';
                    else if (op == 't') op = 'T';
                    else if (op == 'T') op = 't';
                }
                size_t target = cursor;
                bool inc = false;
                if (resolveMotion(op, lastFindChar, cnt, 0, buf, cursor, target, inc)) {
                    cursor = target;
                    dirty = true;
                }
            }
            return Action::None;
        }
        case 'x':
        case 'X': {
            clearPending();
            if (!buf.empty()) {
                if (!replayingDot) { recordingEdit = true; curEditKeys = {c}; }
                size_t st = cursor, en = cursor;
                if (c == 'x') {
                    for (int k = 0; k < cnt && en < buf.size() && buf[en] != '\n'; k++) en = utf8Next(buf, en);
                } else {
                    for (int k = 0; k < cnt && st > lineStartOf(buf, cursor); k++) st = utf8Prev(buf, st);
                }
                if (en > st) {
                    applyRangeOp('d', st, en, buf, cursor);
                    dirty = true;
                    finishNormalEdit();
                }
            }
            return Action::None;
        }
        case 's': {
            clearPending();
            if (!buf.empty()) {
                size_t en = cursor;
                for (int k = 0; k < cnt && en < buf.size() && buf[en] != '\n'; k++) en = utf8Next(buf, en);
                applyRangeOp('c', cursor, en, buf, cursor);
            } else {
                enterInsert(buf, cursor, false);
            }
            dirty = true;
            return Action::None;
        }
        case 'S': {
            clearPending();
            size_t ls = lineStartOf(buf, cursor);
            size_t le = lineEndOf(buf, cursor);
            applyRangeOp('c', ls, le, buf, cursor, true);
            dirty = true;
            return Action::None;
        }
        case 'D':
        case 'C':
        case 'Y': {
            clearPending();
            char op = (char)std::tolower((unsigned char)c);
            if (op != 'y' && !replayingDot) { recordingEdit = true; curEditKeys = {c}; }
            size_t le = lineEndOf(buf, cursor);
            applyRangeOp(op, cursor, le, buf, cursor);
            dirty = true;
            if (op != 'y') finishNormalEdit();
            return Action::None;
        }
        case 'p':
        case 'P': {
            clearPending();
            if (!yankReg.empty()) {
                if (!replayingDot) { recordingEdit = true; curEditKeys = {c}; }
                pushUndo(buf, cursor);
                size_t insAt = cursor;
                if (c == 'p' && !buf.empty() && insAt < buf.size()) insAt = utf8Next(buf, insAt);
                for (int k = 0; k < cnt; k++) {
                    buf.insert(insAt, yankReg);
                    insAt += yankReg.size();
                }
                cursor = (insAt > 0) ? utf8Prev(buf, insAt) : 0;
                clampNormalCursor(buf, cursor);
                dirty = true;
                finishNormalEdit();
            }
            return Action::None;
        }
        case '~': {
            clearPending();
            if (!buf.empty()) {
                if (!replayingDot) { recordingEdit = true; curEditKeys = {'~'}; }
                pushUndo(buf, cursor);
                for (int k = 0; k < cnt && cursor < buf.size(); k++) {
                    unsigned char ch = (unsigned char)buf[cursor];
                    if (std::islower(ch)) buf[cursor] = (char)std::toupper(ch);
                    else if (std::isupper(ch)) buf[cursor] = (char)std::tolower(ch);
                    size_t nx = utf8Next(buf, cursor);
                    if (nx < buf.size()) cursor = nx;
                    else break;
                }
                clampNormalCursor(buf, cursor);
                dirty = true;
                finishNormalEdit();
            }
            return Action::None;
        }
        case 'J': {
            clearPending();
            size_t le = lineEndOf(buf, cursor);
            if (le < buf.size() && buf[le] == '\n') {
                pushUndo(buf, cursor);
                size_t skip = le + 1;
                while (skip < buf.size() && (buf[skip] == ' ' || buf[skip] == '\t')) skip++;
                buf.replace(le, skip - le, " ");
                cursor = le;
                dirty = true;
            }
            return Action::None;
        }
        case 'u':
            clearPending();
            if (undo(buf, cursor)) dirty = true;
            return Action::None;
        case 18: // Ctrl-R: redo in Normal mode
            clearPending();
            if (redo(buf, cursor)) dirty = true;
            return Action::None;
        case '.': {
            clearPending();
            if (!lastEditKeys.empty() && !replayingDot) {
                replayingDot = true;
                auto keys = lastEditKeys;
                for (char k : keys) {
                    handleKey(k, buf, cursor, dirty);
                }
                replayingDot = false;
            }
            return Action::None;
        }
        case 'k':
            clearPending();
            return Action::HistPrev;
        case 'j':
            clearPending();
            return Action::HistNext;
        case 'G':
            clearPending();
            return Action::HistLast;
        case '/':
        case '?':
            clearPending();
            return Action::OpenSearch;
        case 127:
        case 8: { // Backspace moves left in Normal mode
            clearPending();
            size_t p = cursor;
            for (int i = 0; i < cnt && p > 0; i++) p = utf8Prev(buf, p);
            cursor = p;
            dirty = true;
            return Action::None;
        }
        case ' ': { // Space moves right in Normal mode
            clearPending();
            size_t p = cursor;
            size_t lim = lastCharStart(buf);
            for (int i = 0; i < cnt && p < lim; i++) p = utf8Next(buf, p);
            cursor = std::min(p, lim);
            dirty = true;
            return Action::None;
        }
        default: {
            // Standard motions (`h`, `l`, `0`, `^`, `$`, `w`, `W`, `b`, `B`, `e`, `E`, `%`)
            size_t target = cursor;
            bool inc = false;
            if (resolveMotion(c, 0, cnt, 0, buf, cursor, target, inc)) {
                clearPending();
                cursor = target;
                clampNormalCursor(buf, cursor);
                dirty = true;
            } else {
                clearPending();
            }
            return Action::None;
        }
    }
}

const char* Engine::modeName() const {
    switch (mode) {
        case Mode::Insert:     return "INSERT";
        case Mode::Normal:     return "NORMAL";
        case Mode::Visual:     return "VISUAL";
        case Mode::VisualLine: return "V-LINE";
        case Mode::Replace:    return "REPLACE";
    }
    return "INSERT";
}

const char* Engine::cursorShapeSeq() const {
    switch (mode) {
        case Mode::Insert:     return "\x1b[6 q"; // steady bar
        case Mode::Replace:    return "\x1b[4 q"; // steady underline
        case Mode::Normal:
        case Mode::Visual:
        case Mode::VisualLine: return "\x1b[2 q"; // steady block
    }
    return "\x1b[0 q";
}

std::string Engine::statusBadge() const {
    switch (mode) {
        case Mode::Normal:     return "\x1b[1;38;2;13;18;28;48;2;122;162;247m NORMAL \x1b[0m";
        case Mode::Visual:     return "\x1b[1;38;2;13;18;28;48;2;187;154;247m VISUAL \x1b[0m";
        case Mode::VisualLine: return "\x1b[1;38;2;13;18;28;48;2;187;154;247m V-LINE \x1b[0m";
        case Mode::Replace:    return "\x1b[1;38;2;13;18;28;48;2;247;118;142m REPLACE \x1b[0m";
        case Mode::Insert:     return "";
    }
    return "";
}

bool isNvimEditModeEnabled(const ShellState* state) {
    if (state) {
        if (state->optVi) return true;
        auto it = state->shellOpts.find("keymap_vi");
        if (it != state->shellOpts.end() && it->second) return true;
        auto em = state->vars.find("ARK_EDIT_MODE");
        if (em != state->vars.end()) {
            std::string v = toLowerCopy(em->second);
            if (v == "nvim" || v == "vi" || v == "vim") return true;
            if (v == "emacs") return false;
        }
    }
    if (const char* e = std::getenv("ARK_EDIT_MODE")) {
        std::string v = toLowerCopy(e);
        if (v == "nvim" || v == "vi" || v == "vim") return true;
    }
    return false;
}

std::optional<std::string> editBufferInExternalEditor(const std::string& initialBuf) {
    std::string tmpl = platform::tempDir() + "/ark_edit_XXXXXX";
    int fd = ::mkstemp(tmpl.data());
    if (fd < 0) return std::nullopt;
    std::string path = tmpl;
    size_t off = 0;
    while (off < initialBuf.size()) {
        ssize_t w = ::write(fd, initialBuf.data() + off, initialBuf.size() - off);
        if (w > 0) off += (size_t)w;
        else break;
    }
    ::close(fd);
    std::string shPath = path + ".sh";
    if (::rename(path.c_str(), shPath.c_str()) == 0) path = shPath;

    // Resolve editor: $VISUAL -> $EDITOR -> nvim -> vim -> vi -> nano -> notepad
    std::vector<std::string> cmdArgs;
    auto pickEnv = [&](const char* name) {
        if (!cmdArgs.empty()) return;
        const char* v = std::getenv(name);
        if (!v || !*v) return;
        std::istringstream iss(v);
        std::string tok;
        while (iss >> tok) cmdArgs.push_back(tok);
    };
    pickEnv("VISUAL");
    pickEnv("EDITOR");
    if (cmdArgs.empty()) {
#ifdef _WIN32
        const char* cands[] = {"nvim", "vim", "nano", "notepad"};
#else
        const char* cands[] = {"nvim", "vim", "vi", "nano"};
#endif
        for (const char* cand : cands) {
            if (!platform::resolveExecutable(cand).empty()) {
                cmdArgs.push_back(cand);
                break;
            }
        }
    }
    if (cmdArgs.empty()) {
        ::unlink(path.c_str());
        return std::nullopt;
    }
    cmdArgs.push_back(path);

    int exitCode = 0;
    int err = platform::spawnWait(cmdArgs, {}, exitCode);
    std::optional<std::string> result;
    if (err == 0 && exitCode == 0) {
        std::ifstream ifs(path, std::ios::binary);
        if (ifs) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            std::string edited = oss.str();
            // Strip trailing CR/LF added by editors on save
            while (!edited.empty() && (edited.back() == '\n' || edited.back() == '\r')) edited.pop_back();
            // Normalize CRLF -> LF inside multi-line scripts
            std::string clean;
            clean.reserve(edited.size());
            for (size_t i = 0; i < edited.size(); i++) {
                if (edited[i] == '\r' && i + 1 < edited.size() && edited[i + 1] == '\n') continue;
                clean.push_back(edited[i]);
            }
            result = std::move(clean);
        }
    }
    ::unlink(path.c_str());
    return result;
}

} // namespace arknvim
