#include "ecc.h"
#include "vfs.h"

#include <LittleFS.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

namespace {

// ==================== EPX1 Bytecode ISA ====================
static constexpr uint32_t EPX_MAGIC       = 0x31585045; // "EPX1" little-endian
static constexpr size_t   MAX_CODE_BYTES  = 4096;
static constexpr size_t   MAX_STR_BYTES   = 1024;
static constexpr int      MAX_GLOBALS     = 512; // 512 int32 slots = 2 KB runtime pool
static constexpr int      MAX_FUNCS       = 32;
static constexpr int      MAX_LOCALS      = 24;
static constexpr int      MAX_SYMS        = 48;
static constexpr int      VM_STACK_SIZE   = 128;
static constexpr int      VM_MAX_FRAMES   = 16;

enum Op : uint8_t {
    OP_HALT = 0,
    OP_PUSH32,      // int32_le
    OP_PUSH8,       // int8 (compact small constants!)
    OP_POP,
    OP_DUP,
    OP_LOAD_G,      // uint16_le global idx
    OP_STORE_G,     // uint16_le global idx (leaves value on stack)
    OP_LOAD_GA,     // uint16_le base global idx; pops index, pushes globals[base + idx]
    OP_STORE_GA,    // uint16_le base global idx; stack: [idx, val] -> leaves val
    OP_LOAD_L,      // uint8 local idx
    OP_STORE_L,     // uint8 local idx (leaves value on stack)
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR,
    OP_NEG, OP_NOT, OP_BNOT,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_JMP,         // uint16_le target pc
    OP_JZ,          // uint16_le target pc (pops cond)
    OP_JNZ,         // uint16_le target pc (pops cond)
    OP_CALL,        // uint16_le target pc, uint8 nargs, uint8 nlocals
    OP_RET,         // pops return value, restores frame, pushes return value
    OP_SYS,         // uint8 syscall id
    OP_PRINT_STR    // uint16_le str offset
};

enum SysId : uint8_t {
    SYS_PRINT = 0,
    SYS_PRINTLN,
    SYS_PUTC,
    SYS_GETC,
    SYS_CLS,
    SYS_XY,
    SYS_COLOR,
    SYS_SLEEP,
    SYS_MILLIS,
    SYS_RAND,
    SYS_ABS,
    SYS_SIN256,
    SYS_COS256,
    SYS_LED,
    SYS_GPIO_MODE,
    SYS_GPIO_WRITE,
    SYS_GPIO_READ,
    SYS_ADC_READ,
    SYS_HEAP_FREE
};

struct EpxHeader {
    uint32_t magic;
    uint16_t codeLen;
    uint16_t strLen;
    uint16_t entryPc;
    uint16_t numGlobals;
};

// Quarter-wave fixed-point sine table (0..90 deg scaled by 256) - 1980s style!
static const int16_t kSinQ[91] = {
      0,   4,   9,  13,  18,  22,  27,  31,  36,  40,
     44,  49,  53,  58,  62,  66,  71,  75,  79,  83,
     88,  92,  96, 100, 104, 108, 112, 116, 120, 124,
    128, 132, 136, 139, 143, 147, 150, 154, 157, 161,
    164, 168, 171, 174, 178, 181, 184, 187, 190, 193,
    196, 199, 202, 204, 207, 210, 212, 215, 217, 219,
    222, 224, 226, 228, 230, 232, 234, 236, 237, 239,
    241, 242, 243, 245, 246, 247, 248, 249, 250, 251,
    252, 253, 253, 254, 254, 255, 255, 256, 256, 256,
    256
};

static int32_t fastSin256(int32_t deg) {
    deg %= 360;
    if (deg < 0) deg += 360;
    if (deg <= 90)  return  kSinQ[deg];
    if (deg <= 180) return  kSinQ[180 - deg];
    if (deg <= 270) return -kSinQ[deg - 180];
    return -kSinQ[360 - deg];
}

static int32_t fastCos256(int32_t deg) {
    return fastSin256(deg + 90);
}

// ==================== Single-Pass Compiler ====================

enum TokType : uint8_t {
    TK_EOF = 0, TK_NUM, TK_STR, TK_IDENT,
    TK_INT, TK_IF, TK_ELSE, TK_WHILE, TK_FOR, TK_RETURN, TK_BREAK, TK_CONTINUE,
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE, TK_LBRACK, TK_RBRACK,
    TK_SEMI, TK_COMMA,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_AMP, TK_PIPE, TK_CARET, TK_TILDE, TK_BANG,
    TK_SHL, TK_SHR, TK_AND, TK_OR,
    TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE,
    TK_ASSIGN, TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ
};

struct Sym {
    char name[20];
    uint16_t addr;
    uint16_t size; // 0 = scalar, >0 = array length
};

struct FuncSym {
    char name[20];
    uint16_t pc;
    uint8_t nargs;
    uint8_t nlocals;
};

struct LoopCtx {
    uint16_t contTarget;
    uint16_t breakPatches[12];
    uint8_t  breakCount;
    uint16_t contPatches[8];
    uint8_t  contCount;
    bool     contKnown;
};

struct BuiltinDef {
    const char* name;
    SysId id;
    uint8_t nargs;
};

static const BuiltinDef kBuiltins[] = {
    {"print",      SYS_PRINT,      1},
    {"println",    SYS_PRINTLN,    0},
    {"putc",       SYS_PUTC,       1},
    {"getc",       SYS_GETC,       0},
    {"cls",        SYS_CLS,        0},
    {"xy",         SYS_XY,         2},
    {"color",      SYS_COLOR,      1},
    {"sleep",      SYS_SLEEP,      1},
    {"millis",     SYS_MILLIS,     0},
    {"rand",       SYS_RAND,       0},
    {"abs",        SYS_ABS,        1},
    {"sin256",     SYS_SIN256,     1},
    {"cos256",     SYS_COS256,     1},
    {"led",        SYS_LED,        1},
    {"gpio_mode",  SYS_GPIO_MODE,  2},
    {"gpio_write", SYS_GPIO_WRITE, 2},
    {"gpio_read",  SYS_GPIO_READ,  1},
    {"adc_read",   SYS_ADC_READ,   1},
    {"heap_free",  SYS_HEAP_FREE,  0},
};

class EccCompiler {
public:
    EccCompiler(const char* src, SessionIO* io) : src_(src), p_(src), io_(io) {}

