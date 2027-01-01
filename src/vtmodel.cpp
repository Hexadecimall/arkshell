#include "vtmodel.h"

namespace scrollback {

int displayWidth(const std::string& s) {
    int w = 0;
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x1b) {                    // ESC — skip an escape sequence
            i++;
            if (i < s.size() && s[i] == '[') {   // CSI: ESC [ ... <final 0x40..0x7e>
                i++;
                while (i < s.size() && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7e)) i++;
                if (i < s.size()) i++;            // consume final byte
            } else if (i < s.size() && (s[i] == ']' || s[i] == 'P' || s[i] == 'X' || s[i] == '^' || s[i] == '_')) {
                // OSC/DCS/SOS/PM/APC: skip through BEL (0x07) or ST (ESC \)
                i++;
                while (i < s.size()) {
                    if (s[i] == '\x07') { i++; break; }
                    if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '\\') { i += 2; break; }
                    i++;
                }
            } else if (i < s.size()) {
                i++;                              // 2-byte escape
            }
            continue;
        }
        if (c >= 0x80 && c <= 0xbf) { i++; continue; }  // UTF-8 continuation: width 0
        w++;
        i++;
    }
    return w;
}

std::vector<std::string> wrapLine(const std::string& logical, int width) {
    if (width < 1) width = 1;
    std::vector<std::string> rows;
    std::string cur; int col = 0; std::string activeSgr;
    for (size_t i = 0; i < logical.size(); ) {
        unsigned char c = (unsigned char)logical[i];
        if (c == 0x1b) {                          // copy escape verbatim, track SGR
            std::string esc(1, (char)c); i++;
            if (i < logical.size() && logical[i] == '[') { esc += '['; i++;
                while (i < logical.size() && !((unsigned char)logical[i] >= 0x40 && (unsigned char)logical[i] <= 0x7e)) esc += logical[i++];
                if (i < logical.size()) { esc += logical[i]; i++; } }
            else if (i < logical.size() && (logical[i] == ']' || logical[i] == 'P' || logical[i] == 'X' || logical[i] == '^' || logical[i] == '_')) {
                esc += logical[i++];
                while (i < logical.size()) {
                    if (logical[i] == '\x07') { esc += logical[i++]; break; }
                    if (logical[i] == '\x1b' && i + 1 < logical.size() && logical[i + 1] == '\\') { esc += logical[i++]; esc += logical[i++]; break; }
                    esc += logical[i++];
                }
            } else if (i < logical.size()) { esc += logical[i]; i++; }
            cur += esc;
            if (esc.rfind("\x1b[", 0) == 0 && !esc.empty() && esc.back() == 'm') activeSgr = esc;
            continue;
        }
        if (col >= width) { rows.push_back(cur); cur = activeSgr; col = 0; }
        cur += (char)c;
        if (!(c >= 0x80 && c <= 0xbf)) col++;      // continuation bytes are width 0
        i++;
    }
    rows.push_back(cur);
    return rows;
}

