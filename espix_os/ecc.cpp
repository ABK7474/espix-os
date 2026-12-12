#include "ecc.h"
#include "vfs.h"
#include "hw.h"

#include <LittleFS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

namespace {

// ==================== EPX1 Bytecode ISA v2 ====================
static constexpr uint32_t EPX_MAGIC       = 0x31585045; // "EPX1"
static constexpr size_t   MAX_CODE_BYTES  = 4096;
static constexpr size_t   MAX_STR_BYTES   = 1024;
static constexpr int      MAX_GLOBALS     = 512;
static constexpr int      MAX_FUNCS       = 32;
static constexpr int      MAX_LOCALS      = 24;
static constexpr int      MAX_SYMS        = 48;
static constexpr int      MAX_MACROS      = 24;
static constexpr int      VM_STACK_SIZE   = 128;
static constexpr int      VM_MAX_FRAMES   = 16;
static constexpr uint16_t VM_ARENA_SIZE   = 4096; // 4 KB sandboxed linear RAM for malloc/strings/pointers
static constexpr uint16_t VM_STR_BASE     = 16;   // [0..15] NULL guard zone
static constexpr int      VM_MAX_FILES    = 4;

enum Op : uint8_t {
    OP_HALT = 0,
    OP_PUSH32,      // int32_le
    OP_PUSH8,       // int8
    OP_PUSH_STR,    // uint16_le str offset -> pushes VM_STR_BASE + offset (valid char* in arena!)
    OP_POP,
    OP_DUP,
    OP_LOAD_G,      // uint16_le global idx
    OP_STORE_G,     // uint16_le global idx (leaves value on stack)
    OP_LOAD_GA,     // uint16_le base global idx; pops index
    OP_STORE_GA,    // uint16_le base global idx; stack: [idx, val]
    OP_LOAD_L,      // uint8 local idx
    OP_STORE_L,     // uint8 local idx (leaves value on stack)
    OP_PEEK8,       // pops arena addr -> pushes uint8
    OP_POKE8,       // stack: [addr, val] -> writes uint8, leaves val
    OP_PEEK32,      // pops arena addr -> pushes int32
    OP_POKE32,      // stack: [addr, val] -> writes int32, leaves val
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR,
    OP_NEG, OP_NOT, OP_BNOT,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_JMP,         // uint16_le target pc
    OP_JZ,          // uint16_le target pc
    OP_JNZ,         // uint16_le target pc
    OP_CALL,        // uint16_le target pc, uint8 nargs, uint8 nlocals
    OP_RET,
    OP_SYS,         // uint8 syscall id
    OP_PRINT_STR,   // uint16_le str offset
    OP_PRINTF       // uint8 total args (fmt + format values)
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
    SYS_HEAP_FREE,
    // v0.3.0 <stdio.h>
    SYS_PUTS,
    SYS_FOPEN,
    SYS_FCLOSE,
    SYS_FREAD,
    SYS_FWRITE,
    SYS_FPUTS,
    SYS_FGETS,
    // v0.3.0 <stdlib.h> & <string.h>
    SYS_MALLOC,
    SYS_CALLOC,
    SYS_FREE,
    SYS_ATOI,
    SYS_SRAND,
    SYS_EXIT,
    SYS_STRLEN,
    SYS_MEMSET,
    SYS_MEMCPY,
    SYS_STRCMP,
    // v0.3.0 Hardware
    SYS_PWM,
    SYS_PWM_STOP,
    SYS_TONE,
    SYS_ADC_MV,
    SYS_I2C_INIT,
    SYS_I2C_READ,
    SYS_I2C_WRITE,
    SYS_IRQ_ATTACH,
    SYS_IRQ_DETACH,
    SYS_IRQ_COUNT,
    SYS_IRQ_WAIT,
    SYS_PULSE_IN,
    // v0.3.1 Network
    SYS_HTTP_GET,
    SYS_UDP_SEND,
    // v0.4.4 DAC, Touch, Servo
    SYS_DAC,
    SYS_DAC_STOP,
    SYS_TOUCH_READ,
    SYS_SERVO
};

struct EpxHeader {
    uint32_t magic;
    uint16_t codeLen;
    uint16_t strLen;
    uint16_t entryPc;
    uint16_t numGlobals;
};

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

static int32_t fastCos256(int32_t deg) { return fastSin256(deg + 90); }

// ==================== Sandboxed 4 KB Arena Allocator ====================
// Block header (4 bytes): [uint16_t payloadSize] [uint16_t used (0/1)]
struct VmArena {
    uint8_t* mem = nullptr;
    uint16_t heapStart = 16;
    bool segfault = false;

    bool init(const uint8_t* strs, uint16_t strLen) {
        mem = (uint8_t*)calloc(1, VM_ARENA_SIZE);
        if (!mem) return false;
        if (strLen > 0 && VM_STR_BASE + strLen < VM_ARENA_SIZE - 16) {
            memcpy(mem + VM_STR_BASE, strs, strLen);
        }
        heapStart = (uint16_t)((VM_STR_BASE + strLen + 4 + 3) & ~3);
        if (heapStart + 16 < VM_ARENA_SIZE) {
            uint16_t avail = VM_ARENA_SIZE - heapStart - 4;
            wr16(heapStart, avail);
            wr16(heapStart + 2, 0);
        }
        return true;
    }

    ~VmArena() { if (mem) free(mem); }

    uint16_t rd16(uint16_t off) const { return (uint16_t)mem[off] | ((uint16_t)mem[off + 1] << 8); }
    void     wr16(uint16_t off, uint16_t v) { mem[off] = v & 0xFF; mem[off + 1] = (v >> 8) & 0xFF; }

    uint8_t peek8(int32_t addr) {
        if (addr < VM_STR_BASE || addr >= VM_ARENA_SIZE) { segfault = true; return 0; }
        return mem[addr];
    }
    void poke8(int32_t addr, uint8_t v) {
        if (addr < heapStart || addr >= VM_ARENA_SIZE) { segfault = true; return; }
        mem[addr] = v;
    }
    int32_t peek32(int32_t addr) {
        if (addr < VM_STR_BASE || addr + 4 > VM_ARENA_SIZE) { segfault = true; return 0; }
        return (int32_t)((uint32_t)mem[addr] | ((uint32_t)mem[addr + 1] << 8) |
                         ((uint32_t)mem[addr + 2] << 16) | ((uint32_t)mem[addr + 3] << 24));
    }
    void poke32(int32_t addr, int32_t v) {
        if (addr < heapStart || addr + 4 > VM_ARENA_SIZE) { segfault = true; return; }
        mem[addr]     = v & 0xFF;
        mem[addr + 1] = (v >> 8) & 0xFF;
        mem[addr + 2] = (v >> 16) & 0xFF;
        mem[addr + 3] = (v >> 24) & 0xFF;
    }

    const char* cstr(int32_t addr) const {
        if (addr < VM_STR_BASE || addr >= VM_ARENA_SIZE) return "";
        mem[VM_ARENA_SIZE - 1] = '\0';
        return (const char*)(mem + addr);
    }

    int32_t alloc(int32_t reqBytes, bool zeroFill) {
        if (reqBytes <= 0 || reqBytes > VM_ARENA_SIZE) return 0;
        uint16_t need = (uint16_t)((reqBytes + 3) & ~3);
        uint16_t cur = heapStart;
        while (cur + 4 <= VM_ARENA_SIZE) {
            uint16_t bsz  = rd16(cur);
            uint16_t used = rd16(cur + 2);
            if (bsz == 0 && used == 0) break;
            if (!used && bsz >= need) {
                if (bsz >= need + 8) {
                    uint16_t nextOff = cur + 4 + need;
                    wr16(nextOff, bsz - need - 4);
                    wr16(nextOff + 2, 0);
                    wr16(cur, need);
                }
                wr16(cur + 2, 1);
                if (zeroFill) memset(mem + cur + 4, 0, need);
                return (int32_t)(cur + 4);
            }
            cur = (uint16_t)(cur + 4 + bsz);
        }
        return 0; // NULL
    }

