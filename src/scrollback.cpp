#include "scrollback.h"

namespace scrollback {

void Scrollback::setViewport(int width, int height) {
    int w = width < 1 ? 1 : width;
    if (w != width_) physDirty_ = true;   // a width change reflows every line
    width_ = w;
    height_ = height < 1 ? 1 : height;
    scrollLines(0);   // re-clamp against the new geometry
}

std::vector<std::string> Scrollback::allPhysical() const {
    std::vector<std::string> phys;
    for (const auto& l : lines_) {
        auto rows = wrapLine(l.bytes, width_);
        for (auto& r : rows) phys.push_back(std::move(r));
    }
    return phys;
}

int Scrollback::totalPhysical() const {
    if (physDirty_) {
        int n = 0;
        for (const auto& l : lines_) n += (int)wrapLine(l.bytes, width_).size();
        physCache_ = n;
        physDirty_ = false;
    }
    return physCache_;
}

int Scrollback::maxOffset() const {
    int phys = totalPhysical();
    return phys > height_ ? phys - height_ : 0;
}

void Scrollback::push(const LogicalLine& l) {
    int added = (int)wrapLine(l.bytes, width_).size();
    lines_.push_back(l);
    pushed_++;
    if (!physDirty_) physCache_ += added;                 // keep the count current
    while (lines_.size() > cap_) {
        if (!physDirty_) physCache_ -= (int)wrapLine(lines_.front().bytes, width_).size();
        lines_.pop_front();
    }
    if (offset_ > 0) offset_ += added;   // keep viewing the same rows as new output arrives
    scrollLines(0);                       // re-clamp to valid range
}

bool Scrollback::replaceSeq(size_t seq, const LogicalLine& l) {
    // The oldest still-resident line has sequence pushed_ - lines_.size().
    size_t first = pushed_ - lines_.size();
    if (seq < first || seq >= pushed_) return false;   // evicted or never existed
    lines_[seq - first] = l;
    physDirty_ = true;   // the replacement may wrap to a different row count
    scrollLines(0);      // re-clamp against the new geometry
    return true;
}

bool Scrollback::physicalRangeOfSeq(size_t seq, int& firstRow, int& count) const {
    size_t first = pushed_ - lines_.size();
    if (seq < first || seq >= pushed_) return false;   // evicted or never existed
    size_t idx = seq - first;
    int row = 0;
    for (size_t i = 0; i < idx; i++)
        row += (int)wrapLine(lines_[i].bytes, width_).size();
    firstRow = row;
    count = (int)wrapLine(lines_[idx].bytes, width_).size();
    if (count < 1) count = 1;   // an empty logical line still occupies one row
    return true;
}

void Scrollback::scrollLines(int delta) {
    offset_ -= delta;                     // delta<0 (older) increases offset
    if (offset_ < 0) offset_ = 0;
    int mx = maxOffset();
    if (offset_ > mx) offset_ = mx;
}

std::vector<std::string> Scrollback::visibleRows() const {
    auto phys = allPhysical();
    int total = (int)phys.size();
    std::vector<std::string> out((size_t)height_, "");
    // When everything fits, top-align (content flows from the top like a real
    // terminal, blanks below) instead of pinning it to the bottom. When content
    // overflows, show a window whose bottom edge is `offset_` rows up from live.
    int top = (total <= height_) ? 0 : (total - height_ - offset_);
    for (int row = 0; row < height_; row++) {
        int idx = top + row;
        if (idx >= 0 && idx < total) out[(size_t)row] = phys[(size_t)idx];
    }
    return out;
}

} // namespace scrollback
