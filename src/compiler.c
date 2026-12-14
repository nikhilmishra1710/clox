#include "include/compiler.h"
#include "include/chunk.h"
#include "include/memory.h"
#include "include/object.h"
#include "include/scanner.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define UINT8_COUNT UINT8_MAX + 1

static ObjString* stringFromSource(const char* chars, int length) {
    char* decoded = ALLOCATE(char, (size_t) length + 1);
    int decodedLength = 0;

    for (int i = 0; i < length; i++) {
        char c = chars[i];
        if (c != '\\' || i + 1 >= length) {
            decoded[decodedLength++] = c;
            continue;
        }

        char escaped = chars[++i];
        switch (escaped) {
        case 'n':
            decoded[decodedLength++] = '\n';
            break;
        case 't':
            decoded[decodedLength++] = '\t';
            break;
        case 'r':
            decoded[decodedLength++] = '\r';
            break;
        case 'b':
            decoded[decodedLength++] = '\b';
            break;
        case 'f':
            decoded[decodedLength++] = '\f';
            break;
        case '\\':
        case '"':
        case '$':
            decoded[decodedLength++] = escaped;
            break;
        default:
            decoded[decodedLength++] = '\\';
            decoded[decodedLength++] = escaped;
            break;
        }
    }

    decoded[decodedLength] = '\0';
    return takeString(decoded, decodedLength);
}

#ifdef DEBUG_PRINT_CODE
#include "include/debug.h"
#endif

typedef struct {
    Token current;
    Token previous;
    bool hadError;
    bool panicMode;
} Parser;

typedef enum {
    PREC_NONE,
    PREC_ASSIGNMENT, // =
    PREC_TERNARY,    // ?:
    PREC_OR,          // or
    PREC_AND,         // and
    PREC_BITWISE_OR,  // |
    PREC_BITWISE_XOR, // ^
    PREC_BITWISE_AND, // &
    PREC_EQUALITY,    // == !=
    PREC_COMPARISON,  // < > <= >=
    PREC_SHIFT,       // << >>
    PREC_TERM,        // + -
    PREC_FACTOR,      // * / %
    PREC_UNARY,       // ! - ~
    PREC_CALL,        // . ()
    PREC_PRIMARY
} Precedence;

typedef void (*ParseFn)(bool canAssign);

typedef struct {
    ParseFn prefix;
    ParseFn infix;
    Precedence precedence;
} ParseRule;

typedef struct {
    Token name;
    int depth;
    bool isCaptured;
} Local;

typedef struct {
    uint8_t index;
    bool isLocal;
} Upvalue;

typedef enum { TYPE_FUNCTION, TYPE_INITIALIZER, TYPE_METHOD, TYPE_SCRIPT } FunctionType;

typedef struct LoopCompiler {
    struct LoopCompiler* enclosing;
    int start;
    int scopeDepth;
    int breakJumps[64];
    int breakCount;
    int tryDepth;
    int switchDepth;
} LoopCompiler;

typedef struct Compiler {
    struct Compiler* enclosing;
    struct LoopCompiler* currentLoop;
    ObjFunction* function;
    FunctionType type;
    Local locals[UINT8_COUNT];
    int localCount;
    Upvalue upvalues[UINT8_COUNT];
    int scopeDepth;
    int tryDepth;
    int switchDepth;
} Compiler;

typedef struct ClassCompiler {
    struct ClassCompiler* enclosing;
    bool hasSuperclass;
} ClassCompiler;

Parser parser;
Compiler* current = NULL;
ClassCompiler* currentClass = NULL;

static Chunk* currentChunk(void) {
    return &(current->function->chunk);
}

static void errorAt(Token* token, const char* message) {
    if (parser.panicMode)
        return;
    parser.panicMode = true;
    fprintf(stderr, "[line %d] Error", token->line);

    if (token->type == TOKEN_EOF) {
        fprintf(stderr, " at end");
    } else if (token->type == TOKEN_ERROR) {
    } else {
        fprintf(stderr, " at %.*s", token->length, token->start);
    }

    fprintf(stderr, ": %s\n", message);
    parser.hadError = true;
}

static void error(const char* message) {
    errorAt(&parser.previous, message);
}

static void errorAtCurrent(const char* message) {
    errorAt(&parser.current, message);
}

static void advance(void) {
    parser.previous = parser.current;

    for (;;) {
        parser.current = scanToken();
        if (parser.current.type != TOKEN_ERROR)
            break;

        errorAtCurrent(parser.current.start);
    }
}

static void consume(TokenType tokenType, const char* message) {
    if (parser.current.type == tokenType) {
        advance();
        return;
    }

    errorAtCurrent(message);
}

static bool check(TokenType type) {
    return parser.current.type == type;
}

static bool match(TokenType type) {
    if (!check(type))
        return false;
    advance();
    return true;
}

static void emitByte(uint8_t byte) {
    writeChunk(currentChunk(), byte, parser.previous.line);
}

static void emitBytes(uint8_t byte1, uint8_t byte2) {
    emitByte(byte1);
    emitByte(byte2);
}

static void emitLoop(int loopStart) {
    emitByte(OP_LOOP);

    int offset = currentChunk()->count - loopStart + 2;
    if (offset > (int) UINT16_MAX)
        error("Loop body too large.");

    emitByte((uint8_t) ((offset >> 8) & 0xff));
    emitByte((uint8_t) (offset & 0xff));
}

static int emitJump(uint8_t instruction) {
    emitByte(instruction);
    emitByte(0xff);
    emitByte(0xff);

    return currentChunk()->count - 2;
}

static void emitReturn(void) {
    if (current->type == TYPE_INITIALIZER) {
        emitBytes(OP_GET_LOCAL, 0);
    } else {
        emitByte(OP_NIL);
    }
    emitByte(OP_RETURN);
}

static uint8_t makeConstant(Value value) {
    int constant = addConstant(currentChunk(), value);
    if (constant > UINT8_MAX) {
        error("Too many constant in one chunk");
        return 0;
    }

    return (uint8_t) constant;
}

static void emitConstant(Value value) {
    emitBytes(OP_CONSTANT, makeConstant(value));
}

static void patchJump(int offset) {
    int jump = currentChunk()->count - offset - 2;

    if (jump > (int) UINT16_MAX) {
        error("too much code to jump over");
    }

    currentChunk()->code[offset] = (uint8_t) ((jump >> 8) & 0xff);
    currentChunk()->code[offset + 1] = (uint8_t) (jump & 0xff);
}

