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

static constexpr uint16_t AI_FEAT_DIM    = 2048;
static constexpr uint16_t AI_H1          = 128;
static constexpr uint16_t AI_H2          = 64;
static constexpr uint16_t AI_NUM_CLASSES = 32;

// Must match INTENTS order in ai_train/train_espix_ai.py EXACTLY!
enum AiIntent : uint8_t {
    AI_LED_ON = 0,
    AI_LED_OFF,
    AI_LED_BLINK,
    AI_PIN_HIGH,
    AI_PIN_LOW,
    AI_PIN_READ,
    AI_PIN_VOLTAGE,
    AI_PIN_PWM,
    AI_PIN_PWM_STOP,
    AI_PIN_ADC,
    AI_TONE_PLAY,
    AI_I2C_SCAN,
    AI_SCOPE_PIN,
    AI_IRQ_CMD,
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
};

static const char* kIntentNames[AI_NUM_CLASSES] = {
    "LED_ON", "LED_OFF", "LED_BLINK", "PIN_HIGH", "PIN_LOW", "PIN_READ",
    "PIN_VOLTAGE", "PIN_PWM", "PIN_PWM_STOP", "PIN_ADC", "TONE_PLAY",
    "I2C_SCAN", "SCOPE_PIN", "IRQ_CMD", "SYS_MEM", "SYS_DISK", "SYS_TASKS",
    "SYS_INFO", "SYS_UPTIME", "SYS_DMESG", "SYS_REBOOT", "SYS_SLEEP",
    "NET_STATUS", "NET_SCAN", "NET_PING", "NET_NTP", "VNC_STATUS",
    "VNC_START", "VNC_STOP", "FS_LIST", "CRON_JOBS", "GREET_HELP",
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
    float volts;
    int   pct;
    int   freqHz;
    int   durMs;
    int   count;
    char  host[48];
};

struct AiWorkspace {
    FeatBucket feats[192];
    int        featCount;
    float      h1[AI_H1];
    float      h2[AI_H2];
    float      logits[AI_NUM_CLASSES];
    uint8_t    rowBuf[AI_H1 + 4];
    char       norm[256];
    char       tokBuf[256];
    char*      toks[40];
    int        tokCount;
    char       canonBuf[320];
    char*      canon[48];
    int        canonCount;
    char       cmd[192];
    char       note[192];
    AiSlots    sl;
};

