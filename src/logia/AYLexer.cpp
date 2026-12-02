// AYLexer.cpp

#include "AYScript/logia/Lexer.h"
#include <cctype>
#include <unordered_map>

namespace ayt::script::logia
{

Lexer::Lexer(const std::string& source)
    : _source(source), _start(0), _current(0), _line(1), _column(0) {}

void Lexer::tokenize(std::vector<Token>& out)
{
    out.reserve(out.size() + 1024);

    while (!isAtEnd()) {
        _start = _current;
        scanToken(out);
    }

    Token eof;
    eof.type = TokenType::EndOfFile;
    eof.lexeme = "";
    eof.line = _line;
    eof.column = _column;
    out.push_back(eof);
}

void Lexer::scanToken(std::vector<Token>& out)
{
    char c = advance();
    switch (c) {
    case '(':
        makeToken(out, TokenType::LeftParen);
        break;
    case ')':
        makeToken(out, TokenType::RightParen);
        break;
    case '{':
        makeToken(out, TokenType::LeftBrace);
        break;
    case '}':
        makeToken(out, TokenType::RightBrace);
        break;
    case '[':
        makeToken(out, TokenType::LeftBracket);
        break;
    case ']':
        makeToken(out, TokenType::RightBracket);
        break;
    case ',':
        makeToken(out, TokenType::Comma);
        break;
    case ':':
        // R5.2-B (2026-07-14): `::` is the label-decl opener/closer.
        // 2-char peek — if next is `:`, emit `ColonColon`; otherwise
        // emit single `Colon` (preserves `var x: int` / param /
        // for-header type annotations unchanged).
        if (match(':')) {
            makeToken(out, TokenType::ColonColon);
        } else {
            makeToken(out, TokenType::Colon);
        }
        break;
    case ';':
        makeToken(out, TokenType::Semicolon);
        break;
    case '.':
        makeToken(out, TokenType::Dot);
        break;
    case '+':
        makeToken(out, match('=') ? TokenType::PlusEqual : TokenType::Plus);
        break;
    case '-':
        makeToken(out, match('=') ? TokenType::MinusEqual : TokenType::Minus);
        break;
    case '*':
        makeToken(out, match('=') ? TokenType::StarEqual : TokenType::Star);
        break;
    case '/':
        if (match('/')) {
            skipLineComment();
        } else {
            makeToken(out, match('=') ? TokenType::SlashEqual : TokenType::Slash);
        }
        break;
    case '%':
        makeToken(out, TokenType::Percent);
        break;
    case '=':
        makeToken(out, match('=') ? TokenType::EqualEqual : TokenType::Equal);
        break;
    case '!':
        makeToken(out, match('=') ? TokenType::BangEqual : TokenType::Bang);
        break;
    case '<':
        makeToken(out, match('=') ? TokenType::LessEqual : TokenType::Less);
        break;
    case '>':
        makeToken(out, match('=') ? TokenType::GreaterEqual : TokenType::Greater);
        break;
    case '&':
        makeToken(out, match('&') ? TokenType::And : TokenType::Unknown);
        break;
    case '|':
        makeToken(out, match('|') ? TokenType::Or : TokenType::Unknown);
        break;
    case '"':
        stringLiteral(out);
        break;
    case ' ':
    case '\r':
    case '\t':
        break;
    case '\n':
        _line++;
        _column = 0;
        break;
    default:
        if (std::isdigit(static_cast<unsigned char>(c))) {
            number(out);
        } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            identifier(out);
        } else {
            makeToken(out, TokenType::Unknown);
        }
    }
}

Token Lexer::makeToken(std::vector<Token>& out, TokenType type)
{
    const int length = _current - _start;
    Token token;
    token.type = type;
    token.lexeme = _source.substr(_start, static_cast<size_t>(length));
    token.line = _line;
    token.column = _column - length + 1;
    out.push_back(token);
    return token;
}