static void initCompiler(Compiler* compiler, FunctionType type) {
    compiler->enclosing = current;
    compiler->currentLoop = NULL;
    compiler->function = NULL;
    compiler->type = type;
    compiler->localCount = 0;
    compiler->scopeDepth = 0;
    compiler->tryDepth = 0;
    compiler->switchDepth = 0;
    compiler->function = newFunction();
    current = compiler;
    if (type != TYPE_SCRIPT) {
        if (parser.previous.type == TOKEN_FUN) {
            current->function->name = copyString("anonymous", 9);
        } else {
            current->function->name = copyString(parser.previous.start, parser.previous.length);
        }
    }
    Local* local = &current->locals[current->localCount++];
    local->depth = 0;
    local->isCaptured = false;
    if (type != TYPE_FUNCTION) {
        local->name.start = "this";
        local->name.length = 4;
    } else {
        local->name.start = "";
        local->name.length = 0;
    }
}

static void initLoopCompiler(LoopCompiler* loop, int start) {
    loop->enclosing = current->currentLoop;
    loop->start = start;
    loop->scopeDepth = current->scopeDepth;
    loop->breakCount = 0;
    loop->tryDepth = current->tryDepth;
    loop->switchDepth = current->switchDepth;
    current->currentLoop = loop;
}

static ObjFunction* endCompiler(void) {
    emitReturn();
    ObjFunction* function = current->function;

#ifdef DEBUG_PRINT_CODE
    if (!parser.hadError) {
        const char* label;
        char buf[256];

        if (function->module != NULL) {
            if (function->name == NULL) {
                label = function->module->name->chars;
            } else {
                snprintf(buf, sizeof buf, "<%s>:%s", function->module->name->chars,
                         function->name->chars);
                label = buf;
            }
        } else if (function->name != NULL) {
            snprintf(buf, sizeof buf, "<script>:%s", function->name->chars);
            label = buf;
        } else {
            label = "<script>";
        }

        disassembleChunk(currentChunk(), label);
    }
#endif
    current = current->enclosing;
    return function;
}

static void beginScope(void) {
    current->scopeDepth++;
}

static void endScope(void) {
    current->scopeDepth--;
    while (current->localCount > 0 &&
           current->locals[current->localCount - 1].depth > current->scopeDepth) {
        if (current->locals[current->localCount - 1].isCaptured) {
            emitByte(OP_CLOSE_UPVALUE);
        } else {
            emitByte(OP_POP);
        }
        current->localCount--;
    }
}

static void expression(void);
static ParseRule* getRule(TokenType type);
static void parsePrecedence(Precedence precedence);
static void statement(void);
static void declaration(void);
static void function(FunctionType type);

static uint8_t identifierConstant(Token* name) {
    return makeConstant(OBJ_VAL(copyString(name->start, name->length)));
}

static bool identifiersEqual(Token* a, Token* b) {
    if (a->length != b->length)
        return false;
    return memcmp(a->start, b->start, (size_t) a->length) == 0;
}

static int resolveLocal(Compiler* compiler, Token* name) {
    for (int i = compiler->localCount - 1; i >= 0; i--) {
        Local* local = &compiler->locals[i];
        if (identifiersEqual(name, &local->name)) {
            if (local->depth == -1) {
                error("Can't read local variable in its own initializer.");
            }
            return i;
        }
    }

    return -1;
}

static int addUpvalue(Compiler* compiler, uint8_t index, bool isLocal) {
    int upvalueCount = compiler->function->upvalueCount;
    for (int i = 0; i < upvalueCount; i++) {
        Upvalue* upvalue = &compiler->upvalues[i];
        if (upvalue->index == index && upvalue->isLocal == isLocal) {
            return i;
        }
    }
    if (upvalueCount == UINT8_COUNT) {
        error("Too many closure variables in function.");
        return 0;
    }
    compiler->upvalues[upvalueCount].isLocal = isLocal;
    compiler->upvalues[upvalueCount].index = index;
    return compiler->function->upvalueCount++;
}

static int resolveUpvalue(Compiler* compiler, Token* name) {
    if (compiler->enclosing == NULL)
        return -1;

    int local = resolveLocal(compiler->enclosing, name);
    if (local != -1) {
        compiler->enclosing->locals[local].isCaptured = true;
        return addUpvalue(compiler, (uint8_t) local, true);
    }

    int upvalue = resolveUpvalue(compiler->enclosing, name);
    if (upvalue != -1) {
        return addUpvalue(compiler, (uint8_t) upvalue, false);
    }

    return -1;
}

static void addLocal(Token name) {
    if (current->localCount == 256) {
        error("Too many local variables in function.");
        return;
    }
    Local* local = &current->locals[current->localCount++];
    local->name = name;
    local->depth = -1;
    local->isCaptured = false;
}

static void declareVariable(void) {
    if (current->scopeDepth == 0)
        return;

    Token* name = &parser.previous;
    for (int i = current->localCount - 1; i >= 0; i--) {
        Local* local = &current->locals[i];
        if (local->depth != -1 && local->depth < current->scopeDepth) {
            break;
        }

        if (identifiersEqual(name, &local->name)) {
            error("Already a variable with this name in this scope.");
        }
    }
    addLocal(*name);
}

static uint8_t parseVariable(const char* errorMessage) {
    consume(TOKEN_IDENTIFIER, errorMessage);

    declareVariable();
    if (current->scopeDepth > 0)
        return 0;

    return identifierConstant(&parser.previous);
}

static void markInitialized(void) {
    if (current->scopeDepth == 0)
        return;
    current->locals[current->localCount - 1].depth = current->scopeDepth;
}

static void discardLocals(int targetDepth) {
    for (int i = current->localCount - 1; i >= 0 && current->locals[i].depth > targetDepth; i--) {
        if (current->locals[i].isCaptured) {
            emitByte(OP_CLOSE_UPVALUE);
        } else {
            emitByte(OP_POP);
        }
    }
}