    bool compile() {
        nextTok();
        // Reserve 5-byte startup jump/call stub patched after finding main()
        // Stub: OP_CALL main(0, nlocals) [5B] + OP_HALT [1B] = 6B
        for (int i = 0; i < 6; i++) emit8(OP_HALT);

        while (tok_ != TK_EOF && !err_) {
            if (tok_ != TK_INT) {
                error("expected 'int' at top level");
                break;
            }
            nextTok();
            if (tok_ != TK_IDENT) { error("expected identifier"); break; }
            char name[20];
            strncpy(name, tokStr_, sizeof(name) - 1);
            name[sizeof(name) - 1] = '\0';
            nextTok();

            if (tok_ == TK_LPAREN) {
                parseFunction(name);
            } else {
                parseGlobalVar(name);
            }
        }
        if (err_) return false;

        int mainIdx = findFunc("main");
        if (mainIdx < 0) {
            error("missing 'int main()' function");
            return false;
        }
        // Patch entry stub at PC 0
        code_[0] = OP_CALL;
        code_[1] = funcs_[mainIdx].pc & 0xFF;
        code_[2] = (funcs_[mainIdx].pc >> 8) & 0xFF;
        code_[3] = 0; // 0 args
        code_[4] = funcs_[mainIdx].nlocals;
        code_[5] = OP_HALT;
        entryPc_ = 0;
        return true;
    }

    const uint8_t* code() const { return code_; }
    uint16_t codeLen() const { return codeLen_; }
    const uint8_t* strs() const { return strs_; }
    uint16_t strLen() const { return strLen_; }
    uint16_t entryPc() const { return entryPc_; }
    uint16_t numGlobals() const { return nextGlobal_; }

private:
    void error(const char* msg) {
        if (err_) return;
        err_ = true;
        io_->printf("ecc: line %d: %s\r\n", line_, msg);
    }

    void emit8(uint8_t b) {
        if (codeLen_ >= MAX_CODE_BYTES) { error("bytecode buffer overflow (>4KB)"); return; }
        code_[codeLen_++] = b;
    }

    void emit16(uint16_t v) {
        emit8(v & 0xFF);
        emit8((v >> 8) & 0xFF);
    }

    void emit32(int32_t v) {
        emit8(v & 0xFF);
        emit8((v >> 8) & 0xFF);
        emit8((v >> 16) & 0xFF);
        emit8((v >> 24) & 0xFF);
    }

    void patch16(uint16_t at, uint16_t val) {
        if (at + 1 < codeLen_) {
            code_[at]     = val & 0xFF;
            code_[at + 1] = (val >> 8) & 0xFF;
        }
    }

    uint16_t addString(const char* s) {
        size_t l = strlen(s) + 1;
        if (strLen_ + l > MAX_STR_BYTES) { error("string pool overflow"); return 0; }
        uint16_t off = strLen_;
        memcpy(strs_ + strLen_, s, l);
        strLen_ += (uint16_t)l;
        return off;
    }

    // ---- Lexer ----
    void skipWs() {
        while (*p_) {
            if (*p_ == '\n') { line_++; p_++; }
            else if (isspace((unsigned char)*p_)) { p_++; }
            else if (p_[0] == '/' && p_[1] == '/') {
                while (*p_ && *p_ != '\n') p_++;
            } else if (p_[0] == '/' && p_[1] == '*') {
                p_ += 2;
                while (*p_ && !(p_[0] == '*' && p_[1] == '/')) {
                    if (*p_ == '\n') line_++;
                    p_++;
                }
                if (*p_) p_ += 2;
            } else break;
        }
    }