    void dealloc(int32_t ptr) {
        if (ptr < heapStart + 4 || ptr >= VM_ARENA_SIZE) return;
        uint16_t target = (uint16_t)(ptr - 4);
        // Validate block boundary & coalesce free blocks
        uint16_t cur = heapStart;
        while (cur + 4 <= VM_ARENA_SIZE) {
            uint16_t bsz = rd16(cur);
            if (cur == target) {
                wr16(cur + 2, 0);
                break;
            }
            if (bsz == 0) break;
            cur = (uint16_t)(cur + 4 + bsz);
        }
        // Coalesce pass
        cur = heapStart;
        while (cur + 4 <= VM_ARENA_SIZE) {
            uint16_t bsz  = rd16(cur);
            uint16_t used = rd16(cur + 2);
            if (bsz == 0) break;
            uint16_t nxt = (uint16_t)(cur + 4 + bsz);
            if (!used && nxt + 4 <= VM_ARENA_SIZE && rd16(nxt + 2) == 0 && rd16(nxt) > 0) {
                wr16(cur, (uint16_t)(bsz + 4 + rd16(nxt)));
                continue;
            }
            cur = nxt;
        }
    }
};

// ==================== Single-Pass Compiler v2 ====================

enum TokType : uint8_t {
    TK_EOF = 0, TK_NUM, TK_STR, TK_IDENT,
    TK_INT, TK_CHAR, TK_VOID, TK_STRUCT, TK_SIZEOF, TK_IF, TK_ELSE, TK_WHILE, TK_FOR, TK_RETURN, TK_BREAK, TK_CONTINUE,
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE, TK_LBRACK, TK_RBRACK,
    TK_SEMI, TK_COMMA, TK_ARROW,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_AMP, TK_PIPE, TK_CARET, TK_TILDE, TK_BANG,
    TK_SHL, TK_SHR, TK_AND, TK_OR,
    TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE,
    TK_ASSIGN, TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ,
    TK_INC, TK_DEC
};

static constexpr int MAX_STRUCTS = 8;
static constexpr int MAX_FIELDS  = 8;

struct StructDef {
    char name[20];
    char fields[MAX_FIELDS][16];
    uint8_t numFields;
};

struct Sym {
    char name[20];
    uint16_t addr;
    uint16_t size;    // >0 = global array length
    uint8_t  ptrSz;   // 0=scalar, 1=char*, 4=int*
    int8_t   structId;// -1 or index into structs_[]
};

struct LocalSym {
    char name[20];
    uint8_t ptrSz;    // 0=scalar, 1=char*, 4=int*
    int8_t  structId; // -1 or index into structs_[]
};

struct FuncSym {
    char name[20];
    uint16_t pc;
    uint8_t nargs;
    uint8_t nlocals;
};

struct MacroDef {
    char name[20];
    int32_t val;
};

struct LoopCtx {
    uint16_t contTarget;
    uint16_t breakPatches[12];
    uint8_t  breakCount;
};

struct BuiltinDef {
    const char* name;
    SysId id;
    uint8_t nargs;
};

static const BuiltinDef kBuiltins[] = {
    // Core & Legacy
    {"print",      SYS_PRINT,      1},
    {"println",    SYS_PRINTLN,    0},
    {"putc",       SYS_PUTC,       1},
    {"putchar",    SYS_PUTC,       1},
    {"getc",       SYS_GETC,       0},
    {"getchar",    SYS_GETC,       0},
    {"cls",        SYS_CLS,        0},
    {"xy",         SYS_XY,         2},
    {"color",      SYS_COLOR,      1},
    {"sleep",      SYS_SLEEP,      1},
    {"millis",     SYS_MILLIS,     0},
    {"rand",       SYS_RAND,       0},
    {"srand",      SYS_SRAND,      1},
    {"abs",        SYS_ABS,        1},
    {"sin256",     SYS_SIN256,     1},
    {"cos256",     SYS_COS256,     1},
    {"led",        SYS_LED,        1},
    {"gpio_mode",  SYS_GPIO_MODE,  2},
    {"gpio_write", SYS_GPIO_WRITE, 2},
    {"gpio_read",  SYS_GPIO_READ,  1},
    {"adc_read",   SYS_ADC_READ,   1},
    {"heap_free",  SYS_HEAP_FREE,  0},
    // <stdio.h>
    {"puts",       SYS_PUTS,       1},
    {"fopen",      SYS_FOPEN,      2},
    {"fclose",     SYS_FCLOSE,     1},
    {"fread",      SYS_FREAD,      3},
    {"fwrite",     SYS_FWRITE,     3},
    {"fputs",      SYS_FPUTS,      2},
    {"fgets",      SYS_FGETS,      3},
    // <stdlib.h> & <string.h>
    {"malloc",     SYS_MALLOC,     1},
    {"calloc",     SYS_CALLOC,     2},
    {"free",       SYS_FREE,       1},
    {"atoi",       SYS_ATOI,       1},
    {"exit",       SYS_EXIT,       1},
    {"strlen",     SYS_STRLEN,     1},
    {"memset",     SYS_MEMSET,     3},
    {"memcpy",     SYS_MEMCPY,     3},
    {"strcmp",     SYS_STRCMP,     2},
    // Hardware v0.3.0
    {"pwm",        SYS_PWM,        3},
    {"pwm_stop",   SYS_PWM_STOP,   1},
    {"dac",        SYS_DAC,        2},
    {"dac_stop",   SYS_DAC_STOP,   1},
    {"touch_read", SYS_TOUCH_READ, 1},
    {"servo",      SYS_SERVO,      2},
    {"tone",       SYS_TONE,       3},
    {"adc_mv",     SYS_ADC_MV,     1},
    {"i2c_init",   SYS_I2C_INIT,   2},
    {"i2c_read",   SYS_I2C_READ,   2},
    {"i2c_write",  SYS_I2C_WRITE,  3},
    {"irq_attach", SYS_IRQ_ATTACH, 2},
    {"irq_detach", SYS_IRQ_DETACH, 1},
    {"irq_count",  SYS_IRQ_COUNT,  1},
    {"irq_wait",   SYS_IRQ_WAIT,   2},
    {"pulse_in",   SYS_PULSE_IN,   3},
    // Network v0.3.1
    {"http_get",   SYS_HTTP_GET,   3},
    {"udp_send",   SYS_UDP_SEND,   4},
};

class EccCompiler {
public:
    EccCompiler(const char* src, SessionIO* io) : src_(src), p_(src), io_(io) {
        // Pre-define NULL = 0
        addMacro("NULL", 0);
        addMacro("HIGH", 1);
        addMacro("LOW", 0);
        addMacro("INPUT", 0);
        addMacro("OUTPUT", 1);
        addMacro("INPUT_PULLUP", 2);
        addMacro("RISING", 1);
        addMacro("FALLING", 2);
        addMacro("CHANGE", 3);
    }

