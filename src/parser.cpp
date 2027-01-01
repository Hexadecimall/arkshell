#include "parser.h"
#include "compat.h"

static Redirect::Kind redirKindFor(TokKind t) {
    switch (t) {
        case TokKind::RedirIn: return Redirect::Kind::In;
        case TokKind::RedirInOut: return Redirect::Kind::InOut;
        case TokKind::RedirOut: return Redirect::Kind::Out;
        case TokKind::RedirAppend: return Redirect::Kind::Append;
        case TokKind::RedirErrOut: return Redirect::Kind::ErrOut;
        case TokKind::RedirBothOut: return Redirect::Kind::BothOut;
        case TokKind::RedirBothAppend: return Redirect::Kind::BothAppend;
        case TokKind::RedirHerestring: return Redirect::Kind::HereString;
        default: return Redirect::Kind::Out; // unreachable given call sites
    }
}

static bool isWordOrKeyword(TokKind k) {
    switch (k) {
        case TokKind::Word: case TokKind::If: case TokKind::Then: case TokKind::Else:
        case TokKind::Elif: case TokKind::Fi: case TokKind::While: case TokKind::Until:
        case TokKind::Do: case TokKind::Done: case TokKind::For: case TokKind::Select:
        case TokKind::In: case TokKind::Case: case TokKind::Esac: case TokKind::Function:
            return true;
        default:
            return false;
    }
}

// Consume ONE redirection token (and its filename, if any) into node->redirects.
// Returns false if the current token isn't a redirection.
bool Parser::parseRedirectInto(Node* node) {
    TokKind k = peek().kind;
    if (k == TokKind::RedirHeredoc) {
        const Token& t = advance();
        Redirect r{Redirect::Kind::HereDoc, t.text, !t.heredocNoExpand};
        r.fd = t.fd;
        r.fdVar = t.fdVar;
        node->redirects.push_back(std::move(r));
        return true;
    }
    if (k == TokKind::RedirDup) {
        // `N>&M` / `>&M` / `<&M` / `<&$fd` / `N>&M-` / `{fd}<&-`
        const Token& t = advance();
        Redirect r{Redirect::Kind::DupFd, "", true};
        r.fd = t.fd; r.dupFd = t.dupFd; r.fdVar = t.fdVar;
        r.dupFdExpr = t.dupFdExpr; r.moveFd = t.moveFd;
        node->redirects.push_back(std::move(r));
        return true;
    }
    if (k == TokKind::RedirIn || k == TokKind::RedirInOut || k == TokKind::RedirOut ||
        k == TokKind::RedirAppend || k == TokKind::RedirErrOut ||
        k == TokKind::RedirBothOut || k == TokKind::RedirBothAppend ||
        k == TokKind::RedirHerestring) {
        Redirect::Kind rk = redirKindFor(k);
        const Token& op = advance(); // consume the operator (carries the fd)
        int fd = op.fd;
        std::string fdVar = op.fdVar;
        bool clobber = op.clobber;
        if (!isWordOrKeyword(peek().kind)) // a redirection needs a filename/string word next
            throw ParseError(peek().line, peek().col, "expected filename after redirection",
                              peek().kind == TokKind::End);
        std::string target = advance().text; // the filename or here-string word
        Redirect r{rk, target, true};
        r.fd = fd;
        r.fdVar = std::move(fdVar);
        r.clobber = clobber;
        node->redirects.push_back(std::move(r));
        return true;
    }
    return false;
}

// Redirections trailing a compound/subshell: `for ...; done > f`, `(a;b) 2>&1`.
void Parser::parseTrailingRedirects(Node* node) {
    while (parseRedirectInto(node)) { /* keep consuming */ }
}