    void nextTok() {
        skipWs();
        if (!*p_) { tok_ = TK_EOF; return; }

        char c = *p_;
        if (isdigit((unsigned char)c)) {
            char* end = nullptr;
            tokNum_ = (int32_t)strtol(p_, &end, 0);
            p_ = end;
            tok_ = TK_NUM;
            return;
        }
        if (c == '\'') {
            p_++;
            if (*p_ == '\\') {
                p_++;
                if (*p_ == 'n') tokNum_ = '\n';
                else if (*p_ == 'r') tokNum_ = '\r';
                else if (*p_ == 't') tokNum_ = '\t';
                else if (*p_ == '0') tokNum_ = 0;
                else tokNum_ = (unsigned char)*p_;
                if (*p_) p_++;
            } else {
                tokNum_ = (unsigned char)*p_++;
            }
            if (*p_ == '\'') p_++;
            tok_ = TK_NUM;
            return;
        }
        if (c == '"') {
            p_++;
            size_t i = 0;
            while (*p_ && *p_ != '"' && i < sizeof(tokStr_) - 1) {
                if (*p_ == '\\' && p_[1]) {
                    p_++;
                    if (*p_ == 'n') tokStr_[i++] = '\n';
                    else if (*p_ == 'r') tokStr_[i++] = '\r';
                    else if (*p_ == 't') tokStr_[i++] = '\t';
                    else tokStr_[i++] = *p_;
                    p_++;
                } else {
                    tokStr_[i++] = *p_++;
                }
            }
            tokStr_[i] = '\0';
            if (*p_ == '"') p_++;
            tok_ = TK_STR;
            return;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            size_t i = 0;
            while ((isalnum((unsigned char)*p_) || *p_ == '_') && i < sizeof(tokStr_) - 1) {
                tokStr_[i++] = *p_++;
            }
            tokStr_[i] = '\0';
            if (strcmp(tokStr_, "int") == 0) tok_ = TK_INT;
            else if (strcmp(tokStr_, "if") == 0) tok_ = TK_IF;
            else if (strcmp(tokStr_, "else") == 0) tok_ = TK_ELSE;
            else if (strcmp(tokStr_, "while") == 0) tok_ = TK_WHILE;
            else if (strcmp(tokStr_, "for") == 0) tok_ = TK_FOR;
            else if (strcmp(tokStr_, "return") == 0) tok_ = TK_RETURN;
            else if (strcmp(tokStr_, "break") == 0) tok_ = TK_BREAK;
            else if (strcmp(tokStr_, "continue") == 0) tok_ = TK_CONTINUE;
            else tok_ = TK_IDENT;
            return;
        }

        // Two-char operators
        char n = p_[1];
        if (c == '=' && n == '=') { p_ += 2; tok_ = TK_EQ; return; }
        if (c == '!' && n == '=') { p_ += 2; tok_ = TK_NE; return; }
        if (c == '<' && n == '=') { p_ += 2; tok_ = TK_LE; return; }
        if (c == '>' && n == '=') { p_ += 2; tok_ = TK_GE; return; }
        if (c == '<' && n == '<') { p_ += 2; tok_ = TK_SHL; return; }
        if (c == '>' && n == '>') { p_ += 2; tok_ = TK_SHR; return; }
        if (c == '&' && n == '&') { p_ += 2; tok_ = TK_AND; return; }
        if (c == '|' && n == '|') { p_ += 2; tok_ = TK_OR; return; }
        if (c == '+' && n == '=') { p_ += 2; tok_ = TK_PLUSEQ; return; }
        if (c == '-' && n == '=') { p_ += 2; tok_ = TK_MINUSEQ; return; }
        if (c == '*' && n == '=') { p_ += 2; tok_ = TK_STAREQ; return; }
        if (c == '/' && n == '=') { p_ += 2; tok_ = TK_SLASHEQ; return; }

        p_++;
        switch (c) {
            case '(': tok_ = TK_LPAREN; break;
            case ')': tok_ = TK_RPAREN; break;
            case '{': tok_ = TK_LBRACE; break;
            case '}': tok_ = TK_RBRACE; break;
            case '[': tok_ = TK_LBRACK; break;
            case ']': tok_ = TK_RBRACK; break;
            case ';': tok_ = TK_SEMI; break;
            case ',': tok_ = TK_COMMA; break;
            case '+': tok_ = TK_PLUS; break;
            case '-': tok_ = TK_MINUS; break;
            case '*': tok_ = TK_STAR; break;
            case '/': tok_ = TK_SLASH; break;
            case '%': tok_ = TK_PERCENT; break;
            case '&': tok_ = TK_AMP; break;
            case '|': tok_ = TK_PIPE; break;
            case '^': tok_ = TK_CARET; break;
            case '~': tok_ = TK_TILDE; break;
            case '!': tok_ = TK_BANG; break;
            case '<': tok_ = TK_LT; break;
            case '>': tok_ = TK_GT; break;
            case '=': tok_ = TK_ASSIGN; break;
            default: error("unexpected character"); tok_ = TK_EOF; break;
        }
    }

    bool expect(TokType t, const char* msg) {
        if (tok_ != t) { error(msg); return false; }
        nextTok();
        return true;
    }

    int findGlobal(const char* name) {
        for (int i = 0; i < numGlobalSyms_; i++)
            if (strcmp(globals_[i].name, name) == 0) return i;
        return -1;
    }

    int findLocal(const char* name) {
        for (int i = 0; i < numLocals_; i++)
            if (strcmp(locals_[i], name) == 0) return i;
        return -1;
    }

    int findFunc(const char* name) {
        for (int i = 0; i < numFuncs_; i++)
            if (strcmp(funcs_[i].name, name) == 0) return i;
        return -1;
    }

    void parseGlobalVar(const char* name) {
        if (numGlobalSyms_ >= MAX_SYMS) { error("too many globals"); return; }
        uint16_t sz = 0;
        if (tok_ == TK_LBRACK) {
            nextTok();
            if (tok_ != TK_NUM || tokNum_ <= 0) { error("invalid array size"); return; }
            sz = (uint16_t)tokNum_;
            nextTok();
            expect(TK_RBRACK, "expected ']'");
        }
        uint16_t need = (sz > 0) ? sz : 1;
        if (nextGlobal_ + need > MAX_GLOBALS) { error("global pool > 512 ints"); return; }
        strncpy(globals_[numGlobalSyms_].name, name, 19);
        globals_[numGlobalSyms_].name[19] = '\0';
        globals_[numGlobalSyms_].addr = nextGlobal_;
        globals_[numGlobalSyms_].size = sz;
        numGlobalSyms_++;
        nextGlobal_ += need;
        expect(TK_SEMI, "expected ';'");
    }

    void parseFunction(const char* name) {
        if (numFuncs_ >= MAX_FUNCS) { error("too many functions"); return; }
        int fidx = numFuncs_++;
        strncpy(funcs_[fidx].name, name, 19);
        funcs_[fidx].name[19] = '\0';
        funcs_[fidx].pc = codeLen_;
        funcs_[fidx].nargs = 0;
        numLocals_ = 0;

        nextTok(); // consume '('
        while (tok_ != TK_RPAREN && tok_ != TK_EOF && !err_) {
            expect(TK_INT, "expected 'int' parameter");
            if (tok_ != TK_IDENT) { error("expected param name"); return; }
            if (numLocals_ >= MAX_LOCALS) { error("too many locals"); return; }
            strncpy(locals_[numLocals_], tokStr_, 19);
            locals_[numLocals_][19] = '\0';
            numLocals_++;
            funcs_[fidx].nargs++;
            nextTok();
            if (tok_ == TK_COMMA) nextTok();
        }
        expect(TK_RPAREN, "expected ')'");
        expect(TK_LBRACE, "expected '{'");

        while (tok_ != TK_RBRACE && tok_ != TK_EOF && !err_) {
            parseStmt();
        }
        expect(TK_RBRACE, "expected '}'");

        // Implicit return 0 at end of function
        emit8(OP_PUSH8); emit8(0);
        emit8(OP_RET);
        funcs_[fidx].nlocals = (uint8_t)numLocals_;
    }

