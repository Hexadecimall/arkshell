#include "nvim_mode.h"
#include "shell_state.h"

#include <cstdlib>
#include <iostream>
#include <string>

static int g_fails = 0;

static void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        g_fails++;
    }
}

static void feedKeys(arknvim::Engine& eng, const std::string& keys, std::string& buf, size_t& cursor) {
    for (char c : keys) {
        bool dirty = false;
        (void)eng.handleKey(c, buf, cursor, dirty);
    }
}

int main() {
    // 1. Enter Normal mode & word motions (w, b, e, 0, $, ^, f, ;, %)
    {
        arknvim::Engine eng;
        std::string buf = "echo \"hello world\" (foo + bar)";
        size_t cur = buf.size();
        eng.enterNormal(buf, cur);
        check(eng.mode == arknvim::Mode::Normal, "enters Normal mode");
        check(cur == buf.size() - 1, "cursor clamps to last char");

        feedKeys(eng, "0", buf, cur);
        check(cur == 0, "0 moves to col 0");

        feedKeys(eng, "w", buf, cur);
        check(buf[cur] == '"', "w lands on quote punctuation");

        feedKeys(eng, "w", buf, cur);
        check(buf.substr(cur, 5) == "hello", "second w lands on hello");

        feedKeys(eng, "e", buf, cur);
        check(buf[cur] == 'o', "e lands on end of hello");

        feedKeys(eng, "f(", buf, cur);
        check(buf[cur] == '(', "f( finds opening paren");

        feedKeys(eng, "%", buf, cur);
        check(buf[cur] == ')', "% jumps to matching closing paren");

        feedKeys(eng, "%", buf, cur);
        check(buf[cur] == '(', "% jumps back to opening paren");
    }

    // 2. Text objects: ci", di(, daw, yi'
    {
        arknvim::Engine eng;
        std::string buf = "echo \"hello world\" && (one two)";
        size_t cur = 8; // inside "hello world"
        eng.enterNormal(buf, cur);

        feedKeys(eng, "ci\"", buf, cur);
        check(eng.mode == arknvim::Mode::Insert, "ci\" switches to Insert mode");
        check(buf == "echo \"\" && (one two)", "ci\" clears inside quotes");
        check(eng.yankReg == "hello world", "ci\" yanks deleted inner text");

        // Undo restores original buffer
        eng.enterNormal(buf, cur);
        feedKeys(eng, "u", buf, cur);
        check(buf == "echo \"hello world\" && (one two)", "u undoes ci\"");

        // Redo re-applies
        bool dirty = false;
        eng.handleKey(18, buf, cur, dirty); // Ctrl-R
        check(buf == "echo \"\" && (one two)", "Ctrl-R redoes ci\"");

        // Undo back, then di(
        feedKeys(eng, "u", buf, cur);
        feedKeys(eng, "f(ldi(", buf, cur);
        check(buf == "echo \"hello world\" && ()", "di( deletes inside parens");
        check(eng.yankReg == "one two", "di( yanks inside parens");
    }

    // 3. Operators + counts + dot-repeat + paste (`dw`, `cw`, `p`, `.`)
    {
        arknvim::Engine eng;
        std::string buf = "one two three four";
        size_t cur = 0;
        eng.enterNormal(buf, cur);

        feedKeys(eng, "dw", buf, cur);
        check(buf == "two three four", "dw deletes first word and trailing space");
        check(eng.yankReg == "one ", "dw stores deleted word in yank register");

        feedKeys(eng, ".", buf, cur);
        check(buf == "three four", "dot repeats dw");

        feedKeys(eng, "$p", buf, cur);
        check(buf == "three fourtwo ", "p pastes yanked word after cursor");

        // cw preserves trailing space (Neovim rule)
        buf = "alpha beta";
        cur = 0;
        feedKeys(eng, "cw", buf, cur);
        check(eng.mode == arknvim::Mode::Insert, "cw enters Insert mode");
        check(buf == " beta", "cw stops before trailing space");
    }

    // 4. Visual mode selection, yank/delete, and `vv` external editor action
    {
        arknvim::Engine eng;
        std::string buf = "git commit -m fix";
        size_t cur = 0;
        eng.enterNormal(buf, cur);
        feedKeys(eng, "wve", buf, cur); // jump to 'commit', visual select to end of word
        size_t lo = 0, hi = 0;
        check(eng.visualRange(buf, cur, lo, hi), "visualRange active in Visual mode");
        check(buf.substr(lo, hi - lo + 1) == "commit", "ve selects 'commit'");

        feedKeys(eng, "d", buf, cur);
        check(buf == "git  -m fix", "Visual d deletes selected word");
        check(eng.yankReg == "commit", "Visual d yanks selection");
        check(eng.mode == arknvim::Mode::Normal, "Visual d returns to Normal");

        // `vv` triggers external Neovim editor action
        bool dirty = false;
        check(eng.handleKey('v', buf, cur, dirty) == arknvim::Action::None, "first v enters Visual");
        check(eng.handleKey('v', buf, cur, dirty) == arknvim::Action::OpenEditor, "vv triggers OpenEditor");
    }

    // 5. Replace mode & Backspace restore + `o` multiline + `J` join
    {
        arknvim::Engine eng;
        std::string buf = "abc";
        size_t cur = 0;
        eng.enterNormal(buf, cur);
        feedKeys(eng, "RXY", buf, cur);
        check(buf == "XYc", "Replace overwrites chars");
        bool dirty = false;
        eng.handleKey(127, buf, cur, dirty);
        check(buf == "Xbc", "Replace Backspace restores original char");
        eng.handleKey('\x1b', buf, cur, dirty);
        check(eng.mode == arknvim::Mode::Normal, "Esc exits Replace mode");

        feedKeys(eng, "o", buf, cur);
        check(eng.mode == arknvim::Mode::Insert && buf == "Xbc\n", "o inserts newline and enters Insert");
        buf += "  def";
        cur = buf.size();
        eng.enterNormal(buf, cur);
        cur = 0;
        feedKeys(eng, "J", buf, cur);
        check(buf == "Xbc def", "J joins lines cleanly");
    }

    // 6. Mode detection (`set -o nvim`/`vi`, `ARK_EDIT_MODE=nvim`)
    {
        ShellState st;
        check(!arknvim::isNvimEditModeEnabled(&st), "emacs default");
        st.optVi = true;
        check(arknvim::isNvimEditModeEnabled(&st), "optVi enables nvim mode");
        st.optVi = false;
        st.vars["ARK_EDIT_MODE"] = "nvim";
        check(arknvim::isNvimEditModeEnabled(&st), "ARK_EDIT_MODE=nvim enables nvim mode");
        st.vars["ARK_EDIT_MODE"] = "emacs";
        check(!arknvim::isNvimEditModeEnabled(&st), "ARK_EDIT_MODE=emacs disables nvim mode");
    }

    if (g_fails == 0) {
        std::cout << "nvim_mode_test: all assertions passed\n";
        return 0;
    }
    return 1;
}
