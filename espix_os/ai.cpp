#include "ai.h"
#include "vfs.h"
#include "hw.h"
#include "kernel.h"

#include <LittleFS.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <memory>

#if ESPIX_ENABLE_AI

static const char* AI_MODEL_PATH = "/lib/ai/model.bin";
static const char* AI_RULES_PATH = "/etc/ai_rules.conf";

static constexpr uint16_t AI_FEAT_DIM    = 8192;
static constexpr uint16_t AI_H1          = 256;
static constexpr uint16_t AI_H2          = 128;
static constexpr uint16_t AI_NUM_CLASSES = 56;
static constexpr int      AI_MAX_STEPS   = 12;

// Must match INTENTS order in ai_train/train_espix_ai.py EXACTLY!
enum AiIntent : uint8_t {
    AI_LED_ON = 0,
    AI_LED_OFF,
    AI_LED_BLINK,
    AI_PIN_HIGH,
    AI_PIN_LOW,
    AI_PIN_TOGGLE,
    AI_PIN_READ,
    AI_PIN_VOLTAGE,
    AI_PIN_PWM,
    AI_PIN_PWM_STOP,
    AI_PIN_ADC,
    AI_TONE_PLAY,
    AI_I2C_SCAN,
    AI_SCOPE_PIN,
    AI_IRQ_CMD,
    AI_WAIT_HOLD,
    AI_COND_PIN_IF,
    AI_COND_ADC_IF,
    AI_WAIT_UNTIL_PIN,
    AI_PWM_FADE,
    AI_STOP_ALL,
    AI_CRON_ADD,
    AI_SYS_MEM,
    AI_SYS_DISK,
    AI_SYS_TASKS,
    AI_SYS_INFO,
    AI_SYS_UPTIME,
    AI_SYS_DMESG,
    AI_SYS_REBOOT,
    AI_SYS_SLEEP,
    AI_NET_STATUS,
    AI_NET_SCAN,
    AI_NET_PING,
    AI_NET_NTP,
    AI_VNC_STATUS,
    AI_VNC_START,
    AI_VNC_STOP,
    AI_FS_LIST,
    AI_CRON_JOBS,
    AI_GREET_HELP,
    AI_DAC_SET,
    AI_TOUCH_READ,
    AI_PIN_INFO,
    AI_DEV_LIST,
    AI_WAVE_GEN,
    AI_SERVO_SET,
    AI_PULSE_MEASURE,
    AI_PIN_MONITOR,
    AI_FILE_CAT,
    AI_FILE_CREATE,
    AI_FILE_DELETE,
    AI_CRON_CLEAR,
    AI_PWM_BREATHE,
    AI_I2C_READ_REG,
    AI_WIFI_AP_MODE,
    AI_PIN_TEST,
};

static const char* kIntentNames[AI_NUM_CLASSES] = {
    "LED_ON", "LED_OFF", "LED_BLINK", "PIN_HIGH", "PIN_LOW", "PIN_TOGGLE",
    "PIN_READ", "PIN_VOLTAGE", "PIN_PWM", "PIN_PWM_STOP", "PIN_ADC", "TONE_PLAY",
    "I2C_SCAN", "SCOPE_PIN", "IRQ_CMD", "WAIT_HOLD", "COND_PIN_IF", "COND_ADC_IF",
    "WAIT_UNTIL_PIN", "PWM_FADE", "STOP_ALL", "CRON_ADD", "SYS_MEM", "SYS_DISK",
    "SYS_TASKS", "SYS_INFO", "SYS_UPTIME", "SYS_DMESG", "SYS_REBOOT", "SYS_SLEEP",
    "NET_STATUS", "NET_SCAN", "NET_PING", "NET_NTP", "VNC_STATUS", "VNC_START",
    "VNC_STOP", "FS_LIST", "CRON_JOBS", "GREET_HELP", "DAC_SET", "TOUCH_READ",
    "PIN_INFO", "DEV_LIST", "WAVE_GEN", "SERVO_SET", "PULSE_MEASURE", "PIN_MONITOR",
    "FILE_CAT", "FILE_CREATE", "FILE_DELETE", "CRON_CLEAR", "PWM_BREATHE",
    "I2C_READ_REG", "WIFI_AP_MODE", "PIN_TEST",
};

struct __attribute__((packed)) EaiHeader {
    char     magic[4];
    uint16_t featDim;
    uint16_t hidden1;
    uint16_t hidden2;
    uint16_t numClasses;
    uint32_t seed;
    uint32_t w1Off;
    uint32_t b1Off;
    uint32_t w2Off;
    uint32_t w3Off;
};
static_assert(sizeof(EaiHeader) == 32, "EaiHeader must be 32 bytes");

struct FeatBucket {
    uint16_t idx;
    float    val;
};

struct AiSlots {
    int   pin;
    int   secondPin;
    float volts;
    float volts2;
    bool  hasStartVolt;
    int   pct;
    int   pct2;
    int   freqHz;
    int   durMs;
    int   count;
    int   degrees;
    int   hexAddr;
    char  host[48];
    char  filePath[64];
};

enum StepKind : uint8_t {
    STEP_SHELL = 0,
    STEP_WAIT,
    STEP_BLINK,
    STEP_TOGGLE,
    STEP_FADE,
    STEP_BREATHE,
    STEP_WAVE,
    STEP_PULSE,
    STEP_MONITOR,
    STEP_PIN_TEST,
    STEP_COND_PIN,
    STEP_COND_ADC,
    STEP_WAIT_PIN,
    STEP_STOP_ALL,
    STEP_GREET,
};

enum CondAction : uint8_t {
    CACT_STOP_TARGET = 0,
    CACT_HIGH_TARGET,
    CACT_LED_ON,
    CACT_LED_OFF,
    CACT_BEEP,
};

struct PlanStep {
    StepKind   kind;
    uint8_t    intent;
    uint8_t    confPct;
    bool       dangerous;
    bool       useDac;       // true for GPIO25/26 true analog DAC
    bool       expectHigh;   // for COND_PIN / WAIT_PIN
    bool       checkAbove;   // for COND_ADC (true: >= threshold, false: <= threshold)
    bool       fadeUp;       // for PWM_FADE
    CondAction condAct;
    int        pin;          // primary or sensor pin
    int        targetPin;    // target pin for conditional / echo pin for HC-SR04
    int        arg1;         // durMs / count / thresholdMv / freq / waveType / degrees
    int        arg2;         // blinkMs / timeoutMs / duty / dacVal / startVal
    int        arg3;         // endVal for ramp
    char       cmd[112];
    char       desc[120];
};

struct AiWorkspace {
    FeatBucket feats[192];
    int        featCount;
    float      h1[AI_H1];
    float      h2[AI_H2];
    float      logits[AI_NUM_CLASSES];
    uint8_t    rowBuf[(AI_H1 / 2) + 4];
    char       norm[256];
    char       tokBuf[256];
    char*      toks[40];
    int        tokCount;
    char       canonBuf[320];
    char*      canon[48];
    int        canonCount;
    AiSlots    sl;
    // Multi-step planner buffers
    char       clauses[8][160];
    int        clauseCount;
    PlanStep   steps[AI_MAX_STEPS];
    int        stepCount;
    uint32_t   totalMs;
    bool       anyLowConf;
    bool       anyDangerous;
};

// Persistent context memory across conversational turns
static int gLastPin = ESPIX_LED_PIN;
static int gActiveOutPins[8] = {-1, -1, -1, -1, -1, -1, -1, -1};

static void trackActivePin(int pin) {
    if (pin < 0 || pin > 39) return;
    for (int i = 0; i < 8; i++) if (gActiveOutPins[i] == pin) return;
    for (int i = 0; i < 8; i++) if (gActiveOutPins[i] < 0) { gActiveOutPins[i] = pin; return; }
    gActiveOutPins[0] = pin;
}

// ---------------- Shared Hash & Normalization ----------------

static uint32_t fnv1a32(const char* data, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)data[i];
        h *= 16777619u;
    }
    return h;
}

static void normalizeText(const char* in, char* out, size_t outCap) {
    char tmp[256];
    size_t ti = 0;
    size_t inLen = strlen(in);

    for (size_t i = 0; i < inLen && ti + 1 < sizeof(tmp); i++) {
        uint8_t c = (uint8_t)in[i];
        if (c == 0xC3 && i + 1 < inLen) {
            uint8_t n = (uint8_t)in[i + 1];
            if (n == 0xA7 || n == 0x87) { tmp[ti++] = 'c'; i++; continue; }
            if (n == 0xB6 || n == 0x96) { tmp[ti++] = 'o'; i++; continue; }
            if (n == 0xBC || n == 0x9C) { tmp[ti++] = 'u'; i++; continue; }
        } else if (c == 0xC4 && i + 1 < inLen) {
            uint8_t n = (uint8_t)in[i + 1];
            if (n == 0x9F || n == 0x9E) { tmp[ti++] = 'g'; i++; continue; }
            if (n == 0xB1 || n == 0xB0) { tmp[ti++] = 'i'; i++; continue; }
        } else if (c == 0xC5 && i + 1 < inLen) {
            uint8_t n = (uint8_t)in[i + 1];
            if (n == 0x9F || n == 0x9E) { tmp[ti++] = 's'; i++; continue; }
        }
        if (c >= 'A' && c <= 'Z') tmp[ti++] = (char)(c - 'A' + 'a');
        else if (c < 128) tmp[ti++] = (char)c;
        else tmp[ti++] = ' ';
    }
    tmp[ti] = '\0';

    size_t oi = 0;
    bool prevSpace = true;
    for (size_t i = 0; i < ti && oi + 1 < outCap; i++) {
        char ch = tmp[i];
        char emit = ' ';
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '%') {
            emit = ch;
        } else if (ch == '.' || ch == ',') {
            bool prevD = (i > 0 && tmp[i - 1] >= '0' && tmp[i - 1] <= '9');
            bool nextD = (i + 1 < ti && tmp[i + 1] >= '0' && tmp[i + 1] <= '9');
            if (prevD && nextD) emit = '.';
        }
        if (emit == ' ') {
            if (!prevSpace) { out[oi++] = ' '; prevSpace = true; }
        } else {
            out[oi++] = emit;
            prevSpace = false;
        }
    }
    while (oi > 0 && out[oi - 1] == ' ') oi--;
    out[oi] = '\0';
}

// Preserve punctuation/case-folded ASCII for clause splitting
static void foldAsciiPreserveSep(const char* in, char* out, size_t outCap) {
    size_t oi = 0;
    size_t inLen = strlen(in);
    for (size_t i = 0; i < inLen && oi + 1 < outCap; i++) {
        uint8_t c = (uint8_t)in[i];
        if (c == 0xC3 && i + 1 < inLen) {
            uint8_t n = (uint8_t)in[i + 1];
            if (n == 0xA7 || n == 0x87) { out[oi++] = 'c'; i++; continue; }
            if (n == 0xB6 || n == 0x96) { out[oi++] = 'o'; i++; continue; }
            if (n == 0xBC || n == 0x9C) { out[oi++] = 'u'; i++; continue; }
        } else if (c == 0xC4 && i + 1 < inLen) {
            uint8_t n = (uint8_t)in[i + 1];
            if (n == 0x9F || n == 0x9E) { out[oi++] = 'g'; i++; continue; }
            if (n == 0xB1 || n == 0xB0) { out[oi++] = 'i'; i++; continue; }
        } else if (c == 0xC5 && i + 1 < inLen) {
            uint8_t n = (uint8_t)in[i + 1];
            if (n == 0x9F || n == 0x9E) { out[oi++] = 's'; i++; continue; }
        }
        if (c >= 'A' && c <= 'Z') out[oi++] = (char)(c - 'A' + 'a');
        else if (c < 128) out[oi++] = (char)c;
        else out[oi++] = ' ';
    }
    out[oi] = '\0';
}

static bool isNumStr(const char* s, size_t len) {
    if (len == 0) return false;
    int dots = 0, digits = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] >= '0' && s[i] <= '9') digits++;
        else if (s[i] == '.') dots++;
        else return false;
    }
    return digits > 0 && dots <= 1;
}

static int parseTurkishWordNum(const char* w, bool* isOrdinal = nullptr) {
    if (isOrdinal) *isOrdinal = false;
    static const struct { const char* w; int v; bool ord; } kMap[] = {
        {"sifir", 0, false}, {"bir", 1, false}, {"iki", 2, false}, {"uc", 3, false},
        {"dort", 4, false}, {"bes", 5, false}, {"alti", 6, false}, {"yedi", 7, false},
        {"sekiz", 8, false}, {"dokuz", 9, false}, {"on", 10, false}, {"yirmi", 20, false},
        {"otuz", 30, false}, {"kirk", 40, false}, {"elli", 50, false}, {"altmis", 60, false},
        {"yetmis", 70, false}, {"seksen", 80, false}, {"doksan", 90, false}, {"yuz", 100, false},
        {"birinci", 1, true}, {"ikinci", 2, true}, {"ucuncu", 3, true}, {"dorduncu", 4, true},
        {"besinci", 5, true}, {"altinci", 6, true}, {"yedinci", 7, true},
        {"sekizinci", 8, true}, {"dokuzuncu", 9, true}, {"onuncu", 10, true},
    };
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
        if (strcmp(w, kMap[i].w) == 0) {
            if (isOrdinal) *isOrdinal = kMap[i].ord;
            return kMap[i].v;
        }
    }
    return -1;
}

static bool isTrNumWord(const char* w) {
    if (strcmp(w, "yarim") == 0 || strcmp(w, "tam") == 0) return true;
    return parseTurkishWordNum(w) >= 0;
}

static void addFeature(AiWorkspace& ws, const char* key, size_t len, float weight) {
    uint16_t b = (uint16_t)(fnv1a32(key, len) % AI_FEAT_DIM);
    for (int i = 0; i < ws.featCount; i++) {
        if (ws.feats[i].idx == b) {
            ws.feats[i].val += weight;
            return;
        }
    }
    if (ws.featCount < 192) {
        ws.feats[ws.featCount].idx = b;
        ws.feats[ws.featCount].val = weight;
        ws.featCount++;
    }
}