    void parseStmt() {
        if (err_) return;
        if (tok_ == TK_LBRACE) {
            nextTok();
            while (tok_ != TK_RBRACE && tok_ != TK_EOF && !err_) parseStmt();
            expect(TK_RBRACE, "expected '}'");
            return;
        }
        if (tok_ == TK_INT) {
            nextTok();
            while (!err_) {
                if (tok_ != TK_IDENT) { error("expected local var name"); return; }
                if (numLocals_ >= MAX_LOCALS) { error("too many local vars (max 16)"); return; }
                int idx = numLocals_++;
                strncpy(locals_[idx], tokStr_, 19);
                locals_[idx][19] = '\0';
                nextTok();
                if (tok_ == TK_ASSIGN) {
                    nextTok();
                    parseExpr();
                    emit8(OP_STORE_L); emit8((uint8_t)idx);
                    emit8(OP_POP);
                } else {
                    emit8(OP_PUSH8); emit8(0);
                    emit8(OP_STORE_L); emit8((uint8_t)idx);
                    emit8(OP_POP);
                }
                if (tok_ == TK_COMMA) { nextTok(); continue; }
                break;
            }
            expect(TK_SEMI, "expected ';'");
            return;
        }
        if (tok_ == TK_IF) {
            nextTok();
            expect(TK_LPAREN, "expected '('");
            parseExpr();
            expect(TK_RPAREN, "expected ')'");
            emit8(OP_JZ);
            uint16_t jzPatch = codeLen_; emit16(0);
            parseStmt();
            if (tok_ == TK_ELSE) {
                nextTok();
                emit8(OP_JMP);
                uint16_t endPatch = codeLen_; emit16(0);
                patch16(jzPatch, codeLen_);
                parseStmt();
                patch16(endPatch, codeLen_);
            } else {
                patch16(jzPatch, codeLen_);
            }
            return;
        }
        if (tok_ == TK_WHILE) {
            nextTok();
            if (loopDepth_ >= 6) { error("loops nested too deeply"); return; }
            LoopCtx& lc = loops_[loopDepth_++];
            memset(&lc, 0, sizeof(lc));
            lc.contTarget = codeLen_;
            lc.contKnown = true;

            expect(TK_LPAREN, "expected '('");
            parseExpr();
            expect(TK_RPAREN, "expected ')'");
            emit8(OP_JZ);
            uint16_t exitPatch = codeLen_; emit16(0);

            parseStmt();
            emit8(OP_JMP); emit16(lc.contTarget);

            uint16_t endPc = codeLen_;
            patch16(exitPatch, endPc);
            for (int i = 0; i < lc.breakCount; i++) patch16(lc.breakPatches[i], endPc);
            loopDepth_--;
            return;
        }
        if (tok_ == TK_FOR) {
            nextTok();
            if (loopDepth_ >= 6) { error("loops nested too deeply"); return; }
            expect(TK_LPAREN, "expected '('");
            if (tok_ == TK_INT) {
                parseStmt(); // consumes ';'
            } else if (tok_ != TK_SEMI) {
                parseExpr();
                emit8(OP_POP);
                expect(TK_SEMI, "expected ';'");
            } else {
                nextTok();
            }

            uint16_t condPc = codeLen_;
            uint16_t exitPatch = 0;
            bool hasCond = (tok_ != TK_SEMI);
            if (hasCond) {
                parseExpr();
                emit8(OP_JZ);
                exitPatch = codeLen_; emit16(0);
            }
            expect(TK_SEMI, "expected ';'");

            emit8(OP_JMP);
            uint16_t bodyJump = codeLen_; emit16(0);

            uint16_t stepPc = codeLen_;
            if (tok_ != TK_RPAREN) {
                parseExpr();
                emit8(OP_POP);
            }
            expect(TK_RPAREN, "expected ')'");
            emit8(OP_JMP); emit16(condPc);

            patch16(bodyJump, codeLen_);

            LoopCtx& lc = loops_[loopDepth_++];
            memset(&lc, 0, sizeof(lc));
            lc.contTarget = stepPc;
            lc.contKnown = true;

            parseStmt();
            emit8(OP_JMP); emit16(stepPc);

            uint16_t endPc = codeLen_;
            if (hasCond) patch16(exitPatch, endPc);
            for (int i = 0; i < lc.breakCount; i++) patch16(lc.breakPatches[i], endPc);
            loopDepth_--;
            return;
        }
        if (tok_ == TK_BREAK) {
            nextTok();
            expect(TK_SEMI, "expected ';'");
            if (loopDepth_ == 0) { error("break outside loop"); return; }
            LoopCtx& lc = loops_[loopDepth_ - 1];
            if (lc.breakCount < 12) {
                emit8(OP_JMP);
                lc.breakPatches[lc.breakCount++] = codeLen_;
                emit16(0);
            }
            return;
        }
        if (tok_ == TK_CONTINUE) {
            nextTok();
            expect(TK_SEMI, "expected ';'");
            if (loopDepth_ == 0) { error("continue outside loop"); return; }
            LoopCtx& lc = loops_[loopDepth_ - 1];
            emit8(OP_JMP);
            emit16(lc.contTarget);
            return;
        }
        if (tok_ == TK_RETURN) {
            nextTok();
            if (tok_ != TK_SEMI) {
                parseExpr();
            } else {
                emit8(OP_PUSH8); emit8(0);
            }
            expect(TK_SEMI, "expected ';'");
            emit8(OP_RET);
            return;
        }
        if (tok_ == TK_SEMI) {
            nextTok();
            return;
        }
        parseExpr();
        emit8(OP_POP);
        expect(TK_SEMI, "expected ';'");
    }

    void parseExpr() { parseLogOr(); }

    void parseLogOr() {
        parseLogAnd();
        while (tok_ == TK_OR && !err_) {
            nextTok();
            emit8(OP_DUP);
            emit8(OP_JNZ);
            uint16_t skip = codeLen_; emit16(0);
            emit8(OP_POP);
            parseLogAnd();
            patch16(skip, codeLen_);
        }
    }