TokenType Lexer::identifierType(const std::string& lexeme)
{
    // S2.5 redesign: `component` → `script`, `export` removed (C++ AY_PROPERTY
    // is now the single source of truth for which fields are exposed).
    static const std::unordered_map<std::string, TokenType> keywords = {
        {"script", TokenType::Script},
        {"var", TokenType::Var},
        {"state", TokenType::State},
        {"persist", TokenType::Persist},
        {"asset", TokenType::Asset},
        {"await", TokenType::Await},
        {"import", TokenType::Import},
        {"on_start", TokenType::OnStart},
        {"on_update", TokenType::OnUpdate},
        {"on_destroy", TokenType::OnDestroy},
        {"on_reload", TokenType::OnReload},
        {"on_restore", TokenType::OnRestore},
        {"run", TokenType::Run},  // S3.8b: Tool host entry point.
        {"function", TokenType::Function},  // 2026-07-11: script-block helper.
        // S4.1 (2026-07-15): per-component signal declaration. `emit`
        // and `connect` are deliberately NOT keywords — the analyzer
        // shape-recognizes them inside `CallExpr` only (free function
        // ambient pattern), so user identifiers named `emit` /
        // `connect` continue to work elsewhere. Mirrors the input /
        // log / time ambient recognition surface.
        {"signal", TokenType::Signal},
        {"project_event", TokenType::ProjectEvent},
        // NOTE: `local` is intentionally NOT reserved (would break
        // the 15 R3/R4 tests that write `local s = ...` and rely on
        // the implicit-global declaration). SemanticAnalyzer emits a
        // soft warning `LuaKeywordLeak` to surface the leak.
        {"if", TokenType::If},
        {"else", TokenType::Else},
        // R5.0 (2026-07-13): control-flow keywords. Reserved from this
        // point on — any prior R3/R4 test that used `while` / `for`
        // as identifiers must rename (none currently do; case 13 of
        // Test_LogiaEmitDump surfaces LuaKeywordLeak for `local`,
        // and the new keywords close the same gap for these two).
        {"while", TokenType::While},
        {"for", TokenType::For},
        // R5.1 (2026-07-13): loop control. Both are reserved keywords
        // now (no R3/R4 tests use `break` / `continue` as identifiers).
        // Valid only inside a loop body — the parser's loopDepth gate
        // rejects bare references at any other context.
        {"break", TokenType::Break},
        {"continue", TokenType::Continue},
        // R5.2-A (2026-07-13): block-scope entry + closer. Parser
        // matches `do` → parseDoBlock (requires matching `end` after
        // `}`). `end` itself is only used as the closer of `do` blocks;
        // other control-flow statements close implicitly on `}`.
        {"do", TokenType::Do},
        {"end", TokenType::End},
        {"return", TokenType::Return},
        {"true", TokenType::True},
        {"false", TokenType::False},
    };

    const auto it = keywords.find(lexeme);
    return (it != keywords.end()) ? it->second : TokenType::Identifier;
}

Token Lexer::number(std::vector<Token>& out)
{
    while (std::isdigit(static_cast<unsigned char>(peek()))) {
        advance();
    }

    bool hasFraction = false;
    if (peek() == '.' && std::isdigit(static_cast<unsigned char>(peekNext()))) {
        hasFraction = true;
        advance();
        while (std::isdigit(static_cast<unsigned char>(peek()))) {
            advance();
        }
    }

    Token token;
    token.type = hasFraction ? TokenType::FloatLiteral : TokenType::IntLiteral;
    token.lexeme = _source.substr(_start, static_cast<size_t>(_current - _start));
    token.line = _line;
    token.column = _column - static_cast<int>(token.lexeme.length()) + 1;
    out.push_back(token);
    return token;
}

Token Lexer::identifier(std::vector<Token>& out)
{
    while (std::isalnum(static_cast<unsigned char>(peek())) || peek() == '_') {
        advance();
    }

    Token token;
    token.lexeme = _source.substr(_start, static_cast<size_t>(_current - _start));
    token.type = identifierType(token.lexeme);
    token.line = _line;
    token.column = _column - static_cast<int>(token.lexeme.length()) + 1;
    out.push_back(token);
    return token;
}