std::unique_ptr<Node> Parser::parseCommand() {
    auto node = std::make_unique<Node>();
    node->kind = NodeKind::Command;
    while (!atStatementEnd()) {
        TokKind k = peek().kind;
        if (parseRedirectInto(node.get())) continue;
        // PowerShell call operator `& <command> [args...]` at start of simple command.
        if (k == TokKind::Amp && node->words.empty() && node->redirects.empty() &&
            arkcompat::pwshEnabled() && pos_ + 1 < toks_.size() && toks_[pos_ + 1].kind == TokKind::Word) {
            advance();
            continue;
        }
        // Pipe/And/Or/Amp/RParen (and unquoted `}` inside a brace block) end a simple command.
        if (k == TokKind::Pipe || k == TokKind::PipeErr || k == TokKind::And ||
            k == TokKind::Or || k == TokKind::Amp || k == TokKind::RParen) {
            break;
        }
        if (braceGroupDepth_ > 0 && k == TokKind::Word && peek().text == "}") {
            break;
        }
        node->words.push_back(advance().text);
    }
    return node;
}

// One stage of a pipeline: either a `( subshell )` or a simple command. This
// is what lets a subshell appear at any pipeline position -- `(a;b) | c`,
// `c | (a;b)` -- with the pipe correctly consumed (a bare parseCommand can't
// parse a subshell, so those pipes used to be left dangling).
std::unique_ptr<Node> Parser::parsePipelineElement() {
    // A `( subshell )` or a compound command (if/while/for/case) can each be a
    // pipeline stage -- `for x in ..; do ..; done | wc`, `cmd | while read l; do ..`.
    // Each may also carry trailing redirects -- `for ..; done > f`, `(a;b) 2>&1`.
    std::unique_ptr<Node> node;
    if (check(TokKind::LParen) && peekKind(1) == TokKind::RParen) {
        // Zsh anonymous function: `() { body; } [args...]`
        advance(); // '('
        advance(); // ')'
        while (check(TokKind::Newline)) advance();
        node = std::make_unique<Node>();
        node->kind = NodeKind::AnonFunc;
        node->funcBody = parseFunctionBody();
        while (!atStatementEnd()) {
            TokKind k = peek().kind;
            if (parseRedirectInto(node.get())) continue;
            if (k == TokKind::Pipe || k == TokKind::PipeErr || k == TokKind::And ||
                k == TokKind::Or || k == TokKind::Amp || k == TokKind::RParen) break;
            if (k == TokKind::Word && peek().text == "}") break;
            node->words.push_back(advance().text);
        }
        return node;
    } else if (check(TokKind::LParen)) {
        advance(); // '('
        node = std::make_unique<Node>();
        node->kind = NodeKind::Subshell;
        node->children.push_back(parseStatementList({TokKind::RParen}));
        expect(TokKind::RParen, ")");
    } else if (check(TokKind::Word) && peek().text == "{") {
        // Brace group `{ list; }` -- or Zsh `{ try_list; } always { always_list; }`.
        advance(); // '{'
        auto grp = std::make_unique<Node>();
        grp->kind = NodeKind::Group;
        {
            struct DepthGuard { int& d; DepthGuard(int& x) : d(x) { d++; } ~DepthGuard() { d--; } } dg(braceGroupDepth_);
            grp->children.push_back(parseStatementList({}, /*stopOnCloseBrace=*/true));  // stops at Word "}"
        }
        if (check(TokKind::Word) && peek().text == "}") advance();
        else throw ParseError(peek().line, peek().col,
                              "syntax error: expected '}' to close brace group",
                              peek().kind == TokKind::End);
        if (check(TokKind::Word) && peek().text == "always") {
            advance(); // 'always'
            while (check(TokKind::Newline)) advance();
            auto ta = std::make_unique<Node>();
            ta->kind = NodeKind::TryAlways;
            ta->children.push_back(std::move(grp));
            ta->children.push_back(parsePipelineElement());
            node = std::move(ta);
        } else {
            node = std::move(grp);
        }
    } else if (check(TokKind::Word) && peek().text == "repeat" && peekKind(1) == TokKind::Word) {
        // Zsh `repeat N { body; }` / `repeat N; do body; done` / `repeat N cmd`
        advance(); // 'repeat'
        node = std::make_unique<Node>();
        node->kind = NodeKind::Repeat;
        node->forVar = advance().text; // count expression word
        while (check(TokKind::Semi) || check(TokKind::Newline)) advance();
        if (check(TokKind::Do)) {
            advance();
            node->children.push_back(parseStatementList({TokKind::Done}));
            expect(TokKind::Done, "done");
        } else {
            node->children.push_back(parsePipelineElement());
        }
    } else if (check(TokKind::If)) {
        node = parseIf();
    } else if (check(TokKind::While)) {
        node = parseWhile(false);
    } else if (check(TokKind::Until)) {
        node = parseWhile(true);
    } else if (check(TokKind::For)) {
        node = parseFor();
    } else if (check(TokKind::Select)) {
        node = parseSelect();
    } else if (check(TokKind::Case)) {
        node = parseCase();
    } else {
        return parseCommand(); // parseCommand handles its own redirects inline
    }
    parseTrailingRedirects(node.get());
    return node;
}