// Context memory across conversational turns (remembers last GPIO pin used)
static int gLastPin = ESPIX_LED_PIN;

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

    // Step 1: UTF-8 Turkish fold + ASCII lowercase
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

    // Step 2: Keep [a-z0-9%], keep '.' / ',' only between digits (mapped to '.')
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

    // Split raw tokens
    ws.tokCount = 0;
    char* p = ws.tokBuf;
    while (*p && ws.tokCount < 40) {
        while (*p == ' ') p++;
        if (!*p) break;
        ws.toks[ws.tokCount++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = '\0';
    }

    // Build canonical token list (matches Python tokenize_canonical)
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
                strcmp(rest, "volt") == 0 || strcmp(rest, "voltu") == 0 || strcmp(rest, "volta") == 0) {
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

    // Hash unigrams, bigrams, char 3-grams, char 4-grams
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

    // L2 normalize sparse vector
    float normSq = 0.0f;
    for (int i = 0; i < ws.featCount; i++) normSq += ws.feats[i].val * ws.feats[i].val;
    if (normSq > 1e-12f) {
        float inv = 1.0f / sqrtf(normSq);
        for (int i = 0; i < ws.featCount; i++) ws.feats[i].val *= inv;
    }

    // Insertion sort by bucket index for forward sequential Flash seeks!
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

// ---------------- Flash-Streamed INT8 Forward Pass ----------------

static bool runModelInference(const char* input, AiWorkspace& ws,
                              uint8_t& outClass, float& outConf, uint32_t& outMs) {
    uint32_t t0 = millis();
    File f = LittleFS.open(AI_MODEL_PATH, "r");
    if (!f) return false;

    EaiHeader hdr{};
    if (f.read((uint8_t*)&hdr, sizeof(hdr)) != sizeof(hdr) ||
        memcmp(hdr.magic, "EAI1", 4) != 0 ||
        hdr.featDim != AI_FEAT_DIM || hdr.hidden1 != AI_H1 ||
        hdr.hidden2 != AI_H2 || hdr.numClasses != AI_NUM_CLASSES) {
        f.close();
        return false;
    }

    extractFeatures(ws, input);

    // Layer 1: b1 + sparse W1 rows from Flash!
    f.seek(hdr.b1Off);
    if (f.read((uint8_t*)ws.h1, AI_H1 * sizeof(float)) != AI_H1 * sizeof(float)) {
        f.close();
        return false;
    }
    const size_t w1RowBytes = AI_H1 + 4;
    for (int fi = 0; fi < ws.featCount; fi++) {
        uint32_t off = hdr.w1Off + (uint32_t)ws.feats[fi].idx * w1RowBytes;
        f.seek(off);
        if (f.read(ws.rowBuf, w1RowBytes) != w1RowBytes) { f.close(); return false; }
        float scale = 1.0f;
        memcpy(&scale, ws.rowBuf + AI_H1, sizeof(float));
        float vs = ws.feats[fi].val * scale;
        const int8_t* w = (const int8_t*)ws.rowBuf;
        for (int j = 0; j < AI_H1; j++) {
            ws.h1[j] += vs * (float)w[j];
        }
    }
    for (int j = 0; j < AI_H1; j++) {
        if (ws.h1[j] < 0.0f) ws.h1[j] = 0.0f;
    }

    // Layer 2: stream W2 sequentially (64 rows x 132 B) + b2
    const size_t w2RowBytes = AI_H1 + 4;
    uint32_t b2Off = hdr.w2Off + AI_H2 * w2RowBytes;
    f.seek(b2Off);
    if (f.read((uint8_t*)ws.h2, AI_H2 * sizeof(float)) != AI_H2 * sizeof(float)) {
        f.close(); return false;
    }
    f.seek(hdr.w2Off);
    for (int r = 0; r < AI_H2; r++) {
        if (f.read(ws.rowBuf, w2RowBytes) != w2RowBytes) { f.close(); return false; }
        float scale = 1.0f;
        memcpy(&scale, ws.rowBuf + AI_H1, sizeof(float));
        const int8_t* w = (const int8_t*)ws.rowBuf;
        float acc = 0.0f;
        for (int j = 0; j < AI_H1; j++) acc += (float)w[j] * ws.h1[j];
        float v = acc * scale + ws.h2[r];
        ws.h2[r] = (v > 0.0f) ? v : 0.0f;
    }

    // Layer 3: stream W3 sequentially (32 rows x 68 B) + b3
    const size_t w3RowBytes = AI_H2 + 4;
    uint32_t b3Off = hdr.w3Off + AI_NUM_CLASSES * w3RowBytes;
    f.seek(b3Off);
    if (f.read((uint8_t*)ws.logits, AI_NUM_CLASSES * sizeof(float)) != AI_NUM_CLASSES * sizeof(float)) {
        f.close(); return false;
    }
    f.seek(hdr.w3Off);
    for (int r = 0; r < AI_NUM_CLASSES; r++) {
        if (f.read(ws.rowBuf, w3RowBytes) != w3RowBytes) { f.close(); return false; }
        float scale = 1.0f;
        memcpy(&scale, ws.rowBuf + AI_H2, sizeof(float));
        const int8_t* w = (const int8_t*)ws.rowBuf;
        float acc = 0.0f;
        for (int j = 0; j < AI_H2; j++) acc += (float)w[j] * ws.h2[j];
        ws.logits[r] += acc * scale;
    }
    f.close();

    // Softmax & argmax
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

static void extractSlots(const AiWorkspace& ws, const char* rawInput, AiSlots& sl) {
    sl.pin = -1;
    sl.volts = -1.0f;
    sl.pct = -1;
    sl.freqHz = -1;
    sl.durMs = -1;
    sl.count = -1;
    sl.host[0] = '\0';

    // Check rawInput for host/IP (e.g. 8.8.8.8, google.com)
    {
        char copy[256];
        strncpy(copy, rawInput, sizeof(copy) - 1);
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
        }
    }

    // Track unclaimed standalone numbers as fallback pin/value
    int firstPlainNum = -1;
    bool used[40] = {false};

    for (int i = 0; i < ws.tokCount; i++) {
        const char* w = ws.toks[i];
        const char* next = (i + 1 < ws.tokCount) ? ws.toks[i + 1] : "";
        const char* prev = (i > 0) ? ws.toks[i - 1] : "";
        size_t wl = strlen(w);

        // gpio4 / pin18
        if (strncmp(w, "gpio", 4) == 0 && wl > 4 && isdigit((unsigned char)w[4])) {
            sl.pin = atoi(w + 4); used[i] = true; continue;
        }
        if (strncmp(w, "pin", 3) == 0 && wl > 3 && isdigit((unsigned char)w[3])) {
            sl.pin = atoi(w + 3); used[i] = true; continue;
        }

        // %50 or 50%
        if (w[0] == '%' && isdigit((unsigned char)w[1])) {
            sl.pct = atoi(w + 1); used[i] = true; continue;
        }
        if (wl > 1 && w[wl - 1] == '%' && isdigit((unsigned char)w[0])) {
            sl.pct = atoi(w); used[i] = true; continue;
        }
        if (strcmp(w, "yuzde") == 0 && i + 1 < ws.tokCount) {
            float v = 0;
            int tw = parseTurkishWordNum(next);
            if (parseFloatPrefix(next, v)) { sl.pct = (int)lroundf(v); used[i] = used[i + 1] = true; continue; }
            if (tw >= 0) { sl.pct = tw; used[i] = used[i + 1] = true; continue; }
        }

        // Parse number + suffix OR number followed by unit word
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

        // Attached unit suffix
        if (rest && *rest) {
            if (strcmp(rest, "mv") == 0) { sl.volts = val / 1000.0f; used[i] = true; continue; }
            if (strcmp(rest, "v") == 0 || strcmp(rest, "volt") == 0 ||
                strcmp(rest, "voltu") == 0 || strcmp(rest, "volta") == 0) {
                sl.volts = val; used[i] = true; continue;
            }
            if (strcmp(rest, "khz") == 0) { sl.freqHz = (int)lroundf(val * 1000.0f); used[i] = true; continue; }
            if (strcmp(rest, "hz") == 0) { sl.freqHz = (int)lroundf(val); used[i] = true; continue; }
            if (strcmp(rest, "ms") == 0) { sl.durMs = (int)lroundf(val); used[i] = true; continue; }
            if (strcmp(rest, "sn") == 0 || strcmp(rest, "s") == 0 || strcmp(rest, "saniye") == 0) {
                sl.durMs = (int)lroundf(val * 1000.0f); used[i] = true; continue;
            }
        }

        // Next-word unit
        if (strcmp(next, "v") == 0 || strcmp(next, "volt") == 0 || strcmp(next, "voltu") == 0) {
            sl.volts = val; used[i] = used[i + 1] = true; continue;
        }
        if (strcmp(next, "mv") == 0 || strcmp(next, "milivolt") == 0) {
            sl.volts = val / 1000.0f; used[i] = used[i + 1] = true; continue;
        }
        if (strcmp(next, "hz") == 0 || strcmp(next, "hertz") == 0) {
            sl.freqHz = (int)lroundf(val); used[i] = used[i + 1] = true; continue;
        }
        if (strcmp(next, "khz") == 0) {
            sl.freqHz = (int)lroundf(val * 1000.0f); used[i] = used[i + 1] = true; continue;
        }
        if (strcmp(next, "ms") == 0) {
            sl.durMs = (int)lroundf(val); used[i] = used[i + 1] = true; continue;
        }
        if (strcmp(next, "sn") == 0 || strcmp(next, "saniye") == 0) {
            sl.durMs = (int)lroundf(val * 1000.0f); used[i] = used[i + 1] = true; continue;
        }
        if (strcmp(next, "kere") == 0 || strcmp(next, "kez") == 0 ||
            strcmp(next, "defa") == 0 || strcmp(next, "times") == 0) {
            sl.count = (int)lroundf(val); used[i] = used[i + 1] = true; continue;
        }

        // Pin association: "4. pine", "pin 4", "dorduncu pine", "gpio 18"
        if (isPinKeyword(next) || isPinKeyword(prev) || isOrd) {
            if (sl.pin < 0 && val >= 0 && val <= 39) {
                sl.pin = (int)lroundf(val);
                used[i] = true;
                continue;
            }
        }

        if (firstPlainNum < 0) firstPlainNum = (int)lroundf(val);
    }

    if (sl.pin < 0 && firstPlainNum >= 0 && firstPlainNum <= 39) {
        // Keep available for commands that need a pin or count
        sl.pin = firstPlainNum;
    }
}

// ---------------- Hardware Pin Safety Validation ----------------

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
        key.trim();
        cmd.trim();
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

    // Join remaining args as command if user didn't quote it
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
        if (line.length() > 0) {
            sh.io()->printf("  [%d] %s\r\n", ++idx, line.c_str());
        }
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
        sh.io()->writeLine("PC'den yuklemek icin: espssh --put ai_train/model.bin /lib/ai/model.bin");
        return 1;
    }
    size_t fsize = f.size();
    EaiHeader hdr{};
    bool ok = (f.read((uint8_t*)&hdr, sizeof(hdr)) == sizeof(hdr) && memcmp(hdr.magic, "EAI1", 4) == 0);
    f.close();
    if (!ok) { sh.io()->writeLine("Gecersiz model formati."); return 1; }

    uint32_t params = (uint32_t)hdr.featDim * hdr.hidden1 + hdr.hidden1 +
                      (uint32_t)hdr.hidden1 * hdr.hidden2 + hdr.hidden2 +
                      (uint32_t)hdr.hidden2 * hdr.numClasses + hdr.numClasses;
    sh.io()->writeLine("\x1b[1;36m=== Espix-AI Offline Edge Neural Engine ===\x1b[0m");
    sh.io()->printf("  Model Dosyasi : %s (%u B / %.1f KB)\r\n", AI_MODEL_PATH, (unsigned)fsize, fsize / 1024.0f);
    sh.io()->printf("  Mimari        : %u -> %u -> %u -> %u (INT8 Flash-Streamed MLP)\r\n",
                    hdr.featDim, hdr.hidden1, hdr.hidden2, hdr.numClasses);
    sh.io()->printf("  Parametre     : %lu INT8 agirlik\r\n", (unsigned long)params);
    sh.io()->printf("  Calisma RAM   : ~%.1f KB (bosta 0 B)\r\n", (float)sizeof(AiWorkspace) / 1024.0f);
    sh.io()->printf("  Son Pin       : GPIO %d\r\n", gLastPin);
    return 0;
}