    bool compile() {
        nextTok();
        for (int i = 0; i < 6; i++) emit8(OP_HALT);

        while (tok_ != TK_EOF && !err_) {
            if (tok_ == TK_STRUCT) {
                // Either struct definition: struct Foo { int a; int b; };
                // OR global struct pointer: struct Foo *p;
                nextTok();
                if (tok_ != TK_IDENT) { error("expected struct name"); break; }
                char sname[20];
                strncpy(sname, tokStr_, sizeof(sname) - 1); sname[sizeof(sname) - 1] = '\0';
                nextTok();
                if (tok_ == TK_LBRACE) {
                    parseStructDef(sname);
                    continue;
                }
                int8_t sid = findStruct(sname);
                if (sid < 0) { error("unknown struct type"); break; }
                uint8_t ptrSz = 4;
                if (tok_ == TK_STAR) nextTok();
                if (tok_ != TK_IDENT) { error("expected identifier"); break; }
                char name[20];
                strncpy(name, tokStr_, sizeof(name) - 1); name[sizeof(name) - 1] = '\0';
                nextTok();
                parseGlobalVar(name, ptrSz, sid);
                continue;
            }
            uint8_t baseSz = 4;
            int8_t structId = -1;
            if (!parseTypePrefix(baseSz, structId)) {
                error("expected type (int/char/void/FILE/struct) at top level");
                break;
            }
            uint8_t ptrSz = 0;
            if (tok_ == TK_STAR) { ptrSz = baseSz; nextTok(); }
            if (tok_ != TK_IDENT) { error("expected identifier"); break; }
            char name[20];
            strncpy(name, tokStr_, sizeof(name) - 1);
            name[sizeof(name) - 1] = '\0';
            nextTok();

            if (tok_ == TK_LPAREN) {
                parseFunction(name);
            } else {
                parseGlobalVar(name, ptrSz, structId);
            }
        }
        if (err_) return false;

        int mainIdx = findFunc("main");
        if (mainIdx < 0) {
            error("missing 'int main()' function");
            return false;
        }
        code_[0] = OP_CALL;
        code_[1] = funcs_[mainIdx].pc & 0xFF;
        code_[2] = (funcs_[mainIdx].pc >> 8) & 0xFF;
        code_[3] = 0;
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

    void addMacro(const char* name, int32_t val) {
        for (int i = 0; i < numMacros_; i++) {
            if (strcmp(macros_[i].name, name) == 0) { macros_[i].val = val; return; }
        }
        if (numMacros_ < MAX_MACROS) {
            strncpy(macros_[numMacros_].name, name, 19);
            macros_[numMacros_].name[19] = '\0';
            macros_[numMacros_].val = val;
            numMacros_++;
        }
    }

    int findMacro(const char* name) const {
        for (int i = 0; i < numMacros_; i++) {
            if (strcmp(macros_[i].name, name) == 0) return i;
        }
        return -1;
    }

    void emit8(uint8_t b) {
        if (codeLen_ >= MAX_CODE_BYTES) { error("bytecode overflow (>4KB)"); return; }
        code_[codeLen_++] = b;
    }
    void emit16(uint16_t v) { emit8(v & 0xFF); emit8((v >> 8) & 0xFF); }
    void emit32(int32_t v) {
        emit8(v & 0xFF); emit8((v >> 8) & 0xFF);
        emit8((v >> 16) & 0xFF); emit8((v >> 24) & 0xFF);
    }
    void patch16(uint16_t at, uint16_t val) {
        if (at + 1 < codeLen_) { code_[at] = val & 0xFF; code_[at + 1] = (val >> 8) & 0xFF; }
    }

    uint16_t addString(const char* s) {
        size_t l = strlen(s) + 1;
        if (strLen_ + l > MAX_STR_BYTES) { error("string pool overflow"); return 0; }
        uint16_t off = strLen_;
        memcpy(strs_ + strLen_, s, l);
        strLen_ += (uint16_t)l;
        return off;
    }

    // ---- Lexer with #include & #define support ----
    void handlePreprocessor() {
        p_++; // skip '#'
        while (*p_ == ' ' || *p_ == '\t') p_++;
        if (strncmp(p_, "include", 7) == 0) {
            // Zero-cost directive: skip rest of line (<stdio.h>, <stdlib.h>, <string.h>, <espix.h>)
            while (*p_ && *p_ != '\n') p_++;
            return;
        }
        if (strncmp(p_, "define", 6) == 0) {
            p_ += 6;
            while (*p_ == ' ' || *p_ == '\t') p_++;
            char mname[20];
            size_t i = 0;
            while ((isalnum((unsigned char)*p_) || *p_ == '_') && i < 19) mname[i++] = *p_++;
            mname[i] = '\0';
            while (*p_ == ' ' || *p_ == '\t') p_++;
            if (mname[0] && (*p_ == '-' || isdigit((unsigned char)*p_))) {
                char* end = nullptr;
                int32_t v = (int32_t)strtol(p_, &end, 0);
                addMacro(mname, v);
                p_ = end;
            }
            while (*p_ && *p_ != '\n') p_++;
            return;
        }
        while (*p_ && *p_ != '\n') p_++;
    }

    void skipWs() {
        while (*p_) {
            if (*p_ == '\n') { line_++; p_++; }
            else if (isspace((unsigned char)*p_)) { p_++; }
            else if (*p_ == '#') { handlePreprocessor(); }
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
                    else if (*p_ == '0') tokStr_[i++] = '\0';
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
            if (strcmp(tokStr_, "int") == 0 || strcmp(tokStr_, "FILE") == 0) tok_ = TK_INT;
            else if (strcmp(tokStr_, "char") == 0) tok_ = TK_CHAR;
            else if (strcmp(tokStr_, "void") == 0) tok_ = TK_VOID;
            else if (strcmp(tokStr_, "struct") == 0) tok_ = TK_STRUCT;
            else if (strcmp(tokStr_, "sizeof") == 0) tok_ = TK_SIZEOF;
            else if (strcmp(tokStr_, "if") == 0) tok_ = TK_IF;
            else if (strcmp(tokStr_, "else") == 0) tok_ = TK_ELSE;
            else if (strcmp(tokStr_, "while") == 0) tok_ = TK_WHILE;
            else if (strcmp(tokStr_, "for") == 0) tok_ = TK_FOR;
            else if (strcmp(tokStr_, "return") == 0) tok_ = TK_RETURN;
            else if (strcmp(tokStr_, "break") == 0) tok_ = TK_BREAK;
            else if (strcmp(tokStr_, "continue") == 0) tok_ = TK_CONTINUE;
            else {
                int midx = findMacro(tokStr_);
                if (midx >= 0) {
                    tokNum_ = macros_[midx].val;
                    tok_ = TK_NUM;
                } else {
                    tok_ = TK_IDENT;
                }
            }
            return;
        }

        char n = p_[1];
        if (c == '-' && n == '>') { p_ += 2; tok_ = TK_ARROW; return; }
        if (c == '+' && n == '+') { p_ += 2; tok_ = TK_INC; return; }
        if (c == '-' && n == '-') { p_ += 2; tok_ = TK_DEC; return; }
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

    bool isTypeTok() const {
        return tok_ == TK_INT || tok_ == TK_CHAR || tok_ == TK_VOID || tok_ == TK_STRUCT;
    }

    int8_t findStruct(const char* name) const {
        for (int i = 0; i < numStructs_; i++)
            if (strcmp(structs_[i].name, name) == 0) return (int8_t)i;
        return -1;
    }

    int findFieldOffset(int8_t sid, const char* fname) const {
        if (sid < 0 || sid >= numStructs_) return -1;
        for (int i = 0; i < structs_[sid].numFields; i++) {
            if (strcmp(structs_[sid].fields[i], fname) == 0) return i * 4;
        }
        return -1;
    }

    void parseStructDef(const char* name) {
        if (numStructs_ >= MAX_STRUCTS) { error("too many structs (max 8)"); return; }
        StructDef& sd = structs_[numStructs_++];
        memset(&sd, 0, sizeof(sd));
        strncpy(sd.name, name, sizeof(sd.name) - 1);
        nextTok(); // consume '{'
        while (tok_ != TK_RBRACE && tok_ != TK_EOF && !err_) {
            uint8_t bsz = 4; int8_t dummy = -1;
            if (!parseTypePrefix(bsz, dummy)) { error("expected field type"); return; }
            if (tok_ == TK_STAR) nextTok();
            if (tok_ != TK_IDENT) { error("expected field name"); return; }
            if (sd.numFields < MAX_FIELDS) {
                strncpy(sd.fields[sd.numFields], tokStr_, 15);
                sd.fields[sd.numFields][15] = '\0';
                sd.numFields++;
            }
            nextTok();
            expect(TK_SEMI, "expected ';' after struct field");
        }
        expect(TK_RBRACE, "expected '}'");
        if (tok_ == TK_SEMI) nextTok();
    }

    bool parseTypePrefix(uint8_t& baseSz, int8_t& structId) {
        structId = -1;
        if (tok_ == TK_INT)  { baseSz = 4; nextTok(); return true; }
        if (tok_ == TK_CHAR) { baseSz = 1; nextTok(); return true; }
        if (tok_ == TK_VOID) { baseSz = 4; nextTok(); return true; }
        if (tok_ == TK_STRUCT) {
            nextTok();
            if (tok_ != TK_IDENT) { error("expected struct name"); return false; }
            structId = findStruct(tokStr_);
            if (structId < 0) { error("unknown struct type"); return false; }
            baseSz = 4;
            nextTok();
            return true;
        }
        return false;
    }

    int findGlobal(const char* name) {
        for (int i = 0; i < numGlobalSyms_; i++)
            if (strcmp(globals_[i].name, name) == 0) return i;
        return -1;
    }
    int findLocal(const char* name) {
        for (int i = 0; i < numLocals_; i++)
            if (strcmp(locals_[i].name, name) == 0) return i;
        return -1;
    }
    int findFunc(const char* name) {
        for (int i = 0; i < numFuncs_; i++)
            if (strcmp(funcs_[i].name, name) == 0) return i;
        return -1;
    }

    void parseGlobalVar(const char* name, uint8_t ptrSz, int8_t structId = -1) {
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
        globals_[numGlobalSyms_].ptrSz = ptrSz;
        globals_[numGlobalSyms_].structId = structId;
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
            uint8_t baseSz = 4;
            int8_t sid = -1;
            if (!parseTypePrefix(baseSz, sid)) { error("expected param type"); return; }
            if (baseSz == 4 && sid < 0 && tok_ == TK_RPAREN) break; // f(void)
            uint8_t ptrSz = 0;
            if (tok_ == TK_STAR) { ptrSz = baseSz; nextTok(); }
            if (tok_ != TK_IDENT) { error("expected param name"); return; }
            if (numLocals_ >= MAX_LOCALS) { error("too many locals"); return; }
            strncpy(locals_[numLocals_].name, tokStr_, 19);
            locals_[numLocals_].name[19] = '\0';
            locals_[numLocals_].ptrSz = ptrSz;
            locals_[numLocals_].structId = sid;
            numLocals_++;
            funcs_[fidx].nargs++;
            nextTok();
            if (tok_ == TK_COMMA) nextTok();
        }
        expect(TK_RPAREN, "expected ')'");
        expect(TK_LBRACE, "expected '{'");

        while (tok_ != TK_RBRACE && tok_ != TK_EOF && !err_) parseStmt();
        expect(TK_RBRACE, "expected '}'");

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
        if (isTypeTok()) {
            uint8_t baseSz = 4;
            int8_t sid = -1;
            parseTypePrefix(baseSz, sid);
            while (!err_) {
                uint8_t ptrSz = 0;
                if (tok_ == TK_STAR) { ptrSz = baseSz; nextTok(); }
                if (tok_ != TK_IDENT) { error("expected local var name"); return; }
                if (numLocals_ >= MAX_LOCALS) { error("too many local vars (max 24)"); return; }
                int idx = numLocals_++;
                strncpy(locals_[idx].name, tokStr_, 19);
                locals_[idx].name[19] = '\0';
                locals_[idx].ptrSz = ptrSz;
                locals_[idx].structId = sid;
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
            if (isTypeTok()) {
                parseStmt();
            } else if (tok_ != TK_SEMI) {
                parseExpr(); emit8(OP_POP);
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
            if (tok_ != TK_RPAREN) { parseExpr(); emit8(OP_POP); }
            expect(TK_RPAREN, "expected ')'");
            emit8(OP_JMP); emit16(condPc);

            patch16(bodyJump, codeLen_);

            LoopCtx& lc = loops_[loopDepth_++];
            memset(&lc, 0, sizeof(lc));
            lc.contTarget = stepPc;

            parseStmt();
            emit8(OP_JMP); emit16(stepPc);

            uint16_t endPc = codeLen_;
            if (hasCond) patch16(exitPatch, endPc);
            for (int i = 0; i < lc.breakCount; i++) patch16(lc.breakPatches[i], endPc);
            loopDepth_--;
            return;
        }
        if (tok_ == TK_BREAK) {
            nextTok(); expect(TK_SEMI, "expected ';'");
            if (loopDepth_ == 0) { error("break outside loop"); return; }
            LoopCtx& lc = loops_[loopDepth_ - 1];
            if (lc.breakCount < 12) {
                emit8(OP_JMP); lc.breakPatches[lc.breakCount++] = codeLen_; emit16(0);
            }
            return;
        }
        if (tok_ == TK_CONTINUE) {
            nextTok(); expect(TK_SEMI, "expected ';'");
            if (loopDepth_ == 0) { error("continue outside loop"); return; }
            emit8(OP_JMP); emit16(loops_[loopDepth_ - 1].contTarget);
            return;
        }
        if (tok_ == TK_RETURN) {
            nextTok();
            if (tok_ != TK_SEMI) parseExpr();
            else { emit8(OP_PUSH8); emit8(0); }
            expect(TK_SEMI, "expected ';'");
            emit8(OP_RET);
            return;
        }
        if (tok_ == TK_SEMI) { nextTok(); return; }
        parseExpr();
        emit8(OP_POP);
        expect(TK_SEMI, "expected ';'");
    }

    void parseExpr() { parseLogOr(); }
    void parseLogOr() {
        parseLogAnd();
        while (tok_ == TK_OR && !err_) {
            nextTok(); emit8(OP_DUP); emit8(OP_JNZ);
            uint16_t skip = codeLen_; emit16(0);
            emit8(OP_POP); parseLogAnd(); patch16(skip, codeLen_);
        }
    }
    void parseLogAnd() {
        parseBitOr();
        while (tok_ == TK_AND && !err_) {
            nextTok(); emit8(OP_DUP); emit8(OP_JZ);
            uint16_t skip = codeLen_; emit16(0);
            emit8(OP_POP); parseBitOr(); patch16(skip, codeLen_);
        }
    }
    void parseBitOr()  { parseBitXor(); while (tok_ == TK_PIPE  && !err_) { nextTok(); parseBitXor(); emit8(OP_BOR); } }
    void parseBitXor() { parseBitAnd(); while (tok_ == TK_CARET && !err_) { nextTok(); parseBitAnd(); emit8(OP_BXOR); } }
    void parseBitAnd() { parseEq();     while (tok_ == TK_AMP   && !err_) { nextTok(); parseEq();     emit8(OP_BAND); } }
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
        // Pointer dereference: *p or *p = val
        if (tok_ == TK_STAR) {
            nextTok();
            // Peek if dereferencing a char* vs int*
            uint8_t derefSz = 4;
            if (tok_ == TK_IDENT) {
                int l = findLocal(tokStr_);
                if (l >= 0 && locals_[l].ptrSz == 1) derefSz = 1;
                else if (l < 0) {
                    int g = findGlobal(tokStr_);
                    if (g >= 0 && globals_[g].ptrSz == 1) derefSz = 1;
                }
            }
            parseUnary(); // pushes arena address
            if (tok_ == TK_ASSIGN) {
                nextTok();
                parseExpr();
                emit8(derefSz == 1 ? OP_POKE8 : OP_POKE32);
            } else {
                emit8(derefSz == 1 ? OP_PEEK8 : OP_PEEK32);
            }
            return;
        }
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
            int32_t v = tokNum_; nextTok();
            if (v >= -128 && v <= 127) { emit8(OP_PUSH8); emit8((uint8_t)(int8_t)v); }
            else { emit8(OP_PUSH32); emit32(v); }
            return;
        }
        if (tok_ == TK_STR) {
            // String literal pushes its real arena pointer (VM_STR_BASE + offset)!
            uint16_t off = addString(tokStr_);
            nextTok();
            emit8(OP_PUSH_STR); emit16(off);
            return;
        }
        if (tok_ == TK_SIZEOF) {
            nextTok();
            expect(TK_LPAREN, "expected '(' after sizeof");
            int32_t sz = 4;
            if (tok_ == TK_CHAR) { sz = 1; nextTok(); }
            else if (tok_ == TK_INT) { sz = 4; nextTok(); }
            else if (tok_ == TK_STRUCT) {
                nextTok();
                int8_t sid = (tok_ == TK_IDENT) ? findStruct(tokStr_) : -1;
                if (sid < 0) { error("unknown struct in sizeof"); return; }
                sz = (int32_t)structs_[sid].numFields * 4;
                nextTok();
            } else if (tok_ == TK_IDENT) {
                int8_t sid = findStruct(tokStr_);
                if (sid >= 0) sz = (int32_t)structs_[sid].numFields * 4;
                nextTok();
            }
            if (tok_ == TK_STAR) { sz = 4; nextTok(); }
            expect(TK_RPAREN, "expected ')' after sizeof");
            emit8(OP_PUSH8); emit8((uint8_t)sz);
            return;
        }
        if (tok_ == TK_LPAREN) {
            nextTok();
            // Support simple C casts like (int*)malloc(...) or (struct Point*)malloc(...)
            if (isTypeTok()) {
                uint8_t bsz = 4; int8_t dummy = -1;
                parseTypePrefix(bsz, dummy);
                while (tok_ == TK_STAR) nextTok();
                expect(TK_RPAREN, "expected ')' after cast");
                parseUnary();
                return;
            }
            parseExpr();
            expect(TK_RPAREN, "expected ')'");
            return;
        }
        if (tok_ == TK_IDENT) {
            char name[20];
            strncpy(name, tokStr_, sizeof(name) - 1);
            name[sizeof(name) - 1] = '\0';
            nextTok();

            // Function call
            if (tok_ == TK_LPAREN) {
                nextTok();
                if (strcmp(name, "prints") == 0) {
                    if (tok_ != TK_STR) { error("prints() expects string literal"); return; }
                    uint16_t off = addString(tokStr_);
                    nextTok();
                    expect(TK_RPAREN, "expected ')'");
                    emit8(OP_PRINT_STR); emit16(off);
                    emit8(OP_PUSH8); emit8(0);
                    return;
                }
                if (strcmp(name, "printf") == 0) {
                    uint8_t count = 0;
                    while (tok_ != TK_RPAREN && tok_ != TK_EOF && !err_) {
                        parseExpr();
                        count++;
                        if (tok_ == TK_COMMA) nextTok();
                    }
                    expect(TK_RPAREN, "expected ')'");
                    if (count == 0 || count > 8) { error("printf expects 1..8 args"); return; }
                    emit8(OP_PRINTF); emit8(count);
                    return;
                }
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

            // Struct pointer field access: p->field or p->field = val / +=
            if (tok_ == TK_ARROW) {
                int lidx = findLocal(name);
                int gidx = (lidx < 0) ? findGlobal(name) : -1;
                int8_t sid = (lidx >= 0) ? locals_[lidx].structId : (gidx >= 0 ? globals_[gidx].structId : -1);
                if (sid < 0) { error("-> used on non-struct pointer"); return; }
                nextTok();
                if (tok_ != TK_IDENT) { error("expected field name after '->'"); return; }
                int off = findFieldOffset(sid, tokStr_);
                if (off < 0) { error("unknown struct field"); return; }
                nextTok();

                // Push field address = base + off
                if (lidx >= 0) { emit8(OP_LOAD_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_LOAD_G); emit16(globals_[gidx].addr); }
                if (off > 0) { emit8(OP_PUSH8); emit8((uint8_t)off); emit8(OP_ADD); }

                if (tok_ == TK_ASSIGN) {
                    nextTok();
                    parseExpr();
                    emit8(OP_POKE32);
                } else if (tok_ == TK_PLUSEQ || tok_ == TK_MINUSEQ || tok_ == TK_STAREQ || tok_ == TK_SLASHEQ) {
                    TokType at = tok_; nextTok();
                    emit8(OP_DUP);
                    emit8(OP_PEEK32);
                    parseExpr();
                    emitCompoundOp(at);
                    emit8(OP_POKE32);
                } else {
                    emit8(OP_PEEK32);
                }
                return;
            }

            // Indexing: either global array arr[i] OR arena pointer p[i] (int* / char*)!
            if (tok_ == TK_LBRACK) {
                int lidx = findLocal(name);
                int gidx = (lidx < 0) ? findGlobal(name) : -1;

                // Arena pointer indexing? (local var or scalar global pointer)
                if (lidx >= 0 || (gidx >= 0 && globals_[gidx].size == 0)) {
                    uint8_t elemSz = (lidx >= 0) ? locals_[lidx].ptrSz : globals_[gidx].ptrSz;
                    if (elemSz == 0) elemSz = 4;
                    nextTok();
                    // Push base address
                    if (lidx >= 0) { emit8(OP_LOAD_L); emit8((uint8_t)lidx); }
                    else           { emit8(OP_LOAD_G); emit16(globals_[gidx].addr); }
                    parseExpr(); // pushes index
                    expect(TK_RBRACK, "expected ']'");
                    if (elemSz == 4) { emit8(OP_PUSH8); emit8(2); emit8(OP_SHL); } // idx * 4
                    emit8(OP_ADD); // base + offset

                    if (tok_ == TK_ASSIGN) {
                        nextTok();
                        parseExpr();
                        emit8(elemSz == 1 ? OP_POKE8 : OP_POKE32);
                    } else {
                        emit8(elemSz == 1 ? OP_PEEK8 : OP_PEEK32);
                    }
                    return;
                }

                // Classic global array indexing
                if (gidx < 0 || globals_[gidx].size == 0) { error("undefined array"); return; }
                nextTok();
                parseExpr();
                expect(TK_RBRACK, "expected ']'");
                if (tok_ == TK_ASSIGN) {
                    nextTok(); parseExpr();
                    emit8(OP_STORE_GA); emit16(globals_[gidx].addr);
                } else if (tok_ == TK_PLUSEQ || tok_ == TK_MINUSEQ || tok_ == TK_STAREQ || tok_ == TK_SLASHEQ) {
                    TokType at = tok_; nextTok();
                    emit8(OP_DUP);
                    emit8(OP_LOAD_GA); emit16(globals_[gidx].addr);
                    parseExpr();
                    emitCompoundOp(at);
                    emit8(OP_STORE_GA); emit16(globals_[gidx].addr);
                } else {
                    emit8(OP_LOAD_GA); emit16(globals_[gidx].addr);
                }
                return;
            }

            // Variable access / assignment / ++ / --
            int lidx = findLocal(name);
            int gidx = (lidx < 0) ? findGlobal(name) : -1;
            if (lidx < 0 && gidx < 0) { error("undefined variable"); return; }

            if (tok_ == TK_ASSIGN) {
                nextTok(); parseExpr();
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
            } else if (tok_ == TK_INC || tok_ == TK_DEC) {
                bool isInc = (tok_ == TK_INC); nextTok();
                if (lidx >= 0) { emit8(OP_LOAD_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_LOAD_G); emit16(globals_[gidx].addr); }
                emit8(OP_DUP); // leave old value on stack
                emit8(OP_PUSH8); emit8(1);
                emit8(isInc ? OP_ADD : OP_SUB);
                if (lidx >= 0) { emit8(OP_STORE_L); emit8((uint8_t)lidx); }
                else           { emit8(OP_STORE_G); emit16(globals_[gidx].addr); }
                emit8(OP_POP); // pop stored new value, keeping old value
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

    LocalSym locals_[MAX_LOCALS];
    int      numLocals_ = 0;

    MacroDef  macros_[MAX_MACROS];
    int       numMacros_ = 0;

    StructDef structs_[MAX_STRUCTS];
    int       numStructs_ = 0;

    LoopCtx   loops_[6];
    int      loopDepth_ = 0;
};

// ==================== VM Runtime Helpers ====================

struct CallFrame {
    uint16_t retPc;
    int32_t  locals[MAX_LOCALS];
};

struct VmFileSlot {
    bool   open;
    bool   isDev;
    char   path[SHELL_MAX_PATH];
    File   file;
};

static uint16_t rd16(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static int32_t  rd32(const uint8_t* p) {
    return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

static void vmFormatPrintf(SessionIO* io, const VmArena& arena, const char* fmt, const int32_t* args, int nvals) {
    int ai = 0;
    bool interactive = io->isInteractive();
    for (const char* p = fmt; *p; p++) {
        if (*p == '\n' && interactive && (p == fmt || *(p - 1) != '\r')) {
            io->writeStr("\r\n");
            continue;
        }
        if (*p != '%' || !p[1]) {
            io->writeBytes((const uint8_t*)p, 1);
            continue;
        }
        p++;
        if (*p == '%') { io->writeStr("%"); continue; }
        int32_t v = (ai < nvals) ? args[ai++] : 0;
        if (*p == 'd' || *p == 'i') io->printf("%ld", (long)v);
        else if (*p == 'u') io->printf("%lu", (unsigned long)(uint32_t)v);
        else if (*p == 'x') io->printf("%lx", (unsigned long)(uint32_t)v);
        else if (*p == 'X') io->printf("%lX", (unsigned long)(uint32_t)v);
        else if (*p == 'c') { uint8_t ch = (uint8_t)(v & 0xFF); io->writeBytes(&ch, 1); }
        else if (*p == 's') io->writeStr(arena.cstr(v));
        else { io->writeStr("%"); io->writeBytes((const uint8_t*)p, 1); }
    }
}

} // namespace

bool eccIsBinary(const char* absPath) {
    uint8_t hdr[4];
    int n = vfs.readFile(absPath, hdr, 4);
    if (n < 4) return false;
    return memcmp(hdr, "EPX1", 4) == 0;
}

static String preprocessLocalIncludes(const char* srcAbsPath, const String& src, int depth = 0) {
    if (depth > 2) return src;
    String baseDir = "/";
    const char* slash = strrchr(srcAbsPath, '/');
    if (slash && slash > srcAbsPath) {
        baseDir = String(srcAbsPath).substring(0, (int)(slash - srcAbsPath));
    }

    String out;
    out.reserve(src.length() + 128);
    int pos = 0;
    while (pos < (int)src.length()) {
        int nl = src.indexOf('\n', pos);
        String line = (nl < 0) ? src.substring(pos) : src.substring(pos, nl);
        String trimmed = line;
        trimmed.trim();
        if (trimmed.startsWith("#include \"")) {
            int q1 = trimmed.indexOf('"');
            int q2 = trimmed.indexOf('"', q1 + 1);
            if (q1 >= 0 && q2 > q1) {
                String incName = trimmed.substring(q1 + 1, q2);
                char incPath[SHELL_MAX_PATH];
                VFS::normalizePath(baseDir.c_str(), incName.c_str(), incPath, sizeof(incPath));
                bool ok = false;
                String incSrc = vfs.readFileString(incPath, &ok);
                if (!ok) {
                    snprintf(incPath, sizeof(incPath), "/include/%s", incName.c_str());
                    incSrc = vfs.readFileString(incPath, &ok);
                }
                if (ok && out.length() + incSrc.length() < 16384) {
                    out += preprocessLocalIncludes(incPath, incSrc, depth + 1);
                    out += "\n";
                }
            }
        } else {
            out += line;
            out += "\n";
        }
        if (nl < 0) break;
        pos = nl + 1;
    }
    return out;
}

int eccCompileFile(Shell& sh, const char* srcAbsPath, const char* outAbsPath) {
    bool ok = false;
    String rawSrc = vfs.readFileString(srcAbsPath, &ok);
    if (!ok) {
        sh.io()->printf("ecc: cannot read '%s'\r\n", srcAbsPath);
        return 1;
    }
    String src = preprocessLocalIncludes(srcAbsPath, rawSrc, 0);

    EccCompiler* comp = new EccCompiler(src.c_str(), sh.io());
    if (!comp) { sh.io()->writeLine("ecc: out of memory"); return 1; }

    if (!comp->compile()) { delete comp; return 1; }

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
    if (!f) { sh.io()->printf("vm: cannot open '%s'\r\n", epxAbsPath); return 1; }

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
    VmFileSlot* files = new VmFileSlot[VM_MAX_FILES]();
    VmArena arena;

    if (!code || !strs || !globals || !frames || !files) {
        if (code) free(code); if (strs) free(strs); if (globals) free(globals);
        if (frames) free(frames); if (files) delete[] files;
        f.close();
        sh.io()->writeLine("vm: out of memory");
        return 1;
    }
    if (hdr.codeLen > 0) f.read(code, hdr.codeLen);
    if (hdr.strLen > 0)  f.read(strs, hdr.strLen);
    strs[hdr.strLen] = '\0';
    f.close();

    if (!arena.init(strs, hdr.strLen)) {
        free(code); free(strs); free(globals); free(frames); delete[] files;
        sh.io()->writeLine("vm: arena out of memory");
        return 1;
    }

    int32_t st[VM_STACK_SIZE];
    int sp = 0, fp = 0;
    uint16_t pc = hdr.entryPc;
    uint32_t stepCount = 0;
    bool aborted = false;
    int exitCode = 0;
    int pendingKey = -1;
    uint32_t lcgState = esp_random();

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
            vTaskDelay(0);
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
            case OP_PUSH_STR: {
                uint16_t off = rd16(code + pc); pc += 2;
                push((int32_t)(VM_STR_BASE + off));
                break;
            }
            case OP_POP: pop(); break;
            case OP_DUP: if (sp > 0) push(st[sp - 1]); break;
            case OP_LOAD_G: {
                uint16_t idx = rd16(code + pc); pc += 2;
                push(idx < hdr.numGlobals ? globals[idx] : 0);
                break;
            }
            case OP_STORE_G: {
                uint16_t idx = rd16(code + pc); pc += 2;
                if (idx < hdr.numGlobals && sp > 0) globals[idx] = st[sp - 1];
                break;
            }
            case OP_LOAD_GA: {
                uint16_t base = rd16(code + pc); pc += 2;
                int32_t idx = (int32_t)base + pop();
                push((idx >= 0 && idx < hdr.numGlobals) ? globals[idx] : 0);
                break;
            }
            case OP_STORE_GA: {
                uint16_t base = rd16(code + pc); pc += 2;
                int32_t val = pop(), off = pop();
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
                if (fp > 0 && idx < MAX_LOCALS && sp > 0) frames[fp - 1].locals[idx] = st[sp - 1];
                break;
            }
            case OP_PEEK8:  { push((int32_t)arena.peek8(pop())); break; }
            case OP_POKE8:  { int32_t val = pop(), addr = pop(); arena.poke8(addr, (uint8_t)(val & 0xFF)); push(val); break; }
            case OP_PEEK32: { push(arena.peek32(pop())); break; }
            case OP_POKE32: { int32_t val = pop(), addr = pop(); arena.poke32(addr, val); push(val); break; }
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
            case OP_JMP:  pc = rd16(code + pc); break;
            case OP_JZ:   { uint16_t t = rd16(code + pc); pc += 2; if (pop() == 0) pc = t; break; }
            case OP_JNZ:  { uint16_t t = rd16(code + pc); pc += 2; if (pop() != 0) pc = t; break; }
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
            case OP_PRINTF: {
                uint8_t nargs = code[pc++];
                int32_t vals[8];
                for (int i = nargs - 1; i >= 0; i--) vals[i] = pop();
                const char* fmt = arena.cstr(vals[0]);
                vmFormatPrintf(sh.io(), arena, fmt, vals + 1, nargs - 1);
                push(0);
                break;
            }
            case OP_SYS: {
                uint8_t id = code[pc++];
                switch (id) {
                    case SYS_PRINT:   sh.io()->printf("%ld", (long)pop()); push(0); break;
                    case SYS_PRINTLN: sh.io()->writeStr(sh.io()->isInteractive() ? "\r\n" : "\n"); push(0); break;
                    case SYS_PUTC:    { uint8_t ch = (uint8_t)(pop() & 0xFF); sh.io()->writeBytes(&ch, 1); push(0); break; }
                    case SYS_PUTS:    { sh.io()->writeLine(arena.cstr(pop())); push(0); break; }
                    case SYS_GETC: {
                        int ch = -1;
                        if (pendingKey >= 0) { ch = pendingKey; pendingKey = -1; }
                        else if (sh.rawIo()->isInteractive()) { ch = sh.rawIo()->readByte(0); }
                        if (ch == 0x03) aborted = true;
                        push(ch);
                        break;
                    }
                    case SYS_CLS:   sh.io()->writeStr("\x1b[2J\x1b[H"); push(0); break;
                    case SYS_XY:    { int32_t r = pop(), c = pop(); sh.io()->printf("\x1b[%ld;%ldH", (long)r, (long)c); push(0); break; }
                    case SYS_COLOR: {
                        int32_t fg = pop();
                        if (fg == 0) sh.io()->writeStr("\x1b[0m");
                        else sh.io()->printf("\x1b[1;3%ldm", (long)(fg % 8));
                        push(0);
                        break;
                    }
                    case SYS_SLEEP: {
                        int32_t ms = pop(), done = 0;
                        while (done < ms && !aborted) {
                            if (!sh.rawIo()->isConnected()) { aborted = true; break; }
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
                    case SYS_MILLIS:  push((int32_t)(esp_timer_get_time() / 1000ULL)); break;
                    case SYS_SRAND:   lcgState = (uint32_t)pop(); push(0); break;
                    case SYS_RAND:    lcgState = lcgState * 1664525u + 1013904223u; push((int32_t)(lcgState & 0x7FFFFFFF)); break;
                    case SYS_ABS:     { int32_t v = pop(); push(v < 0 ? -v : v); break; }
                    case SYS_SIN256:  push(fastSin256(pop())); break;
                    case SYS_COS256:  push(fastCos256(pop())); break;
                    case SYS_LED:     { int32_t v = pop(); pinMode(ESPIX_LED_PIN, OUTPUT); digitalWrite(ESPIX_LED_PIN, v ? HIGH : LOW); push(0); break; }
                    case SYS_GPIO_MODE: {
                        int32_t m = pop(), pin = pop();
                        if (hw::isSafePin(pin)) {
                            if (m == 1 && pin <= 33) pinMode(pin, OUTPUT);
                            else if (m == 2) pinMode(pin, INPUT_PULLUP);
                            else pinMode(pin, INPUT);
                        }
                        push(0);
                        break;
                    }
                    case SYS_GPIO_WRITE: {
                        int32_t v = pop(), pin = pop();
                        if (hw::isSafeOutputPin(pin)) { pinMode(pin, OUTPUT); digitalWrite(pin, v ? HIGH : LOW); }
                        push(0);
                        break;
                    }
                    case SYS_GPIO_READ: { int32_t pin = pop(); push(hw::isSafePin(pin) ? digitalRead(pin) : 0); break; }
                    case SYS_ADC_READ:  { int32_t pin = pop(); push(hw::isSafePin(pin) ? analogRead(pin) : 0); break; }
                    case SYS_ADC_MV:    { push(hw::adcReadMv(pop())); break; }
                    case SYS_HEAP_FREE: push((int32_t)ESP.getFreeHeap()); break;

                    // ---- <stdlib.h> & <string.h> ----
                    case SYS_MALLOC: { push(arena.alloc(pop(), false)); break; }
                    case SYS_CALLOC: { int32_t sz = pop(), cnt = pop(); push(arena.alloc(cnt * sz, true)); break; }
                    case SYS_FREE:   { arena.dealloc(pop()); push(0); break; }
                    case SYS_ATOI:   { push((int32_t)atoi(arena.cstr(pop()))); break; }
                    case SYS_EXIT:   { exitCode = (int)pop(); pc = hdr.codeLen; break; }
                    case SYS_STRLEN: { push((int32_t)strlen(arena.cstr(pop()))); break; }
                    case SYS_STRCMP: { int32_t b = pop(), a = pop(); push(strcmp(arena.cstr(a), arena.cstr(b))); break; }
                    case SYS_MEMSET: {
                        int32_t n = pop(), v = pop(), dst = pop();
                        for (int32_t i = 0; i < n && !arena.segfault; i++) arena.poke8(dst + i, (uint8_t)(v & 0xFF));
                        push(dst);
                        break;
                    }
                    case SYS_MEMCPY: {
                        int32_t n = pop(), src = pop(), dst = pop();
                        for (int32_t i = 0; i < n && !arena.segfault; i++) arena.poke8(dst + i, arena.peek8(src + i));
                        push(dst);
                        break;
                    }

                    // ---- <stdio.h> File & /dev I/O ----
                    case SYS_FOPEN: {
                        int32_t modeP = pop(), pathP = pop();
                        const char* rawPath = arena.cstr(pathP);
                        const char* modeStr = arena.cstr(modeP);
                        char absPath[SHELL_MAX_PATH];
                        VFS::normalizePath(sh.cwd(), rawPath, absPath, sizeof(absPath));
                        int slot = -1;
                        for (int i = 0; i < VM_MAX_FILES; i++) if (!files[i].open) { slot = i; break; }
                        if (slot < 0) { push(0); break; }
                        bool isVirt = (strncmp(absPath, "/dev/", 5) == 0 || strncmp(absPath, "/proc/", 6) == 0);
                        if (isVirt) {
                            files[slot].open = true;
                            files[slot].isDev = true;
                            strncpy(files[slot].path, absPath, sizeof(files[slot].path) - 1);
                            push(slot + 1);
                        } else {
                            File lf = LittleFS.open(absPath, modeStr[0] ? modeStr : "r");
                            if (!lf || lf.isDirectory()) { if (lf) lf.close(); push(0); break; }
                            files[slot].open = true;
                            files[slot].isDev = false;
                            files[slot].file = lf;
                            strncpy(files[slot].path, absPath, sizeof(files[slot].path) - 1);
                            push(slot + 1);
                        }
                        break;
                    }
                    case SYS_FCLOSE: {
                        int32_t fd = pop();
                        if (fd >= 1 && fd <= VM_MAX_FILES && files[fd - 1].open) {
                            if (!files[fd - 1].isDev) files[fd - 1].file.close();
                            files[fd - 1].open = false;
                        }
                        push(0);
                        break;
                    }
                    case SYS_FPUTS: {
                        int32_t fd = pop(), strP = pop();
                        const char* s = arena.cstr(strP);
                        size_t l = strlen(s);
                        if (fd >= 1 && fd <= VM_MAX_FILES && files[fd - 1].open) {
                            if (files[fd - 1].isDev) {
                                push(vfs.writeFile(files[fd - 1].path, (const uint8_t*)s, l, false) ? (int32_t)l : -1);
                            } else {
                                push((int32_t)files[fd - 1].file.write((const uint8_t*)s, l));
                            }
                        } else push(-1);
                        break;
                    }
                    case SYS_FWRITE: {
                        int32_t fd = pop(), len = pop(), bufP = pop();
                        if (fd >= 1 && fd <= VM_MAX_FILES && files[fd - 1].open && len > 0 &&
                            bufP >= VM_STR_BASE && bufP + len <= VM_ARENA_SIZE) {
                            if (files[fd - 1].isDev) {
                                push(vfs.writeFile(files[fd - 1].path, arena.mem + bufP, (size_t)len, false) ? len : -1);
                            } else {
                                push((int32_t)files[fd - 1].file.write(arena.mem + bufP, (size_t)len));
                            }
                        } else push(0);
                        break;
                    }
                    case SYS_FREAD: {
                        int32_t fd = pop(), len = pop(), bufP = pop();
                        if (fd >= 1 && fd <= VM_MAX_FILES && files[fd - 1].open && len > 0 &&
                            bufP >= arena.heapStart && bufP + len <= VM_ARENA_SIZE) {
                            int n = files[fd - 1].isDev
                                ? vfs.readFile(files[fd - 1].path, arena.mem + bufP, (size_t)len)
                                : files[fd - 1].file.read(arena.mem + bufP, (size_t)len);
                            if (n >= 0 && bufP + n < VM_ARENA_SIZE) arena.mem[bufP + n] = '\0';
                            push(n < 0 ? 0 : n);
                        } else push(0);
                        break;
                    }
                    case SYS_FGETS: {
                        int32_t fd = pop(), maxL = pop(), bufP = pop();
                        if (fd >= 1 && fd <= VM_MAX_FILES && files[fd - 1].open && maxL > 1 &&
                            bufP >= arena.heapStart && bufP + maxL <= VM_ARENA_SIZE && !files[fd - 1].isDev) {
                            int i = 0;
                            while (i < maxL - 1 && files[fd - 1].file.available()) {
                                int ch = files[fd - 1].file.read();
                                if (ch < 0) break;
                                arena.mem[bufP + i++] = (uint8_t)ch;
                                if (ch == '\n') break;
                            }
                            arena.mem[bufP + i] = '\0';
                            push(i > 0 ? bufP : 0);
                        } else push(0);
                        break;
                    }

                    // ---- Hardware v0.3.0 ----
                    case SYS_PWM:        { int32_t fr = pop(), du = pop(), pin = pop(); push(hw::pwmSet(pin, (uint8_t)du, (uint32_t)fr) ? 1 : 0); break; }
                    case SYS_PWM_STOP:   { push(hw::pwmStop(pop()) ? 1 : 0); break; }
                    case SYS_DAC:        { int32_t val = pop(), pin = pop(); push(hw::dacSet(pin, (uint8_t)val) ? 1 : 0); break; }
                    case SYS_DAC_STOP:   { push(hw::dacStop(pop()) ? 1 : 0); break; }
                    case SYS_TOUCH_READ: { push((int32_t)hw::touchReadPin(pop())); break; }
                    case SYS_SERVO:      { int32_t deg = pop(), pin = pop(); push(hw::servoWrite(pin, deg) ? 1 : 0); break; }
                    case SYS_TONE:       { int32_t ms = pop(), fr = pop(), pin = pop(); push(hw::tonePlay(pin, (uint32_t)fr, (uint32_t)ms) ? 1 : 0); break; }
                    case SYS_I2C_INIT:   { int32_t scl = pop(), sda = pop(); push(hw::i2cInit(sda, scl) ? 1 : 0); break; }
                    case SYS_I2C_READ: {
                        int32_t reg = pop(), addr = pop();
                        uint8_t val = 0;
                        int r = hw::i2cReadReg((uint8_t)addr, (uint8_t)reg, &val, 1);
                        push(r == 1 ? (int32_t)val : -1);
                        break;
                    }
                    case SYS_I2C_WRITE: {
                        int32_t val = pop(), reg = pop(), addr = pop();
                        uint8_t b = (uint8_t)(val & 0xFF);
                        push(hw::i2cWriteReg((uint8_t)addr, (uint8_t)reg, &b, 1) ? 1 : 0);
                        break;
                    }
                    case SYS_IRQ_ATTACH: { int32_t m = pop(), pin = pop(); push(hw::irqAttach(pin, m) ? 1 : 0); break; }
                    case SYS_IRQ_DETACH: { push(hw::irqDetach(pop()) ? 1 : 0); break; }
                    case SYS_IRQ_COUNT:  { push((int32_t)hw::irqCount(pop())); break; }
                    case SYS_IRQ_WAIT:   { int32_t t = pop(), pin = pop(); push(hw::irqWait(pin, (uint32_t)t)); break; }
                    case SYS_PULSE_IN:   { int32_t t = pop(), lv = pop(), pin = pop(); push((int32_t)hw::pulseInUs(pin, lv, (uint32_t)t)); break; }
                    case SYS_HTTP_GET: {
                        int32_t maxL = pop(), bufP = pop(), urlP = pop();
                        const char* url = arena.cstr(urlP);
                        if (maxL <= 1 || bufP < arena.heapStart || bufP + maxL > VM_ARENA_SIZE) { push(-1); break; }
                        HTTPClient http;
                        http.setTimeout(6000);
                        http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
                        WiFiClientSecure* sec = nullptr;
                        bool begun = false;
                        if (strncmp(url, "https://", 8) == 0) {
                            sec = new WiFiClientSecure();
                            if (sec) { sec->setInsecure(); begun = http.begin(*sec, url); }
                        } else {
                            begun = http.begin(url);
                        }
                        int code = begun ? http.GET() : -1;
                        if (code > 0) {
                            String body = http.getString();
                            int copyL = (int)body.length() < (maxL - 1) ? (int)body.length() : (maxL - 1);
                            memcpy(arena.mem + bufP, body.c_str(), (size_t)copyL);
                            arena.mem[bufP + copyL] = '\0';
                        } else {
                            arena.mem[bufP] = '\0';
                        }
                        if (begun) http.end();
                        if (sec) delete sec;
                        push(code);
                        break;
                    }
                    case SYS_UDP_SEND: {
                        int32_t len = pop(), bufP = pop(), port = pop(), ipP = pop();
                        const char* ipStr = arena.cstr(ipP);
                        if (len <= 0 || bufP < VM_STR_BASE || bufP + len > VM_ARENA_SIZE) { push(-1); break; }
                        int sfd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                        if (sfd < 0) { push(-1); break; }
                        int bcast = 1;
                        setsockopt(sfd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
                        struct sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_port = htons((uint16_t)port);
                        dst.sin_addr.s_addr = inet_addr(ipStr);
                        int sent = sendto(sfd, arena.mem + bufP, (size_t)len, 0, (struct sockaddr*)&dst, sizeof(dst));
                        close(sfd);
                        push(sent);
                        break;
                    }
                    default: push(0); break;
                }
                break;
            }
            default:
                sh.io()->printf("vm: illegal opcode 0x%02x at pc=%u\r\n", op, (unsigned)(pc - 1));
                aborted = true; exitCode = 1;
                break;
        }

        if (arena.segfault) {
            sh.io()->printf("vm: segmentation fault (out-of-bounds arena access at pc=%u)\r\n", (unsigned)pc);
            aborted = true;
            exitCode = 139;
        }
    }

    // Auto-close any files left open by user program
    for (int i = 0; i < VM_MAX_FILES; i++) {
        if (files[i].open && !files[i].isDev) files[i].file.close();
    }

    if (aborted && exitCode != 139) {
        sh.io()->writeStr("\x1b[0m\x1b[?25h\r\n");
        exitCode = 130;
    }

    delete[] files;
    free(frames);
    free(globals);
    free(strs);
    free(code);
    return exitCode;
}
