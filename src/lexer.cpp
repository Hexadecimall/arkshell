#include "lexer.h"
#include "process_substitution.h"
#include "parser.h" // ParseError (thrown for an unterminated here-document)
#include <cstdlib>
#include <cstring>
#include <unordered_map>

static TokKind keywordKind(const std::string& w) {
    static const std::unordered_map<std::string, TokKind> kw = {
        {"if", TokKind::If}, {"then", TokKind::Then}, {"else", TokKind::Else},
        {"elif", TokKind::Elif},
        {"fi", TokKind::Fi}, {"while", TokKind::While}, {"until", TokKind::Until},
        {"do", TokKind::Do}, {"done", TokKind::Done}, {"for", TokKind::For},
        {"select", TokKind::Select}, {"in", TokKind::In},
        {"case", TokKind::Case}, {"esac", TokKind::Esac}, {"function", TokKind::Function},
    };
    auto it = kw.find(w);
    return it != kw.end() ? it->second : TokKind::Word;
}

char Lexer::peek(size_t off) const {
    size_t p = pos_ + off;
    return p < src_.size() ? src_[p] : '\0';
}

char Lexer::advance() {
    char c = src_[pos_++];
    if (c == '\n') { line_++; col_ = 1; } else { col_++; }
    return c;
}

void Lexer::skipSpacesAndComments() {
    for (;;) {
        while (!atEnd()) {
            if (peek() == ' ' || peek() == '\t') { advance(); continue; }
            if (peek() == '\\' && peek(1) == '\n') { advance(); advance(); continue; }
            if (peek() == '\\' && peek(1) == '\r' && peek(2) == '\n') { advance(); advance(); advance(); continue; }
            break;
        }
        if (peek() == '#') {
            while (!atEnd() && peek() != '\n') advance();
        } else {
            break;
        }
    }
}

std::string Lexer::lexProcessSubstitution() {
    int startLine = line_, startCol = col_;
    char direction = advance();
    advance(); // '('
    std::string body;
    int depth = 1;
    while (!atEnd()) {
        char c = advance();
        if (c == '\\') {
            body += c;
            if (!atEnd()) body += advance();
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            body += c;
            while (!atEnd()) {
                char q = advance();
                body += q;
                if (q == c) break;
                if (c != '\'' && q == '\\' && !atEnd()) body += advance();
            }
            continue;
        }
        if (c == '#' && (body.empty() || std::isspace(static_cast<unsigned char>(body.back())) ||
                         std::string(";|&").find(body.back()) != std::string::npos)) {
            body += c;
            while (!atEnd() && peek() != '\n') body += advance();
            continue;
        }
        if (c == '(') ++depth;
        if (c == ')') {
            if (depth == 1) {
                // A case-pattern ')' or a ')' in an unfinished here-doc is
                // part of the body. Let the shell grammar decide whether the
                // body is complete before accepting this closing delimiter.
                try {
                    Parser parser(Lexer(body).tokenize(), body);
                    parser.parse();
                } catch (const ParseError& e) {
                    if (!e.incomplete) throw;
                    body += c;
                    continue;
                }
                return std::string(1, processSubstitutionMarker) + direction +
                       std::to_string(body.size()) + ":" + body;
            }
            --depth;
        }
        body += c;
    }
    throw ParseError(startLine, startCol, "unterminated process substitution", true);
}