// ---------------- Prompt Confirmation & Execution ----------------

static bool askConfirm(Shell& sh, const char* prompt) {
    if (!sh.rawIo()->isInteractive()) return false;
    sh.io()->printf("%s [E/h] ", prompt);
    while (sh.rawIo()->isConnected()) {
        int c = sh.rawIo()->readByte(200);
        if (c == -1) continue;
        if (c == -2 || c == 0x03) { sh.io()->writeLine("iptal"); return false; }
        if (c == '\r' || c == '\n' || c == 'e' || c == 'E' || c == 'y' || c == 'Y') {
            sh.io()->writeLine("e");
            return true;
        }
        if (c == 'h' || c == 'H' || c == 'n' || c == 'N') {
            sh.io()->writeLine("h");
            return false;
        }
    }
    return false;
}

static int executeAiPrompt(Shell& sh, const char* prompt, bool autoYes) {
    std::unique_ptr<AiWorkspace> ws(new AiWorkspace());
    if (!ws) { sh.io()->writeLine("ai: bellek yetersiz"); return 1; }

    normalizeText(prompt, ws->norm, sizeof(ws->norm));
    if (ws->norm[0] == '\0') return 0;

    // 1. Check user-taught custom rules first!
    if (findTaughtRule(ws->norm, ws->cmd, sizeof(ws->cmd))) {
        sh.io()->printf("\x1b[1;35m[AI Ogretilmis]\x1b[0m -> \x1b[1;33m%s\x1b[0m\r\n", ws->cmd);
        if (autoYes || askConfirm(sh, "  Calistirilsin mi?")) {
            char execBuf[192];
            strncpy(execBuf, ws->cmd, sizeof(execBuf) - 1);
            execBuf[sizeof(execBuf) - 1] = '\0';
            ws.reset();
            return sh.execLine(execBuf);
        }
        return 0;
    }

    // 2. Run Flash-streamed INT8 Neural Network inference on ESP32!
    uint8_t intent = 0;
    float conf = 0.0f;
    uint32_t ms = 0;
    if (!runModelInference(prompt, *ws, intent, conf, ms)) {
        sh.io()->printf("\x1b[1;31m[AI]\x1b[0m Model yuklenemedi (%s).\r\n", AI_MODEL_PATH);
        sh.io()->writeLine("PC'den gondermek icin: espssh put ai_train/model.bin root@espix.local:/lib/ai/model.bin");
        return 1;
    }

    AiSlots& sl = ws->sl;
    extractSlots(*ws, prompt, sl);

    // Build concrete EspixOS command + human explanation (in heap workspace to keep stack tiny!)
    char* cmd = ws->cmd;
    char* note = ws->note;
    cmd[0] = '\0';
    note[0] = '\0';
    constexpr size_t kCmdCap = sizeof(ws->cmd);
    constexpr size_t kNoteCap = sizeof(ws->note);
    bool dangerous = false;
    bool directAction = false;
    int blinkPin = ESPIX_LED_PIN, blinkCnt = 3, blinkMs = 200;

    // Smart pin resolution: use extracted pin if present, else context lastPin
    auto resolvePin = [&](int fallback) -> int {
        return (sl.pin >= 0) ? sl.pin : fallback;
    };

    switch (intent) {
        case AI_LED_ON:
            gLastPin = ESPIX_LED_PIN;
            snprintf(cmd, kCmdCap, "gpio write %d 1", ESPIX_LED_PIN);
            snprintf(note, kNoteCap, "Dahili LED (GPIO %d) aciliyor", ESPIX_LED_PIN);
            break;
        case AI_LED_OFF:
            gLastPin = ESPIX_LED_PIN;
            snprintf(cmd, kCmdCap, "gpio write %d 0", ESPIX_LED_PIN);
            snprintf(note, kNoteCap, "Dahili LED (GPIO %d) kapatiliyor", ESPIX_LED_PIN);
            break;
        case AI_LED_BLINK: {
            blinkPin = (strstr(ws->norm, "pin") || strstr(ws->norm, "gpio")) ? resolvePin(ESPIX_LED_PIN) : ESPIX_LED_PIN;
            if (!checkOutputPinSafe(sh, blinkPin)) return 1;
            gLastPin = blinkPin;
            blinkCnt = (sl.count > 0 && sl.count <= 30) ? sl.count :
                       ((sl.pin >= 2 && sl.pin <= 15 && blinkPin == ESPIX_LED_PIN && !strstr(ws->norm, "pin")) ? sl.pin : 3);
            blinkMs = (sl.durMs >= 50 && sl.durMs <= 2000) ? sl.durMs : 200;
            snprintf(cmd, kCmdCap, "(blink GPIO %d x%d, %dms)", blinkPin, blinkCnt, blinkMs);
            snprintf(note, kNoteCap, "GPIO %d %d kez yanip sonecek", blinkPin, blinkCnt);
            directAction = true;
            break;
        }
        case AI_PIN_HIGH: {
            int pin = resolvePin(gLastPin);
            if (!checkOutputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            snprintf(cmd, kCmdCap, "gpio write %d 1", pin);
            snprintf(note, kNoteCap, "GPIO %d HIGH (3.3V) yapiliyor", pin);
            break;
        }
        case AI_PIN_LOW: {
            int pin = resolvePin(gLastPin);
            if (!checkOutputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            snprintf(cmd, kCmdCap, "pwm stop %d ; gpio write %d 0", pin, pin);
            snprintf(note, kNoteCap, "GPIO %d LOW (0V) yapiliyor", pin);
            break;
        }
        case AI_PIN_READ: {
            int pin = resolvePin(gLastPin);
            if (!checkInputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            snprintf(cmd, kCmdCap, "gpio read %d", pin);
            snprintf(note, kNoteCap, "GPIO %d dijital okunuyor", pin);
            break;
        }
        case AI_PIN_VOLTAGE: {
            int pin = resolvePin(gLastPin);
            if (!checkOutputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            float v = (sl.volts >= 0.0f) ? sl.volts : 3.3f;
            if (v > 3.3f) {
                sh.io()->printf("\x1b[1;33m[Uyari]\x1b[0m ESP32 maks 3.3V verebilir (%.2fV icin harici MOSFET/level-shifter gerekir). 3.30V ile sinirlandi.\r\n", v);
                v = 3.3f;
            }
            if (v <= 0.02f) {
                snprintf(cmd, kCmdCap, "pwm stop %d ; gpio write %d 0", pin, pin);
                snprintf(note, kNoteCap, "GPIO %d -> 0.00V (LOW)", pin);
            } else if (v >= 3.26f) {
                snprintf(cmd, kCmdCap, "pwm stop %d ; gpio write %d 1", pin, pin);
                snprintf(note, kNoteCap, "GPIO %d -> 3.30V (HIGH)", pin);
            } else {
                int duty = (int)lroundf((v / 3.3f) * 255.0f);
                if (duty < 1) duty = 1;
                if (duty > 254) duty = 254;
                snprintf(cmd, kCmdCap, "pwm %d %d 5000", pin, duty);
                snprintf(note, kNoteCap, "GPIO %d -> ~%.2fV (PWM 5kHz, duty %d/255 = %%%d)",
                         pin, v, duty, (duty * 100) / 255);
            }
            break;
        }
        case AI_PIN_PWM: {
            int pin = resolvePin(gLastPin);
            if (!checkOutputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            int freq = (sl.freqHz >= 10 && sl.freqHz <= 40000) ? sl.freqHz : 5000;
            int duty = 128;
            if (sl.pct >= 0) {
                int p = (sl.pct > 100) ? 100 : sl.pct;
                duty = (p * 255) / 100;
            }
            snprintf(cmd, kCmdCap, "pwm %d %d %d", pin, duty, freq);
            snprintf(note, kNoteCap, "GPIO %d PWM %dHz, duty %d/255 (%%%d)",
                     pin, freq, duty, (duty * 100) / 255);
            break;
        }
        case AI_PIN_PWM_STOP: {
            int pin = resolvePin(gLastPin);
            if (!checkOutputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            snprintf(cmd, kCmdCap, "pwm stop %d", pin);
            snprintf(note, kNoteCap, "GPIO %d PWM durduruluyor", pin);
            break;
        }
        case AI_PIN_ADC: {
            int pin = (sl.pin >= 0) ? sl.pin : 34;
            if (!checkInputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            snprintf(cmd, kCmdCap, "gpio adc %d", pin);
            snprintf(note, kNoteCap, "GPIO %d analog voltaj okunuyor", pin);
            break;
        }
        case AI_TONE_PLAY: {
            int pin = resolvePin(gLastPin);
            if (!checkOutputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            int freq = (sl.freqHz >= 50 && sl.freqHz <= 12000) ? sl.freqHz : 440;
            int dur  = (sl.durMs >= 30 && sl.durMs <= 5000) ? sl.durMs : 300;
            snprintf(cmd, kCmdCap, "tone %d %d %d", pin, freq, dur);
            snprintf(note, kNoteCap, "GPIO %d uzerinden %dHz %dms ton", pin, freq, dur);
            break;
        }
        case AI_I2C_SCAN:
            snprintf(cmd, kCmdCap, "i2c scan");
            snprintf(note, kNoteCap, "I2C veriyolu taranacak");
            break;
        case AI_SCOPE_PIN: {
            int pin = (sl.pin >= 0) ? sl.pin : 34;
            if (!checkInputPinSafe(sh, pin)) return 1;
            gLastPin = pin;
            snprintf(cmd, kCmdCap, "scope %d", pin);
            snprintf(note, kNoteCap, "GPIO %d canli osiloskop", pin);
            break;
        }
        case AI_IRQ_CMD:
            if (sl.pin >= 0) {
                if (!checkInputPinSafe(sh, sl.pin)) return 1;
                gLastPin = sl.pin;
                snprintf(cmd, kCmdCap, "irq attach %d rising", sl.pin);
                snprintf(note, kNoteCap, "GPIO %d donanim kesmesi baglaniyor", sl.pin);
            } else {
                snprintf(cmd, kCmdCap, "irq list");
                snprintf(note, kNoteCap, "Aktif donanim kesmeleri");
            }
            break;
        case AI_SYS_MEM:
            snprintf(cmd, kCmdCap, "free -h");
            snprintf(note, kNoteCap, "RAM kullanimi");
            break;
        case AI_SYS_DISK:
            snprintf(cmd, kCmdCap, "df");
            snprintf(note, kNoteCap, "LittleFS depolama kullanimi");
            break;
        case AI_SYS_TASKS:
            snprintf(cmd, kCmdCap, "ps");
            snprintf(note, kNoteCap, "Calisan FreeRTOS gorevleri");
            break;
        case AI_SYS_INFO:
            snprintf(cmd, kCmdCap, "sysinfo");
            snprintf(note, kNoteCap, "Donanim ve sistem ozeti");
            break;
        case AI_SYS_UPTIME:
            snprintf(cmd, kCmdCap, "uptime && date");
            snprintf(note, kNoteCap, "Calisma suresi ve saat");
            break;
        case AI_SYS_DMESG:
            snprintf(cmd, kCmdCap, "dmesg");
            snprintf(note, kNoteCap, "Cekirdek kayitlari");
            break;
        case AI_SYS_REBOOT:
            snprintf(cmd, kCmdCap, "reboot");
            snprintf(note, kNoteCap, "ESP32 yeniden baslatilacak");
            dangerous = true;
            break;
        case AI_SYS_SLEEP:
            snprintf(cmd, kCmdCap, "poweroff");
            snprintf(note, kNoteCap, "ESP32 derin uykuya gececek");
            dangerous = true;
            break;
        case AI_NET_STATUS:
            snprintf(cmd, kCmdCap, "ifconfig");
            snprintf(note, kNoteCap, "Wi-Fi, IP ve E-SSH durumu");
            break;
        case AI_NET_SCAN:
            snprintf(cmd, kCmdCap, "wifi scan");
            snprintf(note, kNoteCap, "Cevredeki Wi-Fi aglari taranacak");
            break;
        case AI_NET_PING:
            snprintf(cmd, kCmdCap, "ping %s", sl.host[0] ? sl.host : "1.1.1.1");
            snprintf(note, kNoteCap, "ICMP baglanti testi");
            break;
        case AI_NET_NTP:
            snprintf(cmd, kCmdCap, "ntp");
            snprintf(note, kNoteCap, "Saat internetten senkronize edilecek");
            break;
        case AI_VNC_STATUS:
            snprintf(cmd, kCmdCap, "vnc status");
            snprintf(note, kNoteCap, "VNC masaustu durumu");
            break;
        case AI_VNC_START:
            snprintf(cmd, kCmdCap, "vnc start");
            snprintf(note, kNoteCap, "VNC grafik masaustu baslatilacak");
            break;
        case AI_VNC_STOP:
            snprintf(cmd, kCmdCap, "vnc stop");
            snprintf(note, kNoteCap, "VNC sunucusu durdurulacak");
            break;
        case AI_FS_LIST:
            snprintf(cmd, kCmdCap, "ls -l");
            snprintf(note, kNoteCap, "Gecerli dizin listesi");
            break;
        case AI_CRON_JOBS:
            snprintf(cmd, kCmdCap, "cron list && jobs");
            snprintf(note, kNoteCap, "Zamanlanmis ve arka plan gorevleri");
            break;
        case AI_GREET_HELP:
        default:
            sh.io()->printf("\x1b[1;36m[Espix-AI | %lums | %%%d]\x1b[0m Merhaba! Ben ESP32 uzerinde tamamen offline calisan 272K parametreli INT8 sinir agiyim.\r\n",
                            (unsigned long)ms, (int)(conf * 100.0f));
            sh.io()->writeLine("  Ornekler:");
            sh.io()->writeLine("    ai 4. pine 3v gonder       | ai -y ledi yak");
            sh.io()->writeLine("    ai 34. pindeki voltaji oku | ai pin 4 yuzde 50 pwm yap");
            sh.io()->writeLine("    ai 18. pinden 440hz bip    | ai ram ne kadar kaldi");
            sh.io()->writeLine("    ai teach \"salonu yak\" \"gpio write 4 1\"");
            sh.io()->writeLine("    ai                         (etkilesimli sohbet modu)");
            return 0;
    }

    int pctConf = (int)lroundf(conf * 100.0f);
    sh.io()->printf("\x1b[1;36m[AI %lums | %%%d | %s]\x1b[0m %s\r\n",
                    (unsigned long)ms, pctConf, kIntentNames[intent], note);
    sh.io()->printf("  Komut: \x1b[1;33m%s\x1b[0m\r\n", cmd);

    if (conf < 0.35f) {
        sh.io()->writeLine("  \x1b[1;33m(Dusuk guven — emin degilim, onayiniz gerekiyor)\x1b[0m");
        autoYes = false;
    }
    if (dangerous) autoYes = false;

    bool doRun = autoYes || askConfirm(sh, "  Calistirilsin mi?");
    if (!doRun) return 0;

    if (directAction && intent == AI_LED_BLINK) {
        ws.reset();
        pinMode(blinkPin, OUTPUT);
        for (int i = 0; i < blinkCnt; i++) {
            digitalWrite(blinkPin, HIGH);
            vTaskDelay(pdMS_TO_TICKS(blinkMs));
            digitalWrite(blinkPin, LOW);
            vTaskDelay(pdMS_TO_TICKS(blinkMs));
        }
        sh.io()->printf("  -> GPIO %d %d kez yanip sondu.\r\n", blinkPin, blinkCnt);
        return 0;
    }

    char execBuf[192];
    strncpy(execBuf, cmd, sizeof(execBuf) - 1);
    execBuf[sizeof(execBuf) - 1] = '\0';
    ws.reset();
    return sh.execLine(execBuf);
}

// ---------------- Interactive Conversational AI Shell ----------------

static int runAiInteractive(Shell& sh) {
    if (!sh.rawIo()->isInteractive()) {
        sh.io()->writeLine("ai: etkilesimli terminal gerekli (veya: ai -y <istek>)");
        return 1;
    }
    sh.io()->writeLine("\x1b[1;36m=== Espix-AI Etkilesimli Mod (Offline 272K INT8) ===\x1b[0m");
    sh.io()->writeLine("Turkce/Ingilizce yazin (ornek: '4. pine 3v gonder', 'simdi 1.5v yap', 'onu kapat').");
    sh.io()->writeLine("Otomatik calistirma acik. Cikmak icin 'q' veya 'exit' yazin.\r\n");

    char line[200];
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
        executeAiPrompt(sh, line, true);
    }
    return 0;
}

int runAiCommand(Shell& sh, int argc, char* argv[]) {
    if (argc < 2) {
        return runAiInteractive(sh);
    }
    if (strcmp(argv[1], "info") == 0) return cmdAiInfo(sh);
    if (strcmp(argv[1], "rules") == 0) return cmdAiRules(sh);
    if (strcmp(argv[1], "teach") == 0) return cmdAiTeach(sh, argc, argv);
    if (strcmp(argv[1], "forget") == 0) {
        int idx = (argc >= 3) ? atoi(argv[2]) : -1;
        return cmdAiForget(sh, idx);
    }

    bool autoYes = false;
    int startIdx = 1;
    if (strcmp(argv[1], "-y") == 0 || strcmp(argv[1], "--yes") == 0) {
        autoYes = true;
        startIdx = 2;
    }
    if (startIdx >= argc) {
        return runAiInteractive(sh);
    }

    char prompt[220];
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
    return executeAiPrompt(sh, prompt, autoYes);
}

#endif // ESPIX_ENABLE_AI