std::string VtModel::renderCells() const {
    std::string out;
    std::string lastSgr;
    for (const auto& c : cells_) {
        if (!c.sgr.empty() && c.sgr != lastSgr) { out += c.sgr; lastSgr = c.sgr; }
        out += c.set ? c.glyph : ' ';
    }
    // trim trailing unset/blank cells
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void VtModel::flushLine() {
    completed_.push_back(LogicalLine{renderCells()});
    cells_.clear();
    pendingSgr_.clear();
    col_ = 0;
}

std::string VtModel::partial() const {
    return renderCells();
}

VtEvent VtModel::feed(const char* data, size_t n) {
    std::string chunk(data, n);
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)data[i];
        if (ch == '\n') { flushLine(); continue; }
        if (ch == '\r') { col_ = 0; continue; }
        if (ch == '\b') { if (col_ > 0) col_--; continue; }
        if (ch == '\t') {
            int stop = (col_ / 8 + 1) * 8;
            while (col_ < stop) {
                if ((int)cells_.size() <= col_) cells_.resize(col_ + 1);
                cells_[col_].set = false;
                col_++;
            }
            continue;
        }
        if (ch == 0x1b) {                       // gather an escape sequence
            std::string esc(1, (char)ch);
            char finalByte = 0;
            bool isCsi = false;
            std::string csiParams;
            i++;
            if (i < n && data[i] == '[') {
                isCsi = true;
                esc += '['; i++;
                while (i < n && !((unsigned char)data[i] >= 0x40 && (unsigned char)data[i] <= 0x7e)) {
                    csiParams += data[i];
                    esc += data[i++];
                }
                if (i < n) { finalByte = data[i]; esc += data[i]; }   // final byte; loop i++ advances past it
            } else if (i < n && (data[i] == ']' || data[i] == 'P' || data[i] == 'X' || data[i] == '^' || data[i] == '_')) {
                // Consume entire OSC / DCS / APC string through BEL (\x07) or ST (\x1b\\)
                // so sequences like cargo's OSC 9;4 progress bar never leak as text.
                i++;
                while (i < n) {
                    if (data[i] == '\x07') break;
                    if (data[i] == '\x1b' && i + 1 < n && data[i + 1] == '\\') { i++; break; }
                    i++;
                }
                continue;
            } else if (i < n) {
                esc += data[i];
            }
            // Handle CSI K (Erase in Line), C/D/G (horizontal cursor movement),
            // and X/P (erase/delete characters) so in-place progress bars and
            // Windows ConPTY indented/padded output (`cargo`, `npm`, `brew`)
            // preserve exact column spacing without ghost tails or smashed words.
            if (isCsi && finalByte == 'K') {
                int mode = csiParams.empty() ? 0 : std::atoi(csiParams.c_str());
                if (mode == 0) {
                    if (col_ < (int)cells_.size()) cells_.resize((size_t)col_);
                } else if (mode == 1) {
                    int lim = col_ < (int)cells_.size() ? col_ + 1 : (int)cells_.size();
                    for (int k = 0; k < lim; k++) { cells_[k].set = false; cells_[k].glyph = ' '; }
                } else if (mode == 2) {
                    cells_.clear();
                }
                continue;
            }
            if (isCsi && finalByte == 'C') {
                int step = csiParams.empty() ? 1 : std::atoi(csiParams.c_str());
                if (step < 1) step = 1;
                if (step > 4096) step = 4096;
                col_ += step;
                if ((int)cells_.size() < col_) cells_.resize((size_t)col_);
                continue;
            }
            if (isCsi && finalByte == 'D') {
                int step = csiParams.empty() ? 1 : std::atoi(csiParams.c_str());
                if (step < 1) step = 1;
                col_ = (col_ > step) ? (col_ - step) : 0;
                continue;
            }
            if (isCsi && finalByte == 'G') {
                int target = csiParams.empty() ? 1 : std::atoi(csiParams.c_str());
                col_ = (target > 1) ? (target - 1) : 0;
                if (col_ > 4096) col_ = 4096;
                if ((int)cells_.size() < col_) cells_.resize((size_t)col_);
                continue;
            }
            if (isCsi && finalByte == 'X') {
                int cnt = csiParams.empty() ? 1 : std::atoi(csiParams.c_str());
                if (cnt < 1) cnt = 1;
                int lim = col_ + cnt;
                if (lim > (int)cells_.size()) lim = (int)cells_.size();
                for (int k = col_; k < lim; k++) {
                    cells_[k].set = false;
                    cells_[k].glyph = ' ';
                    cells_[k].sgr.clear();
                }
                continue;
            }
            if (isCsi && finalByte == 'P') {
                int cnt = csiParams.empty() ? 1 : std::atoi(csiParams.c_str());
                if (cnt < 1) cnt = 1;
                if (col_ < (int)cells_.size()) {
                    size_t del = (size_t)cnt;
                    if ((size_t)col_ + del > cells_.size()) del = cells_.size() - (size_t)col_;
                    cells_.erase(cells_.begin() + col_, cells_.begin() + col_ + (std::ptrdiff_t)del);
                }
                continue;
            }
            // ONLY keep SGR (CSI ... 'm') -- color/style is safe to store and
            // replay at any cursor position. Cursor-movement, erase, and mode
            // sequences (H/f/J, ?...h/l, etc.) are DROPPED so captured lines stay
            // pure text + color.
            if (isCsi && finalByte == 'm') pendingSgr_ += esc;
            continue;
        }
        if ((int)cells_.size() <= col_) cells_.resize(col_ + 1);
        cells_[col_].glyph = (char)ch;
        cells_[col_].set = true;
        if (!pendingSgr_.empty()) { cells_[col_].sgr = pendingSgr_; pendingSgr_.clear(); }
        col_++;
    }

    VtEvent ev = VtEvent::None;
    auto scan = [&](const char* pat, VtEvent e) {
        size_t pos = 0;
        while ((pos = chunk.find(pat, pos)) != std::string::npos) { ev = e; pos++; }
    };
    scan("\x1b[?1049h", VtEvent::EnterAltScreen);
    scan("\x1b[?1047h", VtEvent::EnterAltScreen);
    scan("\x1b[?47h",   VtEvent::EnterAltScreen);
    scan("\x1b[?1049l", VtEvent::LeaveAltScreen);
    scan("\x1b[?1047l", VtEvent::LeaveAltScreen);
    scan("\x1b[?47l",   VtEvent::LeaveAltScreen);
    // Also detect combined private-mode CSI sequences such as ESC[?1049;2004h
    // or ESC[?25l;1049h emitted by some TUI frameworks.
    for (size_t pos = 0; (pos = chunk.find("\x1b[?", pos)) != std::string::npos; pos += 3) {
        size_t j = pos + 3;
        while (j < chunk.size() && ((chunk[j] >= '0' && chunk[j] <= '9') || chunk[j] == ';')) j++;
        if (j >= chunk.size() || (chunk[j] != 'h' && chunk[j] != 'l')) continue;
        bool enter = (chunk[j] == 'h');
        std::string params = chunk.substr(pos + 3, j - (pos + 3));
        size_t p = 0;
        while (p <= params.size()) {
            size_t sc = params.find(';', p);
            std::string tok = (sc == std::string::npos) ? params.substr(p) : params.substr(p, sc - p);
            if (tok == "1049" || tok == "1047" || tok == "47") {
                ev = enter ? VtEvent::EnterAltScreen : VtEvent::LeaveAltScreen;
            }
            if (sc == std::string::npos) break;
            p = sc + 1;
        }
    }
    return ev;
}

std::vector<LogicalLine> VtModel::takeCompleted() {
    std::vector<LogicalLine> out;
    out.swap(completed_);
    return out;
}

} // namespace scrollback