Token Lexer::lexWord() {
    int startLine = line_, startCol = col_;
    size_t startPos = pos_;
    std::string out;
    int bracketDepth = 0;
    // Recognize Windows paths so backslashes act as literal path separators
    // instead of POSIX escape chars (`C:\Users\name` stays `C:\Users\name`,
    // never `C:Usersname`, and `cd C:\` stays `C:\` rather than continuing).
    bool winPathWord = (pos_ + 2 < src_.size() &&
                        std::isalpha((unsigned char)src_[pos_]) &&
                        src_[pos_ + 1] == ':' && src_[pos_ + 2] == '\\');
#ifdef _WIN32
    if (!winPathWord && pos_ + 2 < src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == '\\' &&
        (std::isalnum((unsigned char)src_[pos_ + 2]) || src_[pos_ + 2] == '.' || src_[pos_ + 2] == '_')) {
        for (size_t sp = pos_ + 3; sp < src_.size() && !std::isspace((unsigned char)src_[sp]); sp++) {
            if (src_[sp] == '\\') { winPathWord = true; break; }
        }
    }
    if (!winPathWord && pos_ + 1 < src_.size() && src_[pos_] == '.' && src_[pos_ + 1] == '\\') {
        winPathWord = true;
    }
    if (!winPathWord && pos_ + 2 < src_.size() && src_[pos_] == '.' && src_[pos_ + 1] == '.' && src_[pos_ + 2] == '\\') {
        winPathWord = true;
    }
#endif
    auto hasClosingBracketOnLine = [&]() {
        int bd = 0;
        for (size_t p = pos_; p < src_.size() && src_[p] != '\n'; p++) {
            if (src_[p] == '\\' && p + 1 < src_.size()) { p++; continue; }
            if (src_[p] == '[') bd++;
            else if (src_[p] == ']') { if (--bd == 0) return true; }
        }
        return false;
    };
    while (!atEnd()) {
        char c = peek();
        if ((c == ' ' || c == '\t' || c == '\n') && bracketDepth == 0) break;
        if (c == '\n') break;
        if ((c == '<' || c == '>') && peek(1) == '(' && bracketDepth == 0) {
            out += lexProcessSubstitution();
            continue;
        }
        if (c == '=' && peek(1) == '(' && out.empty()) {
            out += lexProcessSubstitution();
            continue;
        }
        // Zsh inline glob flags / qualifiers like `(#a1)`, `(#i)`, `(#qN-/)` inside a word.
        if (!out.empty() && c == '(' && peek(1) == '#' && bracketDepth == 0) {
            out += advance(); // '('
            int depth = 1;
            while (!atEnd() && depth > 0) {
                char cc = advance();
                if (cc == '(') depth++;
                else if (cc == ')') depth--;
                out += cc;
            }
            continue;
        }
        // Bash extglob `?(pat)`, `*(pat)`, `+(pat)`, `@(pat)`, `!(pat)` (no space before `(`).
        if (bracketDepth == 0 && (c == '?' || c == '*' || c == '+' || c == '@' || c == '!') && peek(1) == '(') {
            out += advance(); // prefix char
            out += advance(); // '('
            int depth = 1;
            while (!atEnd() && depth > 0) {
                char cc = advance();
                out += cc;
                if (cc == '\\' && !atEnd()) { out += advance(); continue; }
                if (cc == '\'' || cc == '"') {
                    char q = cc;
                    while (!atEnd() && peek() != q) {
                        if (q == '"' && peek() == '\\' && peek(1) != '\0') { out += advance(); out += advance(); }
                        else out += advance();
                    }
                    if (!atEnd()) out += advance();
                    continue;
                }
                if (cc == '(') depth++;
                else if (cc == ')') depth--;
            }
            continue;
        }
        // Track `[...]` depth inside array subscripts (`arr[63|_ble_decode_Ctrl]=1`) so
        // operators like `|`, `&`, `<`, `>`, `(`, `)` inside subscripts don't split the word.
        if (c == '[' && !out.empty() && hasClosingBracketOnLine()) {
            bracketDepth++;
            out += advance();
            continue;
        }
        if (c == ']' && bracketDepth > 0) {
            bracketDepth--;
            out += advance();
            continue;
        }
        // Operator-starting characters end a word (unless inside `[...]` subscript).
        if (bracketDepth == 0 && std::string("|&;<>()").find(c) != std::string::npos) break;
        // Bash locale translation quoting `$"..."`: treat as double-quoted string.
        if (c == '$' && peek(1) == '"') {
            advance(); // skip '$'
            c = '"';
        }
        if (c == '\'') {
            advance(); // consume opening quote
            // \x02 marks single-quoted content: unlike double quotes (\x01,
            // no split but $ still expands), single quotes suppress BOTH
            // splitting AND $ expansion -- fully literal.
            out += '\x02';
            while (!atEnd() && peek() != '\'') out += advance();
            out += '\x02';
            if (!atEnd()) advance(); // consume closing quote
            continue;
        }
        if (c == '"') {
            advance();
            out += '\x01';
            while (!atEnd() && peek() != '"') {
                if (peek() == '\\' && peek(1) == '\n') {
                    advance(); advance(); // line continuation inside "...": drop both
                } else if (peek() == '\\' && peek(1) == '\r' && peek(2) == '\n') {
                    advance(); advance(); advance();
                } else if (peek() == '\\' && peek(1) == '\0') {
                    throw ParseError(line_, col_, "incomplete line continuation", true);
                } else if (peek() == '\\' && peek(1) == '$') {
                    advance(); // drop backslash
                    out += '\x02';
                    out += advance(); // literal '$' protected from $ expansion
                    out += '\x02';
                } else if (peek() == '\\' && (peek(1) == '"' || peek(1) == '\\' || peek(1) == '`')) {
                    advance();
                    out += advance();
                } else if (peek() == '`') {
                    // Backtick command substitution inside double quotes: rewrite to $(...)
                    advance();
                    std::string inner;
                    while (!atEnd() && peek() != '`') {
                        if (peek() == '\\' && (peek(1) == '`' || peek(1) == '\\' || peek(1) == '$' || peek(1) == '"')) {
                            advance(); inner += advance();
                        } else {
                            inner += advance();
                        }
                    }
                    if (!atEnd()) advance();
                    out += "$(";
                    out += inner;
                    out += ")";
                } else if (peek() == '$' && peek(1) == '(') {
                    // Nested $(...) or $((...)) inside double quotes: allow inner quotes cleanly!
                    out += advance(); // '$'
                    out += advance(); // '('
                    int depth = 1;
                    while (!atEnd() && depth > 0) {
                        char cc = advance();
                        out += cc;
                        if (cc == '\\' && !atEnd()) { out += advance(); continue; }
                        if (cc == '\'' || cc == '"') {
                            char q = cc;
                            while (!atEnd() && peek() != q) {
                                if (q == '"' && peek() == '\\') { out += advance(); if (!atEnd()) out += advance(); }
                                else out += advance();
                            }
                            if (!atEnd()) out += advance();
                            continue;
                        }
                        if (cc == '(') depth++;
                        else if (cc == ')') depth--;
                    }
                } else if (peek() == '$' && peek(1) == '{') {
                    // Nested ${...} inside double quotes: allow inner `"..."` and `'...'` cleanly!
                    out += advance(); // '$'
                    out += advance(); // '{'
                    int depth = 1;
                    while (!atEnd() && depth > 0) {
                        char cc = advance();
                        if (cc == '\\' && !atEnd()) { out += cc; out += advance(); continue; }
                        if (cc == '\'' || cc == '"') {
                            char q = cc;
                            out += cc;
                            while (!atEnd() && peek() != q) {
                                if (q == '"' && peek() == '\\') { out += advance(); if (!atEnd()) out += advance(); }
                                else out += advance();
                            }
                            if (!atEnd()) out += advance();
                            continue;
                        }
                        out += cc;
                        if (cc == '{') depth++;
                        else if (cc == '}') depth--;
                    }
                } else {
                    out += advance();
                }
            }
            out += '\x01';
            if (!atEnd()) advance();
            continue;
        }
        if (c == '\\') {
            advance();
            if (winPathWord) {
                // Inside a Windows path (`C:\Users\name`, `C:\Users\demo\`, `.\dir\file`),
                // preserve `\` literally (even before `\n` or EOF!) while still honoring
                // `\ ` for escaped spaces (`C:\Program\ Files`).
                if (!atEnd() && peek() == ' ') {
                    out += '\x02';
                    out += advance();
                    out += '\x02';
                } else {
                    out += '\x02';
                    out += '\\';
                    out += '\x02';
                }
                continue;
            }
            if (atEnd()) {
                throw ParseError(line_, col_, "incomplete line continuation", true);
            }
            if (peek() == '\n') advance(); // line continuation: drop backslash+newline
            else if (peek() == '\r' && peek(1) == '\n') { advance(); advance(); }
#ifdef _WIN32
            else if (!out.empty() && out[0] != '-' &&
                     (std::isalnum((unsigned char)peek()) || peek() == '.' || peek() == '_' || peek() == '-')) {
                // Relative Windows path like `src\main.cpp`: keep `\` literally.
                out += '\x02';
                out += '\\';
                out += '\x02';
            }
#endif
            else {
                // A backslash escapes the next char, making it fully LITERAL --
                // no field-splitting, no globbing, no expansion -- exactly like
                // single-quoting that one char. Wrap it in the single-quote
                // sentinel (\x02) so every later stage skips it; without this the
                // backslash was just dropped and an escaped space still split the
                // word, so `/path\ with\ spaces` broke into three arguments.
                out += '\x02';
                out += advance();
                out += '\x02';
            }
            continue;
        }
        if (c == '`') {
            // Legacy backtick command substitution: rewrite `cmd` into the
            // modern $(cmd) form so the expander's single command-sub path
            // handles both. A backslash before a char inside is unescaped
            // (bash's backtick quoting removes one level). No nesting of
            // backticks (the old syntax can't nest without escaping anyway).
            advance(); // opening '`'
            std::string inner;
            while (!atEnd() && peek() != '`') {
                if (peek() == '\\' && (peek(1) == '`' || peek(1) == '\\' || peek(1) == '$')) {
                    advance(); inner += advance();
                } else {
                    inner += advance();
                }
            }
            if (!atEnd()) advance(); // closing '`'
            out += "$(";
            out += inner;
            out += ")";
            continue;
        }
        if (c == '$' && peek(1) == '\'') {
            // ANSI-C quoting: $'...' interprets backslash escapes and wraps the
            // decoded literal bytes in \x02...\x02 so later stages won't split,
            // glob, or $-expand them. Literal bytes that collide with internal
            // sentinels (0x01, 0x02, 0x10, 0x1f, etc.) are escaped with DLE (\x10).
            advance(); advance(); // '$' '\''
            auto emitAnsiByte = [&](char b) {
                unsigned char u = (unsigned char)b;
                if (u == 0x01 || u == 0x02 || u == 0x03 ||
                    u == 0x0e || u == 0x0f || u == 0x10 ||
                    u == 0x19 || u == 0x1c || u == 0x1d ||
                    u == 0x1e || u == 0x1f) {
                    out += '\x10';
                    out += (char)(u + 0x40);
                } else {
                    out += b;
                }
            };
            out += '\x02';
            while (!atEnd() && peek() != '\'') {
                char ch = advance();
                if (ch == '\\' && !atEnd()) {
                    char e = advance();
                    switch (e) {
                        case 'n': emitAnsiByte('\n'); break;
                        case 't': emitAnsiByte('\t'); break;
                        case 'r': emitAnsiByte('\r'); break;
                        case 'a': emitAnsiByte('\a'); break;
                        case 'b': emitAnsiByte('\b'); break;
                        case 'f': emitAnsiByte('\f'); break;
                        case 'v': emitAnsiByte('\v'); break;
                        case 'e': case 'E': emitAnsiByte('\033'); break;
                        case '\\': emitAnsiByte('\\'); break;
                        case '\'': emitAnsiByte('\''); break;
                        case '"': emitAnsiByte('"'); break;
                        case '?': emitAnsiByte('?'); break;
                        case 'c':
                            if (!atEnd()) emitAnsiByte((char)(advance() & 0x1f));
                            break;
                        case 'x': {
                            int v = 0, cnt = 0;
                            while (cnt < 2 && !atEnd() && std::isxdigit((unsigned char)peek())) {
                                char d = advance();
                                v = v * 16 + (d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                                cnt++;
                            }
                            if (cnt > 0) emitAnsiByte((char)v); else { out += "\\x"; }
                            break;
                        }
                        case 'u': case 'U': {
                            int maxd = (e == 'u') ? 4 : 8;
                            unsigned cp = 0; int cnt = 0;
                            while (cnt < maxd && !atEnd() && std::isxdigit((unsigned char)peek())) {
                                char d = advance();
                                cp = cp * 16 + (unsigned)(d <= '9' ? d - '0' : std::tolower((unsigned char)d) - 'a' + 10);
                                cnt++;
                            }
                            if (cnt == 0) { out += '\\'; out += e; }
                            else if (cp < 0x80) emitAnsiByte((char)cp);
                            else if (cp < 0x800) { emitAnsiByte((char)(0xC0 | (cp >> 6))); emitAnsiByte((char)(0x80 | (cp & 0x3F))); }
                            else if (cp < 0x10000) { emitAnsiByte((char)(0xE0 | (cp >> 12))); emitAnsiByte((char)(0x80 | ((cp >> 6) & 0x3F))); emitAnsiByte((char)(0x80 | (cp & 0x3F))); }
                            else { emitAnsiByte((char)(0xF0 | (cp >> 18))); emitAnsiByte((char)(0x80 | ((cp >> 12) & 0x3F))); emitAnsiByte((char)(0x80 | ((cp >> 6) & 0x3F))); emitAnsiByte((char)(0x80 | (cp & 0x3F))); }
                            break;
                        }
                        default:
                            if (e >= '0' && e <= '7') {
                                int v = e - '0', cnt = 1;
                                while (cnt < 3 && !atEnd() && peek() >= '0' && peek() <= '7') {
                                    v = v * 8 + (advance() - '0'); cnt++;
                                }
                                emitAnsiByte((char)v);
                            } else {
                                out += '\\'; emitAnsiByte(e);
                            }
                            break;
                    }
                } else {
                    emitAnsiByte(ch);
                }
            }
            out += '\x02';
            if (!atEnd()) advance(); // closing '\''
            continue;
        }
        if (c == '$' && peek(1) == '{') {
            // Balanced `${...}` capture: keeps Zsh parameter flags like `${(k)color}`,
            // nested `${${(On)order}}`, and `${a:-b|c}` intact inside ONE word token
            // so `(` / `)` / `|` inside braces don't split the word.
            out += advance(); // '$'
            out += advance(); // '{'
            int depth = 1;
            while (!atEnd() && depth > 0) {
                char cc = advance();
                if (cc == '\\' && !atEnd()) { out += cc; out += advance(); continue; }
                if (cc == '\'') {
                    out += cc;
                    while (!atEnd() && peek() != '\'') out += advance();
                    if (!atEnd()) out += advance();
                    continue;
                }
                if (cc == '"') {
                    out += cc;
                    while (!atEnd() && peek() != '"') {
                        if (peek() == '\\' && peek(1) != '\0') { out += advance(); out += advance(); }
                        else out += advance();
                    }
                    if (!atEnd()) out += advance();
                    continue;
                }
                out += cc;
                if (cc == '{') depth++;
                else if (cc == '}') depth--;
            }
            continue;
        }
        if (c == '$' && peek(1) == '(') {
            // Command substitution used bare (not inside "quotes"): without
            // this, the '(' right after '$' would hit the operator-starting
            // terminator check above on the very next loop iteration,
            // splitting "$(echo one)" into a one-character Word("$") plus a
            // stray LParen token the parser doesn't know what to do with --
            // that previously hung the parser outright (an unhandled-token
            // infinite loop, the same bug class as Task 5's unhandled Pipe).
            // Depth-tracked so nested substitutions ($(echo $(echo x))) are
            // consumed as one unit; doesn't account for a literal paren
            // inside a quoted string within the substitution, a known
            // simplification.
            out += advance(); // '$'
            out += advance(); // '('
            int depth = 1;
            while (!atEnd() && depth > 0) {
                char cc = advance();
                out += cc;
                if (cc == '\\' && !atEnd()) { out += advance(); continue; }
                // Skip quoted spans so a paren inside '...'/"..." doesn't
                // throw off the depth count (e.g. $(echo 'x)y')).
                if (cc == '\'' || cc == '"') {
                    char q = cc;
                    while (!atEnd() && peek() != q) {
                        if (q == '"' && peek() == '\\') {
                            out += advance();
                            if (!atEnd()) out += advance();
                        } else {
                            out += advance();
                        }
                    }
                    if (!atEnd()) out += advance();
                    continue;
                }
                if (cc == '(') depth++;
                else if (cc == ')') depth--;
            }
            continue;
        }
        char ch = advance();
        out += ch;
        // Array literal assignment: `name=(...)` or `name+=(...)`. Detect an
        // unquoted identifier (optional `+`) followed immediately by `=(`, and
        // capture the balanced body behind sentinel '\x1c' so exec/declare/local
        // can parse its elements with full quote/expansion/comment support.
        if (ch == '=' && !atEnd() && peek() == '(' && out.size() >= 2) {
            size_t nameEnd = out.size() - 1;
            if (nameEnd > 1 && out[nameEnd - 1] == '+') nameEnd--;
            bool validName = nameEnd > 0 && (std::isalpha((unsigned char)out[0]) || out[0] == '_');
            for (size_t k = 1; validName && k < nameEnd; k++)
                if (!(std::isalnum((unsigned char)out[k]) || out[k] == '_')) validName = false;
            if (validName) {
                advance(); // '('
                out += '\x1c';
                int depth = 1;
                while (!atEnd() && depth > 0) {
                    char ac = advance();
                    if (ac == '\\') {
                        out += ac;
                        if (!atEnd()) out += advance();
                        continue;
                    }
                    if (ac == '\'' || ac == '"') {
                        out += ac;
                        while (!atEnd()) {
                            char q = advance();
                            out += q;
                            if (q == ac) break;
                            if (ac == '"' && q == '\\' && !atEnd()) out += advance();
                        }
                        continue;
                    }
                    if (ac == '#' && (out.back() == '\x1c' || std::isspace((unsigned char)out.back()))) {
                        while (!atEnd() && peek() != '\n') advance();
                        continue;
                    }
                    if (ac == '(') { depth++; out += ac; }
                    else if (ac == ')') {
                        depth--;
                        if (depth > 0) out += ac;
                    } else {
                        out += ac;
                    }
                }
                if (depth != 0)
                    throw ParseError(startLine, startCol, "unterminated array literal", true);
            }
        }
    }
    TokKind kind = keywordKind(out);
    Token tk{kind, out, startLine, startCol};
    tk.srcStart = startPos;
    tk.srcEnd = pos_;
    return tk;
}

// One here-doc awaiting its body: which token to fill, the terminator word,
// whether to strip leading tabs (<<-), and whether the delimiter was quoted
// (<<'EOF' -> literal body, no expansion).
struct PendingHeredoc {
    size_t tokenIndex;
    std::string delimiter;
    bool stripTabs;
    bool noExpand;
};

// Sentinel bytes marking a captured `[[ ... ]]` extended test / `(( ... ))`
// arithmetic construct in a Word's text. These control bytes never occur in
// real input, so the parser/exec can detect them unambiguously (see
// SENT_COND/SENT_ARITH in exec.cpp).
static const char SENT_COND  = '\x1d';  // `[[ ... ]]`  -> "\x1d" + raw inner
static const char SENT_ARITH = '\x1e';  // `(( ... ))`  -> "\x1e" + raw inner

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> toks;
    std::vector<PendingHeredoc> pending;

    // Are we at a command-word position? `[[` and `((` are only reserved words
    // (extended test / arithmetic) at the start of a command -- everywhere else
    // (`echo [[ x ]]`, a glob char-class) they are literal. Approximated by the
    // kind of the previously emitted token: a separator/keyword that introduces
    // a command list means the next word starts a fresh command.
    auto atCommandPos = [&]() -> bool {
        if (toks.empty()) return true;
        const Token& prev = toks.back();
        if (prev.kind == TokKind::Word && (prev.text == "!" || prev.text == "{" || prev.text == "always"))
            return true;
        switch (prev.kind) {
            case TokKind::Newline: case TokKind::Semi:  case TokKind::And:
            case TokKind::Or:      case TokKind::Pipe:  case TokKind::PipeErr:
            case TokKind::Amp:     case TokKind::LParen: case TokKind::RParen:
            case TokKind::If:      case TokKind::Then:  case TokKind::Elif:
            case TokKind::Else:    case TokKind::While: case TokKind::Until:
            case TokKind::Do:      case TokKind::For:   case TokKind::Select:
            case TokKind::DSemi:   case TokKind::SemiAmp: case TokKind::DSemiAmp:
                return true;
            default:
                return false;
        }
    };

    // Read one whole source line (up to and including the newline, which is
    // consumed). Used to collect here-doc bodies after a command line ends.
    auto readRawLine = [&](std::string& out) -> bool {
        if (atEnd()) return false;
        while (!atEnd() && peek() != '\n') out += advance();
        if (!atEnd()) advance(); // consume the '\n'
        return true;
    };

    for (;;) {
        skipSpacesAndComments();
        if (atEnd()) break;
        if (peek() == '\n') {
            int l = line_, c = col_;
            advance();
            toks.push_back(Token{TokKind::Newline, "\n", l, c});
            // After the command line's newline, collect any here-doc bodies
            // whose `<<` appeared on that line, in order.
            for (auto& ph : pending) {
                std::string body;
                bool terminated = false;
                for (;;) {
                    std::string lineText;
                    if (!readRawLine(lineText)) break; // ran out of input before the delimiter
                    std::string cmp = lineText;
                    if (ph.stripTabs) {
                        size_t t = 0;
                        while (t < cmp.size() && cmp[t] == '\t') t++;
                        cmp = cmp.substr(t);
                        size_t bt = 0;
                        while (bt < lineText.size() && lineText[bt] == '\t') bt++;
                        lineText = lineText.substr(bt);
                    }
                    if (cmp == ph.delimiter) { terminated = true; break; } // terminator, not added
                    body += lineText;
                    body += '\n';
                }
                // The closing delimiter never arrived in the input we have. In
                // interactive mode that just means the user hasn't typed the
                // rest yet -- signal `incomplete` so the REPL keeps collecting
                // lines (the continuation prompt), exactly like an unfinished
                // if/while/quote. Without this the opener ran immediately with
                // an empty body and the body lines became bogus commands
                // ("hello: command not found"). Reported as a normal (fatal)
                // parse error in non-interactive mode, where there IS no more.
                if (!terminated)
                    throw ParseError(line_, col_,
                                     "unterminated here-document (want `" + ph.delimiter + "')", true);
                toks[ph.tokenIndex].text = body;
                toks[ph.tokenIndex].heredocNoExpand = ph.noExpand;
            }
            pending.clear();
            continue;
        }
        // `[[ ... ]]` extended test: captured whole as a single sentinel-marked
        // Word so it never reaches the command/word path (where `[[` was being
        // "autocorrected" to `[`). Only at command position and only when a space
        // follows `[[` -- so a glob char-class like `[[:alnum:]]` in an argument
        // is left alone. Reads raw source up to the matching top-level `]]`.
        if (atCommandPos() && peek() == '[' && peek(1) == '[' &&
            (peek(2) == ' ' || peek(2) == '\t' || peek(2) == '\n')) {
            int l = line_, c = col_;
            size_t tokStart = pos_;
            advance(); advance(); // '[['
            std::string inner;
            bool closed = false;
            int bracketDepth = 0;
            while (!atEnd()) {
                char cc = peek();
                if (cc == '$' && peek(1) == '\'') {
                    inner += advance(); inner += advance();
                    while (!atEnd()) {
                        char qc = advance();
                        inner += qc;
                        if (qc == '\\' && !atEnd()) { inner += advance(); continue; }
                        if (qc == '\'') break;
                    }
                    continue;
                }
                if (cc == '\'' || cc == '"') {
                    char q = advance();
                    inner += q;
                    while (!atEnd()) {
                        char qc = advance();
                        inner += qc;
                        if (qc == q) break;
                        if (q == '"' && qc == '\\' && !atEnd()) inner += advance();
                    }
                    continue;
                }
                if (cc == '\\' && peek(1) != '\0') {
                    inner += advance();
                    inner += advance();
                    continue;
                }
                if (cc == '[') {
                    bracketDepth++;
                    inner += advance();
                    continue;
                }
                if (cc == ']' && bracketDepth > 0) {
                    bracketDepth--;
                    inner += advance();
                    continue;
                }
                if (cc == ']' && peek(1) == ']') {
                    char after = peek(2);
                    bool endBound = (after == '\0' || after == ' ' || after == '\t' || after == '\n' ||
                                     after == ';' || after == '&' || after == '|' || after == ')' ||
                                     after == '<' || after == '>');
                    if (endBound) { advance(); advance(); closed = true; break; }
                }
                if (cc == '\n') { advance(); inner += ' '; continue; }
                inner += advance();
            }
            if (!closed && atEnd())
                throw ParseError(l, c, "unterminated '[[' conditional expression", true);
            Token tk{TokKind::Word, std::string(1, SENT_COND) + inner, l, c};
            tk.srcStart = tokStart;
            tk.srcEnd = pos_;
            toks.push_back(std::move(tk));
            continue;
        }
        if (atCommandPos() && peek() == '(' && peek(1) == '(') {
            int l = line_, c = col_;
            size_t tokStart = pos_;
            advance(); advance(); // '(('
            std::string inner;
            int bal = 0;
            bool closed = false;
            while (!atEnd()) {
                if (peek() == ')' && peek(1) == ')' && bal == 0) { advance(); advance(); closed = true; break; }
                char cc = advance();
                if (cc == '(') bal++;
                else if (cc == ')') bal--;
                inner += cc;
            }
            if (!closed && atEnd())
                throw ParseError(l, c, "unterminated '((' arithmetic expression", true);
            Token tk{TokKind::Word, std::string(1, SENT_ARITH) + inner, l, c};
            tk.srcStart = tokStart;
            tk.srcEnd = pos_;
            toks.push_back(std::move(tk));
            continue;
        }
        // Process substitution is a word, not a redirection operator.
        if ((peek() == '<' || peek() == '>') && peek(1) == '(') {
            toks.push_back(lexWord());
            continue;
        }
        // Here-string: `<<< word` (Bash/Zsh). Checked before `<<` here-doc.
        if (peek() == '<' && peek(1) == '<' && peek(2) == '<') {
            int l = line_, c = col_;
            advance(); advance(); advance(); // '<<<'
            toks.push_back(Token{TokKind::RedirHerestring, "<<<", l, c});
            continue;
        }
        // Combined stdout+stderr redirect: `&>> file` / `&> file` (plus Zsh clobber `&>|`/`&>!`/`&>>|`/`&>>!`).
        if (peek() == '&' && peek(1) == '>') {
            int l = line_, c = col_;
            advance(); advance(); // '&>'
            bool app = false;
            if (peek() == '>') { advance(); app = true; }
            if (peek() == '|' || peek() == '!') advance(); // Zsh force-clobber
            toks.push_back(Token{app ? TokKind::RedirBothAppend : TokKind::RedirBothOut,
                                 app ? "&>>" : "&>", l, c});
            continue;
        }
        // Here-doc: `<<` or `<<-`, followed by a (possibly quoted) delimiter.
        // Checked before the general redirect scanner so `<<` isn't read as two
        // input redirects.
        if (peek() == '<' && peek(1) == '<') {
            int l = line_, c = col_;
            advance(); advance(); // '<<'
            bool stripTabs = false;
            if (peek() == '-') { advance(); stripTabs = true; }
            while (!atEnd() && (peek() == ' ' || peek() == '\t')) advance();
            // Read the delimiter word (supports 'EOF', "EOF", \EOF, and mixed E'O'F).
            std::string delim;
            bool noExpand = false;
            while (!atEnd() && peek() != ' ' && peek() != '\t' && peek() != '\n' &&
                   std::string("|&;<>()").find(peek()) == std::string::npos) {
                char dc = peek();
                if (dc == '\'' || dc == '"') {
                    char q = advance();
                    noExpand = true;
                    while (!atEnd() && peek() != q) delim += advance();
                    if (!atEnd()) advance();
                } else if (dc == '\\') {
                    advance();
                    noExpand = true;
                    if (!atEnd()) delim += advance();
                } else {
                    delim += advance();
                }
            }
            toks.push_back(Token{TokKind::RedirHeredoc, "", l, c});
            pending.push_back(PendingHeredoc{toks.size() - 1, delim, stripTabs, noExpand});
            continue;
        }
        // Redirections with an optional leading fd (or Zsh `{fdvar}`) and fd-duplication:
        //   >  >>  >|  >!  >>|  <   N>  N>>  N<   N<<  N<<<  >&M  N>&M  <&M  N>&-  >&file  {fd}<  {fd}<&-
        {
            size_t p = pos_;
            std::string fdVar;
            if (p < src_.size() && src_[p] == '{') {
                size_t q = p + 1;
                if (q < src_.size() && (std::isalpha((unsigned char)src_[q]) || src_[q] == '_')) {
                    q++;
                    while (q < src_.size() && (std::isalnum((unsigned char)src_[q]) || src_[q] == '_')) q++;
                    if (q < src_.size() && src_[q] == '}' &&
                        q + 1 < src_.size() && (src_[q + 1] == '<' || src_[q + 1] == '>') &&
                        !(q + 2 < src_.size() && src_[q + 2] == '(')) {
                        fdVar = src_.substr(p + 1, q - (p + 1));
                        p = q + 1;
                    }
                }
            }
            if (fdVar.empty()) {
                while (p < src_.size() && std::isdigit((unsigned char)src_[p])) p++;
            }
            if (p < src_.size() && (src_[p] == '<' || src_[p] == '>') &&
                !(p + 1 < src_.size() && src_[p + 1] == '(')) {
                int l = line_, c = col_;
                int fdnum = (fdVar.empty() && p > pos_) ? std::atoi(src_.substr(pos_, p - pos_).c_str()) : -1;
                while (pos_ < p) advance();       // consume fd digits or `{fdVar}`
                if (peek() == '<' && peek(1) == '<' && peek(2) == '<') {
                    advance(); advance(); advance();
                    Token tk{TokKind::RedirHerestring, "<<<", l, c};
                    tk.fd = fdnum;
                    tk.fdVar = fdVar;
                    toks.push_back(tk);
                    continue;
                }
                if (peek() == '<' && peek(1) == '<') {
                    advance(); advance();
                    bool stripTabs = false;
                    if (peek() == '-') { advance(); stripTabs = true; }
                    while (!atEnd() && (peek() == ' ' || peek() == '\t')) advance();
                    std::string delim;
                    bool noExpand = false;
                    while (!atEnd() && peek() != ' ' && peek() != '\t' && peek() != '\n' &&
                           std::string("|&;<>()").find(peek()) == std::string::npos) {
                        char dc = peek();
                        if (dc == '\'' || dc == '"') {
                            char q = advance(); noExpand = true;
                            while (!atEnd() && peek() != q) delim += advance();
                            if (!atEnd()) advance();
                        } else if (dc == '\\') {
                            advance(); noExpand = true;
                            if (!atEnd()) delim += advance();
                        } else delim += advance();
                    }
                    Token tk{TokKind::RedirHeredoc, "", l, c};
                    tk.fd = fdnum;
                    tk.fdVar = fdVar;
                    toks.push_back(tk);
                    pending.push_back(PendingHeredoc{toks.size() - 1, delim, stripTabs, noExpand});
                    continue;
                }
                char dir = advance();             // '<' or '>'
                // Read-write redirect `<>` / `N<>` / `{fd}<>`
                if (dir == '<' && peek() == '>') {
                    advance();
                    Token tk{TokKind::RedirInOut, "<>", l, c};
                    tk.fd = fdnum;
                    tk.fdVar = fdVar;
                    toks.push_back(std::move(tk));
                    continue;
                }
                bool append = (dir == '>' && peek() == '>');
                if (append) advance();
                bool clobber = false;
                if (dir == '>' && (peek() == '|' || peek() == '!')) {
                    advance(); // POSIX/Zsh force-clobber (`>|`, `>!`, `>>|`, `>>!`)
                    clobber = true;
                } else if (peek() == '&') {       // fd-duplication OR Bash/Zsh `>& file`
                    advance();
                    // Check if immediately `-`, digit, `$var`, or quoted `"$fd"` / `'$fd'`
                    size_t sp = pos_;
                    while (sp < src_.size() && (src_[sp] == ' ' || src_[sp] == '\t')) sp++;
                    bool isExplicitDupCtx = (fdnum >= 0 || !fdVar.empty() || dir == '<');
                    bool hasImmediateDup = (peek() == '-' || std::isdigit((unsigned char)peek()) ||
                                            peek() == '$' ||
                                            (peek() == '"' && (peek(1) == '$' || peek(1) == '-' || std::isdigit((unsigned char)peek(1)))) ||
                                            (isExplicitDupCtx && (peek() == '"' || peek() == '\'')));
                    bool hasSpacedDup = isExplicitDupCtx && sp < src_.size() &&
                                        (src_[sp] == '-' || std::isdigit((unsigned char)src_[sp]) ||
                                         src_[sp] == '$' || src_[sp] == '"' || src_[sp] == '\'');
                    if (!hasImmediateDup && !hasSpacedDup && !isExplicitDupCtx && dir == '>') {
                        // Bash/Zsh `>& file` / `>>& file` redirects both stdout and stderr!
                        if (peek() == '|' || peek() == '!') { advance(); clobber = true; }
                        Token tk{append ? TokKind::RedirBothAppend : TokKind::RedirBothOut,
                                 append ? ">>&" : ">&", l, c};
                        tk.clobber = clobber;
                        toks.push_back(std::move(tk));
                        continue;
                    }
                    if (!hasImmediateDup && hasSpacedDup) {
                        while (pos_ < sp) advance();
                    }
                    int dupFd = -1;
                    bool moveFd = false;
                    std::string dupFdExpr;
                    if (peek() == '$' || peek() == '"' || peek() == '\'') {
                        // Read full word expression (e.g. `"$fd"`, `"$_ble_util_fd"-`, `$fd`)
                        Token w = lexWord();
                        dupFdExpr = w.text;
                        if (!dupFdExpr.empty() && dupFdExpr.back() == '-' && dupFdExpr.size() > 1) {
                            moveFd = true;
                            dupFdExpr.pop_back();
                        }
                    } else if (peek() == '-') {
                        advance();
                        dupFd = -1;
                    } else {
                        std::string t;
                        while (!atEnd() && std::isdigit((unsigned char)peek())) t += advance();
                        dupFd = t.empty() ? -1 : std::atoi(t.c_str());
                        if (peek() == '-') { advance(); moveFd = true; }
                    }
                    Token tk{TokKind::RedirDup, "", l, c};
                    tk.fd = (fdnum >= 0) ? fdnum : (dir == '>' ? 1 : 0);
                    tk.dupFd = dupFd;
                    tk.fdVar = fdVar;
                    tk.dupFdExpr = std::move(dupFdExpr);
                    tk.moveFd = moveFd;
                    toks.push_back(std::move(tk));
                    continue;
                }
                // Preserve the legacy dedicated `2>` token (RedirErrOut) so the
                // existing stderr-redirect path/tests are unchanged; other fds
                // use the general fd-carrying Out/Append/In tokens.
                if (fdVar.empty() && fdnum == 2 && dir == '>' && !append && !clobber) {
                    toks.push_back(Token{TokKind::RedirErrOut, "2>", l, c});
                    continue;
                }
                TokKind k = (dir == '<') ? TokKind::RedirIn
                          : (append ? TokKind::RedirAppend : TokKind::RedirOut);
                Token tk{k, dir == '<' ? "<" : (append ? ">>" : ">"), l, c};
                tk.fd = fdnum;
                tk.fdVar = fdVar;
                tk.clobber = clobber;
                toks.push_back(std::move(tk));
                continue;
            }
        }
        if (std::string("|&;<>()").find(peek()) != std::string::npos) {
            int l = line_, c = col_;
            size_t tokStart = pos_;
            char ch = advance();
            TokKind kind;
            std::string text(1, ch);
            switch (ch) {
                case '|':
                    if (peek() == '|') { advance(); text += '|'; kind = TokKind::Or; }
                    else if (peek() == '&') { advance(); text += '&'; kind = TokKind::PipeErr; }
                    else kind = TokKind::Pipe;
                    break;
                case '&':
                    if (peek() == '&') { advance(); text += '&'; kind = TokKind::And; }
                    else if (peek() == '|' || peek() == '!') { text += advance(); kind = TokKind::Amp; } // Zsh `&|` / `&!` disowned bg
                    else kind = TokKind::Amp;
                    break;
                case ';':
                    if (peek() == ';') {
                        advance(); text += ';';
                        if (peek() == '&') { advance(); text += '&'; kind = TokKind::DSemiAmp; }
                        else kind = TokKind::DSemi;
                    } else if (peek() == '&') {
                        advance(); text += '&'; kind = TokKind::SemiAmp;
                    } else {
                        kind = TokKind::Semi;
                    }
                    break;
                case '(': kind = TokKind::LParen; break;
                case ')': kind = TokKind::RParen; break;
                case '>': kind = (peek() == '>') ? (advance(), text += '>', TokKind::RedirAppend) : TokKind::RedirOut; break;
                case '<': kind = TokKind::RedirIn; break;
                default: kind = TokKind::Word; break;
            }
            Token tk{kind, text, l, c};
            tk.srcStart = tokStart;
            tk.srcEnd = pos_;
            toks.push_back(std::move(tk));
            continue;
        }
        Token w = lexWord();
        // zsh-style glob qualifier: a `(...)` attached with NO space directly
        // after a word that contains a glob metacharacter (* ? [) OR after a
        // quoted/path/var word like `"$cache"(Nm-1)` when `(...)` contains only
        // qualifier syntax (never empty `()` like `foo()`).
        if (!atEnd() && peek() == '(' && peek(1) != ')') {
            bool attachQual = (w.text.find_first_of("*?[") != std::string::npos);
            if (!attachQual && !w.text.empty() &&
                (w.text.back() == '\x01' || w.text.back() == '\x02' ||
                 w.text.find('/') != std::string::npos || w.text.find('$') != std::string::npos)) {
                size_t scan = pos_ + 1;
                bool ok = true;
                while (scan < src_.size() && src_[scan] != ')') {
                    char qc = src_[scan++];
                    if (!std::strchr("ND.-/@x*rwLmhdwMs+-0123456789oOn[],:kgtreha", qc)) { ok = false; break; }
                }
                if (ok && scan < src_.size() && src_[scan] == ')' && scan > pos_ + 1) attachQual = true;
            }
            if (attachQual) {
                std::string q(1, advance()); // '('
                int depth = 1;
                while (!atEnd() && depth > 0) {
                    char cc = advance();
                    if (cc == '(') depth++;
                    else if (cc == ')') depth--;
                    q += cc;
                }
                w.text += q;
            }
        }
        toks.push_back(w);
    }
    // A here-doc opener with NO following newline yet (the common interactive
    // case: you just typed `cat << EOF` and pressed Enter -- readLine strips the
    // newline, so the body-collection above, which only fires on a '\n', never
    // ran). The body/delimiter are still coming on later lines, so signal
    // `incomplete` and let the REPL keep collecting -- otherwise the opener runs
    // instantly with an empty body and your body lines become stray commands.
    if (!pending.empty())
        throw ParseError(line_, col_,
                         "unterminated here-document (want `" + pending.front().delimiter + "')", true);
    toks.push_back(Token{TokKind::End, "", line_, col_});
    return toks;
}