static void extractFeatures(AiWorkspace& ws, const char* input) {
    normalizeText(input, ws.norm, sizeof(ws.norm));
    strncpy(ws.tokBuf, ws.norm, sizeof(ws.tokBuf) - 1);
    ws.tokBuf[sizeof(ws.tokBuf) - 1] = '\0';

    ws.tokCount = 0;
    char* p = ws.tokBuf;
    while (*p && ws.tokCount < 40) {
        while (*p == ' ') p++;
        if (!*p) break;
        ws.toks[ws.tokCount++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = '\0';
    }

    ws.canonCount = 0;
    size_t cpos = 0;
    auto pushCanon = [&](const char* tok) {
        if (ws.canonCount >= 48) return;
        size_t tl = strlen(tok);
        if (cpos + tl + 1 >= sizeof(ws.canonBuf)) return;
        char* dst = ws.canonBuf + cpos;
        memcpy(dst, tok, tl + 1);
        cpos += tl + 1;
        ws.canon[ws.canonCount++] = dst;
    };

    for (int i = 0; i < ws.tokCount; i++) {
        const char* w = ws.toks[i];
        size_t wl = strlen(w);
        if (wl == 0) continue;

        if (strncmp(w, "gpio", 4) == 0 && wl > 4 && isdigit((unsigned char)w[4])) {
            pushCanon("pin"); pushCanon("__num__"); continue;
        }
        if (strncmp(w, "pin", 3) == 0 && wl > 3 && isdigit((unsigned char)w[3])) {
            pushCanon("pin"); pushCanon("__num__"); continue;
        }
        if (w[0] == 'd' && wl >= 2 && isdigit((unsigned char)w[1])) {
            size_t j = 1;
            while (j < wl && isdigit((unsigned char)w[j])) j++;
            if (wl - j <= 3) { pushCanon("pin"); pushCanon("__num__"); continue; }
        }
        if (strcmp(w, "vp") == 0 || strcmp(w, "svp") == 0 || strcmp(w, "vn") == 0 || strcmp(w, "svn") == 0 ||
            strcmp(w, "rx2") == 0 || strcmp(w, "tx2") == 0 || strcmp(w, "sda") == 0 || strcmp(w, "scl") == 0 ||
            strcmp(w, "mosi") == 0 || strcmp(w, "miso") == 0 || strcmp(w, "sck") == 0) {
            pushCanon("pin"); pushCanon(w); continue;
        }
        if (strncmp(w, "dac", 3) == 0 && wl >= 4 && isdigit((unsigned char)w[3])) {
            pushCanon("dac"); pushCanon("__num__"); continue;
        }
        if ((w[0] == 't' && wl == 2 && isdigit((unsigned char)w[1])) ||
            (strncmp(w, "touch", 5) == 0 && wl == 6 && isdigit((unsigned char)w[5]))) {
            pushCanon("touch"); pushCanon("__num__"); continue;
        }
        if ((w[0] == '%' && isNumStr(w + 1, wl - 1)) ||
            (w[wl - 1] == '%' && isNumStr(w, wl - 1))) {
            pushCanon("__pct__"); continue;
        }
        if (wl > 2 && strcmp(w + wl - 2, "mv") == 0 && isNumStr(w, wl - 2)) {
            pushCanon("__volt__"); continue;
        }
        if (wl > 4 && strcmp(w + wl - 4, "volt") == 0 && isNumStr(w, wl - 4)) {
            pushCanon("__volt__"); continue;
        }
        if (wl >= 2 && w[wl - 1] == 'v' && isNumStr(w, wl - 1)) {
            pushCanon("__volt__"); continue;
        }
        if (wl > 3 && strcmp(w + wl - 3, "khz") == 0 && isNumStr(w, wl - 3)) {
            pushCanon("__hz__"); continue;
        }
        if (wl > 2 && strcmp(w + wl - 2, "hz") == 0 && isNumStr(w, wl - 2)) {
            pushCanon("__hz__"); continue;
        }
        if (wl > 2 && strcmp(w + wl - 2, "ms") == 0 && isNumStr(w, wl - 2)) {
            pushCanon("__time__"); continue;
        }
        if (wl > 2 && strcmp(w + wl - 2, "sn") == 0 && isNumStr(w, wl - 2)) {
            pushCanon("__time__"); continue;
        }
        if (wl >= 2 && w[wl - 1] == 's' && isNumStr(w, wl - 1)) {
            pushCanon("__time__"); continue;
        }
        if (isdigit((unsigned char)w[0])) {
            size_t j = 0;
            while (j < wl && (isdigit((unsigned char)w[j]) || w[j] == '.')) j++;
            const char* rest = w + j;
            if (*rest == '\0') { pushCanon("__num__"); continue; }
            if (strcmp(rest, "v") == 0 || strcmp(rest, "mv") == 0 ||
                strcmp(rest, "volt") == 0 || strcmp(rest, "voltu") == 0 || strcmp(rest, "volta") == 0 ||
                strcmp(rest, "volttan") == 0 || strcmp(rest, "voltdan") == 0) {
                pushCanon("__volt__"); continue;
            }
            if (strcmp(rest, "hz") == 0 || strcmp(rest, "khz") == 0) {
                pushCanon("__hz__"); continue;
            }
            if (strcmp(rest, "ms") == 0 || strcmp(rest, "sn") == 0 ||
                strcmp(rest, "s") == 0 || strcmp(rest, "saniye") == 0) {
                pushCanon("__time__"); continue;
            }
            if (strlen(rest) <= 4) { pushCanon("__num__"); continue; }
        }
        if (isTrNumWord(w)) { pushCanon("__num__"); continue; }
        pushCanon(w);
    }

    ws.featCount = 0;
    char key[96];
    for (int i = 0; i < ws.canonCount; i++) {
        const char* t = ws.canon[i];
        int n = snprintf(key, sizeof(key), "w:%s", t);
        if (n > 0) addFeature(ws, key, (size_t)n, 2.0f);

        if (i + 1 < ws.canonCount) {
            int bn = snprintf(key, sizeof(key), "b:%s_%s", t, ws.canon[i + 1]);
            if (bn > 0) addFeature(ws, key, (size_t)bn, 1.5f);
        }

        size_t tl = strlen(t);
        if (!(tl >= 2 && t[0] == '_' && t[1] == '_') && tl >= 2 && tl < 40) {
            char pad[48];
            pad[0] = '^';
            memcpy(pad + 1, t, tl);
            pad[tl + 1] = '$';
            size_t pl = tl + 2;
            for (size_t k = 0; k + 3 <= pl; k++) {
                key[0] = 'c'; key[1] = ':';
                memcpy(key + 2, pad + k, 3);
                addFeature(ws, key, 5, 0.7f);
            }
            for (size_t k = 0; k + 4 <= pl; k++) {
                key[0] = 'd'; key[1] = ':';
                memcpy(key + 2, pad + k, 4);
                addFeature(ws, key, 6, 0.7f);
            }
        }
    }

    float normSq = 0.0f;
    for (int i = 0; i < ws.featCount; i++) normSq += ws.feats[i].val * ws.feats[i].val;
    if (normSq > 1e-12f) {
        float inv = 1.0f / sqrtf(normSq);
        for (int i = 0; i < ws.featCount; i++) ws.feats[i].val *= inv;
    }

    // Sort buckets ascending for forward sequential Flash seeks
    for (int i = 1; i < ws.featCount; i++) {
        FeatBucket tmp = ws.feats[i];
        int j = i - 1;
        while (j >= 0 && ws.feats[j].idx > tmp.idx) {
            ws.feats[j + 1] = ws.feats[j];
            j--;
        }
        ws.feats[j + 1] = tmp;
    }
}

// ---------------- Multi-Step Clause Splitter ----------------

static void splitClauses(const char* rawPrompt, AiWorkspace& ws) {
    char buf[256];
    foldAsciiPreserveSep(rawPrompt, buf, sizeof(buf));
    ws.clauseCount = 0;

    auto pushClause = [&](const char* start, size_t len) {
        while (len > 0 && isspace((unsigned char)*start)) { start++; len--; }
        while (len > 0 && isspace((unsigned char)start[len - 1])) len--;
        if (len == 0 || ws.clauseCount >= 8) return;
        if (len >= sizeof(ws.clauses[0])) len = sizeof(ws.clauses[0]) - 1;
        memcpy(ws.clauses[ws.clauseCount], start, len);
        ws.clauses[ws.clauseCount][len] = '\0';
        ws.clauseCount++;
    };

    const char* cur = buf;
    const char* p = buf;
    while (*p) {
        // Explicit ';' or non-decimal ','
        if (*p == ';') {
            pushClause(cur, (size_t)(p - cur));
            p++;
            cur = p;
            continue;
        }
        if (*p == ',') {
            bool prevD = (p > buf && isdigit((unsigned char)*(p - 1)));
            bool nextD = isdigit((unsigned char)*(p + 1));
            if (!(prevD && nextD)) {
                pushClause(cur, (size_t)(p - cur));
                p++;
                cur = p;
                continue;
            }
        }
        // Sequence conjunctions surrounded by spaces
        if (p > buf && isspace((unsigned char)*(p - 1))) {
            static const char* kSeps[] = {
                "ve daha sonra ", "ve sonra ", "daha sonra ", "sonra ", "ardindan ", "akabinde ", "ve ", "then ", "and "
            };
            bool matched = false;
            for (const char* sep : kSeps) {
                size_t sl = strlen(sep);
                if (strncmp(p, sep, sl) == 0) {
                    // Don't split "tarih ve saat"
                    if (strcmp(sep, "ve ") == 0 && (p - cur) >= 5 &&
                        strncmp(p - 6, "tarih ", 6) == 0 && strncmp(p + 3, "saat", 4) == 0) {
                        continue;
                    }
                    pushClause(cur, (size_t)(p - cur));
                    p += sl;
                    cur = p;
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
        }
        p++;
    }
    pushClause(cur, (size_t)(p - cur));
}

// ---------------- Flash-Streamed Packed INT4 Forward Pass (EAI5) ----------------

static bool runModelInference(File& f, const EaiHeader& hdr, const char* clause,
                              AiWorkspace& ws, uint8_t& outClass, float& outConf, uint32_t& outMs) {
    uint32_t t0 = millis();
    extractFeatures(ws, clause);

    // Layer 1: b1 + sparse active INT4 rows of W1 (132 B/row!)
    f.seek(hdr.b1Off);
    if (f.read((uint8_t*)ws.h1, AI_H1 * sizeof(float)) != AI_H1 * sizeof(float)) return false;

    const size_t w1Packed = AI_H1 / 2;
    const size_t w1RowBytes = w1Packed + 4;
    for (int fi = 0; fi < ws.featCount; fi++) {
        uint32_t off = hdr.w1Off + (uint32_t)ws.feats[fi].idx * w1RowBytes;
        f.seek(off);
        if (f.read(ws.rowBuf, w1RowBytes) != w1RowBytes) return false;
        float scale = 1.0f;
        memcpy(&scale, ws.rowBuf + w1Packed, sizeof(float));
        float vs = ws.feats[fi].val * scale;
        for (size_t k = 0; k < w1Packed; k++) {
            uint8_t b = ws.rowBuf[k];
            ws.h1[2 * k]     += vs * (float)((int)(b & 0x0F) - 8);
            ws.h1[2 * k + 1] += vs * (float)((int)(b >> 4) - 8);
        }
    }
    for (int j = 0; j < AI_H1; j++) if (ws.h1[j] < 0.0f) ws.h1[j] = 0.0f;

    // Layer 2: stream packed INT4 W2 sequentially + b2
    const size_t w2Packed = AI_H1 / 2;
    const size_t w2RowBytes = w2Packed + 4;
    f.seek(hdr.w2Off + AI_H2 * w2RowBytes);
    if (f.read((uint8_t*)ws.h2, AI_H2 * sizeof(float)) != AI_H2 * sizeof(float)) return false;

    f.seek(hdr.w2Off);
    for (int r = 0; r < AI_H2; r++) {
        if (f.read(ws.rowBuf, w2RowBytes) != w2RowBytes) return false;
        float scale = 1.0f;
        memcpy(&scale, ws.rowBuf + w2Packed, sizeof(float));
        float acc = 0.0f;
        for (size_t k = 0; k < w2Packed; k++) {
            uint8_t b = ws.rowBuf[k];
            acc += (float)((int)(b & 0x0F) - 8) * ws.h1[2 * k]
                 + (float)((int)(b >> 4) - 8) * ws.h1[2 * k + 1];
        }
        float v = acc * scale + ws.h2[r];
        ws.h2[r] = (v > 0.0f) ? v : 0.0f;
    }

    // Layer 3: stream packed INT4 W3 sequentially + b3
    const size_t w3Packed = AI_H2 / 2;
    const size_t w3RowBytes = w3Packed + 4;
    f.seek(hdr.w3Off + AI_NUM_CLASSES * w3RowBytes);
    if (f.read((uint8_t*)ws.logits, AI_NUM_CLASSES * sizeof(float)) != AI_NUM_CLASSES * sizeof(float)) return false;

    f.seek(hdr.w3Off);
    for (int r = 0; r < AI_NUM_CLASSES; r++) {
        if (f.read(ws.rowBuf, w3RowBytes) != w3RowBytes) return false;
        float scale = 1.0f;
        memcpy(&scale, ws.rowBuf + w3Packed, sizeof(float));
        float acc = 0.0f;
        for (size_t k = 0; k < w3Packed; k++) {
            uint8_t b = ws.rowBuf[k];
            acc += (float)((int)(b & 0x0F) - 8) * ws.h2[2 * k]
                 + (float)((int)(b >> 4) - 8) * ws.h2[2 * k + 1];
        }
        ws.logits[r] += acc * scale;
    }

    float maxL = ws.logits[0];
    int best = 0;
    for (int i = 1; i < AI_NUM_CLASSES; i++) {
        if (ws.logits[i] > maxL) { maxL = ws.logits[i]; best = i; }
    }
    float sumExp = 0.0f;
    for (int i = 0; i < AI_NUM_CLASSES; i++) {
        ws.logits[i] = expf(ws.logits[i] - maxL);
        sumExp += ws.logits[i];
    }
    outClass = (uint8_t)best;
    outConf = (sumExp > 0.0f) ? (ws.logits[best] / sumExp) : 0.0f;
    outMs = millis() - t0;
    return true;
}

// ---------------- Deterministic Numeric & Unit Slot Extractor ----------------

static bool parseFloatPrefix(const char* s, float& outVal, const char** restOut = nullptr) {
    if (!s || !isdigit((unsigned char)s[0])) return false;
    char* end = nullptr;
    float v = strtof(s, &end);
    if (end == s) return false;
    outVal = v;
    if (restOut) *restOut = end;
    return true;
}

static bool isPinKeyword(const char* w) {
    return strcmp(w, "pin") == 0 || strcmp(w, "pine") == 0 || strcmp(w, "pini") == 0 ||
           strcmp(w, "pinde") == 0 || strcmp(w, "pinden") == 0 || strcmp(w, "pindeki") == 0 ||
           strcmp(w, "gpio") == 0 || strcmp(w, "nolu") == 0;
}

static void extractSlots(const AiWorkspace& ws, const char* rawClause, AiSlots& sl) {
    sl.pin = -1;
    sl.secondPin = -1;
    sl.volts = -1.0f;
    sl.volts2 = -1.0f;
    sl.hasStartVolt = false;
    sl.pct = -1;
    sl.pct2 = -1;
    sl.freqHz = -1;
    sl.durMs = -1;
    sl.count = -1;
    sl.degrees = -1;
    sl.hexAddr = -1;
    sl.host[0] = '\0';
    sl.filePath[0] = '\0';

    auto recordPin = [&](int p) {
        if (p < 0 || p > 39) return;
        if (sl.pin < 0) sl.pin = p;
        else if (sl.secondPin < 0 && p != sl.pin) sl.secondPin = p;
    };
    auto recordVolt = [&](float v) {
        if (sl.volts < 0.0f) sl.volts = v;
        else if (sl.volts2 < 0.0f) sl.volts2 = v;
    };
    auto recordPct = [&](int pc) {
        if (sl.pct < 0) sl.pct = pc;
        else if (sl.pct2 < 0) sl.pct2 = pc;
    };

    // Host/IP extraction from raw clause
    {
        char copy[160];
        strncpy(copy, rawClause, sizeof(copy) - 1);
        copy[sizeof(copy) - 1] = '\0';
        char* p = copy;
        while (*p) {
            while (*p == ' ') p++;
            if (!*p) break;
            char* start = p;
            while (*p && *p != ' ') p++;
            if (*p) *p++ = '\0';
            int dots = 0;
            bool hasAlpha = false;
            for (const char* q = start; *q; q++) {
                if (*q == '.') dots++;
                else if (isalpha((unsigned char)*q)) hasAlpha = true;
            }
            if ((dots == 3 && isdigit((unsigned char)start[0])) ||
                (dots >= 1 && hasAlpha && strlen(start) >= 4 && strchr(start, '.') != start + strlen(start) - 1)) {
                strncpy(sl.host, start, sizeof(sl.host) - 1);
                sl.host[sizeof(sl.host) - 1] = '\0';
            }
            if (start[0] == '/' || (dots == 1 && hasAlpha && strlen(start) >= 3 && !isdigit((unsigned char)start[0]))) {
                strncpy(sl.filePath, start, sizeof(sl.filePath) - 1);
                sl.filePath[sizeof(sl.filePath) - 1] = '\0';
            }
            if ((start[0] == '0' && (start[1] == 'x' || start[1] == 'X')) && isxdigit((unsigned char)start[2])) {
                sl.hexAddr = (int)strtol(start, nullptr, 16);
            }
        }
    }

    int firstPlainNum = -1;

    for (int i = 0; i < ws.tokCount; i++) {
        const char* w = ws.toks[i];
        const char* next = (i + 1 < ws.tokCount) ? ws.toks[i + 1] : "";
        const char* prev = (i > 0) ? ws.toks[i - 1] : "";
        size_t wl = strlen(w);

        if (strncmp(w, "gpio", 4) == 0 && wl > 4 && isdigit((unsigned char)w[4])) {
            recordPin(atoi(w + 4)); continue;
        }
        if (strncmp(w, "pin", 3) == 0 && wl > 3 && isdigit((unsigned char)w[3])) {
            recordPin(atoi(w + 3)); continue;
        }
        // Silkscreen aliases: d4, vp, vn, boot, dac1, dac2, sda, scl, rx2, tx2, mosi, miso, sck, t0..t9, touch0..touch9
        if (!isdigit((unsigned char)w[0]) && strcmp(w, "led") != 0) {
            int aliasPin = hw::resolvePinName(w);
            if (aliasPin >= 0) { recordPin(aliasPin); continue; }
        }
        if (w[0] == '%' && isdigit((unsigned char)w[1])) {
            recordPct(atoi(w + 1)); continue;
        }
        if (wl > 1 && w[wl - 1] == '%' && isdigit((unsigned char)w[0])) {
            recordPct(atoi(w)); continue;
        }
        if (strcmp(w, "yuzde") == 0 && i + 1 < ws.tokCount) {
            float v = 0;
            int tw = parseTurkishWordNum(next);
            if (parseFloatPrefix(next, v)) { recordPct((int)lroundf(v)); i++; continue; }
            if (tw >= 0) { recordPct(tw); i++; continue; }
        }

        float val = 0.0f;
        const char* rest = nullptr;
        bool hasNum = parseFloatPrefix(w, val, &rest);
        bool isOrd = false;
        if (!hasNum) {
            if (strcmp(w, "yarim") == 0) { val = 0.5f; hasNum = true; rest = ""; }
            else {
                int tw = parseTurkishWordNum(w, &isOrd);
                if (tw >= 0) { val = (float)tw; hasNum = true; rest = ""; }
            }
        }
        if (!hasNum) continue;

        if (rest && *rest) {
            if (strcmp(rest, "mv") == 0) { recordVolt(val / 1000.0f); continue; }
            if (strcmp(rest, "v") == 0 || strcmp(rest, "volt") == 0 ||
                strcmp(rest, "voltu") == 0 || strcmp(rest, "volta") == 0 ||
                strcmp(rest, "volttan") == 0 || strcmp(rest, "voltdan") == 0) {
                recordVolt(val); continue;
            }
            if (strcmp(rest, "khz") == 0) { sl.freqHz = (int)lroundf(val * 1000.0f); continue; }
            if (strcmp(rest, "hz") == 0) { sl.freqHz = (int)lroundf(val); continue; }
            if (strcmp(rest, "ms") == 0) { sl.durMs = (int)lroundf(val); continue; }
            if (strcmp(rest, "sn") == 0 || strcmp(rest, "s") == 0 || strcmp(rest, "saniye") == 0) {
                sl.durMs = (int)lroundf(val * 1000.0f); continue;
            }
        }

        if (strcmp(next, "v") == 0 || strcmp(next, "volt") == 0 || strcmp(next, "voltu") == 0 ||
            strcmp(next, "volta") == 0 || strcmp(next, "volttan") == 0 || strcmp(next, "voltdan") == 0) {
            recordVolt(val); i++; continue;
        }
        if (strcmp(next, "mv") == 0 || strcmp(next, "milivolt") == 0 ||
            strcmp(next, "milivolttan") == 0 || strcmp(next, "milivolta") == 0) {
            recordVolt(val / 1000.0f); i++; continue;
        }
        if (strcmp(next, "derece") == 0 || strcmp(next, "dereceye") == 0 ||
            strcmp(next, "deg") == 0 || strcmp(next, "degrees") == 0) {
            sl.degrees = (int)lroundf(val); i++; continue;
        }
        if (strcmp(next, "dan") == 0 || strcmp(next, "den") == 0 || strcmp(next, "tan") == 0 || strcmp(next, "ten") == 0) {
            // Handle "0 dan baslayarak" / "0 dan 3.3 volta" -> start voltage!
            if (val >= 0.0f && val <= 3.5f &&
                (strstr(ws.norm, "volt") || strstr(ws.norm, "v ") || strstr(ws.norm, "arttir") ||
                 strstr(ws.norm, "azalt") || strstr(ws.norm, "basla") || strstr(ws.norm, "rampa"))) {
                recordVolt(val);
                sl.hasStartVolt = true;
                i++;
                continue;
            }
        }
        // Handle "3.3 e kadar" / "2.0 a kadar" / "2.5 ye kadar" / "3.3 kadar"
        if (val >= 0.0f && val <= 3.5f) {
            const char* next2 = (i + 2 < ws.tokCount) ? ws.toks[i + 2] : "";
            if (strcmp(next, "kadar") == 0) {
                if (sl.volts < 0.0f) sl.volts = val; else sl.volts2 = val;
                i++; continue;
            }
            if ((strcmp(next, "e") == 0 || strcmp(next, "a") == 0 || strcmp(next, "ye") == 0 || strcmp(next, "ya") == 0) &&
                strcmp(next2, "kadar") == 0) {
                if (sl.volts < 0.0f) sl.volts = val; else sl.volts2 = val;
                i += 2; continue;
            }
        }
        if (strcmp(next, "hz") == 0 || strcmp(next, "hertz") == 0) {
            sl.freqHz = (int)lroundf(val); i++; continue;
        }
        if (strcmp(next, "khz") == 0) {
            sl.freqHz = (int)lroundf(val * 1000.0f); i++; continue;
        }
        if (strcmp(next, "ms") == 0) {
            sl.durMs = (int)lroundf(val); i++; continue;
        }
        if (strcmp(next, "sn") == 0 || strcmp(next, "saniye") == 0 || strcmp(next, "saniyede") == 0) {
            sl.durMs = (int)lroundf(val * 1000.0f); i++; continue;
        }
        if (strcmp(next, "kere") == 0 || strcmp(next, "kez") == 0 ||
            strcmp(next, "defa") == 0 || strcmp(next, "times") == 0) {
            sl.count = (int)lroundf(val); i++; continue;
        }

        if (isPinKeyword(next) || isPinKeyword(prev) || isOrd) {
            recordPin((int)lroundf(val));
            continue;
        }

        if (firstPlainNum < 0) firstPlainNum = (int)lroundf(val);
    }

    if (sl.pin < 0 && firstPlainNum >= 0 && firstPlainNum <= 39) {
        // Avoid misinterpreting "0 ise" / "1 ise" boolean value as a pin number
        if (!(firstPlainNum <= 1 && (strstr(ws.norm, "0 ise") || strstr(ws.norm, "1 ise")))) {
            sl.pin = firstPlainNum;
        }
    }
}

// ---------------- Hardware Safety & Interruptible Wait ----------------

static bool checkOutputPinSafe(Shell& sh, int pin) {
    if (pin < 0 || pin > 39) {
        sh.io()->printf("\x1b[1;31m[Guvenlik]\x1b[0m Gecersiz pin: GPIO %d (0-39 arasi olmali)\r\n", pin);
        return false;
    }
    if (pin >= 6 && pin <= 11) {
        sh.io()->printf("\x1b[1;31m[Guvenlik]\x1b[0m GPIO %d dahili SPI Flash pinidir! Yazmak ESP32'yi kilitler, engellendi.\r\n", pin);
        return false;
    }
    if (pin >= 34 && pin <= 39) {
        sh.io()->printf("\x1b[1;31m[Guvenlik]\x1b[0m GPIO %d sadece giris (input-only) pinidir, cikis/voltaj verilemez.\r\n", pin);
        return false;
    }
    return true;
}

static bool checkInputPinSafe(Shell& sh, int pin) {
    if (pin < 0 || pin > 39) {
        sh.io()->printf("\x1b[1;31m[Guvenlik]\x1b[0m Gecersiz pin: GPIO %d\r\n", pin);
        return false;
    }
    if (pin >= 6 && pin <= 11) {
        sh.io()->printf("\x1b[1;31m[Guvenlik]\x1b[0m GPIO %d dahili SPI Flash pinidir, okunamaz.\r\n", pin);
        return false;
    }
    return true;
}

// Returns true if completed normally, false if aborted via Ctrl+C or disconnect
static bool interruptibleWaitMs(Shell& sh, int ms) {
    uint32_t start = millis();
    while ((int)(millis() - start) < ms) {
        if (!sh.rawIo()->isConnected()) return false;
        int remain = ms - (int)(millis() - start);
        int slice = (remain > 50) ? 50 : remain;
        int c = sh.rawIo()->readByte((uint32_t)slice);
        if (c == 0x03 || c == -2) {
            sh.io()->writeLine("  \x1b[1;33m[Ctrl+C ile iptal edildi]\x1b[0m");
            return false;
        }
    }
    return true;
}

// ---------------- On-Device Taught Rules (/etc/ai_rules.conf) ----------------

static bool findTaughtRule(const char* normInput, char* outCmd, size_t outCap) {
    if (!vfs.exists(AI_RULES_PATH)) return false;
    String content = vfs.readFileString(AI_RULES_PATH);
    int pos = 0;
    while (pos < (int)content.length()) {
        int nl = content.indexOf('\n', pos);
        if (nl < 0) nl = content.length();
        String line = content.substring(pos, nl);
        line.trim();
        pos = nl + 1;
        int eq = line.indexOf('=');
        if (eq <= 0) continue;
        String key = line.substring(0, eq);
        String cmd = line.substring(eq + 1);
        key.trim(); cmd.trim();
        if (key.length() > 0 && strcmp(key.c_str(), normInput) == 0) {
            strncpy(outCmd, cmd.c_str(), outCap - 1);
            outCmd[outCap - 1] = '\0';
            return true;
        }
    }
    return false;
}

static int cmdAiTeach(Shell& sh, int argc, char* argv[]) {
    if (argc < 4) {
        sh.io()->writeLine("Kullanim: ai teach \"<cumle>\" \"<espix_komutu>\"");
        sh.io()->writeLine("Ornek:    ai teach \"salonu yak\" \"gpio write 4 1\"");
        return 1;
    }
    char normKey[160];
    normalizeText(argv[2], normKey, sizeof(normKey));
    if (normKey[0] == '\0') { sh.io()->writeLine("ai teach: bos cumle"); return 1; }

    String cmd;
    for (int i = 3; i < argc; i++) {
        if (i > 3) cmd += " ";
        cmd += argv[i];
    }

    String out;
    bool replaced = false;
    if (vfs.exists(AI_RULES_PATH)) {
        String old = vfs.readFileString(AI_RULES_PATH);
        int pos = 0;
        while (pos < (int)old.length()) {
            int nl = old.indexOf('\n', pos);
            if (nl < 0) nl = old.length();
            String line = old.substring(pos, nl);
            line.trim();
            pos = nl + 1;
            if (line.length() == 0) continue;
            int eq = line.indexOf('=');
            if (eq > 0 && line.substring(0, eq) == String(normKey)) {
                out += String(normKey) + "=" + cmd + "\n";
                replaced = true;
            } else {
                out += line + "\n";
            }
        }
    }
    if (!replaced) out += String(normKey) + "=" + cmd + "\n";
    vfs.writeFile(AI_RULES_PATH, (const uint8_t*)out.c_str(), out.length(), false);
    sh.io()->printf("\x1b[1;32m[AI Ogrendi]\x1b[0m \"%s\" -> %s\r\n", normKey, cmd.c_str());
    return 0;
}

static int cmdAiRules(Shell& sh) {
    if (!vfs.exists(AI_RULES_PATH)) {
        sh.io()->writeLine("Henuz ogretilmis kural yok. Ornek: ai teach \"salonu yak\" \"gpio write 4 1\"");
        return 0;
    }
    String content = vfs.readFileString(AI_RULES_PATH);
    sh.io()->writeLine("\x1b[1;36mOgretilmis AI Kurallari (/etc/ai_rules.conf):\x1b[0m");
    int pos = 0, idx = 0;
    while (pos < (int)content.length()) {
        int nl = content.indexOf('\n', pos);
        if (nl < 0) nl = content.length();
        String line = content.substring(pos, nl);
        line.trim();
        pos = nl + 1;
        if (line.length() > 0) sh.io()->printf("  [%d] %s\r\n", ++idx, line.c_str());
    }
    if (idx == 0) sh.io()->writeLine("  (bos)");
    return 0;
}

static int cmdAiForget(Shell& sh, int targetIdx) {
    if (!vfs.exists(AI_RULES_PATH) || targetIdx <= 0) {
        sh.io()->writeLine("ai forget: gecersiz kural numarasi");
        return 1;
    }
    String content = vfs.readFileString(AI_RULES_PATH);
    String out;
    int pos = 0, idx = 0;
    bool removed = false;
    while (pos < (int)content.length()) {
        int nl = content.indexOf('\n', pos);
        if (nl < 0) nl = content.length();
        String line = content.substring(pos, nl);
        line.trim();
        pos = nl + 1;
        if (line.length() == 0) continue;
        idx++;
        if (idx == targetIdx) { removed = true; continue; }
        out += line + "\n";
    }
    if (!removed) { sh.io()->writeLine("ai forget: numara bulunamadi"); return 1; }
    vfs.writeFile(AI_RULES_PATH, (const uint8_t*)out.c_str(), out.length(), false);
    sh.io()->printf("Kural [%d] silindi.\r\n", targetIdx);
    return 0;
}

static int cmdAiInfo(Shell& sh) {
    File f = LittleFS.open(AI_MODEL_PATH, "r");
    if (!f) {
        sh.io()->printf("Model bulunamadi: %s\r\n", AI_MODEL_PATH);
        sh.io()->writeLine("Yuklemek icin: espssh put ai_train/model.bin root@espix.local:/lib/ai/model.bin");
        return 1;
    }
    size_t fsize = f.size();
    EaiHeader hdr{};
    bool ok = (f.read((uint8_t*)&hdr, sizeof(hdr)) == sizeof(hdr) && memcmp(hdr.magic, "EAI5", 4) == 0);
    f.close();
    if (!ok) {
        sh.io()->writeLine("Eski veya gecersiz model formati (EAI5 gerekli). Yeni model.bin yukleyin.");
        return 1;
    }

    uint32_t params = (uint32_t)hdr.featDim * hdr.hidden1 + hdr.hidden1 +
                      (uint32_t)hdr.hidden1 * hdr.hidden2 + hdr.hidden2 +
                      (uint32_t)hdr.hidden2 * hdr.numClasses + hdr.numClasses;
    sh.io()->writeLine("\x1b[1;36m=== Espix-AI v0.4.6 Offline Edge Neural Engine ===\x1b[0m");
    sh.io()->printf("  Model Dosyasi : %s (%u B / %.1f KB)\r\n", AI_MODEL_PATH, (unsigned)fsize, fsize / 1024.0f);
    sh.io()->printf("  Mimari        : %u -> %u -> %u -> %u (EAI5 Packed 4-bit INT4)\r\n",
                    hdr.featDim, hdr.hidden1, hdr.hidden2, hdr.numClasses);
    sh.io()->printf("  Parametre     : %lu INT4 agirlik (~%.2fM)\r\n", (unsigned long)params, params / 1000000.0f);
    sh.io()->printf("  Calisma RAM   : ~%.1f KB (bosta 0 B)\r\n", (float)sizeof(AiWorkspace) / 1024.0f);
    sh.io()->printf("  Yetenekler    : 56 niyet, 140K ornek, DAC/Rampa/Dalga/Nefes/Servo/I2C/Dosya\r\n");
    sh.io()->printf("  Son Pin       : GPIO %d\r\n", gLastPin);
    return 0;
}

// ---------------- Multi-Step Planner ----------------

static CondAction parseCondAction(const char* norm) {
    if (strstr(norm, "ledi yak") || strstr(norm, "led yak") || strstr(norm, "turn on led")) return CACT_LED_ON;
    if (strstr(norm, "ledi sondur") || strstr(norm, "ledi kapat") || strstr(norm, "turn off led")) return CACT_LED_OFF;
    if (strstr(norm, "bip") || strstr(norm, "alarm") || strstr(norm, "uyar") || strstr(norm, "ses")) return CACT_BEEP;
    if (strstr(norm, "pini ac") || strstr(norm, "high") || strstr(norm, "1 yap")) return CACT_HIGH_TARGET;
    return CACT_STOP_TARGET;
}

static bool buildPlan(Shell& sh, AiWorkspace& ws, const char* fullPrompt) {
    File f = LittleFS.open(AI_MODEL_PATH, "r");
    if (!f) {
        sh.io()->printf("\x1b[1;31m[AI]\x1b[0m Model bulunamadi (%s).\r\n", AI_MODEL_PATH);
        sh.io()->writeLine("Yuklemek icin: espssh put ai_train/model.bin root@espix.local:/lib/ai/model.bin");
        return false;
    }
    EaiHeader hdr{};
    if (f.read((uint8_t*)&hdr, sizeof(hdr)) != sizeof(hdr) ||
        memcmp(hdr.magic, "EAI5", 4) != 0 ||
        hdr.featDim != AI_FEAT_DIM || hdr.hidden1 != AI_H1 ||
        hdr.hidden2 != AI_H2 || hdr.numClasses != AI_NUM_CLASSES) {
        f.close();
        sh.io()->writeLine("\x1b[1;31m[AI]\x1b[0m Model surumu uyumsuz (EAI5 gerekli). Yeni model.bin yukleyin.");
        return false;
    }

    splitClauses(fullPrompt, ws);
    ws.stepCount = 0;
    ws.totalMs = 0;
    ws.anyLowConf = false;
    ws.anyDangerous = false;

    int ctxPin = gLastPin;

    auto addStep = [&]() -> PlanStep* {
        if (ws.stepCount >= AI_MAX_STEPS) return nullptr;
        PlanStep* st = &ws.steps[ws.stepCount++];
        memset(st, 0, sizeof(PlanStep));
        return st;
    };

    for (int ci = 0; ci < ws.clauseCount; ci++) {
        const char* clause = ws.clauses[ci];
        bool hasNext = (ci + 1 < ws.clauseCount);

        uint8_t intent = 0;
        float conf = 0.0f;
        uint32_t ms = 0;
        if (!runModelInference(f, hdr, clause, ws, intent, conf, ms)) {
            f.close();
            sh.io()->writeLine("\x1b[1;31m[AI]\x1b[0m Model okuma hatasi.");
            return false;
        }
        ws.totalMs += ms;
        if (conf < 0.35f) ws.anyLowConf = true;
        uint8_t confPct = (uint8_t)lroundf(conf * 100.0f);

        AiSlots& sl = ws.sl;
        extractSlots(ws, clause, sl);

        auto resolvePin = [&](int fallback) -> int {
            return (sl.pin >= 0) ? sl.pin : fallback;
        };

        auto appendWaitAndOptionalAutoOff = [&](int waitMs, int offPin, bool autoOff) {
            if (waitMs <= 0) return;
            if (waitMs > 300000) waitMs = 300000;
            if (PlanStep* w = addStep()) {
                w->kind = STEP_WAIT;
                w->intent = AI_WAIT_HOLD;
                w->confPct = confPct;
                w->arg1 = waitMs;
                snprintf(w->desc, sizeof(w->desc), "%.1f sn bekle/tut (Ctrl+C ile iptal)", waitMs / 1000.0f);
                snprintf(w->cmd, sizeof(w->cmd), "sleep %.1f", waitMs / 1000.0f);
            }
            if (autoOff && offPin >= 0) {
                if (PlanStep* off = addStep()) {
                    off->kind = STEP_SHELL;
                    off->intent = AI_PIN_LOW;
                    off->confPct = confPct;
                    off->pin = offPin;
                    off->useDac = (offPin == 25 || offPin == 26);
                    if (off->useDac) {
                        snprintf(off->cmd, sizeof(off->cmd), "dac %d stop ; gpio write %d 0", offPin, offPin);
                    } else {
                        snprintf(off->cmd, sizeof(off->cmd), "pwm stop -q %d ; gpio write %d 0", offPin, offPin);
                    }
                    snprintf(off->desc, sizeof(off->desc), "GPIO %d otomatik kapat (LOW)", offPin);
                }
            }
        };

        switch (intent) {
            case AI_LED_ON: {
                ctxPin = ESPIX_LED_PIN;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = ESPIX_LED_PIN;
                    snprintf(st->cmd, sizeof(st->cmd), "gpio write %d 1", ESPIX_LED_PIN);
                    snprintf(st->desc, sizeof(st->desc), "Dahili LED (GPIO %d) AC", ESPIX_LED_PIN);
                }
                if (sl.durMs > 0) appendWaitAndOptionalAutoOff(sl.durMs, ESPIX_LED_PIN, !hasNext);
                break;
            }
            case AI_LED_OFF: {
                int pin = (ci > 0 && ctxPin != ESPIX_LED_PIN && !strstr(ws.norm, "led")) ? ctxPin : ESPIX_LED_PIN;
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "pwm stop -q %d ; gpio write %d 0", pin, pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d KAPAT (LOW)", pin);
                }
                break;
            }
            case AI_LED_BLINK: {
                bool mentionsLed = (strstr(ws.norm, "led") || strstr(ws.norm, "isik") || strstr(ws.norm, "lamba"));
                int pin = mentionsLed ? ESPIX_LED_PIN : ((sl.pin >= 0) ? sl.pin : ((ci > 0) ? ctxPin : gLastPin));
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int cnt = (sl.count > 0 && sl.count <= 50) ? sl.count : 3;
                int bms = (sl.durMs >= 50 && sl.durMs <= 2000) ? sl.durMs : 200;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_BLINK; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->arg1 = cnt; st->arg2 = bms;
                    snprintf(st->cmd, sizeof(st->cmd), "(blink GPIO %d x%d @ %dms)", pin, cnt, bms);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d %d kez acip kapat (%dms)", pin, cnt, bms);
                }
                break;
            }
            case AI_PIN_HIGH: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                if (pin == 1 || pin == 3) {
                    sh.io()->printf("\x1b[1;33m[Uyari]\x1b[0m GPIO %d USB UART0 seri konsol pinidir!\r\n", pin);
                    ws.anyDangerous = true;
                }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "pwm stop -q %d ; gpio write %d 1", pin, pin);
                    const hw::EspPinInfo* info = hw::findPin(pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) HIGH (3.30V)", pin, info ? info->alias : "?");
                }
                if (sl.durMs > 0) appendWaitAndOptionalAutoOff(sl.durMs, pin, !hasNext);
                break;
            }
            case AI_PIN_LOW: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "pwm stop -q %d ; gpio write %d 0", pin, pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d LOW (0V)", pin);
                }
                break;
            }
            case AI_PIN_TOGGLE: {
                int pin = strstr(ws.norm, "led") ? ESPIX_LED_PIN : resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_TOGGLE; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "(toggle GPIO %d)", pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d durumunu ters cevir", pin);
                }
                break;
            }
            case AI_PIN_READ: {
                int pin = resolvePin(ctxPin);
                if (!checkInputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "gpio read %d", pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d dijital oku", pin);
                }
                break;
            }
            case AI_PIN_VOLTAGE: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                if (pin == 1 || pin == 3) {
                    sh.io()->printf("\x1b[1;33m[Uyari]\x1b[0m GPIO %d USB UART0 seri konsol pinidir!\r\n", pin);
                    ws.anyDangerous = true;
                }
                ctxPin = pin;
                float v = (sl.volts >= 0.0f) ? sl.volts : 3.3f;
                if (v > 3.3f) {
                    sh.io()->printf("\x1b[1;33m[Uyari]\x1b[0m ESP32 maks 3.3V verebilir (%.2fV -> 3.30V ile sinirlandi).\r\n", v);
                    v = 3.3f;
                }
                const hw::EspPinInfo* pinfo = hw::findPin(pin);
                bool hasTrueDac = (pinfo && (pinfo->caps & hw::PIN_CAP_DAC));
                // Repeated voltage pulse (e.g., "26. pine 3.3v ver 5 kez") -> pulsed blink!
                if (sl.count > 1 && sl.count <= 50) {
                    int bms = (sl.durMs >= 50 && sl.durMs <= 2000) ? sl.durMs : 250;
                    if (PlanStep* st = addStep()) {
                        st->kind = STEP_BLINK; st->intent = intent; st->confPct = confPct;
                        st->pin = pin; st->useDac = hasTrueDac;
                        st->arg1 = sl.count; st->arg2 = bms;
                        st->arg3 = (int)lroundf((v / 3.3f) * 255.0f);
                        snprintf(st->cmd, sizeof(st->cmd), "(pulse GPIO %d %.2fV x%d)", pin, v, sl.count);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d %d kez %.2fV darbe ver (%dms)", pin, sl.count, v, bms);
                    }
                    break;
                }
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    if (v <= 0.02f) {
                        st->useDac = hasTrueDac;
                        snprintf(st->cmd, sizeof(st->cmd), hasTrueDac ? "dac %d stop ; gpio write %d 0" : "pwm stop -q %d ; gpio write %d 0", pin, pin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d -> 0.00V (LOW)", pin);
                    } else if (hasTrueDac) {
                        int dval = (int)lroundf((v / 3.3f) * 255.0f);
                        if (dval < 0) dval = 0; if (dval > 255) dval = 255;
                        st->useDac = true;
                        st->arg2 = dval;
                        snprintf(st->cmd, sizeof(st->cmd), "dac %d %.2fv", pin, v);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d (DAC%d) -> Gercek %.2fV DC Analog (val %d/255)",
                                 pin, pinfo->dacCh, v, dval);
                    } else if (v >= 3.26f) {
                        snprintf(st->cmd, sizeof(st->cmd), "pwm stop -q %d ; gpio write %d 1", pin, pin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) -> 3.30V (HIGH)", pin, pinfo ? pinfo->alias : "?");
                    } else {
                        int duty = (int)lroundf((v / 3.3f) * 255.0f);
                        if (duty < 1) duty = 1;
                        if (duty > 254) duty = 254;
                        st->arg1 = 5000;
                        st->arg2 = duty;
                        snprintf(st->cmd, sizeof(st->cmd), "pwm %d %d 5000", pin, duty);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) -> ~%.2fV (PWM duty %d/255 = %%%d)",
                                 pin, pinfo ? pinfo->alias : "?", v, duty, (duty * 100) / 255);
                    }
                }
                if (sl.durMs > 0) appendWaitAndOptionalAutoOff(sl.durMs, pin, !hasNext);
                break;
            }
            case AI_PIN_PWM: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int freq = (sl.freqHz >= 10 && sl.freqHz <= 40000) ? sl.freqHz : 5000;
                int duty = 128;
                if (sl.pct >= 0) duty = ((sl.pct > 100 ? 100 : sl.pct) * 255) / 100;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->arg1 = freq; st->arg2 = duty;
                    snprintf(st->cmd, sizeof(st->cmd), "pwm %d %d %d", pin, duty, freq);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d PWM %dHz duty %d/255 (%%%d)",
                             pin, freq, duty, (duty * 100) / 255);
                }
                if (sl.durMs > 0) appendWaitAndOptionalAutoOff(sl.durMs, pin, !hasNext);
                break;
            }
            case AI_PIN_PWM_STOP: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "pwm stop %d", pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d PWM durdur", pin);
                }
                break;
            }
            case AI_PIN_ADC: {
                int pin = (sl.pin >= 0) ? sl.pin : 34;
                if (!checkInputPinSafe(sh, pin)) { f.close(); return false; }
                const hw::EspPinInfo* info = hw::findPin(pin);
                if (info && !(info->caps & hw::PIN_CAP_ADC1)) {
                    if (info->caps & hw::PIN_CAP_ADC2) {
                        sh.io()->printf("\x1b[1;33m[Donanim Uyari]\x1b[0m GPIO %d ADC2 pinidir, Wi-Fi acikken ADC2 okunamaz!\r\n", pin);
                        sh.io()->writeLine("  Wi-Fi ile uyumlu ADC1 pinleri: GPIO 32, 33, 34, 35, 36 (VP), 39 (VN)");
                        f.close();
                        return false;
                    } else {
                        sh.io()->printf("\x1b[1;31m[Guvenlik]\x1b[0m GPIO %d ADC desteklemiyor! ADC1 pinleri: 32,33,34,35,36(VP),39(VN)\r\n", pin);
                        f.close();
                        return false;
                    }
                }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "gpio adc_mv %d", pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) kalibreli ADC1 mV oku (/dev/adc%d)",
                             pin, info ? info->alias : "?", pin);
                }
                break;
            }
            case AI_TONE_PLAY: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int freq = (sl.freqHz >= 50 && sl.freqHz <= 12000) ? sl.freqHz : 440;
                int dur  = (sl.durMs >= 30 && sl.durMs <= 5000) ? sl.durMs : 300;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "tone %d %d %d", pin, freq, dur);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d %dHz %dms bip cal", pin, freq, dur);
                }
                break;
            }
            case AI_I2C_SCAN:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "i2c scan");
                    snprintf(st->desc, sizeof(st->desc), "I2C veriyolu tara");
                }
                break;
            case AI_SCOPE_PIN: {
                int pin = (sl.pin >= 0) ? sl.pin : 34;
                if (!checkInputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "scope %d", pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d canli osiloskop", pin);
                }
                break;
            }
            case AI_IRQ_CMD:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    if (sl.pin >= 0) {
                        if (!checkInputPinSafe(sh, sl.pin)) { f.close(); return false; }
                        ctxPin = sl.pin;
                        snprintf(st->cmd, sizeof(st->cmd), "irq attach %d rising", sl.pin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d donanim kesmesi bagla", sl.pin);
                    } else {
                        snprintf(st->cmd, sizeof(st->cmd), "irq list");
                        snprintf(st->desc, sizeof(st->desc), "Aktif donanim kesmelerini listele");
                    }
                }
                break;
            case AI_WAIT_HOLD: {
                int wms = (sl.durMs > 0) ? sl.durMs : 1000;
                if (wms > 300000) wms = 300000;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_WAIT; st->intent = intent; st->confPct = confPct; st->arg1 = wms;
                    snprintf(st->cmd, sizeof(st->cmd), "sleep %.1f", wms / 1000.0f);
                    snprintf(st->desc, sizeof(st->desc), "%.1f sn bekle/tut (Ctrl+C ile iptal)", wms / 1000.0f);
                }
                break;
            }
            case AI_COND_PIN_IF: {
                int sensorPin = (sl.pin >= 0) ? sl.pin : 0; // GPIO 0 (BOOT button fallback)
                if (!checkInputPinSafe(sh, sensorPin)) { f.close(); return false; }
                bool neg = (strstr(ws.norm, "gelmez") || strstr(ws.norm, "basilmaz") ||
                            strstr(ws.norm, "olmaz") || strstr(ws.norm, "yoksa") ||
                            strstr(ws.norm, "vermez") || strstr(ws.norm, "degil") ||
                            strstr(ws.norm, "dusuk") || strstr(ws.norm, "low") ||
                            strstr(ws.norm, "0 ise") || strstr(ws.norm, "not "));
                CondAction act = parseCondAction(ws.norm);
                int targetPin = (sl.secondPin >= 0) ? sl.secondPin :
                                ((act == CACT_LED_ON || act == CACT_LED_OFF) ? ESPIX_LED_PIN : ctxPin);
                if (!checkOutputPinSafe(sh, targetPin)) { f.close(); return false; }
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_COND_PIN; st->intent = intent; st->confPct = confPct;
                    st->pin = sensorPin; st->targetPin = targetPin;
                    st->expectHigh = !neg; st->condAct = act;
                    const char* actTxt = (act == CACT_STOP_TARGET) ? "durdur (LOW)" :
                                         (act == CACT_HIGH_TARGET) ? "AC (HIGH)" :
                                         (act == CACT_LED_ON) ? "LED AC" :
                                         (act == CACT_LED_OFF) ? "LED KAPAT" : "bip cal";
                    snprintf(st->cmd, sizeof(st->cmd), "if (pin_read(%d)==%d) -> GPIO%d %s",
                             sensorPin, neg ? 0 : 1, targetPin, actTxt);
                    snprintf(st->desc, sizeof(st->desc), "Eger GPIO %d == %s (%s) -> GPIO %d %s",
                             sensorPin, neg ? "LOW" : "HIGH", neg ? "yanit yok" : "sinyal var", targetPin, actTxt);
                }
                break;
            }
            case AI_COND_ADC_IF: {
                int sensorPin = (sl.pin >= 0) ? sl.pin : 34;
                if (!checkInputPinSafe(sh, sensorPin)) { f.close(); return false; }
                int threshMv = (sl.volts >= 0.0f) ? (int)lroundf(sl.volts * 1000.0f) : 1650;
                bool checkAbove = !(strstr(ws.norm, "altind") || strstr(ws.norm, "kucuk") ||
                                    strstr(ws.norm, "dusuk") || strstr(ws.norm, "below"));
                CondAction act = parseCondAction(ws.norm);
                int targetPin = (sl.secondPin >= 0) ? sl.secondPin :
                                ((act == CACT_LED_ON || act == CACT_LED_OFF) ? ESPIX_LED_PIN : ctxPin);
                if (!checkOutputPinSafe(sh, targetPin)) { f.close(); return false; }
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_COND_ADC; st->intent = intent; st->confPct = confPct;
                    st->pin = sensorPin; st->targetPin = targetPin;
                    st->arg1 = threshMv; st->checkAbove = checkAbove; st->condAct = act;
                    snprintf(st->cmd, sizeof(st->cmd), "if (adc_mv(%d) %s %d) -> GPIO%d",
                             sensorPin, checkAbove ? ">=" : "<=", threshMv, targetPin);
                    snprintf(st->desc, sizeof(st->desc), "Eger GPIO %d %s %.2fV -> GPIO %d aksiyonu",
                             sensorPin, checkAbove ? ">=" : "<=", threshMv / 1000.0f, targetPin);
                }
                break;
            }
            case AI_WAIT_UNTIL_PIN: {
                int sensorPin = (sl.pin >= 0) ? sl.pin : 0;
                if (!checkInputPinSafe(sh, sensorPin)) { f.close(); return false; }
                int timeoutMs = (sl.durMs > 0) ? sl.durMs : 15000;
                bool expectHigh = !(strstr(ws.norm, "low") || strstr(ws.norm, "0 olana"));
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_WAIT_PIN; st->intent = intent; st->confPct = confPct;
                    st->pin = sensorPin; st->expectHigh = expectHigh; st->arg2 = timeoutMs;
                    snprintf(st->cmd, sizeof(st->cmd), "wait GPIO%d == %d (max %.1fs)",
                             sensorPin, expectHigh ? 1 : 0, timeoutMs / 1000.0f);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d %s olana kadar bekle (maks %.1fs)",
                             sensorPin, expectHigh ? "HIGH" : "LOW", timeoutMs / 1000.0f);
                }
                break;
            }
            case AI_PWM_FADE: {
                int pin = strstr(ws.norm, "led") ? ESPIX_LED_PIN : resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                bool useDac = (pin == 25 || pin == 26);
                bool down = (strstr(ws.norm, "azalt") || strstr(ws.norm, "sondur") ||
                             strstr(ws.norm, "out") || strstr(ws.norm, "dusur"));
                int startVal = down ? 255 : 0;
                int endVal   = down ? 0   : 255;
                if (sl.volts >= 0.0f && sl.volts2 >= 0.0f) {
                    float v1 = sl.volts > 3.3f ? 3.3f : sl.volts;
                    float v2 = sl.volts2 > 3.3f ? 3.3f : sl.volts2;
                    startVal = (int)lroundf((v1 / 3.3f) * 255.0f);
                    endVal   = (int)lroundf((v2 / 3.3f) * 255.0f);
                } else if (sl.pct >= 0 && sl.pct2 >= 0) {
                    startVal = ((sl.pct > 100 ? 100 : sl.pct) * 255) / 100;
                    endVal   = ((sl.pct2 > 100 ? 100 : sl.pct2) * 255) / 100;
                } else if (sl.hasStartVolt && sl.volts >= 0.0f) {
                    float v1 = sl.volts > 3.3f ? 3.3f : sl.volts;
                    startVal = (int)lroundf((v1 / 3.3f) * 255.0f);
                    endVal   = down ? 0 : 255;
                } else if (sl.volts >= 0.0f) {
                    float v = sl.volts > 3.3f ? 3.3f : sl.volts;
                    int val = (int)lroundf((v / 3.3f) * 255.0f);
                    if (down) { startVal = val; endVal = 0; }
                    else      { startVal = 0;   endVal = val; }
                }
                if (startVal == endVal) {
                    endVal = down ? 0 : 255;
                }
                int fms = (sl.durMs >= 200 && sl.durMs <= 30000) ? sl.durMs : 2000;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_FADE; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->useDac = useDac; st->fadeUp = (endVal >= startVal);
                    st->arg1 = fms; st->arg2 = startVal; st->arg3 = endVal;
                    snprintf(st->cmd, sizeof(st->cmd), "%s_ramp GPIO%d %d->%d (%.1fs)",
                             useDac ? "dac" : "pwm", pin, startVal, endVal, fms / 1000.0f);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) %.2fV -> %.2fV yumusak rampa (%.1fs)",
                             pin, useDac ? "Gercek DAC" : "PWM",
                             startVal * 3.3f / 255.0f, endVal * 3.3f / 255.0f, fms / 1000.0f);
                }
                break;
            }
            case AI_STOP_ALL:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_STOP_ALL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "(stop all active GPIOs/PWM)");
                    snprintf(st->desc, sizeof(st->desc), "Tum aktif cikislari ve PWM kanallarini kes");
                }
                break;
            case AI_CRON_ADD: {
                int sec = (sl.durMs >= 1000) ? (sl.durMs / 1000) : 5;
                char subCmd[48] = "free -h";
                if (strstr(ws.norm, "i2c")) strcpy(subCmd, "i2c scan");
                else if (strstr(ws.norm, "oku") || strstr(ws.norm, "volt") || strstr(ws.norm, "adc")) {
                    int p = (sl.pin >= 0) ? sl.pin : 34;
                    snprintf(subCmd, sizeof(subCmd), "gpio adc %d", p);
                } else if (strstr(ws.norm, "sistem")) strcpy(subCmd, "uptime");
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "cron add %d %s", sec, subCmd);
                    snprintf(st->desc, sizeof(st->desc), "Her %d sn: '%s' cron gorevi ekle", sec, subCmd);
                }
                break;
            }
            case AI_SYS_MEM:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "free -h"); strcpy(st->desc, "RAM kullanimi");
                }
                break;
            case AI_SYS_DISK:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "df"); strcpy(st->desc, "LittleFS depolama kullanimi");
                }
                break;
            case AI_SYS_TASKS:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "ps"); strcpy(st->desc, "Calisan FreeRTOS gorevleri");
                }
                break;
            case AI_SYS_INFO:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "sysinfo"); strcpy(st->desc, "Donanim ve sistem ozeti");
                }
                break;
            case AI_SYS_UPTIME:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "uptime && date"); strcpy(st->desc, "Calisma suresi ve saat");
                }
                break;
            case AI_SYS_DMESG:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "dmesg"); strcpy(st->desc, "Cekirdek kayitlari");
                }
                break;
            case AI_SYS_REBOOT:
                ws.anyDangerous = true;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->dangerous = true;
                    strcpy(st->cmd, "reboot"); strcpy(st->desc, "ESP32 yeniden baslat");
                }
                break;
            case AI_SYS_SLEEP:
                ws.anyDangerous = true;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->dangerous = true;
                    strcpy(st->cmd, "poweroff"); strcpy(st->desc, "ESP32 derin uykuya gec");
                }
                break;
            case AI_NET_STATUS:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "ifconfig"); strcpy(st->desc, "Wi-Fi, IP ve E-SSH durumu");
                }
                break;
            case AI_NET_SCAN:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "wifi scan"); strcpy(st->desc, "Wi-Fi aglarini tara");
                }
                break;
            case AI_NET_PING:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "ping %s", sl.host[0] ? sl.host : "1.1.1.1");
                    strcpy(st->desc, "ICMP baglanti testi");
                }
                break;
            case AI_NET_NTP:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "ntp"); strcpy(st->desc, "Saat NTP senkronizasyonu");
                }
                break;
            case AI_VNC_STATUS:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "vnc status"); strcpy(st->desc, "VNC masaustu durumu");
                }
                break;
            case AI_VNC_START:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "vnc start"); strcpy(st->desc, "VNC masaustu baslat");
                }
                break;
            case AI_VNC_STOP:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "vnc stop"); strcpy(st->desc, "VNC masaustu durdur");
                }
                break;
            case AI_FS_LIST:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "ls -l"); strcpy(st->desc, "Dizin listesi");
                }
                break;
            case AI_CRON_JOBS:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "cron list && jobs"); strcpy(st->desc, "Cron ve arka plan gorevleri");
                }
                break;
            case AI_DAC_SET: {
                int pin = (sl.pin == 26) ? 26 : 25;
                if (strstr(ws.norm, "dac2")) pin = 26;
                ctxPin = pin;
                bool stopDac = (strstr(ws.norm, "kapat") || strstr(ws.norm, "durdur") || strstr(ws.norm, "stop"));
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    if (stopDac) {
                        snprintf(st->cmd, sizeof(st->cmd), "dac %d stop", pin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d (DAC%d) durdur", pin, pin == 25 ? 1 : 2);
                    } else {
                        float v = (sl.volts >= 0.0f) ? sl.volts : 1.65f;
                        if (v > 3.3f) {
                            sh.io()->printf("\x1b[1;33m[Uyari]\x1b[0m DAC maks 3.3V verebilir (%.2fV -> 3.30V).\r\n", v);
                            v = 3.3f;
                        }
                        int dval = (int)lroundf((v / 3.3f) * 255.0f);
                        if (dval < 0) dval = 0; if (dval > 255) dval = 255;
                        st->useDac = true;
                        st->arg2 = dval;
                        snprintf(st->cmd, sizeof(st->cmd), "dac %d %.2fv", pin, v);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d (DAC%d) gercek %.2fV analog DC cikis (val %d/255)",
                                 pin, pin == 25 ? 1 : 2, v, dval);
                    }
                }
                if (!stopDac && sl.durMs > 0) appendWaitAndOptionalAutoOff(sl.durMs, pin, !hasNext);
                break;
            }
            case AI_TOUCH_READ: {
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    if (sl.pin >= 0 && hw::findPin(sl.pin) && hw::findPin(sl.pin)->touchCh >= 0) {
                        ctxPin = sl.pin;
                        snprintf(st->cmd, sizeof(st->cmd), "tsense %d", sl.pin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d (T%d) kapasitif dokunma oku (/dev/touch%d)",
                                 sl.pin, hw::findPin(sl.pin)->touchCh, hw::findPin(sl.pin)->touchCh);
                    } else {
                        strcpy(st->cmd, "tsense");
                        strcpy(st->desc, "Tum kapasitif dokunmatik kanallari (T0..T9) oku");
                    }
                }
                break;
            }
            case AI_PIN_INFO: {
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    if (sl.pin >= 0) {
                        snprintf(st->cmd, sizeof(st->cmd), "pinout %d", sl.pin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d donanim yetenekleri ve /dev/ bilgisi", sl.pin);
                    } else if (strstr(ws.norm, "adc")) {
                        strcpy(st->cmd, "echo ADC1 Wi-Fi uyumlu: GPIO 32, 33, 34, 35, 36-VP, 39-VN");
                        strcpy(st->desc, "Wi-Fi uyumlu ADC1 pin listesi");
                    } else if (strstr(ws.norm, "dac")) {
                        strcpy(st->cmd, "echo Gercek 8-bit Analog DAC: GPIO 25 /dev/dac1 ve GPIO 26 /dev/dac2");
                        strcpy(st->desc, "Gercek Analog DAC pin listesi");
                    } else if (strstr(ws.norm, "dokun") || strstr(ws.norm, "touch")) {
                        strcpy(st->cmd, "tsense");
                        strcpy(st->desc, "Kapasitif dokunmatik pinler (T0..T9)");
                    } else if (strstr(ws.norm, "sadece giris") || strstr(ws.norm, "input")) {
                        strcpy(st->cmd, "echo Sadece giris pinleri: GPIO 34, 35, 36-VP, 39-VN");
                        strcpy(st->desc, "Sadece giris pin listesi");
                    } else if (strstr(ws.norm, "yasak") || strstr(ws.norm, "flash")) {
                        strcpy(st->cmd, "echo Yasakli SPI Flash pinleri: GPIO 6, 7, 8, 9, 10, 11");
                        strcpy(st->desc, "Engelli SPI Flash pinleri");
                    } else if (strstr(ws.norm, "i2c")) {
                        strcpy(st->cmd, "echo Varsayilan I2C: SDA=GPIO21 /dev/sda, SCL=GPIO22 /dev/scl");
                        strcpy(st->desc, "I2C pinleri");
                    } else if (strstr(ws.norm, "spi")) {
                        strcpy(st->cmd, "echo VSPI: MOSI=23, MISO=19, SCK=18, SS=5");
                        strcpy(st->desc, "SPI pinleri");
                    } else {
                        strcpy(st->cmd, "pinout");
                        strcpy(st->desc, "Tum ESP32 pin haritasi (/dev/pinout)");
                    }
                }
                break;
            }
            case AI_DEV_LIST:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "ls /dev");
                    strcpy(st->desc, "Tum /dev/ donanim aygitlarini listele");
                }
                break;
            case AI_WAVE_GEN: {
                int wtype = 0; // 0=sine, 1=triangle, 2=sawtooth, 3=square
                if (strstr(ws.norm, "ucgen") || strstr(ws.norm, "tri")) wtype = 1;
                else if (strstr(ws.norm, "testere") || strstr(ws.norm, "saw")) wtype = 2;
                else if (strstr(ws.norm, "kare") || strstr(ws.norm, "square")) wtype = 3;
                int pin = (sl.pin >= 0) ? sl.pin : ((wtype == 3) ? ctxPin : 25);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int dur = (sl.durMs >= 300 && sl.durMs <= 30000) ? sl.durMs : 5000;
                // Frequency / speed for analog DAC waveforms (mHz or stepUs)
                int freq = sl.freqHz;
                const char* speedLbl = "normal (~2Hz)";
                int stepUs = 8000; // default ~2 Hz (64 * 8ms = 512ms/cycle — clearly visible on LED!)
                if (wtype == 3) {
                    if (freq < 10) freq = 1000;
                    speedLbl = "PWM";
                } else if (freq >= 1 && freq <= 500) {
                    stepUs = 1000000 / (freq * 64);
                    if (stepUs < 50) stepUs = 50;
                    speedLbl = "ozel Hz";
                } else if (strstr(ws.norm, "cok yavas") || strstr(ws.norm, "asiri yavas")) {
                    stepUs = 32000; // ~0.49 Hz (2.05 sec/cycle — very slow breathing sine!)
                    speedLbl = "cok yavas (~0.5Hz)";
                } else if (strstr(ws.norm, "yavas") || strstr(ws.norm, "slow")) {
                    stepUs = 16000; // ~1.0 Hz (1.0 sec/cycle)
                    speedLbl = "yavas (~1Hz)";
                } else if (strstr(ws.norm, "cok hizli")) {
                    stepUs = 150;   // ~104 Hz
                    speedLbl = "cok hizli (~100Hz)";
                } else if (strstr(ws.norm, "hizli") || strstr(ws.norm, "fast")) {
                    stepUs = 1000;  // ~15 Hz
                    speedLbl = "hizli (~15Hz)";
                }
                const char* wnames[] = {"Sinus", "Ucgen", "Testere", "Kare"};
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_WAVE; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->useDac = (pin == 25 || pin == 26);
                    st->arg1 = wtype; st->arg2 = dur; st->arg3 = (wtype == 3) ? freq : stepUs;
                    snprintf(st->cmd, sizeof(st->cmd), "wave %s GPIO%d %.1fs (%s)", wnames[wtype], pin, dur / 1000.0f, speedLbl);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) %s dalga — %s (%.1fs)",
                             pin, st->useDac ? "Gercek DAC" : "PWM", wnames[wtype], speedLbl, dur / 1000.0f);
                }
                break;
            }
            case AI_SERVO_SET: {
                int pin = resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int deg = (sl.degrees >= 0) ? sl.degrees : (strstr(ws.norm, "ortala") ? 90 : 90);
                if (deg > 180) deg = 180;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->arg1 = deg;
                    snprintf(st->cmd, sizeof(st->cmd), "servo %d %d", pin, deg);
                    snprintf(st->desc, sizeof(st->desc), "Servo GPIO %d -> %d derece (50Hz)", pin, deg);
                }
                break;
            }
            case AI_PULSE_MEASURE: {
                bool ultrasonic = (strstr(ws.norm, "mesafe") || strstr(ws.norm, "ultrason") ||
                                   strstr(ws.norm, "sr04") || strstr(ws.norm, "trig") || strstr(ws.norm, "distance"));
                int trigPin = (sl.pin >= 0) ? sl.pin : 5;
                int echoPin = (sl.secondPin >= 0) ? sl.secondPin : (ultrasonic ? 18 : trigPin);
                if (!checkInputPinSafe(sh, echoPin)) { f.close(); return false; }
                if (ultrasonic && !checkOutputPinSafe(sh, trigPin)) { f.close(); return false; }
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_PULSE; st->intent = intent; st->confPct = confPct;
                    st->pin = trigPin; st->targetPin = echoPin; st->arg1 = ultrasonic ? 1 : 0;
                    if (ultrasonic) {
                        snprintf(st->cmd, sizeof(st->cmd), "hc-sr04 trig=%d echo=%d", trigPin, echoPin);
                        snprintf(st->desc, sizeof(st->desc), "HC-SR04 ultrasonik mesafe olc (TRIG=%d, ECHO=%d)", trigPin, echoPin);
                    } else {
                        snprintf(st->cmd, sizeof(st->cmd), "pulse_in GPIO%d", echoPin);
                        snprintf(st->desc, sizeof(st->desc), "GPIO %d darbe genisligi (us) olc", echoPin);
                    }
                }
                break;
            }
            case AI_PIN_MONITOR: {
                int pin = (sl.pin >= 0) ? sl.pin : 34;
                if (!checkInputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int dur = (sl.durMs >= 500 && sl.durMs <= 60000) ? sl.durMs : 5000;
                int mode = 0; // 0=ADC1, 1=Touch, 2=Digital
                const hw::EspPinInfo* info = hw::findPin(pin);
                if (strstr(ws.norm, "dokun") || strstr(ws.norm, "touch")) mode = 1;
                else if (info && (info->caps & hw::PIN_CAP_ADC1)) mode = 0;
                else mode = 2;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_MONITOR; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->arg1 = dur; st->arg2 = mode;
                    snprintf(st->cmd, sizeof(st->cmd), "monitor GPIO%d %.1fs", pin, dur / 1000.0f);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d canli %s izleme (%.1fs, Ctrl+C ile dur)",
                             pin, mode == 0 ? "ADC1 mV" : (mode == 1 ? "Touch" : "dijital"), dur / 1000.0f);
                }
                break;
            }
            case AI_FILE_CAT: {
                const char* fp = sl.filePath[0] ? sl.filePath : "/etc/motd";
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "cat %s", fp);
                    snprintf(st->desc, sizeof(st->desc), "Dosyayi oku: %s", fp);
                }
                break;
            }
            case AI_FILE_CREATE: {
                const char* fp = sl.filePath[0] ? sl.filePath : "/root/yeni.txt";
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "touch %s", fp);
                    snprintf(st->desc, sizeof(st->desc), "Dosya olustur: %s", fp);
                }
                break;
            }
            case AI_FILE_DELETE: {
                const char* fp = sl.filePath[0] ? sl.filePath : "";
                if (!fp[0]) {
                    sh.io()->writeLine("  Silinecek dosya adini belirtin (ornek: test.txt dosyasini sil)");
                    f.close(); return false;
                }
                ws.anyDangerous = true;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->dangerous = true;
                    snprintf(st->cmd, sizeof(st->cmd), "rm %s", fp);
                    snprintf(st->desc, sizeof(st->desc), "Dosyayi sil: %s", fp);
                }
                break;
            }
            case AI_CRON_CLEAR:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    strcpy(st->cmd, "cron clear");
                    strcpy(st->desc, "Tum zamanlanmis cron gorevlerini temizle");
                }
                break;
            case AI_PWM_BREATHE: {
                bool mentionsLed = (strstr(ws.norm, "led") || strstr(ws.norm, "isik"));
                int pin = mentionsLed ? ESPIX_LED_PIN : resolvePin(ctxPin);
                if (!checkOutputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                int dur = (sl.durMs >= 1000 && sl.durMs <= 30000) ? sl.durMs : 5000;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_BREATHE; st->intent = intent; st->confPct = confPct;
                    st->pin = pin; st->useDac = (pin == 25 || pin == 26); st->arg1 = dur;
                    snprintf(st->cmd, sizeof(st->cmd), "breathe GPIO%d %.1fs", pin, dur / 1000.0f);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d (%s) nefes alma efekti (%.1fs)",
                             pin, st->useDac ? "Gercek DAC" : "PWM", dur / 1000.0f);
                }
                break;
            }
            case AI_I2C_READ_REG: {
                int addr = (sl.hexAddr > 0 && sl.hexAddr < 128) ? sl.hexAddr : 0x68;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct;
                    snprintf(st->cmd, sizeof(st->cmd), "i2c read 0x%02X 0x00 4", addr);
                    snprintf(st->desc, sizeof(st->desc), "I2C cihaz 0x%02X register 0x00 oku", addr);
                }
                break;
            }
            case AI_WIFI_AP_MODE:
                ws.anyDangerous = true;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_SHELL; st->intent = intent; st->confPct = confPct; st->dangerous = true;
                    strcpy(st->cmd, "wifi ap EspixOS espix1234");
                    strcpy(st->desc, "ESP32 Wi-Fi Hotspot (AP) moduna gec");
                }
                break;
            case AI_PIN_TEST: {
                int pin = resolvePin(ctxPin);
                if (!checkInputPinSafe(sh, pin)) { f.close(); return false; }
                ctxPin = pin;
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_PIN_TEST; st->intent = intent; st->confPct = confPct; st->pin = pin;
                    snprintf(st->cmd, sizeof(st->cmd), "selftest GPIO%d", pin);
                    snprintf(st->desc, sizeof(st->desc), "GPIO %d donanim tanilama testi", pin);
                }
                break;
            }
            case AI_GREET_HELP:
            default:
                if (PlanStep* st = addStep()) {
                    st->kind = STEP_GREET; st->intent = intent; st->confPct = confPct;
                    strcpy(st->desc, "Yardim / tanitim");
                }
                break;
        }
    }

    f.close();
    gLastPin = ctxPin;
    return ws.stepCount > 0;
}