static bool matchCompoundOp(uint8_t* opOut) {
    if (match(TOKEN_PLUS_EQUAL)) {
        *opOut = OP_ADD;
        return true;
    }
    if (match(TOKEN_MINUS_EQUAL)) {
        *opOut = OP_SUBTRACT;
        return true;
    }
    if (match(TOKEN_STAR_EQUAL)) {
        *opOut = OP_MULTIPLY;
        return true;
    }
    if (match(TOKEN_SLASH_EQUAL)) {
        *opOut = OP_DIVIDE;
        return true;
    }
    return false;
}

static void breakStatement(void) {
    if (current->currentLoop == NULL) {
        error("Can't use 'break' outside of a loop.");
        return;
    }
    if (current->currentLoop->switchDepth < current->switchDepth) {
        error("Can't use 'break' inside a switch; case blocks exit automatically.");
        return;
    }
    consume(TOKEN_SEMICOLON, "Expect ';' after 'break'.");

    // Pop/close any locals declared inside the loop
    discardLocals(current->currentLoop->scopeDepth);
    for (int d = current->tryDepth; d > current->currentLoop->tryDepth; d--) {
        emitByte(OP_POP_HANDLER);
    }
    if (current->currentLoop->breakCount == 64) {
        error("Too many 'break' statements in one loop.");
        return;
    }
    current->currentLoop->breakJumps[current->currentLoop->breakCount++] = emitJump(OP_JUMP);
}

static void continueStatement(void) {
    if (current->currentLoop == NULL) {
        error("Can't use 'continue' outside of a loop.");
        return;
    }
    if (current->currentLoop->switchDepth < current->switchDepth) {
        error("Can't use 'continue' inside a switch; case blocks exit automatically.");
        return;
    }
    consume(TOKEN_SEMICOLON, "Expect ';' after 'continue'.");

    // Pop/close any locals declared inside the loop body
    discardLocals(current->currentLoop->scopeDepth);
    for (int d = current->tryDepth; d > current->currentLoop->tryDepth; d--) {
        emitByte(OP_POP_HANDLER);
    }
    // Jump back to the loop start (or increment clause in a for-loop)
    emitLoop(current->currentLoop->start);
}

static void defineVariable(uint8_t global) {
    if (current->scopeDepth > 0) {
        markInitialized();
        return;
    }
    emitBytes(OP_DEFINE_GLOBAL, global);
}

static uint8_t argumentList(void) {
    uint8_t argCount = 0;
    if (!check(TOKEN_RIGHT_PAREN)) {
        do {
            expression();
            if (argCount == 255) {
                error("Can't have more than 255 arguments.");
            }
            argCount++;
        } while (match(TOKEN_COMMA));
    }
    consume(TOKEN_RIGHT_PAREN, "Expect ')' after arguments.");
    return argCount;
}

static void and_(bool canAssign) {
    (void) canAssign;
    int endJump = emitJump(OP_JUMP_IF_FALSE);

    emitByte(OP_POP);
    parsePrecedence(PREC_AND);

    patchJump(endJump);
}

static void ternary(bool canAssign) {
    (void) canAssign;
    int thenJump = emitJump(OP_JUMP_IF_FALSE);
    emitByte(OP_POP);
    expression();

    consume(TOKEN_COLON, "Expect : after then branch of ternary operator");
    int elseJump = emitJump(OP_JUMP);
    patchJump(thenJump);
    emitByte(OP_POP);
    expression();
    patchJump(elseJump);
}

static void binary(bool canAssign) {
    (void) canAssign;
    TokenType operatorType = parser.previous.type;
    ParseRule* rule = getRule(operatorType);
    parsePrecedence((Precedence) (rule->precedence + 1));

    switch (operatorType) {
    case TOKEN_EQUAL_EQUAL:
        emitByte(OP_EQUAL);
        break;
    case TOKEN_BANG_EQUAL:
        emitBytes(OP_EQUAL, OP_NOT);
        break;
    case TOKEN_GREATER:
        emitByte(OP_GREATER);
        break;
    case TOKEN_GREATER_EQUAL:
        emitBytes(OP_LESS, OP_NOT);
        break;
    case TOKEN_LESS:
        emitByte(OP_LESS);
        break;
    case TOKEN_LESS_EQUAL:
        emitBytes(OP_GREATER, OP_NOT);
        break;
    case TOKEN_PLUS:
        emitByte(OP_ADD);
        break;
    case TOKEN_MINUS:
        emitByte(OP_SUBTRACT);
        break;
    case TOKEN_STAR:
        emitByte(OP_MULTIPLY);
        break;
    case TOKEN_SLASH:
        emitByte(OP_DIVIDE);
        break;
    case TOKEN_PERCENT:
        emitByte(OP_MODULO);
        break;
    case TOKEN_AMPERSAND:
        emitByte(OP_BITWISE_AND);
        break;
    case TOKEN_PIPE:
        emitByte(OP_BITWISE_OR);
        break;
    case TOKEN_CARET:
        emitByte(OP_BITWISE_XOR);
        break;
    case TOKEN_LESS_LESS:
        emitByte(OP_BITWISE_SHL);
        break;
    case TOKEN_GREATER_GREATER:
        emitByte(OP_BITWISE_SHR);
        break;
    default:
        return; // Unreachable.
    }
}

static void call(bool canAssign) {
    (void) canAssign;
    uint8_t argCount = argumentList();
    emitBytes(OP_CALL, argCount);
}

static void dot(bool canAssign) {
    consume(TOKEN_IDENTIFIER, "Expect property name after '.'.");
    uint8_t name = identifierConstant(&parser.previous);

    uint8_t compoundOp;
    if (canAssign && match(TOKEN_EQUAL)) {
        expression();
        emitBytes(OP_SET_PROPERTY, name);
    } else if (canAssign && matchCompoundOp(&compoundOp)) {
        emitByte(OP_DUP);                 // [obj] -> [obj, obj]
        emitBytes(OP_GET_PROPERTY, name); // -> [obj, oldVal]
        expression();                     // -> [obj, oldVal, rhs]
        emitByte(compoundOp);             // -> [obj, newVal]
        emitBytes(OP_SET_PROPERTY, name); // -> [newVal]
    } else if (canAssign && (match(TOKEN_PLUS_PLUS) || match(TOKEN_MINUS_MINUS))) {
        uint8_t op = (parser.previous.type == TOKEN_PLUS_PLUS) ? OP_ADD : OP_SUBTRACT;
        emitByte(OP_DUP);                 // [obj, obj]
        emitBytes(OP_GET_PROPERTY, name); // [obj, oldVal]
        emitConstant(NUMBER_VAL(1));      // [obj, oldVal, 1]
        emitByte(op);                     // [obj, newVal]
        emitBytes(OP_SET_PROPERTY, name); // [newVal]
        emitConstant(NUMBER_VAL(1));
        emitByte(op == OP_ADD ? OP_SUBTRACT : OP_ADD); // [oldVal]
    } else if (match(TOKEN_LEFT_PAREN)) {
        uint8_t argCount = argumentList();
        emitBytes(OP_INVOKE, name);
        emitByte(argCount);
    } else {
        emitBytes(OP_GET_PROPERTY, name);
    }
}