std::unique_ptr<Node> Parser::parsePipeline() {
    auto first = parsePipelineElement();
    if (!check(TokKind::Pipe) && !check(TokKind::PipeErr)) return first;
    auto pipe = std::make_unique<Node>();
    pipe->kind = NodeKind::Pipeline;
    pipe->children.push_back(std::move(first));
    while (check(TokKind::Pipe) || check(TokKind::PipeErr)) {
        bool errPipe = check(TokKind::PipeErr);
        advance();
        pipe->pipeErr.push_back(errPipe);
        while (check(TokKind::Newline)) advance(); // allow multiline pipelines after `|` / `|&`
        pipe->children.push_back(parsePipelineElement());
    }
    pipe->pipeErr.push_back(false);
    return pipe;
}

std::unique_ptr<Node> Parser::parseStatementList(std::initializer_list<TokKind> stopTokens, bool stopOnCloseBrace) {
    auto list = std::make_unique<Node>();
    list->kind = NodeKind::List;
    for (;;) {
        while (check(TokKind::Newline) || check(TokKind::Semi)) advance();
        bool stop = false;
        for (TokKind t : stopTokens) if (check(t)) { stop = true; break; }
        if (stop || check(TokKind::End)) break;
        if (stopOnCloseBrace && check(TokKind::Word) && peek().text == "}") break;
        if (!stopOnCloseBrace && check(TokKind::Word) && peek().text == "}") {
            throw ParseError(peek().line, peek().col, "syntax error near unexpected token '}'", false);
        }
        // No-progress guard: if parseStatement() consumes NOTHING (e.g. a
        // stray ';;' or ')' that no rule handles), we'd loop forever -- the
        // recurring "unhandled token stalls the parser" hang, hit generically
        // here so any such token becomes a clean syntax error instead.
        size_t before = pos_;
        list->children.push_back(parseStatement());
        if (pos_ == before) {
            throw ParseError(peek().line, peek().col,
                              "syntax error near unexpected token '" + peek().text + "'",
                              peek().kind == TokKind::End);
        }
    }
    return list;
}

std::unique_ptr<Node> Parser::parseIf(bool isElif) {
    advance(); // consume 'if' (or 'elif' when recursed)
    auto ifn = std::make_unique<Node>();
    ifn->kind = NodeKind::If;
    ifn->children.push_back(parseStatementList({TokKind::Then}));           // condition
    expect(TokKind::Then, "then");
    ifn->children.push_back(parseStatementList({TokKind::Elif, TokKind::Else, TokKind::Fi})); // then-body
    // `elif COND; then ...` becomes the else-branch modeled as a nested If.
    // The nested parseIf(true) does NOT consume the shared `fi` -- only the
    // outermost `if` does, once the whole chain has unwound.
    if (check(TokKind::Elif)) {
        ifn->children.push_back(parseIf(/*isElif=*/true));
    } else if (check(TokKind::Else)) {
        advance();
        ifn->children.push_back(parseStatementList({TokKind::Fi}));         // else-body
    }
    if (!isElif) expect(TokKind::Fi, "fi");
    return ifn;
}