// ---------------- Standalone Mini-C Code Generator (--code) ----------------

static int generateMiniCScript(Shell& sh, const AiWorkspace& ws) {
    String code;
    code += "#include <stdio.h>\n";
    code += "// Espix-AI v0.4.6 tarafindan otomatik uretildi\n\n";
    code += "int main() {\n";
    for (int i = 0; i < ws.stepCount; i++) {
        const PlanStep& st = ws.steps[i];
        char line[192];
        if (st.kind == STEP_SHELL) {
            if (st.intent == AI_SERVO_SET) {
                snprintf(line, sizeof(line), "  servo(%d, %d);\n", st.pin, st.arg1);
                code += line;
            } else if (st.useDac && (st.intent == AI_PIN_VOLTAGE || st.intent == AI_DAC_SET)) {
                if (strstr(st.cmd, "stop") || strstr(st.cmd, " 0")) {
                    snprintf(line, sizeof(line), "  dac_stop(%d);\n  gpio_write(%d, 0);\n", st.pin, st.pin);
                } else {
                    snprintf(line, sizeof(line), "  dac(%d, %d); // ~%.2fV gercek analog DC\n",
                             st.pin, st.arg2, st.arg2 * 3.3f / 255.0f);
                }
                code += line;
            } else if (st.intent == AI_LED_ON || st.intent == AI_PIN_HIGH ||
                       (st.intent == AI_PIN_VOLTAGE && strstr(st.cmd, "write") && strstr(st.cmd, " 1"))) {
                snprintf(line, sizeof(line), "  gpio_write(%d, 1);\n", st.pin);
                code += line;
            } else if (st.intent == AI_LED_OFF || st.intent == AI_PIN_LOW ||
                       (st.intent == AI_PIN_VOLTAGE && strstr(st.cmd, " 0"))) {
                if (st.pin == 25 || st.pin == 26) {
                    snprintf(line, sizeof(line), "  dac_stop(%d);\n  gpio_write(%d, 0);\n", st.pin, st.pin);
                } else {
                    snprintf(line, sizeof(line), "  pwm_stop(%d);\n  gpio_write(%d, 0);\n", st.pin, st.pin);
                }
                code += line;
            } else if (st.intent == AI_PIN_VOLTAGE || st.intent == AI_PIN_PWM) {
                snprintf(line, sizeof(line), "  pwm(%d, %d, %d);\n",
                         st.pin, st.arg2 > 0 ? st.arg2 : 128, st.arg1 > 0 ? st.arg1 : 5000);
                code += line;
            } else if (st.intent == AI_PIN_ADC) {
                snprintf(line, sizeof(line), "  printf(\"GPIO%d = %%d mV\\n\", adc_mv(%d));\n", st.pin, st.pin);
                code += line;
            } else if (st.intent == AI_TOUCH_READ && st.pin >= 0) {
                snprintf(line, sizeof(line), "  printf(\"Touch GPIO%d = %%d\\n\", touch_read(%d));\n", st.pin, st.pin);
                code += line;
            } else if (st.intent == AI_PIN_READ) {
                snprintf(line, sizeof(line), "  printf(\"GPIO%d = %%d\\n\", gpio_read(%d));\n", st.pin, st.pin);
                code += line;
            } else {
                snprintf(line, sizeof(line), "  printf(\"[adim %d] %s\\n\");\n", i + 1, st.desc);
                code += line;
            }
        } else if (st.kind == STEP_WAIT) {
            snprintf(line, sizeof(line), "  sleep(%d);\n", st.arg1);
            code += line;
        } else if (st.kind == STEP_FADE) {
            int steps = 50;
            int stepMs = st.arg1 / steps;
            if (stepMs < 10) stepMs = 10;
            int diff = st.arg3 - st.arg2;
            snprintf(line, sizeof(line),
                     "  for (int s = 0; s <= %d; s++) {\n    int v = %d + (s * %d) / %d;\n    %s(%d, v%s);\n    sleep(%d);\n  }\n",
                     steps, st.arg2, diff, steps,
                     st.useDac ? "dac" : "pwm", st.pin, st.useDac ? "" : ", 5000", stepMs);
            code += line;
        } else if (st.kind == STEP_TOGGLE) {
            snprintf(line, sizeof(line), "  gpio_write(%d, 1 - gpio_read(%d));\n", st.pin, st.pin);
            code += line;
        } else if (st.kind == STEP_BLINK) {
            snprintf(line, sizeof(line),
                     "  for (int i = 0; i < %d; i++) { gpio_write(%d, 1); sleep(%d); gpio_write(%d, 0); sleep(%d); }\n",
                     st.arg1, st.pin, st.arg2, st.pin, st.arg2);
            code += line;
        } else if (st.kind == STEP_COND_PIN) {
            snprintf(line, sizeof(line), "  if (gpio_read(%d) == %d) {\n", st.pin, st.expectHigh ? 1 : 0);
            code += line;
            if (st.condAct == CACT_STOP_TARGET) {
                snprintf(line, sizeof(line), "    %s(%d); gpio_write(%d, 0);\n",
                         (st.targetPin == 25 || st.targetPin == 26) ? "dac_stop" : "pwm_stop",
                         st.targetPin, st.targetPin);
            } else if (st.condAct == CACT_LED_ON || st.condAct == CACT_HIGH_TARGET) {
                snprintf(line, sizeof(line), "    gpio_write(%d, 1);\n", st.targetPin);
            } else if (st.condAct == CACT_LED_OFF) {
                snprintf(line, sizeof(line), "    gpio_write(%d, 0);\n", st.targetPin);
            } else {
                snprintf(line, sizeof(line), "    tone(%d, 440, 300);\n", st.targetPin);
            }
            code += line;
            code += "  }\n";
        } else if (st.kind == STEP_COND_ADC) {
            snprintf(line, sizeof(line), "  if (adc_mv(%d) %s %d) {\n    gpio_write(%d, %d);\n  }\n",
                     st.pin, st.checkAbove ? ">=" : "<=", st.arg1,
                     st.targetPin, (st.condAct == CACT_STOP_TARGET || st.condAct == CACT_LED_OFF) ? 0 : 1);
            code += line;
        }
    }
    code += "  return 0;\n}\n";

    const char* outPath = "/root/ai_prog.c";
    vfs.writeFile(outPath, (const uint8_t*)code.c_str(), code.length(), false);
    sh.io()->printf("\x1b[1;32m[AI Kod Uretildi]\x1b[0m %s (%u B)\r\n", outPath, (unsigned)code.length());
    sh.io()->writeLine("----------------------------------------");
    for (size_t i = 0; i < code.length(); i++) {
        if (code[i] == '\n') sh.io()->writeStr("\r\n");
        else { uint8_t b = (uint8_t)code[i]; sh.io()->writeBytes(&b, 1); }
    }
    sh.io()->writeLine("----------------------------------------");
    sh.io()->writeLine("Derlemek icin: ecc /root/ai_prog.c && ai_prog");
    return 0;
}