static void literal(bool canAssign) {
    (void) canAssign;
    switch (parser.previous.type) {
    case TOKEN_TRUE:
        emitByte(OP_TRUE);
        break;
    case TOKEN_FALSE:
        emitByte(OP_FALSE);
        break;
    case TOKEN_NIL:
        emitByte(OP_NIL);
        break;
    default:
        break;
    }
}

static void grouping(bool canAssign) {
    (void) canAssign;
    expression();
    consume(TOKEN_RIGHT_PAREN, "Expect ')' after expression.");
}

static void number(bool canAssign) {
    (void) canAssign;
    double value = strtod(parser.previous.start, NULL);
    emitConstant(NUMBER_VAL(value));
}

static void or_(bool canAssign) {
    (void) canAssign;
    int elseJump = emitJump(OP_JUMP_IF_FALSE);
    int endJump = emitJump(OP_JUMP);

    patchJump(elseJump);
    emitByte(OP_POP);

    parsePrecedence(PREC_OR);
    patchJump(endJump);
}

static void string(bool canAssign) {
    (void) canAssign;
    emitConstant(OBJ_VAL(stringFromSource(parser.previous.start + 1, parser.previous.length - 2)));
}

static void namedVariable(Token name, bool canAssign) {
    uint8_t getOp, setOp;
    int arg = resolveLocal(current, &name);
    if (arg != -1) {
        getOp = OP_GET_LOCAL;
        setOp = OP_SET_LOCAL;
    } else if ((arg = resolveUpvalue(current, &name)) != -1) {
        getOp = OP_GET_UPVALUE;
        setOp = OP_SET_UPVALUE;
    } else {
        arg = identifierConstant(&name);
        getOp = OP_GET_GLOBAL;
        setOp = OP_SET_GLOBAL;
    }

    uint8_t compoundOp;
    if (canAssign && match(TOKEN_EQUAL)) {
        expression();
        emitBytes(setOp, (uint8_t) arg);
    } else if (canAssign && matchCompoundOp(&compoundOp)) {
        emitBytes(getOp, (uint8_t) arg);
        expression();
        emitByte(compoundOp);
        emitBytes(setOp, (uint8_t) arg);
    } else if (canAssign && (match(TOKEN_PLUS_PLUS) || match(TOKEN_MINUS_MINUS))) {
        uint8_t op = (parser.previous.type == TOKEN_PLUS_PLUS) ? OP_ADD : OP_SUBTRACT;
        emitBytes(getOp, (uint8_t) arg); // Keep old value on stack as result
        emitBytes(getOp, (uint8_t) arg); // Load again to compute new value
        emitConstant(NUMBER_VAL(1));
        emitByte(op);
        emitBytes(setOp, (uint8_t) arg);
        emitByte(OP_POP); // Pop new value, leaving old value
    } else {
        emitBytes(getOp, (uint8_t) arg);
    }
}

static void prefixIncDec(bool canAssign) {
    (void) canAssign;

    TokenType type = parser.previous.type;
    if (type == TOKEN_MINUS_MINUS && !check(TOKEN_IDENTIFIER)) {
        parsePrecedence(PREC_UNARY);
        emitByte(OP_NEGATE);
        emitByte(OP_NEGATE);
        return;
    }

    uint8_t op = (parser.previous.type == TOKEN_PLUS_PLUS) ? OP_ADD : OP_SUBTRACT;

    consume(TOKEN_IDENTIFIER, "Expect variable name after '++' or '--'.");
    Token name = parser.previous;

    uint8_t getOp, setOp;
    int arg = resolveLocal(current, &name);
    if (arg != -1) {
        getOp = OP_GET_LOCAL;
        setOp = OP_SET_LOCAL;
    } else if ((arg = resolveUpvalue(current, &name)) != -1) {
        getOp = OP_GET_UPVALUE;
        setOp = OP_SET_UPVALUE;
    } else {
        arg = identifierConstant(&name);
        getOp = OP_GET_GLOBAL;
        setOp = OP_SET_GLOBAL;
    }

    emitBytes(getOp, (uint8_t) arg);
    emitConstant(NUMBER_VAL(1));
    emitByte(op);
    emitBytes(setOp, (uint8_t) arg); // Leaves the new value on top of the stack!
}

static void variable(bool canAssign) {
    namedVariable(parser.previous, canAssign);
}

static Token syntheticToken(const char* text) {
    Token token;
    token.start = text;
    token.length = (int) strlen(text);
    return token;
}

static void super_(bool canAssign) {
    (void) canAssign;
    if (currentClass == NULL) {
        error("Can't use 'super' outside of a class.");
    } else if (!currentClass->hasSuperclass) {
        error("Can't use 'super' in a class with no superclass.");
    }
    consume(TOKEN_DOT, "Expect '.' after 'super'.");
    consume(TOKEN_IDENTIFIER, "Expect superclass method name.");
    uint8_t name = identifierConstant(&parser.previous);

    namedVariable(syntheticToken("this"), false);
    if (match(TOKEN_LEFT_PAREN)) {
        uint8_t argCount = argumentList();
        namedVariable(syntheticToken("super"), false);
        emitBytes(OP_SUPER_INVOKE, name);
        emitByte(argCount);
    } else {
        namedVariable(syntheticToken("super"), false);
        emitBytes(OP_GET_SUPER, name);
    }
}

static void this_(bool canAssign) {
    (void) canAssign;
    if (currentClass == NULL) {
        error("Can't use 'this' outside of a class.");
        return;
    }
    variable(false);
}