std::unique_ptr<Node> Parser::parseWhile(bool isUntil) {
    advance(); // consume 'while' or 'until'
    auto wn = std::make_unique<Node>();
    wn->kind = isUntil ? NodeKind::Until : NodeKind::While;
    wn->children.push_back(parseStatementList({TokKind::Do}));
    expect(TokKind::Do, "do");
    wn->children.push_back(parseStatementList({TokKind::Done}));
    expect(TokKind::Done, "done");
    return wn;
}

std::unique_ptr<Node> Parser::parseSelect() {
    advance(); // 'select'
    auto sn = std::make_unique<Node>();
    sn->kind = NodeKind::Select;
    sn->forVar = advance().text;
    while (check(TokKind::Newline)) advance();
    if (check(TokKind::In)) {
        advance();
        while (!atStatementEnd() && !check(TokKind::Do)) sn->forWords.push_back(advance().text);
    } else {
        sn->forWords.push_back("\x01$@\x01");
    }
    while (check(TokKind::Semi) || check(TokKind::Newline)) advance();
    expect(TokKind::Do, "do");
    sn->children.push_back(parseStatementList({TokKind::Done}));
    expect(TokKind::Done, "done");
    return sn;
}

std::unique_ptr<Node> Parser::parseFor() {
    advance(); // 'for'
    auto fn = std::make_unique<Node>();
    fn->kind = NodeKind::For;

    // C-style loop: `for (( init; cond; step )); do ... done`. The lexer captured
    // the `(( ... ))` header as one sentinel-marked Word ('\x1e' + inner). Split
    // the inner on top-level ';' into the three arithmetic clauses and stash them
    // in forWords, marking the loop with forVar = "\x1e" so runFor picks the
    // C-style path. A missing clause (e.g. `for ((;;))`) yields an empty string.
    if (check(TokKind::Word) && !peek().text.empty() && peek().text[0] == '\x1e') {
        std::string inner = advance().text.substr(1);
        std::vector<std::string> parts;
        std::string cur;
        int depth = 0;
        for (char ch : inner) {
            if (ch == '(') depth++;
            else if (ch == ')') depth--;
            if (ch == ';' && depth == 0) { parts.push_back(cur); cur.clear(); }
            else cur += ch;
        }
        parts.push_back(cur);
        while (parts.size() < 3) parts.push_back("");
        fn->forVar = "\x1e"; // C-style marker
        fn->forWords = {parts[0], parts[1], parts[2]};
        while (check(TokKind::Semi) || check(TokKind::Newline)) advance();
        expect(TokKind::Do, "do");
        fn->children.push_back(parseStatementList({TokKind::Done}));
        expect(TokKind::Done, "done");
        return fn;
    }

    fn->forVar = advance().text; // variable name
    // Zsh multi-variable for loop: `for k v (a 1 b 2); do ... done` / `for k v in ...`
    while (check(TokKind::Word)) {
        fn->extraForVars.push_back(advance().text);
    }
    // Zsh short-for: `for x (a b c) { ... }` or `for x (a b c) cmd`
    if (check(TokKind::LParen)) {
        advance(); // '('
        while (!check(TokKind::RParen) && !check(TokKind::End)) {
            if (check(TokKind::Newline)) { advance(); continue; }
            fn->forWords.push_back(advance().text);
        }
        expect(TokKind::RParen, ")");
        while (check(TokKind::Semi) || check(TokKind::Newline)) advance();
        if (check(TokKind::Do)) {
            advance();
            fn->children.push_back(parseStatementList({TokKind::Done}));
            expect(TokKind::Done, "done");
        } else {
            fn->children.push_back(parsePipelineElement());
        }
        return fn;
    }
    while (check(TokKind::Newline)) advance();
    if (check(TokKind::In)) {
        advance(); // 'in'
        while (!atStatementEnd() && !check(TokKind::Do)) {
            fn->forWords.push_back(advance().text);
        }
    } else {
        fn->forWords.push_back("\x01$@\x01");
    }
    while (check(TokKind::Semi) || check(TokKind::Newline)) advance(); // separator(s) before 'do'
    if (check(TokKind::Word) && peek().text == "{") {
        // Zsh brace-body for loop: `for x in a b; { echo $x; }`
        fn->children.push_back(parsePipelineElement());
        return fn;
    }
    expect(TokKind::Do, "do");
    fn->children.push_back(parseStatementList({TokKind::Done}));
    expect(TokKind::Done, "done");
    return fn;
}