// ---------------- Confirmation & Multi-Step Execution ----------------

static bool askConfirm(Shell& sh, const char* prompt) {
    if (!sh.rawIo()->isInteractive()) return false;
    sh.io()->printf("%s [E/h] ", prompt);
    while (sh.rawIo()->isConnected()) {
        int c = sh.rawIo()->readByte(200);
        if (c == -1) continue;
        if (c == -2 || c == 0x03) { sh.io()->writeLine("iptal"); return false; }
        if (c == '\r' || c == '\n' || c == 'e' || c == 'E' || c == 'y' || c == 'Y') {
            sh.io()->writeLine("e"); return true;
        }
        if (c == 'h' || c == 'H' || c == 'n' || c == 'N') {
            sh.io()->writeLine("h"); return false;
        }
    }
    return false;
}

static void runCondAction(Shell& sh, CondAction act, int targetPin) {
    if (act == CACT_STOP_TARGET) {
        hw::pwmStop(targetPin);
        pinMode(targetPin, OUTPUT);
        digitalWrite(targetPin, LOW);
        sh.io()->printf("  -> GPIO %d durduruldu (LOW / 0V).\r\n", targetPin);
    } else if (act == CACT_HIGH_TARGET || act == CACT_LED_ON) {
        hw::pwmStop(targetPin);
        pinMode(targetPin, OUTPUT);
        digitalWrite(targetPin, HIGH);
        trackActivePin(targetPin);
        sh.io()->printf("  -> GPIO %d ACILDI (HIGH / 3.3V).\r\n", targetPin);
    } else if (act == CACT_LED_OFF) {
        hw::pwmStop(targetPin);
        pinMode(targetPin, OUTPUT);
        digitalWrite(targetPin, LOW);
        sh.io()->printf("  -> GPIO %d KAPATILDI (LOW).\r\n", targetPin);
    } else if (act == CACT_BEEP) {
        hw::tonePlay(targetPin, 440, 300);
        sh.io()->printf("  -> GPIO %d uzerinden bip calindi.\r\n", targetPin);
    }
}