static void unary(bool canAssign) {
    (void) canAssign;
    TokenType operatorType = parser.previous.type;

    parsePrecedence(PREC_UNARY);
    switch (operatorType) {
    case TOKEN_BANG:
        emitByte(OP_NOT);
        break;
    case TOKEN_MINUS:
        emitByte(OP_NEGATE);
        break;
    case TOKEN_TILDE:
        emitByte(OP_BITWISE_NOT);
        break;
    default:
        break;
    }
}

static void list(bool canAssign) {
    (void) canAssign;
    int itemCount = 0;
    if (!check(TOKEN_RIGHT_SQUARE_BRACE)) {
        do {
            if (check(TOKEN_RIGHT_SQUARE_BRACE)) {
                break; // Allow trailing comma: [1, 2, ]
            }
            expression();
            if (itemCount == 255) {
                error("Can't have more than 255 items in a list literal.");
            }
            itemCount++;
        } while (match(TOKEN_COMMA));
    }
    consume(TOKEN_RIGHT_SQUARE_BRACE, "Expect ']' after list elements.");
    emitBytes(OP_BUILD_LIST, (uint8_t) itemCount);
}

static void subscript(bool canAssign) {
    if (match(TOKEN_COLON)) {
        // s[:end] or s[:]
        emitByte(OP_NIL);
        if (check(TOKEN_RIGHT_SQUARE_BRACE)) {
            emitByte(OP_NIL);
        } else {
            expression();
        }
        consume(TOKEN_RIGHT_SQUARE_BRACE, "Expect ']' after slice.");
        emitByte(OP_SLICE);
        return;
    }

    expression(); // Compile start index

    if (match(TOKEN_COLON)) {
        // s[start:end] or s[start:]
        if (check(TOKEN_RIGHT_SQUARE_BRACE)) {
            emitByte(OP_NIL);
        } else {
            expression();
        }
        consume(TOKEN_RIGHT_SQUARE_BRACE, "Expect ']' after slice.");
        emitByte(OP_SLICE);
        return;
    }

    consume(TOKEN_RIGHT_SQUARE_BRACE, "Expect ']' after index.");

    uint8_t compoundOp;
    if (canAssign && match(TOKEN_EQUAL)) {
        expression();
        emitByte(OP_INDEX_SET);
    } else if (canAssign && matchCompoundOp(&compoundOp)) {
        emitByte(OP_DUP2);      // [list, idx] -> [list, idx, list, idx]
        emitByte(OP_INDEX_GET); // -> [list, idx, oldVal]
        expression();           // -> [list, idx, oldVal, rhs]
        emitByte(compoundOp);   // -> [list, idx, newVal]
        emitByte(OP_INDEX_SET); // -> [newVal]
    } else if (canAssign && (match(TOKEN_PLUS_PLUS) || match(TOKEN_MINUS_MINUS))) {
        uint8_t op = (parser.previous.type == TOKEN_PLUS_PLUS) ? OP_ADD : OP_SUBTRACT;
        emitByte(OP_DUP2);           // [list, idx, list, idx]
        emitByte(OP_INDEX_GET);      // [list, idx, oldVal]
        emitConstant(NUMBER_VAL(1)); // [list, idx, oldVal, 1]
        emitByte(op);                // [list, idx, newVal]
        emitByte(OP_INDEX_SET);      // [newVal]
        // Convert newVal back to oldVal so postfix a[0]++ returns the old value
        emitConstant(NUMBER_VAL(1));
        emitByte(op == OP_ADD ? OP_SUBTRACT : OP_ADD);
    } else {
        emitByte(OP_INDEX_GET);
    }
}

static void map(bool canAssign) {
    (void) canAssign;
    int entryCount = 0;
    if (!check(TOKEN_RIGHT_BRACE)) {
        do {
            if (check(TOKEN_RIGHT_BRACE)) {
                break; // Allow trailing comma: {"a": 1, }
            }
            expression(); // Compile key
            consume(TOKEN_COLON, "Expect ':' after map key.");
            expression(); // Compile value

            if (entryCount == 127) {
                error("Can't have more than 127 key-value pairs in a map literal.");
            }
            entryCount++;
        } while (match(TOKEN_COMMA));
    }
    consume(TOKEN_RIGHT_BRACE, "Expect '}' after map elements.");
    emitBytes(OP_BUILD_MAP, (uint8_t) entryCount);
}

static void interpolation(bool canAssign) {
    (void) canAssign;
    int count = 0;
    do {
        // Strip leading '"' or '}' (1 char) and trailing "${" (2 chars) => length - 3
        emitConstant(OBJ_VAL(stringFromSource(parser.previous.start + 1, parser.previous.length - 3)));
        if (count > 0) {
            emitByte(OP_ADD);
        }

        expression(); // Compile the expression inside ${...}
        emitByte(OP_TO_STRING);
        emitByte(OP_ADD);
        count++;
    } while (match(TOKEN_INTERPOLATION));

    consume(TOKEN_STRING, "Expect end of string interpolation.");
    // Strip leading '}' (1 char) and trailing '"' (1 char) => length - 2
    emitConstant(OBJ_VAL(stringFromSource(parser.previous.start + 1, parser.previous.length - 2)));
    emitByte(OP_ADD);
}

static void lambda(bool canAssign) {
    (void) canAssign;
    if (check(TOKEN_IDENTIFIER)) {
        error("Expect expression.");
        return;
    }
    function(TYPE_FUNCTION);
}

static void import_(bool canAssign) {
    (void) canAssign;
    consume(TOKEN_STRING, "Expect module file path string after 'import'.");
    // Strip the surrounding quotes: start + 1, length - 2
    uint8_t pathConstant =
        makeConstant(OBJ_VAL(stringFromSource(parser.previous.start + 1, parser.previous.length - 2)));
    emitBytes(OP_IMPORT, pathConstant);
}