    void parseLogAnd() {
        parseBitOr();
        while (tok_ == TK_AND && !err_) {
            nextTok();
            emit8(OP_DUP);
            emit8(OP_JZ);
            uint16_t skip = codeLen_; emit16(0);
            emit8(OP_POP);
            parseBitOr();
            patch16(skip, codeLen_);
        }
    }

    void parseBitOr() {
        parseBitXor();
        while (tok_ == TK_PIPE && !err_) { nextTok(); parseBitXor(); emit8(OP_BOR); }
    }

    void parseBitXor() {
        parseBitAnd();
        while (tok_ == TK_CARET && !err_) { nextTok(); parseBitAnd(); emit8(OP_BXOR); }
    }

    void parseBitAnd() {
        parseEq();
        while (tok_ == TK_AMP && !err_) { nextTok(); parseEq(); emit8(OP_BAND); }
    }

    void parseEq() {
        parseRel();
        while ((tok_ == TK_EQ || tok_ == TK_NE) && !err_) {
            TokType op = tok_; nextTok(); parseRel();
            emit8(op == TK_EQ ? OP_EQ : OP_NE);
        }
    }

    void parseRel() {
        parseShift();
        while ((tok_ == TK_LT || tok_ == TK_LE || tok_ == TK_GT || tok_ == TK_GE) && !err_) {
            TokType op = tok_; nextTok(); parseShift();
            if (op == TK_LT) emit8(OP_LT);
            else if (op == TK_LE) emit8(OP_LE);
            else if (op == TK_GT) emit8(OP_GT);
            else emit8(OP_GE);
        }
    }

    void parseShift() {
        parseAdd();
        while ((tok_ == TK_SHL || tok_ == TK_SHR) && !err_) {
            TokType op = tok_; nextTok(); parseAdd();
            emit8(op == TK_SHL ? OP_SHL : OP_SHR);
        }
    }

    void parseAdd() {
        parseMul();
        while ((tok_ == TK_PLUS || tok_ == TK_MINUS) && !err_) {
            TokType op = tok_; nextTok(); parseMul();
            emit8(op == TK_PLUS ? OP_ADD : OP_SUB);
        }
    }

    void parseMul() {
        parseUnary();
        while ((tok_ == TK_STAR || tok_ == TK_SLASH || tok_ == TK_PERCENT) && !err_) {
            TokType op = tok_; nextTok(); parseUnary();
            if (op == TK_STAR) emit8(OP_MUL);
            else if (op == TK_SLASH) emit8(OP_DIV);
            else emit8(OP_MOD);
        }
    }

    void parseUnary() {
        if (tok_ == TK_MINUS) { nextTok(); parseUnary(); emit8(OP_NEG); return; }
        if (tok_ == TK_BANG)  { nextTok(); parseUnary(); emit8(OP_NOT); return; }
        if (tok_ == TK_TILDE) { nextTok(); parseUnary(); emit8(OP_BNOT); return; }
        parsePrimary();
    }

    void emitCompoundOp(TokType assignTok) {
        if (assignTok == TK_PLUSEQ) emit8(OP_ADD);
        else if (assignTok == TK_MINUSEQ) emit8(OP_SUB);
        else if (assignTok == TK_STAREQ) emit8(OP_MUL);
        else if (assignTok == TK_SLASHEQ) emit8(OP_DIV);
    }

    void parsePrimary() {
        if (tok_ == TK_NUM) {
            int32_t v = tokNum_;
            nextTok();
            if (v >= -128 && v <= 127) {
                emit8(OP_PUSH8); emit8((uint8_t)(int8_t)v);
            } else {
                emit8(OP_PUSH32); emit32(v);
            }
            return;
        }
        if (tok_ == TK_LPAREN) {
            nextTok();
            parseExpr();
            expect(TK_RPAREN, "expected ')'");
            return;
        }
        if (tok_ == TK_IDENT) {
            char name[20];
            strncpy(name, tokStr_, sizeof(name) - 1);
            name[sizeof(name) - 1] = '\0';
            nextTok();

            // Function call?
            if (tok_ == TK_LPAREN) {
                nextTok();
                // Special built-in: prints("literal")
                if (strcmp(name, "prints") == 0) {
                    if (tok_ != TK_STR) { error("prints() expects string literal"); return; }
                    uint16_t off = addString(tokStr_);
                    nextTok();
                    expect(TK_RPAREN, "expected ')'");
                    emit8(OP_PRINT_STR); emit16(off);
                    emit8(OP_PUSH8); emit8(0);
                    return;
                }

                // Check built-ins
                for (size_t i = 0; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); i++) {
                    if (strcmp(name, kBuiltins[i].name) == 0) {
                        uint8_t count = 0;
                        while (tok_ != TK_RPAREN && tok_ != TK_EOF && !err_) {
                            parseExpr();
                            count++;
                            if (tok_ == TK_COMMA) nextTok();
                        }
                        expect(TK_RPAREN, "expected ')'");
                        if (count != kBuiltins[i].nargs) { error("wrong builtin arg count"); return; }
                        emit8(OP_SYS); emit8(kBuiltins[i].id);
                        return;
                    }
                }

                // User-defined function
                int fidx = findFunc(name);
                if (fidx < 0) { error("undefined function"); return; }
                uint8_t count = 0;
                while (tok_ != TK_RPAREN && tok_ != TK_EOF && !err_) {
                    parseExpr();
                    count++;
                    if (tok_ == TK_COMMA) nextTok();
                }
                expect(TK_RPAREN, "expected ')'");
                if (count != funcs_[fidx].nargs) { error("wrong function arg count"); return; }
                emit8(OP_CALL);
                emit16(funcs_[fidx].pc);
                emit8(funcs_[fidx].nargs);
                emit8(funcs_[fidx].nlocals);
                return;
            }

            // Array indexing: arr[idx] or arr[idx] = val
            if (tok_ == TK_LBRACK) {
                int gidx = findGlobal(name);
                if (gidx < 0 || globals_[gidx].size == 0) { error("undefined array"); return; }
                nextTok();
                parseExpr(); // pushes idx
                expect(TK_RBRACK, "expected ']'");

                if (tok_ == TK_ASSIGN) {
                    nextTok();
                    parseExpr(); // pushes val
                    emit8(OP_STORE_GA); emit16(globals_[gidx].addr);
                } else if (tok_ == TK_PLUSEQ || tok_ == TK_MINUSEQ || tok_ == TK_STAREQ || tok_ == TK_SLASHEQ) {
                    TokType at = tok_; nextTok();
                    emit8(OP_DUP); // dup idx
                    emit8(OP_LOAD_GA); emit16(globals_[gidx].addr);
                    parseExpr();
                    emitCompoundOp(at);
                    emit8(OP_STORE_GA); emit16(globals_[gidx].addr);
                } else {
                    emit8(OP_LOAD_GA); emit16(globals_[gidx].addr);
                }
                return;
            }

            // Local or global scalar variable
            int lidx = findLocal(name);
            int gidx = (lidx < 0) ? findGlobal(name) : -1;
            if (lidx < 0 && gidx < 0) { error("undefined variable"); return; }

            if (tok_ == TK_ASSIGN) {
                nextTok();
                parseExpr();
                if (lidx >= 0) { emit8(OP_STORE_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_STORE_G); emit16(globals_[gidx].addr); }
            } else if (tok_ == TK_PLUSEQ || tok_ == TK_MINUSEQ || tok_ == TK_STAREQ || tok_ == TK_SLASHEQ) {
                TokType at = tok_; nextTok();
                if (lidx >= 0) { emit8(OP_LOAD_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_LOAD_G); emit16(globals_[gidx].addr); }
                parseExpr();
                emitCompoundOp(at);
                if (lidx >= 0) { emit8(OP_STORE_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_STORE_G); emit16(globals_[gidx].addr); }
            } else {
                if (lidx >= 0) { emit8(OP_LOAD_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_LOAD_G); emit16(globals_[gidx].addr); }
            }
            return;
        }
        error("unexpected token in expression");
    }