std::unique_ptr<Node> Parser::parseCase() {
    advance(); // 'case'
    auto cn = std::make_unique<Node>();
    cn->kind = NodeKind::Case;
    cn->caseWord = advance().text;
    while (check(TokKind::Newline)) advance();
    expect(TokKind::In, "in");
    while (check(TokKind::Newline) || check(TokKind::Semi)) advance();
    // Stop at End as well as Esac -- otherwise a `case` with no matching
    // `esac` walks off the end of the token stream (advance() past the End
    // sentinel) and reads out of bounds: a SIGBUS. expect(Esac) below then
    // reports the missing esac cleanly (incomplete on End -> continuation
    // prompt interactively).
    while (!check(TokKind::Esac) && !check(TokKind::End)) {
        // A clause pattern may have an optional POSIX leading '(' (e.g. `(a|b)`)
        // AND/OR Zsh extended-glob parenthesized groups inside the pattern
        // (e.g. `plugin::(disable|enable|load))`, `(http|https)://*)`).
        // Distinguish POSIX optional '(' from a Zsh glob group by peeking past
        // the matching ')': if followed by ')', '|', Word, or '(', it's a glob group.
        if (check(TokKind::LParen)) {
            int bal = 0;
            size_t scan = pos_;
            while (scan < toks_.size()) {
                if (toks_[scan].kind == TokKind::LParen) bal++;
                else if (toks_[scan].kind == TokKind::RParen) { bal--; if (bal == 0) break; }
                else if (toks_[scan].kind == TokKind::End) break;
                scan++;
            }
            TokKind after = (scan + 1 < toks_.size()) ? toks_[scan + 1].kind : TokKind::End;
            bool adjacent = (scan + 1 < toks_.size() && toks_[scan].srcEnd == toks_[scan + 1].srcStart);
            bool isGlobGroup = (after == TokKind::RParen || after == TokKind::Pipe);
            if (!isGlobGroup && adjacent && (after == TokKind::Word || after == TokKind::LParen)) {
                // Only treat `(a|b)word` as a Zsh glob group (like `(http|https)://*)`)
                // if a real case-pattern closing `)` follows before any statement boundary;
                // otherwise `(pat)cmd ;;` is POSIX optional `(` with no space before `cmd`.
                int pd = 0;
                for (size_t k = scan + 1; k < toks_.size(); k++) {
                    TokKind tk = toks_[k].kind;
                    if (tk == TokKind::LParen) pd++;
                    else if (tk == TokKind::RParen) {
                        if (pd == 0) { isGlobGroup = true; break; }
                        pd--;
                    } else if (tk == TokKind::DSemi || tk == TokKind::SemiAmp || tk == TokKind::DSemiAmp ||
                               tk == TokKind::Semi || tk == TokKind::Newline || tk == TokKind::Esac || tk == TokKind::End) {
                        break;
                    }
                }
            }
            if (!isGlobGroup) advance(); // optional POSIX leading '('
        }
        std::string pattern;
        int parenDepth = 0;
        while (!check(TokKind::End)) {
            if (check(TokKind::RParen)) {
                if (parenDepth == 0) break;
                parenDepth--;
                pattern += ')';
                advance();
            } else if (check(TokKind::LParen)) {
                parenDepth++;
                pattern += '(';
                advance();
            } else if (check(TokKind::Pipe)) {
                pattern += '|';
                advance();
            } else {
                pattern += advance().text;
            }
        }
        if (check(TokKind::RParen)) advance(); // ')'
        auto body = parseStatementList({TokKind::DSemi, TokKind::SemiAmp, TokKind::DSemiAmp, TokKind::Esac});
        CaseTerm term = CaseTerm::Break;
        if (check(TokKind::DSemi)) { advance(); term = CaseTerm::Break; }
        else if (check(TokKind::SemiAmp)) { advance(); term = CaseTerm::Fallthrough; }
        else if (check(TokKind::DSemiAmp)) { advance(); term = CaseTerm::TestNext; }
        cn->caseClauses.emplace_back(pattern, std::move(body));
        cn->caseTerms.push_back(term);
        while (check(TokKind::Newline) || check(TokKind::Semi)) advance();
    }
    expect(TokKind::Esac, "esac");
    return cn;
}