ParseRule rules[] = {
    [TOKEN_LEFT_PAREN] = {grouping, call, PREC_CALL},
    [TOKEN_RIGHT_PAREN] = {NULL, NULL, PREC_NONE},
    [TOKEN_LEFT_BRACE] = {map, NULL, PREC_NONE},
    [TOKEN_RIGHT_BRACE] = {NULL, NULL, PREC_NONE},
    [TOKEN_LEFT_SQUARE_BRACE] = {list, subscript, PREC_CALL},
    [TOKEN_RIGHT_SQUARE_BRACE] = {NULL, NULL, PREC_NONE},
    [TOKEN_COMMA] = {NULL, NULL, PREC_NONE},
    [TOKEN_DOT] = {NULL, dot, PREC_CALL},
    [TOKEN_MINUS] = {unary, binary, PREC_TERM},
    [TOKEN_PLUS] = {NULL, binary, PREC_TERM},
    [TOKEN_PERCENT] = {NULL, binary, PREC_FACTOR},
    [TOKEN_AMPERSAND] = {NULL, binary, PREC_BITWISE_AND},
    [TOKEN_PIPE] = {NULL, binary, PREC_BITWISE_OR},
    [TOKEN_CARET] = {NULL, binary, PREC_BITWISE_XOR},
    [TOKEN_TILDE] = {unary, NULL, PREC_NONE},
    [TOKEN_LESS_LESS] = {NULL, binary, PREC_SHIFT},
    [TOKEN_GREATER_GREATER] = {NULL, binary, PREC_SHIFT},
    [TOKEN_SEMICOLON] = {NULL, NULL, PREC_NONE},
    [TOKEN_SLASH] = {NULL, binary, PREC_FACTOR},
    [TOKEN_STAR] = {NULL, binary, PREC_FACTOR},
    [TOKEN_QUESTION] = {NULL, ternary, PREC_TERNARY},
    [TOKEN_BANG] = {unary, NULL, PREC_NONE},
    [TOKEN_BANG_EQUAL] = {NULL, binary, PREC_EQUALITY},
    [TOKEN_EQUAL] = {NULL, NULL, PREC_NONE},
    [TOKEN_EQUAL_EQUAL] = {NULL, binary, PREC_EQUALITY},
    [TOKEN_GREATER] = {NULL, binary, PREC_COMPARISON},
    [TOKEN_GREATER_EQUAL] = {NULL, binary, PREC_COMPARISON},
    [TOKEN_LESS] = {NULL, binary, PREC_COMPARISON},
    [TOKEN_LESS_EQUAL] = {NULL, binary, PREC_COMPARISON},
    [TOKEN_PLUS_EQUAL] = {NULL, NULL, PREC_NONE},
    [TOKEN_MINUS_EQUAL] = {NULL, NULL, PREC_NONE},
    [TOKEN_STAR_EQUAL] = {NULL, NULL, PREC_NONE},
    [TOKEN_SLASH_EQUAL] = {NULL, NULL, PREC_NONE},
    [TOKEN_PLUS_PLUS] = {prefixIncDec, NULL, PREC_NONE},
    [TOKEN_MINUS_MINUS] = {prefixIncDec, NULL, PREC_NONE},
    [TOKEN_IDENTIFIER] = {variable, NULL, PREC_NONE},
    [TOKEN_STRING] = {string, NULL, PREC_NONE},
    [TOKEN_INTERPOLATION] = {interpolation, NULL, PREC_NONE},
    [TOKEN_NUMBER] = {number, NULL, PREC_NONE},
    [TOKEN_AND] = {NULL, and_, PREC_AND},
    [TOKEN_CLASS] = {NULL, NULL, PREC_NONE},
    [TOKEN_ELSE] = {NULL, NULL, PREC_NONE},
    [TOKEN_FALSE] = {literal, NULL, PREC_NONE},
    [TOKEN_FOR] = {NULL, NULL, PREC_NONE},
    [TOKEN_FUN] = {lambda, NULL, PREC_NONE},
    [TOKEN_IF] = {NULL, NULL, PREC_NONE},
    [TOKEN_NIL] = {literal, NULL, PREC_NONE},
    [TOKEN_OR] = {NULL, or_, PREC_OR},
    [TOKEN_PRINT] = {NULL, NULL, PREC_NONE},
    [TOKEN_RETURN] = {NULL, NULL, PREC_NONE},
    [TOKEN_SUPER] = {super_, NULL, PREC_NONE},
    [TOKEN_THIS] = {this_, NULL, PREC_NONE},
    [TOKEN_TRUE] = {literal, NULL, PREC_NONE},
    [TOKEN_VAR] = {NULL, NULL, PREC_NONE},
    [TOKEN_WHILE] = {NULL, NULL, PREC_NONE},
    [TOKEN_ERROR] = {NULL, NULL, PREC_NONE},
    [TOKEN_IMPORT] = {import_, NULL, PREC_NONE},
    [TOKEN_EOF] = {NULL, NULL, PREC_NONE},
};

static void parsePrecedence(Precedence precedence) {
    advance();
    ParseFn prefixRule = getRule(parser.previous.type)->prefix;
    if (prefixRule == NULL) {
        error("Expect expression.");
        return;
    }

    bool canAssign = precedence <= PREC_ASSIGNMENT;
    prefixRule(canAssign);

    while (precedence <= getRule(parser.current.type)->precedence) {
        advance();
        ParseFn infixRule = getRule(parser.previous.type)->infix;
        infixRule(canAssign);
    }

    if (canAssign && match(TOKEN_EQUAL)) {
        error("Invalid assignment target.");
    }

    uint8_t dummy;
    if (canAssign && (match(TOKEN_EQUAL) || matchCompoundOp(&dummy) || match(TOKEN_PLUS_PLUS) ||
                      match(TOKEN_MINUS_MINUS))) {
        error("Invalid assignment target.");
    }
}

static ParseRule* getRule(TokenType type) {
    return &rules[type];
}

static void expression(void) {
    parsePrecedence(PREC_ASSIGNMENT);
}

static void block(void) {
    while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
        declaration();
    }

    consume(TOKEN_RIGHT_BRACE, "Expect '}' after block.");
}

static void throwStatement(void) {
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after thrown value.");
    emitByte(OP_THROW);
}