    const char* src_;
    const char* p_;
    SessionIO* io_;
    int line_ = 1;
    bool err_ = false;

    TokType tok_ = TK_EOF;
    int32_t tokNum_ = 0;
    char tokStr_[128] = {0};

    uint8_t  code_[MAX_CODE_BYTES];
    uint16_t codeLen_ = 0;
    uint8_t  strs_[MAX_STR_BYTES];
    uint16_t strLen_ = 0;
    uint16_t entryPc_ = 0;

    Sym      globals_[MAX_SYMS];
    int      numGlobalSyms_ = 0;
    uint16_t nextGlobal_ = 0;

    FuncSym  funcs_[MAX_FUNCS];
    int      numFuncs_ = 0;

    char     locals_[MAX_LOCALS][20];
    int      numLocals_ = 0;

    LoopCtx  loops_[6];
    int      loopDepth_ = 0;
};

// ==================== Compact Stack VM ====================

struct CallFrame {
    uint16_t retPc;
    int32_t  locals[MAX_LOCALS];
};

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int32_t rd32(const uint8_t* p) {
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

} // namespace

bool eccIsBinary(const char* absPath) {
    uint8_t hdr[4];
    int n = vfs.readFile(absPath, hdr, 4);
    if (n < 4) return false;
    return memcmp(hdr, "EPX1", 4) == 0;
}

int eccCompileFile(Shell& sh, const char* srcAbsPath, const char* outAbsPath) {
    bool ok = false;
    String src = vfs.readFileString(srcAbsPath, &ok);
    if (!ok) {
        sh.io()->printf("ecc: cannot read '%s'\r\n", srcAbsPath);
        return 1;
    }

    EccCompiler* comp = new EccCompiler(src.c_str(), sh.io());
    if (!comp) {
        sh.io()->writeLine("ecc: out of memory");
        return 1;
    }

    bool compiled = comp->compile();
    if (!compiled) {
        delete comp;
        return 1;
    }

    EpxHeader hdr{};
    hdr.magic      = EPX_MAGIC;
    hdr.codeLen    = comp->codeLen();
    hdr.strLen     = comp->strLen();
    hdr.entryPc    = comp->entryPc();
    hdr.numGlobals = comp->numGlobals();

    File f = LittleFS.open(outAbsPath, "w");
    if (!f) {
        sh.io()->printf("ecc: cannot write '%s'\r\n", outAbsPath);
        delete comp;
        return 1;
    }
    f.write((const uint8_t*)&hdr, sizeof(hdr));
    if (hdr.codeLen > 0) f.write(comp->code(), hdr.codeLen);
    if (hdr.strLen > 0)  f.write(comp->strs(), hdr.strLen);
    f.close();

    size_t totalBytes = sizeof(hdr) + hdr.codeLen + hdr.strLen;
    sh.io()->printf("ecc: compiled %s -> %s (%u B: %uB code, %uB str, %u globals)\r\n",
                    srcAbsPath, outAbsPath, (unsigned)totalBytes,
                    (unsigned)hdr.codeLen, (unsigned)hdr.strLen, (unsigned)hdr.numGlobals);
    delete comp;
    return 0;
}

