#include "include/scanner.h"
#include "include/common.h"
#include <string.h>

Scanner scanner;

void initScanner(const char* source) {
    scanner.start = source;
    scanner.current = source;
    scanner.line = 1;
    scanner.interpolationDepth = 0;
}

static bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

static bool isAlpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool isAtEnd(void) {
    return (*scanner.current == '\0');
}

static char advance(void) {
    scanner.current++;
    return scanner.current[-1];
}

static char peek(void) {
    return *scanner.current;
}

static char peekNext(void) {
    if (isAtEnd())
        return '\0';
    return scanner.current[1];
}

static bool match(char expected) {
    if (isAtEnd())
        return false;
    if (*scanner.current != expected)
        return false;
    scanner.current++;
    return true;
}

static Token makeToken(TokenType type) {
    Token token;
    token.type = type;
    token.start = scanner.start;
    token.length = (int) (scanner.current - scanner.start);
    token.line = scanner.line;
    return token;
}

static Token errorToken(char* msg) {
    Token token;
    token.type = TOKEN_ERROR;
    token.start = msg;
    token.length = (int) strlen(msg);
    token.line = scanner.line;
    return token;
}

static void skipWhitespace(void) {
    for (;;) {
        char c = peek();
        switch (c) {
        case ' ':
        case '\r':
        case '\t':
            advance();
            break;
        case '\n':
            scanner.line++;
            advance();
            break;
        case '/':
            if (peekNext() == '/') // Single Line comment
            {
                while (peek() != '\n' && !isAtEnd())
                    advance();
            } else {
                return;
            }
            break;
        default:
            return;
        }
    }
}

static TokenType checkKeyword(int start, int length, const char* rest, TokenType type) {
    if (scanner.current - scanner.start == start + length &&
        memcmp(scanner.start + start, rest, (size_t) length) == 0) {
        return type;
    }

    return TOKEN_IDENTIFIER;
}

static TokenType identifierType(void) {
    switch (scanner.start[0]) {
    case 'a':
        return checkKeyword(1, 2, "nd", TOKEN_AND);
    case 'b':
        return checkKeyword(1, 4, "reak", TOKEN_BREAK);
    case 'c':
        if (scanner.current - scanner.start > 1) {
            switch (scanner.start[1]) {
            case 'a': {
                if (scanner.current - scanner.start > 2) {
                    switch (scanner.start[2]) {
                    case 's':
                        return checkKeyword(3, 1, "e", TOKEN_CASE);
                    case 't':
                        return checkKeyword(3, 2, "ch", TOKEN_CATCH);
                    }
                }
                break;
            }
            case 'l':
                return checkKeyword(2, 3, "ass", TOKEN_CLASS);
            case 'o':
                return checkKeyword(2, 6, "ntinue", TOKEN_CONTINUE);
            }
        }
        break;
    case 'd':
        return checkKeyword(1, 6, "efault", TOKEN_DEFAULT);
    case 'e':
        return checkKeyword(1, 3, "lse", TOKEN_ELSE);
    case 'f':
        if (scanner.current - scanner.start > 1) {
            switch (scanner.start[1]) {
            case 'a':
                return checkKeyword(2, 3, "lse", TOKEN_FALSE);
            case 'o':
                return checkKeyword(2, 1, "r", TOKEN_FOR);
            case 'u':
                return checkKeyword(2, 1, "n", TOKEN_FUN);
            }
        }
        break;
    case 'i':
        if (scanner.current - scanner.start > 1) {
            switch (scanner.start[1]) {
            case 'f':
                return checkKeyword(2, 0, "", TOKEN_IF);
            case 'm':
                return checkKeyword(2, 4, "port", TOKEN_IMPORT);
            }
        }
        break;
    case 'n':
        return checkKeyword(1, 2, "il", TOKEN_NIL);
    case 'o':
        return checkKeyword(1, 1, "r", TOKEN_OR);
    case 'p':
        return checkKeyword(1, 4, "rint", TOKEN_PRINT);
    case 'r':
        return checkKeyword(1, 5, "eturn", TOKEN_RETURN);
    case 's':
        if (scanner.current - scanner.start > 1) {
            switch (scanner.start[1]) {
            case 'u':
                return checkKeyword(2, 3, "per", TOKEN_SUPER);
            case 'w':
                return checkKeyword(2, 4, "itch", TOKEN_SWITCH);
            }
        }
        break;
    case 't':
        if (scanner.current - scanner.start > 1) {
            switch (scanner.start[1]) {
            case 'h':
                if (scanner.current - scanner.start > 2) {
                    switch (scanner.start[2]) {
                    case 'i':
                        return checkKeyword(3, 1, "s", TOKEN_THIS);
                    case 'r':
                        return checkKeyword(3, 2, "ow", TOKEN_THROW);
                    }
                }
                break;
            case 'r':
                if (scanner.current - scanner.start > 2) {
                    switch (scanner.start[2]) {
                    case 'u':
                        return checkKeyword(3, 1, "e", TOKEN_TRUE);
                    case 'y':
                        return checkKeyword(3, 0, "", TOKEN_TRY);
                    }
                }
                break;
            }
        }
        break;
    case 'v':
        return checkKeyword(1, 2, "ar", TOKEN_VAR);
    case 'w':
        return checkKeyword(1, 4, "hile", TOKEN_WHILE);
    }
    return TOKEN_IDENTIFIER;
}