static int executeAiPrompt(Shell& sh, const char* prompt, bool autoYes, bool codeOnly) {
    std::unique_ptr<AiWorkspace> ws(new AiWorkspace());
    if (!ws) { sh.io()->writeLine("ai: bellek yetersiz"); return 1; }

    normalizeText(prompt, ws->norm, sizeof(ws->norm));
    if (ws->norm[0] == '\0') return 0;

    // 1. Check user-taught custom rules first
    char taughtCmd[128];
    if (!codeOnly && findTaughtRule(ws->norm, taughtCmd, sizeof(taughtCmd))) {
        sh.io()->printf("\x1b[1;35m[AI Ogretilmis]\x1b[0m -> \x1b[1;33m%s\x1b[0m\r\n", taughtCmd);
        ws.reset();
        if (autoYes || askConfirm(sh, "  Calistirilsin mi?")) return sh.execLine(taughtCmd);
        return 0;
    }

    // 2. Build multi-step neural plan
    if (!buildPlan(sh, *ws, prompt)) return 1;

    if (ws->stepCount == 1 && ws->steps[0].kind == STEP_GREET) {
        sh.io()->printf("\x1b[1;36m[Espix-AI v0.4.6 | %lums | %%%u]\x1b[0m Merhaba! 2.14M parametreli offline Edge-AI hazir.\r\n",
                        (unsigned long)ws->totalMs, (unsigned)ws->steps[0].confPct);
        sh.io()->writeLine("  Ornekler:");
        sh.io()->writeLine("    ai ledi 10 saniye yak sonra sondur");
        sh.io()->writeLine("    ai 4. pinden 3.3v ver 3 saniye tut sonra 15. pine bagli butondan yanit gelmezse durdur");
        sh.io()->writeLine("    ai 34. pin 2v ustundeyse ledi yak");
        sh.io()->writeLine("    ai 4. pini yavasca arttir | ai --code \"...\"");
        sh.io()->writeLine("    ai teach \"salonu yak\" \"gpio write 4 1\"");
        return 0;
    }

    // Print plan preview
    if (ws->stepCount == 1) {
        const PlanStep& st = ws->steps[0];
        sh.io()->printf("\x1b[1;36m[AI %lums | %%%u | %s]\x1b[0m %s\r\n",
                        (unsigned long)ws->totalMs, (unsigned)st.confPct, kIntentNames[st.intent], st.desc);
        sh.io()->printf("  Komut: \x1b[1;33m%s\x1b[0m\r\n", st.cmd);
    } else {
        sh.io()->printf("\x1b[1;36m[AI Plan | %d adim | %lums]\x1b[0m\r\n",
                        ws->stepCount, (unsigned long)ws->totalMs);
        for (int i = 0; i < ws->stepCount; i++) {
            const PlanStep& st = ws->steps[i];
            sh.io()->printf("  \x1b[1;32m%d.\x1b[0m [%s %%%u] %s\r\n",
                            i + 1, kIntentNames[st.intent], (unsigned)st.confPct, st.desc);
        }
    }

    if (codeOnly) {
        return generateMiniCScript(sh, *ws);
    }

    if (ws->anyLowConf) {
        sh.io()->writeLine("  \x1b[1;33m(Dusuk guven — onayiniz gerekiyor)\x1b[0m");
        autoYes = false;
    }
    if (ws->anyDangerous) autoYes = false;

    if (!autoYes && !askConfirm(sh, "  Calistirilsin mi?")) return 0;

    // Copy compact step array to tiny heap block and free large AiWorkspace BEFORE running shell!
    int nSteps = ws->stepCount;
    std::unique_ptr<PlanStep[]> plan(new PlanStep[nSteps]);
    if (!plan) { sh.io()->writeLine("ai: bellek yetersiz"); return 1; }
    memcpy(plan.get(), ws->steps, sizeof(PlanStep) * nSteps);
    ws.reset();

    int rc = 0;
    for (int i = 0; i < nSteps; i++) {
        const PlanStep& st = plan[i];
        if (nSteps > 1) {
            sh.io()->printf("\x1b[90m[Adim %d/%d]\x1b[0m %s\r\n", i + 1, nSteps, st.desc);
        }
        switch (st.kind) {
            case STEP_SHELL:
                if (st.intent == AI_LED_ON || st.intent == AI_PIN_HIGH ||
                    st.intent == AI_PIN_VOLTAGE || st.intent == AI_PIN_PWM) {
                    trackActivePin(st.pin);
                }
                rc = sh.execLine(st.cmd);
                break;

            case STEP_WAIT:
                if (!interruptibleWaitMs(sh, st.arg1)) return 130;
                break;

            case STEP_BLINK: {
                hw::pwmStop(st.pin);
                if (st.pin == 25 || st.pin == 26) hw::dacStop(st.pin);
                int hiVal = (st.arg3 > 0 && st.arg3 < 255) ? st.arg3 : 255;
                bool dacPulse = (st.useDac && hiVal < 255);
                if (!dacPulse) pinMode(st.pin, OUTPUT);
                trackActivePin(st.pin);
                for (int k = 0; k < st.arg1; k++) {
                    if (dacPulse) hw::dacSet(st.pin, (uint8_t)hiVal);
                    else digitalWrite(st.pin, HIGH);
                    if (!interruptibleWaitMs(sh, st.arg2)) {
                        if (dacPulse) hw::dacStop(st.pin); else digitalWrite(st.pin, LOW);
                        return 130;
                    }
                    if (dacPulse) hw::dacSet(st.pin, 0);
                    else digitalWrite(st.pin, LOW);
                    if (!interruptibleWaitMs(sh, st.arg2)) return 130;
                }
                if (dacPulse) { hw::dacStop(st.pin); pinMode(st.pin, OUTPUT); digitalWrite(st.pin, LOW); }
                sh.io()->printf("  -> GPIO %d %d kez acilip kapandi.\r\n", st.pin, st.arg1);
                break;
            }

            case STEP_TOGGLE: {
                hw::pwmStop(st.pin);
                int cur = digitalRead(st.pin);
                pinMode(st.pin, OUTPUT);
                digitalWrite(st.pin, cur ? LOW : HIGH);
                trackActivePin(st.pin);
                sh.io()->printf("  -> GPIO %d: %d -> %d\r\n", st.pin, cur, cur ? 0 : 1);
                break;
            }

            case STEP_FADE: {
                trackActivePin(st.pin);
                int steps = 50;
                int slice = st.arg1 / steps;
                if (slice < 10) slice = 10;
                int startV = st.arg2, endV = st.arg3;
                for (int s = 0; s <= steps; s++) {
                    int v = startV + ((endV - startV) * s) / steps;
                    if (v < 0) v = 0; if (v > 255) v = 255;
                    if (st.useDac) hw::dacSet(st.pin, (uint8_t)v);
                    else hw::pwmSet(st.pin, (uint8_t)v, 5000);
                    if (!interruptibleWaitMs(sh, slice)) {
                        if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                        return 130;
                    }
                }
                if (endV == 0) {
                    if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                    pinMode(st.pin, OUTPUT); digitalWrite(st.pin, LOW);
                }
                sh.io()->printf("  -> GPIO %d (%s) %.2fV -> %.2fV rampa tamamlandi.\r\n",
                                st.pin, st.useDac ? "DAC" : "PWM",
                                startV * 3.3f / 255.0f, endV * 3.3f / 255.0f);
                break;
            }

            case STEP_BREATHE: {
                trackActivePin(st.pin);
                uint32_t t0 = millis();
                int ph = 0;
                while ((int)(millis() - t0) < st.arg1) {
                    float ang = (ph * 6.2831853f) / 64.0f;
                    uint8_t val = (uint8_t)(127.5f - 127.5f * cosf(ang));
                    if (st.useDac) hw::dacSet(st.pin, val);
                    else hw::pwmSet(st.pin, val, 5000);
                    ph = (ph + 1) & 63;
                    if (!interruptibleWaitMs(sh, 28)) {
                        if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                        return 130;
                    }
                }
                if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                pinMode(st.pin, OUTPUT); digitalWrite(st.pin, LOW);
                sh.io()->printf("  -> GPIO %d nefes alma efekti tamamlandi.\r\n", st.pin);
                break;
            }

            case STEP_PIN_TEST: {
                const hw::EspPinInfo* info = hw::findPin(st.pin);
                if (!info) { sh.io()->printf("  GPIO %d gecersiz.\r\n", st.pin); break; }
                sh.io()->printf("  [Test] GPIO %u (%s) — %s\r\n", info->gpio, info->alias, info->note);
                if (info->caps & hw::PIN_CAP_ADC1) {
                    int mv = hw::adcReadMv(st.pin);
                    sh.io()->printf("    ADC1: %d mV (%.2fV)\r\n", mv, mv / 1000.0f);
                }
                if (info->touchCh >= 0) {
                    sh.io()->printf("    Touch T%d: %d\r\n", info->touchCh, hw::touchReadPin(st.pin));
                }
                if ((info->caps & hw::PIN_CAP_OUT) && st.pin != 1 && st.pin != 3) {
                    if (info->caps & hw::PIN_CAP_DAC) {
                        sh.io()->writeLine("    DAC test: 0V -> 1.65V -> 3.30V -> 0V...");
                        hw::dacSet(st.pin, 128); vTaskDelay(pdMS_TO_TICKS(300));
                        hw::dacSet(st.pin, 255); vTaskDelay(pdMS_TO_TICKS(300));
                        hw::dacStop(st.pin);
                    } else {
                        sh.io()->writeLine("    Dijital test: HIGH -> LOW...");
                        pinMode(st.pin, OUTPUT);
                        digitalWrite(st.pin, HIGH); vTaskDelay(pdMS_TO_TICKS(250));
                        digitalWrite(st.pin, LOW);
                    }
                }
                sh.io()->printf("  -> GPIO %d testi tamamlandi.\r\n", st.pin);
                break;
            }

            case STEP_WAVE: {
                trackActivePin(st.pin);
                uint32_t t0 = millis();
                if (st.arg1 == 3) {
                    // Square wave via hardware LEDC PWM
                    hw::pwmSet(st.pin, 128, (uint32_t)st.arg3);
                    bool ok = interruptibleWaitMs(sh, st.arg2);
                    hw::pwmStop(st.pin);
                    if (!ok) return 130;
                } else {
                    // Sine / Triangle / Sawtooth via real 8-bit DAC (or PWM) with speed control!
                    int stepUs = (st.arg3 >= 50) ? st.arg3 : 8000;
                    uint32_t ph = 0;
                    while ((int)(millis() - t0) < st.arg2) {
                        uint8_t val = 0;
                        uint8_t idx = (uint8_t)(ph & 63);
                        if (st.arg1 == 0) {
                            float ang = (idx * 6.2831853f) / 64.0f;
                            val = (uint8_t)(127.5f + 127.5f * sinf(ang));
                        } else if (st.arg1 == 1) {
                            val = (idx < 32) ? (uint8_t)(idx * 8) : (uint8_t)((63 - idx) * 8);
                        } else {
                            val = (uint8_t)(idx * 4);
                        }
                        if (st.useDac) hw::dacSet(st.pin, val);
                        else hw::pwmSet(st.pin, val, 10000);
                        ph++;
                        if (stepUs >= 2000) {
                            if (!interruptibleWaitMs(sh, stepUs / 1000)) {
                                if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                                return 130;
                            }
                        } else if ((ph & 31) == 0) {
                            int c = sh.rawIo()->readByte(1);
                            if (c == 0x03 || c == -2) {
                                if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                                sh.io()->writeLine("  \x1b[1;33m[Ctrl+C ile durduruldu]\x1b[0m");
                                return 130;
                            }
                        } else {
                            delayMicroseconds((uint32_t)stepUs);
                        }
                    }
                    if (st.useDac) hw::dacStop(st.pin); else hw::pwmStop(st.pin);
                }
                sh.io()->printf("  -> GPIO %d dalga uretimi tamamlandi.\r\n", st.pin);
                break;
            }

            case STEP_PULSE: {
                if (st.arg1 == 1) {
                    // HC-SR04 Ultrasonic trigger + echo
                    pinMode(st.pin, OUTPUT);
                    pinMode(st.targetPin, INPUT);
                    digitalWrite(st.pin, LOW);
                    delayMicroseconds(2);
                    digitalWrite(st.pin, HIGH);
                    delayMicroseconds(10);
                    digitalWrite(st.pin, LOW);
                    uint32_t us = hw::pulseInUs(st.targetPin, 1, 30000);
                    if (us == 0) {
                        sh.io()->printf("  -> HC-SR04 (TRIG=%d, ECHO=%d): yanit yok (sensor bagli mi?)\r\n", st.pin, st.targetPin);
                    } else {
                        sh.io()->printf("  -> Mesafe: %.1f cm (echo=%lu us)\r\n", us / 58.0f, (unsigned long)us);
                    }
                } else {
                    pinMode(st.targetPin, INPUT);
                    uint32_t us = hw::pulseInUs(st.targetPin, 1, 50000);
                    sh.io()->printf("  -> GPIO %d darbe suresi: %lu us\r\n", st.targetPin, (unsigned long)us);
                }
                break;
            }

            case STEP_MONITOR: {
                uint32_t t0 = millis();
                int sample = 0;
                while ((int)(millis() - t0) < st.arg1) {
                    sample++;
                    if (st.arg2 == 0) {
                        int mv = hw::adcReadMv(st.pin);
                        sh.io()->printf("  [%2d] GPIO%d ADC1: %4d mV (%.2fV)\r\n", sample, st.pin, mv, mv / 1000.0f);
                    } else if (st.arg2 == 1) {
                        int tv = hw::touchReadPin(st.pin);
                        sh.io()->printf("  [%2d] GPIO%d Touch: %d\r\n", sample, st.pin, tv);
                    } else {
                        int dv = digitalRead(st.pin);
                        sh.io()->printf("  [%2d] GPIO%d Dijital: %d (%s)\r\n", sample, st.pin, dv, dv ? "HIGH" : "LOW");
                    }
                    if (!interruptibleWaitMs(sh, 250)) return 130;
                }
                break;
            }

            case STEP_COND_PIN: {
                if (st.pin < 34) pinMode(st.pin, INPUT_PULLDOWN);
                else pinMode(st.pin, INPUT);
                vTaskDelay(pdMS_TO_TICKS(5));
                int val = digitalRead(st.pin);
                bool met = st.expectHigh ? (val != 0) : (val == 0);
                sh.io()->printf("  -> GPIO %d okundu: %s (%d)\r\n", st.pin, val ? "HIGH" : "LOW", val);
                if (met) {
                    sh.io()->writeLine("  \x1b[1;32m[Kosul SAGLANDI]\x1b[0m");
                    runCondAction(sh, st.condAct, st.targetPin);
                } else {
                    sh.io()->writeLine("  \x1b[90m[Kosul saglanmadi — aksiyon atlandi]\x1b[0m");
                }
                break;
            }

            case STEP_COND_ADC: {
                int mv = hw::adcReadMv(st.pin);
                if (mv < 0) mv = 0;
                bool met = st.checkAbove ? (mv >= st.arg1) : (mv <= st.arg1);
                sh.io()->printf("  -> GPIO %d ADC: %d mV (%.2fV) [esik: %d mV]\r\n",
                                st.pin, mv, mv / 1000.0f, st.arg1);
                if (met) {
                    sh.io()->writeLine("  \x1b[1;32m[Kosul SAGLANDI]\x1b[0m");
                    runCondAction(sh, st.condAct, st.targetPin);
                } else {
                    sh.io()->writeLine("  \x1b[90m[Kosul saglanmadi — aksiyon atlandi]\x1b[0m");
                }
                break;
            }

            case STEP_WAIT_PIN: {
                if (st.pin < 34) pinMode(st.pin, INPUT_PULLDOWN);
                else pinMode(st.pin, INPUT);
                uint32_t t0 = millis();
                bool triggered = false;
                while ((int)(millis() - t0) < st.arg2) {
                    int val = digitalRead(st.pin);
                    if ((st.expectHigh && val != 0) || (!st.expectHigh && val == 0)) {
                        triggered = true;
                        break;
                    }
                    if (!interruptibleWaitMs(sh, 25)) return 130;
                }
                if (triggered) {
                    sh.io()->printf("  \x1b[1;32m[Sinyal alindi]\x1b[0m GPIO %d %s (%lu ms)\r\n",
                                    st.pin, st.expectHigh ? "HIGH" : "LOW", (unsigned long)(millis() - t0));
                } else {
                    sh.io()->printf("  \x1b[1;33m[Zaman asimi]\x1b[0m GPIO %d %.1fs icinde tetiklenmedi, kalan adimlar iptal.\r\n",
                                    st.pin, st.arg2 / 1000.0f);
                    return 1;
                }
                break;
            }

            case STEP_STOP_ALL: {
                int stopped = 0;
                hw::dacStop(25);
                hw::dacStop(26);
                for (int k = 0; k < 8; k++) {
                    if (gActiveOutPins[k] >= 0) {
                        hw::pwmStop(gActiveOutPins[k]);
                        pinMode(gActiveOutPins[k], OUTPUT);
                        digitalWrite(gActiveOutPins[k], LOW);
                        stopped++;
                        gActiveOutPins[k] = -1;
                    }
                }
                hw::pwmStop(gLastPin);
                if (gLastPin >= 0 && gLastPin < 34 && !(gLastPin >= 6 && gLastPin <= 11)) {
                    pinMode(gLastPin, OUTPUT);
                    digitalWrite(gLastPin, LOW);
                }
                sh.io()->printf("  -> Tum aktif cikislar kesildi (%d pin + GPIO %d LOW).\r\n", stopped, gLastPin);
                break;
            }

            default:
                break;
        }
    }
    return rc;
}