int eccRunFile(Shell& sh, const char* epxAbsPath) {
    File f = LittleFS.open(epxAbsPath, "r");
    if (!f) {
        sh.io()->printf("vm: cannot open '%s'\r\n", epxAbsPath);
        return 1;
    }
    EpxHeader hdr{};
    if (f.read((uint8_t*)&hdr, sizeof(hdr)) != sizeof(hdr) || hdr.magic != EPX_MAGIC) {
        f.close();
        sh.io()->printf("vm: '%s' is not a valid EPX1 binary\r\n", epxAbsPath);
        return 1;
    }
    if (hdr.codeLen > MAX_CODE_BYTES || hdr.strLen > MAX_STR_BYTES || hdr.numGlobals > MAX_GLOBALS) {
        f.close();
        sh.io()->writeLine("vm: binary exceeds limits");
        return 1;
    }

    uint8_t* code = (uint8_t*)malloc(hdr.codeLen + 1);
    uint8_t* strs = (uint8_t*)malloc(hdr.strLen + 1);
    int32_t* globals = (int32_t*)calloc(hdr.numGlobals > 0 ? hdr.numGlobals : 1, sizeof(int32_t));
    CallFrame* frames = (CallFrame*)calloc(VM_MAX_FRAMES, sizeof(CallFrame));
    if (!code || !strs || !globals || !frames) {
        if (code) free(code);
        if (strs) free(strs);
        if (globals) free(globals);
        if (frames) free(frames);
        f.close();
        sh.io()->writeLine("vm: out of memory");
        return 1;
    }
    if (hdr.codeLen > 0) f.read(code, hdr.codeLen);
    if (hdr.strLen > 0)  f.read(strs, hdr.strLen);
    strs[hdr.strLen] = '\0';
    f.close();

    int32_t st[VM_STACK_SIZE];
    int sp = 0;
    int fp = 0;
    uint16_t pc = hdr.entryPc;
    uint32_t stepCount = 0;
    bool aborted = false;
    int exitCode = 0;
    int pendingKey = -1;

    auto push = [&](int32_t v) { if (sp < VM_STACK_SIZE) st[sp++] = v; };
    auto pop  = [&]() -> int32_t { return sp > 0 ? st[--sp] : 0; };

    while (pc < hdr.codeLen && !aborted) {
        if ((++stepCount & 0x1FF) == 0) {
            if (!sh.rawIo()->isConnected()) { aborted = true; break; }
            if (sh.rawIo()->isInteractive()) {
                int ch = sh.rawIo()->readByte(0);
                if (ch == 0x03 || ch == -2) { aborted = true; break; }
                if (ch >= 0 && pendingKey < 0) pendingKey = ch;
            }
            vTaskDelay(0); // yield to Wi-Fi/FreeRTOS
        }

        uint8_t op = code[pc++];
        switch (op) {
            case OP_HALT:
                exitCode = (sp > 0) ? (int)st[sp - 1] : 0;
                pc = hdr.codeLen;
                break;
            case OP_PUSH8:
                push((int8_t)code[pc++]);
                break;
            case OP_PUSH32:
                push(rd32(code + pc)); pc += 4;
                break;
            case OP_POP:
                pop();
                break;
            case OP_DUP:
                if (sp > 0) push(st[sp - 1]);
                break;
            case OP_LOAD_G: {
                uint16_t idx = rd16(code + pc); pc += 2;
                push(idx < hdr.numGlobals ? globals[idx] : 0);
                break;
            }
            case OP_STORE_G: {
                uint16_t idx = rd16(code + pc); pc += 2;
                int32_t v = (sp > 0) ? st[sp - 1] : 0;
                if (idx < hdr.numGlobals) globals[idx] = v;
                break;
            }
            case OP_LOAD_GA: {
                uint16_t base = rd16(code + pc); pc += 2;
                int32_t off = pop();
                int32_t idx = (int32_t)base + off;
                push((idx >= 0 && idx < hdr.numGlobals) ? globals[idx] : 0);
                break;
            }
            case OP_STORE_GA: {
                uint16_t base = rd16(code + pc); pc += 2;
                int32_t val = pop();
                int32_t off = pop();
                int32_t idx = (int32_t)base + off;
                if (idx >= 0 && idx < hdr.numGlobals) globals[idx] = val;
                push(val);
                break;
            }
            case OP_LOAD_L: {
                uint8_t idx = code[pc++];
                push((fp > 0 && idx < MAX_LOCALS) ? frames[fp - 1].locals[idx] : 0);
                break;
            }
            case OP_STORE_L: {
                uint8_t idx = code[pc++];
                int32_t v = (sp > 0) ? st[sp - 1] : 0;
                if (fp > 0 && idx < MAX_LOCALS) frames[fp - 1].locals[idx] = v;
                break;
            }
            case OP_ADD:  { int32_t b = pop(), a = pop(); push(a + b); break; }
            case OP_SUB:  { int32_t b = pop(), a = pop(); push(a - b); break; }
            case OP_MUL:  { int32_t b = pop(), a = pop(); push(a * b); break; }
            case OP_DIV:  { int32_t b = pop(), a = pop(); push(b != 0 ? a / b : 0); break; }
            case OP_MOD:  { int32_t b = pop(), a = pop(); push(b != 0 ? a % b : 0); break; }
            case OP_BAND: { int32_t b = pop(), a = pop(); push(a & b); break; }
            case OP_BOR:  { int32_t b = pop(), a = pop(); push(a | b); break; }
            case OP_BXOR: { int32_t b = pop(), a = pop(); push(a ^ b); break; }
            case OP_SHL:  { int32_t b = pop(), a = pop(); push(a << (b & 31)); break; }
            case OP_SHR:  { int32_t b = pop(), a = pop(); push(a >> (b & 31)); break; }
            case OP_NEG:  { push(-pop()); break; }
            case OP_NOT:  { push(!pop()); break; }
            case OP_BNOT: { push(~pop()); break; }
            case OP_EQ:   { int32_t b = pop(), a = pop(); push(a == b); break; }
            case OP_NE:   { int32_t b = pop(), a = pop(); push(a != b); break; }
            case OP_LT:   { int32_t b = pop(), a = pop(); push(a < b); break; }
            case OP_LE:   { int32_t b = pop(), a = pop(); push(a <= b); break; }
            case OP_GT:   { int32_t b = pop(), a = pop(); push(a > b); break; }
            case OP_GE:   { int32_t b = pop(), a = pop(); push(a >= b); break; }
            case OP_JMP:
                pc = rd16(code + pc);
                break;
            case OP_JZ: {
                uint16_t t = rd16(code + pc); pc += 2;
                if (pop() == 0) pc = t;
                break;
            }
            case OP_JNZ: {
                uint16_t t = rd16(code + pc); pc += 2;
                if (pop() != 0) pc = t;
                break;
            }
            case OP_CALL: {
                uint16_t target = rd16(code + pc); pc += 2;
                uint8_t nargs   = code[pc++];
                uint8_t nlocals = code[pc++];
                (void)nlocals;
                if (fp >= VM_MAX_FRAMES) { sh.io()->writeLine("vm: call stack overflow"); aborted = true; break; }
                CallFrame& fr = frames[fp++];
                memset(&fr, 0, sizeof(fr));
                fr.retPc = pc;
                for (int i = (int)nargs - 1; i >= 0; i--) {
                    int32_t arg = pop();
                    if (i < MAX_LOCALS) fr.locals[i] = arg;
                }
                pc = target;
                break;
            }
            case OP_RET: {
                int32_t rv = pop();
                if (fp <= 0) { exitCode = (int)rv; pc = hdr.codeLen; break; }
                pc = frames[--fp].retPc;
                push(rv);
                break;
            }
            case OP_PRINT_STR: {
                uint16_t off = rd16(code + pc); pc += 2;
                if (off < hdr.strLen) sh.io()->writeStr((const char*)(strs + off));
                break;
            }
            case OP_SYS: {
                uint8_t id = code[pc++];
                switch (id) {
                    case SYS_PRINT:
                        sh.io()->printf("%ld", (long)pop());
                        push(0);
                        break;
                    case SYS_PRINTLN:
                        sh.io()->writeStr(sh.io()->isInteractive() ? "\r\n" : "\n");
                        push(0);
                        break;
                    case SYS_PUTC: {
                        uint8_t ch = (uint8_t)(pop() & 0xFF);
                        sh.io()->writeBytes(&ch, 1);
                        push(0);
                        break;
                    }
                    case SYS_GETC: {
                        int ch = -1;
                        if (pendingKey >= 0) {
                            ch = pendingKey;
                            pendingKey = -1;
                        } else if (sh.rawIo()->isInteractive()) {
                            ch = sh.rawIo()->readByte(0);
                        }
                        if (ch == 0x03) aborted = true;
                        push(ch);
                        break;
                    }
                    case SYS_CLS:
                        sh.io()->writeStr("\x1b[2J\x1b[H");
                        push(0);
                        break;
                    case SYS_XY: {
                        int32_t row = pop(), col = pop();
                        sh.io()->printf("\x1b[%ld;%ldH", (long)row, (long)col);
                        push(0);
                        break;
                    }
                    case SYS_COLOR: {
                        int32_t fg = pop();
                        if (fg == 0) sh.io()->writeStr("\x1b[0m");
                        else sh.io()->printf("\x1b[1;3%ldm", (long)(fg % 8));
                        push(0);
                        break;
                    }
                    case SYS_SLEEP: {
                        int32_t ms = pop();
                        int32_t done = 0;
                        while (done < ms && !aborted) {
                            int32_t step = (ms - done > 25) ? 25 : (ms - done);
                            if (sh.rawIo()->isInteractive()) {
                                int ch = sh.rawIo()->readByte((uint32_t)step);
                                if (ch == 0x03 || ch == -2) { aborted = true; break; }
                                if (ch >= 0 && pendingKey < 0) pendingKey = ch;
                            } else {
                                vTaskDelay(pdMS_TO_TICKS(step));
                            }
                            done += step;
                        }
                        push(0);
                        break;
                    }
                    case SYS_MILLIS:
                        push((int32_t)(esp_timer_get_time() / 1000ULL));
                        break;
                    case SYS_RAND:
                        push((int32_t)(esp_random() & 0x7FFFFFFF));
                        break;
                    case SYS_ABS: {
                        int32_t v = pop();
                        push(v < 0 ? -v : v);
                        break;
                    }
                    case SYS_SIN256:
                        push(fastSin256(pop()));
                        break;
                    case SYS_COS256:
                        push(fastCos256(pop()));
                        break;
                    case SYS_LED: {
                        int32_t v = pop();
                        pinMode(ESPIX_LED_PIN, OUTPUT);
                        digitalWrite(ESPIX_LED_PIN, v ? HIGH : LOW);
                        push(0);
                        break;
                    }
                    case SYS_GPIO_MODE: {
                        int32_t m = pop(), pin = pop();
                        if (pin >= 0 && pin <= 39 && !(pin >= 6 && pin <= 11)) {
                            if (m == 1 && pin <= 33) pinMode(pin, OUTPUT);
                            else if (m == 2) pinMode(pin, INPUT_PULLUP);
                            else pinMode(pin, INPUT);
                        }
                        push(0);
                        break;
                    }
                    case SYS_GPIO_WRITE: {
                        int32_t v = pop(), pin = pop();
                        if (pin >= 0 && pin <= 33 && !(pin >= 6 && pin <= 11)) {
                            pinMode(pin, OUTPUT);
                            digitalWrite(pin, v ? HIGH : LOW);
                        }
                        push(0);
                        break;
                    }
                    case SYS_GPIO_READ: {
                        int32_t pin = pop();
                        push((pin >= 0 && pin <= 39 && !(pin >= 6 && pin <= 11)) ? digitalRead(pin) : 0);
                        break;
                    }
                    case SYS_ADC_READ: {
                        int32_t pin = pop();
                        push((pin >= 0 && pin <= 39 && !(pin >= 6 && pin <= 11)) ? analogRead(pin) : 0);
                        break;
                    }
                    case SYS_HEAP_FREE:
                        push((int32_t)ESP.getFreeHeap());
                        break;
                    default:
                        push(0);
                        break;
                }
                break;
            }
            default:
                sh.io()->printf("vm: illegal opcode 0x%02x at pc=%u\r\n", op, (unsigned)(pc - 1));
                aborted = true;
                exitCode = 1;
                break;
        }
    }

    if (aborted) {
        sh.io()->writeStr("\x1b[0m\x1b[?25h\r\n");
        exitCode = 130;
    }

    free(frames);
    free(globals);
    free(strs);
    free(code);
    return exitCode;
}