static void tryStatement(void) {
    // 1. Register the exception handler with a 2-byte jump offset to the catch block
    int handlerJump = emitJump(OP_PUSH_HANDLER);

    current->tryDepth++;
    // 2. Compile the 'try' block
    consume(TOKEN_LEFT_BRACE, "Expect '{' after 'try'.");
    beginScope();
    block();
    endScope();
    current->tryDepth--;
    // 3. If 'try' finishes normally, pop the handler and jump over the 'catch' block
    emitByte(OP_POP_HANDLER);
    int exitJump = emitJump(OP_JUMP);

    // 4. Patch OP_PUSH_HANDLER to land right at the start of 'catch'
    patchJump(handlerJump);

    consume(TOKEN_CATCH, "Expect 'catch' after 'try' block.");
    beginScope();

    // Optional '(err)' variable binding in catch: supports both 'catch (e) {}' and 'catch {}'
    if (match(TOKEN_LEFT_PAREN)) {
        uint8_t errVar = parseVariable("Expect exception variable name.");
        defineVariable(errVar); // The VM pushes the thrown value onto this exact stack slot!
        consume(TOKEN_RIGHT_PAREN, "Expect ')' after catch variable.");
    } else {
        // If no catch variable was specified, pop the thrown value the VM pushed
        emitByte(OP_POP);
    }

    consume(TOKEN_LEFT_BRACE, "Expect '{' before 'catch' block.");
    block();
    endScope(); // Automatically pops the 'err' local variable!

    patchJump(exitJump);
}

static void function(FunctionType type) {
    Compiler compiler;
    initCompiler(&compiler, type);
    beginScope();

    consume(TOKEN_LEFT_PAREN, "Expect '(' after function name.");
    if (!check(TOKEN_RIGHT_PAREN)) {
        do {
            current->function->arity++;
            if (current->function->arity > 255) {
                errorAtCurrent("Can't have more than 255 parameters.");
            }
            uint8_t constant = parseVariable("Expect parameter name.");
            defineVariable(constant);
        } while (match(TOKEN_COMMA));
    }
    consume(TOKEN_RIGHT_PAREN, "Expect ')' after parameters.");
    consume(TOKEN_LEFT_BRACE, "Expect '{' before function body.");
    block();

    ObjFunction* function = endCompiler();
    emitBytes(OP_CLOSURE, makeConstant(OBJ_VAL(function)));

    for (int i = 0; i < function->upvalueCount; i++) {
        emitByte(compiler.upvalues[i].isLocal ? 1 : 0);
        emitByte(compiler.upvalues[i].index);
    }
}

static void method(void) {
    consume(TOKEN_IDENTIFIER, "Expect method name.");
    uint8_t constant = identifierConstant(&parser.previous);
    FunctionType type = TYPE_METHOD;
    if (parser.previous.length == 4 && memcmp(parser.previous.start, "init", 4) == 0) {
        type = TYPE_INITIALIZER;
    }
    function(type);
    emitBytes(OP_METHOD, constant);
}

static void classDeclaration(void) {
    consume(TOKEN_IDENTIFIER, "Expect class name.");
    Token className = parser.previous;
    uint8_t nameConstant = identifierConstant(&parser.previous);
    declareVariable();

    emitBytes(OP_CLASS, nameConstant);
    defineVariable(nameConstant);
    ClassCompiler classCompiler;
    classCompiler.hasSuperclass = false;
    classCompiler.enclosing = currentClass;
    currentClass = &classCompiler;
    if (match(TOKEN_LESS)) {
        consume(TOKEN_IDENTIFIER, "Expect superclass name.");
        variable(false);
        if (identifiersEqual(&className, &parser.previous)) {
            error("A class can't inherit from itself.");
        }
        beginScope();
        addLocal(syntheticToken("super"));
        defineVariable(0);
        namedVariable(className, false);
        emitByte(OP_INHERIT);
        classCompiler.hasSuperclass = true;
    }
    namedVariable(className, false);
    consume(TOKEN_LEFT_BRACE, "Expect '{' before class body.");
    while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
        method();
    }
    consume(TOKEN_RIGHT_BRACE, "Expect '}' after class body.");
    emitByte(OP_POP);
    if (classCompiler.hasSuperclass) {
        endScope();
    }
    currentClass = currentClass->enclosing;
}

static void funDeclaration(void) {
    uint8_t global = parseVariable("Expect function name.");
    markInitialized();
    function(TYPE_FUNCTION);
    defineVariable(global);
}

static void varDeclaration(void) {
    uint8_t global = parseVariable("Expect variable name.");

    if (match(TOKEN_EQUAL)) {
        expression();
    } else {
        emitByte(OP_NIL);
    }
    consume(TOKEN_SEMICOLON, "Expect ';' after variable declaration.");

    defineVariable(global);
}

static void expressionStmt(void) {
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after expression.");
    emitByte(OP_POP);
}

static void forStatement(void) {
    beginScope();
    consume(TOKEN_LEFT_PAREN, "Expected '(' after 'for'");
    if (match(TOKEN_SEMICOLON)) {

    } else if (match(TOKEN_VAR)) {
        varDeclaration();
    } else {
        expressionStmt();
    }

    int loopStart = currentChunk()->count;
    int exitJump = -1;
    if (!match(TOKEN_SEMICOLON)) {
        expression();
        consume(TOKEN_SEMICOLON, "Expect ';' after loop condition.");
        exitJump = emitJump(OP_JUMP_IF_FALSE);
        emitByte(OP_POP);
    }

    if (!match(TOKEN_RIGHT_PAREN)) {
        int bodyJump = emitJump(OP_JUMP);
        int incrementStart = currentChunk()->count;
        expression();
        emitByte(OP_POP);
        consume(TOKEN_RIGHT_PAREN, "Expect ')' after for clauses.");

        emitLoop(loopStart);
        loopStart = incrementStart;
        patchJump(bodyJump);
    }
    LoopCompiler loop;
    initLoopCompiler(&loop, loopStart);
    statement();
    emitLoop(loopStart);

    if (exitJump != -1) {
        patchJump(exitJump);
        emitByte(OP_POP); // Condition.
    }

    for (int i = 0; i < loop.breakCount; i++) {
        patchJump(loop.breakJumps[i]);
    }

    current->currentLoop = current->currentLoop->enclosing;
    endScope();
}

static void ifStatement(void) {
    consume(TOKEN_LEFT_PAREN, "Expected '(' after if.");
    expression();
    consume(TOKEN_RIGHT_PAREN, "Expected ')' after condition.");

    int thenJump = emitJump(OP_JUMP_IF_FALSE);
    emitByte(OP_POP);
    statement();

    int elseJump = emitJump(OP_JUMP);
    patchJump(thenJump);
    emitByte(OP_POP);
    if (match(TOKEN_ELSE))
        statement();

    patchJump(elseJump);
}

static void printStatement(void) {
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after value.");
    emitByte(OP_PRINT);
}