std::unique_ptr<Node> Parser::parseFunctionBody() {
    if (check(TokKind::Word) && peek().text == "{") {
        advance();
        std::unique_ptr<Node> body;
        {
            struct DepthGuard { int& d; DepthGuard(int& x) : d(x) { d++; } ~DepthGuard() { d--; } } dg(braceGroupDepth_);
            body = parseStatementList({}, /*stopOnCloseBrace=*/true);
        }
        if (check(TokKind::Word) && peek().text == "}") advance();
        else throw ParseError(peek().line, peek().col, "expected '}' to close function body",
                              peek().kind == TokKind::End);
        return body;
    }
    if (check(TokKind::LParen) || check(TokKind::If) || check(TokKind::While) ||
        check(TokKind::Until) || check(TokKind::For) || check(TokKind::Select) ||
        check(TokKind::Case)) {
        return parsePipelineElement();
    }
    throw ParseError(peek().line, peek().col, "expected '{' for function body",
                      peek().kind == TokKind::End);
}

std::unique_ptr<Node> Parser::parseFunctionDef() {
    advance(); // 'function'
    auto fn = std::make_unique<Node>();
    fn->kind = NodeKind::FunctionDef;
    fn->line = peek().line;
    fn->funcName = advance().text;
    if (check(TokKind::LParen)) {
        advance(); // '('
        if (check(TokKind::RParen)) advance(); // ')'
    } else {
        // Zsh multi-name function definition: `function a b c { ... }`
        while (check(TokKind::Word) && peek().text != "{") {
            fn->extraFuncNames.push_back(advance().text);
        }
    }
    while (check(TokKind::Newline)) advance(); // allow a newline before the body
    size_t bodyStartOff = peek().srcStart;
    fn->funcBody = parseFunctionBody();
    size_t bodyEndOff = (pos_ > 0 && pos_ <= toks_.size()) ? toks_[pos_ - 1].srcEnd : 0;
    if (!rawSrc_.empty() && bodyEndOff > bodyStartOff && bodyEndOff <= rawSrc_.size()) {
        fn->funcRawBody = rawSrc_.substr(bodyStartOff, bodyEndOff - bodyStartOff);
    }
    return fn;
}