static Token number(void) {
    while (isDigit(peek()))
        advance();

    if (peek() == '.' && isDigit(peekNext())) {
        advance();
        while (isDigit(peek()))
            advance();
    }

    return makeToken(TOKEN_NUMBER);
}

static Token string(void) {
    while (peek() != '"' && !isAtEnd()) {
        if (peek() == '\\') {
            advance();
            if (isAtEnd())
                break;
            if (peek() == '\n')
                scanner.line++;
            advance();
            continue;
        }
        if (peek() == '\n')
            scanner.line++;
        if (peek() == '$' && peekNext() == '{') {
            if (scanner.interpolationDepth >= 8) {
                return errorToken("Too many nested string interpolations.");
            }
            scanner.braceDepths[scanner.interpolationDepth++] = 0;
            advance(); // consume '$'
            advance(); // consume '{'
            return makeToken(TOKEN_INTERPOLATION);
        }
        advance();
    }

    if (isAtEnd())
        return errorToken("Unterminated String.");

    advance(); // closing '"'
    return makeToken(TOKEN_STRING);
}

static Token identifier(void) {
    while (isDigit(peek()) || isAlpha(peek()))
        advance();
    return makeToken(identifierType());
}

Token scanToken(void) {
    skipWhitespace();
    scanner.start = scanner.current;

    if (isAtEnd())
        return makeToken(TOKEN_EOF);

    char c = advance();
    if (isAlpha(c))
        return identifier();
    if (isDigit(c))
        return number();
    switch (c) {
    case '(':
        return makeToken(TOKEN_LEFT_PAREN);
    case ')':
        return makeToken(TOKEN_RIGHT_PAREN);
    case '[':
        return makeToken(TOKEN_LEFT_SQUARE_BRACE);
    case ']':
        return makeToken(TOKEN_RIGHT_SQUARE_BRACE);
    case '{':
        if (scanner.interpolationDepth > 0) {
            scanner.braceDepths[scanner.interpolationDepth - 1]++;
        }
        return makeToken(TOKEN_LEFT_BRACE);
    case '}':
        if (scanner.interpolationDepth > 0) {
            if (scanner.braceDepths[scanner.interpolationDepth - 1] == 0) {
                scanner.interpolationDepth--;
                return string();
            }
            scanner.braceDepths[scanner.interpolationDepth - 1]--;
        }
        return makeToken(TOKEN_RIGHT_BRACE);
    case ';':
        return makeToken(TOKEN_SEMICOLON);
    case ',':
        return makeToken(TOKEN_COMMA);
    case '.':
        return makeToken(TOKEN_DOT);
    case '-':
        if (match('-'))
            return makeToken(TOKEN_MINUS_MINUS);
        if (match('='))
            return makeToken(TOKEN_MINUS_EQUAL);
        return makeToken(TOKEN_MINUS);
    case '+':
        if (match('+'))
            return makeToken(TOKEN_PLUS_PLUS);
        if (match('='))
            return makeToken(TOKEN_PLUS_EQUAL);
        return makeToken(TOKEN_PLUS);
    case '/':
        return makeToken(match('=') ? TOKEN_SLASH_EQUAL : TOKEN_SLASH);
    case '*':
        return makeToken(match('=') ? TOKEN_STAR_EQUAL : TOKEN_STAR);
    case '?':
        return makeToken(TOKEN_QUESTION);
    case ':':
        return makeToken(TOKEN_COLON);
    case '!':
        return makeToken(match('=') ? TOKEN_BANG_EQUAL : TOKEN_BANG);
    case '=':
        return makeToken(match('=') ? TOKEN_EQUAL_EQUAL : TOKEN_EQUAL);
    case '<':
        if (match('=')) {
            return makeToken(TOKEN_LESS_EQUAL);
        }
        if (match('<')) {
            return makeToken(TOKEN_LESS_LESS);
        }
        return makeToken(TOKEN_LESS);
    case '>':
        if (match('=')) {
            return makeToken(TOKEN_GREATER_EQUAL);
        }
        if (match('>')) {
            return makeToken(TOKEN_GREATER_GREATER);
        }
        return makeToken(TOKEN_GREATER);
    case '%':
        return makeToken(TOKEN_PERCENT);
    case '&':
        return makeToken(TOKEN_AMPERSAND);
    case '|':
        return makeToken(TOKEN_PIPE);
    case '^':
        return makeToken(TOKEN_CARET);
    case '~':
        return makeToken(TOKEN_TILDE);
    case '"':
        return string();
    }

    return errorToken("Unexpected character.");
}
