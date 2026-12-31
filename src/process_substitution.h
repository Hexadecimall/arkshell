#pragma once
#include <cctype>
#include <stdexcept>
#include <string>

// An unquoted process substitution is kept opaque until word expansion.
// Length framing keeps quotes, braces and nested shell syntax in its body
// out of the enclosing word's expansion passes.
inline constexpr char processSubstitutionMarker = '\x03';
struct ProcessSubstitutionText {
    char direction;
    size_t body;
    size_t end;
};
inline ProcessSubstitutionText processSubstitutionText(const std::string& word, size_t pos) {
    auto invalid = [] { throw std::runtime_error("invalid process substitution token"); };
    size_t i = pos + 1;
    if (i >= word.size() || (word[i] != '<' && word[i] != '>' && word[i] != '=')) invalid();
    char direction = word[i++];
    size_t length = 0, first = i;
    while (i < word.size() && std::isdigit(static_cast<unsigned char>(word[i]))) {
        size_t digit = word[i++] - '0';
        if (length > word.size() / 10 || length * 10 + digit > word.size()) invalid();
        length = length * 10 + digit;
    }
    if (i == first || i >= word.size() || word[i++] != ':') invalid();
    if (length > word.size() - i) invalid();
    return {direction, i, i + length};
}