static void returnStatement(void) {
    if (current->type == TYPE_SCRIPT) {
        error("Can't return from top level code");
    }

    if (match(TOKEN_SEMICOLON)) {
        emitReturn();
    } else {
        if (current->type == TYPE_INITIALIZER) {
            error("Can't return a value from an initializer.");
        }
        expression();
        consume(TOKEN_SEMICOLON, "Expect ';' after return value.");
        emitByte(OP_RETURN);
    }
}

static void whileStatement(void) {
    LoopCompiler loop;
    int loopStart = currentChunk()->count;
    initLoopCompiler(&loop, loopStart);
    consume(TOKEN_LEFT_PAREN, "Expect '(' after 'while'.");
    expression();
    consume(TOKEN_RIGHT_PAREN, "Expect ')' after condition.");

    int exitJump = emitJump(OP_JUMP_IF_FALSE);
    emitByte(OP_POP);
    statement();
    emitLoop(loopStart);

    patchJump(exitJump);
    emitByte(OP_POP);
    for (int i = 0; i < loop.breakCount; i++) {
        patchJump(loop.breakJumps[i]);
    }

    current->currentLoop = current->currentLoop->enclosing;
}

static void switchStatement(void) {
    consume(TOKEN_LEFT_PAREN, "Expected '(' after switch.");
    expression();
    consume(TOKEN_RIGHT_PAREN, "Expected ')' after condition.");

    consume(TOKEN_LEFT_BRACE, "Expected '{' after condition.");

    if (current->localCount == UINT8_COUNT) {
        error("Too many local variables in function.");
        return;
    }

    // Reserve a local slot for the switch value so following locals use the correct stack slots.
    Local* switchLocal = &current->locals[current->localCount++];
    switchLocal->depth = current->scopeDepth;
    switchLocal->isCaptured = false;
    switchLocal->name.start = "";
    switchLocal->name.length = 0;

    current->switchDepth++;

    int caseJumps[256];
    int caseCount = 0;
    while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_DEFAULT) && !check(TOKEN_EOF)) {
        consume(TOKEN_CASE, "Expected 'case'.");
        expression();
        emitByte(OP_COMPARE_SWITCH);
        consume(TOKEN_COLON, "Expected ':' after case value.");

        int jumpNext = emitJump(OP_JUMP_IF_FALSE);
        emitByte(OP_POP); // Comparison was true.

        consume(TOKEN_LEFT_BRACE, "Expected '{' after ':'.");
        beginScope();
        block();
        endScope();

        if (caseCount == 256) {
            error("Too many cases in switch.");
            return;
        }
        caseJumps[caseCount++] = emitJump(OP_JUMP);

        patchJump(jumpNext);
        emitByte(OP_POP); // Comparison was false.
    }

    if (match(TOKEN_DEFAULT)) {
        consume(TOKEN_COLON, "Expect ':' after 'default'.");
        consume(TOKEN_LEFT_BRACE, "Expected '{' after ':'.");
        beginScope();
        block();
        endScope();
        if (check(TOKEN_CASE)) {
            errorAtCurrent("Default case must be last.");
        }
    }

    consume(TOKEN_RIGHT_BRACE, "Expected '}' at end of switch.");

    for (int i = 0; i < caseCount; i++) {
        patchJump(caseJumps[i]);
    }

    emitByte(OP_POP); // Discard the switch value.
    current->localCount--;

    current->switchDepth--;
}

static void synchronize(void) {
    parser.panicMode = false;

    while (parser.current.type != TOKEN_EOF) {
        if (parser.previous.type == TOKEN_SEMICOLON)
            return;
        switch (parser.current.type) {
        case TOKEN_CLASS:
        case TOKEN_FUN:
        case TOKEN_VAR:
        case TOKEN_FOR:
        case TOKEN_IF:
        case TOKEN_WHILE:
        case TOKEN_PRINT:
        case TOKEN_RETURN:
        case TOKEN_BREAK:
        case TOKEN_CONTINUE:
        case TOKEN_TRY:
        case TOKEN_THROW:
        case TOKEN_IMPORT:
            return;

        default:; // Do nothing.
        }

        advance();
    }
}

static void importStatement(void) {
    consume(TOKEN_STRING, "Expect module file path string after 'import'.");
    uint8_t pathConstant =
        makeConstant(OBJ_VAL(stringFromSource(parser.previous.start + 1, parser.previous.length - 2)));
    consume(TOKEN_SEMICOLON, "Expect ';' after import.");
    emitBytes(OP_IMPORT, pathConstant);
    emitByte(OP_POP);
}

static void statement(void) {
    if (match(TOKEN_PRINT)) {
        printStatement();
    } else if (match(TOKEN_SWITCH)) {
        switchStatement();
    } else if (match(TOKEN_FOR)) {
        forStatement();
    } else if (match(TOKEN_RETURN)) {
        returnStatement();
    } else if (match(TOKEN_IF)) {
        ifStatement();
    } else if (match(TOKEN_WHILE)) {
        whileStatement();
    } else if (match(TOKEN_TRY)) {
        tryStatement();
    } else if (match(TOKEN_THROW)) {
        throwStatement();
    } else if (match(TOKEN_LEFT_BRACE)) {
        beginScope();
        block();
        endScope();
    } else if (match(TOKEN_BREAK)) {
        breakStatement();
    } else if (match(TOKEN_CONTINUE)) {
        continueStatement();
    } else if (match(TOKEN_IMPORT)) {
        importStatement();
    } else {
        expressionStmt();
    }
}

static void declaration(void) {
    if (match(TOKEN_CLASS)) {
        classDeclaration();
    } else if (match(TOKEN_FUN)) {
        funDeclaration();
    } else if (match(TOKEN_VAR)) {
        varDeclaration();
    } else {
        statement();
    }

    if (parser.panicMode)
        synchronize();
}

ObjFunction* compile(const char* source) {
    initScanner(source);
    Compiler compiler;
    initCompiler(&compiler, TYPE_SCRIPT);
    parser.hadError = false;
    parser.panicMode = false;
    advance();
    while (!match(TOKEN_EOF)) {
        declaration();
    }
    consume(TOKEN_EOF, "Expect end of expression!");

    ObjFunction* function = endCompiler();
    return parser.hadError ? NULL : function;
}

void markCompilerRoots(void) {
    Compiler* compiler = current;
    while (compiler != NULL) {
        markObject((Obj*) compiler->function);
        compiler = compiler->enclosing;
    }
}