std::unique_ptr<Node> Parser::parseStatement() {
    int stmtLine = peek().line;
    // Bash/Zsh `time [-p] pipeline` reserved word: times any pipeline or compound command.
    if (check(TokKind::Word) && peek().text == "time") {
        advance();
        auto tn = std::make_unique<Node>();
        tn->kind = NodeKind::Time;
        tn->line = stmtLine;
        if (check(TokKind::Word) && peek().text == "-p") { advance(); tn->timePosix = true; }
        if (!atStatementEnd() && !(braceGroupDepth_ > 0 && check(TokKind::Word) && peek().text == "}")) {
            tn->children.push_back(parseStatement());
        }
        return tn;
    }
    // Bash/Zsh `coproc [NAME] cmd`: runs command asynchronously with bidirectional pipes.
    if (check(TokKind::Word) && peek().text == "coproc") {
        advance();
        auto cn = std::make_unique<Node>();
        cn->kind = NodeKind::Coproc;
        cn->line = stmtLine;
        cn->coprocName = "COPROC";
        // Bash `coproc NAME compound_cmd`: if next token is a plain word followed by a compound starter
        TokKind k1 = peekKind(1);
        if (check(TokKind::Word) && (k1 == TokKind::LParen || k1 == TokKind::If || k1 == TokKind::While ||
            k1 == TokKind::Until || k1 == TokKind::For || k1 == TokKind::Case ||
            (k1 == TokKind::Word && pos_ + 1 < toks_.size() && toks_[pos_ + 1].text == "{"))) {
            cn->coprocName = advance().text;
        }
        size_t bodyStartOff = peek().srcStart;
        cn->children.push_back(parsePipeline());
        size_t bodyEndOff = (pos_ > 0 && pos_ <= toks_.size()) ? toks_[pos_ - 1].srcEnd : 0;
        if (!rawSrc_.empty() && bodyEndOff > bodyStartOff && bodyEndOff <= rawSrc_.size()) {
            cn->funcRawBody = rawSrc_.substr(bodyStartOff, bodyEndOff - bodyStartOff);
        }
        return cn;
    }
    // Leading `!` negates the statement's exit status (bash's pipeline `!`).
    bool negate = false;
    if (check(TokKind::Word) && peek().text == "!") { advance(); negate = true; }

    std::unique_ptr<Node> stmt;
    if (check(TokKind::Function)) {
        stmt = parseFunctionDef();
        parseTrailingRedirects(stmt.get());
    } else if (check(TokKind::Word) && peekKind(1) == TokKind::LParen && peekKind(2) == TokKind::RParen) {
        auto fn = std::make_unique<Node>();
        fn->kind = NodeKind::FunctionDef;
        fn->line = stmtLine;
        fn->funcName = advance().text; // name
        advance(); // '('
        advance(); // ')'
        while (check(TokKind::Newline)) advance(); // bash allows a newline before the body
        size_t bodyStartOff = peek().srcStart;
        fn->funcBody = parseFunctionBody();
        size_t bodyEndOff = (pos_ > 0 && pos_ <= toks_.size()) ? toks_[pos_ - 1].srcEnd : 0;
        if (!rawSrc_.empty() && bodyEndOff > bodyStartOff && bodyEndOff <= rawSrc_.size()) {
            fn->funcRawBody = rawSrc_.substr(bodyStartOff, bodyEndOff - bodyStartOff);
        }
        parseTrailingRedirects(fn.get());
        stmt = std::move(fn);
    } else {
        stmt = parsePipeline();
    }
    if (stmt && stmt->line == 0) stmt->line = stmtLine;
    if (negate) stmt->negate = !stmt->negate;
    if (check(TokKind::Amp)) { advance(); stmt->background = true; }
    if (check(TokKind::And)) { advance(); stmt->joinOp = JoinOp::And; }
    else if (check(TokKind::Or)) { advance(); stmt->joinOp = JoinOp::Or; }
    else if (check(TokKind::Semi)) { stmt->joinOp = JoinOp::Seq; }
    return stmt;
}

std::unique_ptr<Node> Parser::parse() {
    return parseStatementList({});
}