// ---------------- Interactive Conversational AI Shell ----------------

static int runAiInteractive(Shell& sh) {
    if (!sh.rawIo()->isInteractive()) {
        sh.io()->writeLine("ai: etkilesimli terminal gerekli (veya: ai -y <istek>)");
        return 1;
    }
    sh.io()->writeLine("\x1b[1;36m=== Espix-AI v0.4.6 Etkilesimli Mod (2.14M INT4 Offline) ===\x1b[0m");
    sh.io()->writeLine("Cok adimli + sureli + kosullu Turkce/Ingilizce komutlar yazin:");
    sh.io()->writeLine("  'ledi 10 saniye yak sonra sondur'");
    sh.io()->writeLine("  '4. pinden 3.3v ver 3 saniye tut sonra 15. pine bagli butondan yanit gelmezse durdur'");
    sh.io()->writeLine("Cikmak icin 'q' veya 'exit'.\r\n");

    char line[240];
    while (sh.rawIo()->isConnected()) {
        sh.io()->printf("\x1b[1;35mai[pin:%d]>\x1b[0m ", gLastPin);
        size_t len = 0;
        while (sh.rawIo()->isConnected()) {
            int c = sh.rawIo()->readByte(100);
            if (c == -1) continue;
            if (c == -2 || c == 0x03) { sh.io()->writeLine("^C"); return 0; }
            if (c == '\r' || c == '\n') { sh.io()->writeStr("\r\n"); break; }
            if ((c == 0x7F || c == 0x08) && len > 0) {
                len--;
                sh.io()->writeStr("\b \b");
                continue;
            }
            if (c >= 32 && len + 1 < sizeof(line)) {
                line[len++] = (char)c;
                uint8_t b = (uint8_t)c;
                sh.io()->writeBytes(&b, 1);
            }
        }
        line[len] = '\0';
        if (len == 0) continue;
        if (strcmp(line, "q") == 0 || strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            sh.io()->writeLine("Espix-AI kapatildi.");
            return 0;
        }
        if (strcmp(line, "info") == 0) { cmdAiInfo(sh); continue; }
        if (strcmp(line, "rules") == 0) { cmdAiRules(sh); continue; }
        if (strncmp(line, "code ", 5) == 0) { executeAiPrompt(sh, line + 5, true, true); continue; }
        executeAiPrompt(sh, line, true, false);
    }
    return 0;
}