Token Lexer::stringLiteral(std::vector<Token>& out)
{
    const int startLine = _line;
    const int startColumn = _column;
    Token escapeError;
    std::string value;
    value.reserve(16);

    while (peek() != '"' && !isAtEnd()) {
        char c = peek();

        if (c == '\\') {
            const int escapeLine = _line;
            const int escapeColumn = _column + 1;
            auto reportEscape = [&](const char* message) {
                if (escapeError.type == TokenType::Unknown) {
                    escapeError = {TokenType::InvalidStringEscape, message, escapeLine, escapeColumn};
                }
            };
            advance();  // consume '\'
            if (isAtEnd()) break;
            char esc = peek();
            switch (esc) {
            case '"':  value += '"';  advance(); break;
            case '\\': value += '\\'; advance(); break;
            case 'n':  value += '\n'; advance(); break;
            case 'r':  value += '\r'; advance(); break;
            case 't':  value += '\t'; advance(); break;
            case '0':  value += '\0'; advance(); break;
            case '\n':
                // Line continuation: '\' + newline → discard both
                advance();
                _line++;
                _column = 0;
                break;
            case 'x': {
                // \xHH — exactly two hex digits required
                advance();
                if (!std::isxdigit(static_cast<unsigned char>(peek())) ||
                    !std::isxdigit(static_cast<unsigned char>(peekNext()))) {
                    reportEscape("Hexadecimal string escape requires two digits");
                    break;
                }
                const int hi = advance();
                const int lo = advance();
                auto hexVal = [](int d) -> int {
                    if (d >= '0' && d <= '9') return d - '0';
                    if (d >= 'a' && d <= 'f') return 10 + (d - 'a');
                    return 10 + (d - 'A');
                };
                value += static_cast<char>((hexVal(hi) << 4) | hexVal(lo));
                break;
            }
            default:
                reportEscape("Unknown string escape");
                advance();
                break;
            }
            continue;
        }

        value += advance();
        if (c == '\n') {
            // Unescaped newline inside a string literal — keep as-is in the
            // value but advance the line counter so subsequent error
            // messages have correct locations.
            _line++;
            _column = 0;
        }
    }

    if (isAtEnd()) {
        // Unterminated string — emit Unknown token covering the span we read
        Token unknown{TokenType::Unknown, _source.substr(_start, _current - _start), startLine, startColumn};
        out.push_back(unknown);
        return unknown;
    }

    // Consume closing '"'
    advance();
    if (escapeError.type == TokenType::InvalidStringEscape) {
        out.push_back(escapeError);
        return escapeError;
    }

    Token token;
    token.type = TokenType::StringLiteral;
    token.lexeme = std::move(value);
    token.line = startLine;
    token.column = startColumn;
    out.push_back(token);
    return token;
}

void Lexer::skipLineComment()
{
    while (peek() != '\n' && !isAtEnd()) {
        advance();
    }
}

char Lexer::advance()
{
    _current++;
    _column++;
    return _source[static_cast<size_t>(_current - 1)];
}

bool Lexer::match(char expected)
{
    if (isAtEnd()) {
        return false;
    }
    if (_source[static_cast<size_t>(_current)] != expected) {
        return false;
    }
    _current++;
    _column++;
    return true;
}

bool Lexer::isAtEnd() const
{
    return _current >= static_cast<int>(_source.size());
}

char Lexer::peek() const
{
    if (isAtEnd()) {
        return '\0';
    }
    return _source[static_cast<size_t>(_current)];
}

char Lexer::peekNext() const
{
    if (_current + 1 >= static_cast<int>(_source.size())) {
        return '\0';
    }
    return _source[static_cast<size_t>(_current + 1)];
}

} // namespace ayt::script::logia