int runAiCommand(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) return runAiInteractive(sh);
    if (strcmp(argv[1], "info") == 0) return cmdAiInfo(sh);
    if (strcmp(argv[1], "rules") == 0) return cmdAiRules(sh);
    if (strcmp(argv[1], "teach") == 0) return cmdAiTeach(sh, argc, argv);
    if (strcmp(argv[1], "forget") == 0) {
        int idx = (argc >= 3) ? atoi(argv[2]) : -1;
        return cmdAiForget(sh, idx);
    }

    bool autoYes = false;
    bool codeOnly = false;
    int startIdx = 1;
    while (startIdx < argc) {
        if (strcmp(argv[startIdx], "-y") == 0 || strcmp(argv[startIdx], "--yes") == 0) {
            autoYes = true; startIdx++;
        } else if (strcmp(argv[startIdx], "--code") == 0 || strcmp(argv[startIdx], "-c") == 0) {
            codeOnly = true; startIdx++;
        } else {
            break;
        }
    }
    if (startIdx >= argc) return runAiInteractive(sh);

    char prompt[256];
    prompt[0] = '\0';
    size_t pos = 0;
    for (int i = startIdx; i < argc; i++) {
        if (i > startIdx && pos + 1 < sizeof(prompt)) prompt[pos++] = ' ';
        size_t al = strlen(argv[i]);
        if (pos + al >= sizeof(prompt)) al = sizeof(prompt) - pos - 1;
        memcpy(prompt + pos, argv[i], al);
        pos += al;
    }
    prompt[pos] = '\0';
    return executeAiPrompt(sh, prompt, autoYes, codeOnly);
}

#endif // ESPIX_ENABLE_AI
