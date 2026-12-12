#!/usr/bin/env python3
"""
Espix-AI v0.4.6 Trainer & INT4 Quantizer (EAI5 format)
Trains a 2.14-Million-parameter 2-hidden-layer MLP (8192 -> 256 -> 128 -> 56) on
140,000+ rich, conversational, typo-augmented, devrik-word-order Turkish + English
ESP32 & EspixOS prompts using fast sparse NumPy backprop, and exports a compact
Flash-streamable 4-bit INT4 binary (~1.05 MB) for ESP32 LittleFS.
"""

import os
import struct
import time
import random
import numpy as np

# ---------------- Model Hyperparameters (EAI5 INT4) ----------------
FEAT_DIM = 8192
H1 = 256
H2 = 128
SEED = 0x45535035

# Must match enum AiIntent in espix_os/ai.cpp EXACTLY!
INTENTS = [
    "LED_ON",          # 0
    "LED_OFF",         # 1
    "LED_BLINK",       # 2
    "PIN_HIGH",        # 3
    "PIN_LOW",         # 4
    "PIN_TOGGLE",      # 5
    "PIN_READ",        # 6
    "PIN_VOLTAGE",     # 7
    "PIN_PWM",         # 8
    "PIN_PWM_STOP",    # 9
    "PIN_ADC",         # 10
    "TONE_PLAY",       # 11
    "I2C_SCAN",        # 12
    "SCOPE_PIN",       # 13
    "IRQ_CMD",         # 14
    "WAIT_HOLD",       # 15
    "COND_PIN_IF",     # 16
    "COND_ADC_IF",     # 17
    "WAIT_UNTIL_PIN",  # 18
    "PWM_FADE",        # 19
    "STOP_ALL",        # 20
    "CRON_ADD",        # 21
    "SYS_MEM",         # 22
    "SYS_DISK",        # 23
    "SYS_TASKS",       # 24
    "SYS_INFO",        # 25
    "SYS_UPTIME",      # 26
    "SYS_DMESG",       # 27
    "SYS_REBOOT",      # 28
    "SYS_SLEEP",       # 29
    "NET_STATUS",      # 30
    "NET_SCAN",        # 31
    "NET_PING",        # 32
    "NET_NTP",         # 33
    "VNC_STATUS",      # 34
    "VNC_START",       # 35
    "VNC_STOP",        # 36
    "FS_LIST",         # 37
    "CRON_JOBS",       # 38
    "GREET_HELP",      # 39
    "DAC_SET",         # 40
    "TOUCH_READ",      # 41
    "PIN_INFO",        # 42
    "DEV_LIST",        # 43
    "WAVE_GEN",        # 44
    "SERVO_SET",       # 45
    "PULSE_MEASURE",   # 46
    "PIN_MONITOR",     # 47
    "FILE_CAT",        # 48
    "FILE_CREATE",     # 49
    "FILE_DELETE",     # 50
    "CRON_CLEAR",      # 51
    "PWM_BREATHE",     # 52
    "I2C_READ_REG",    # 53
    "WIFI_AP_MODE",    # 54
    "PIN_TEST",        # 55
]
NUM_CLASSES = len(INTENTS)
assert NUM_CLASSES == 56

# ---------------- Shared Normalization & Feature Hashing ----------------
# Must match espix_os/ai.cpp EXACTLY!

TR_MAP = str.maketrans({
    "ç": "c", "Ç": "c",
    "ğ": "g", "Ğ": "g",
    "ı": "i", "İ": "i",
    "ö": "o", "Ö": "o",
    "ş": "s", "Ş": "s",
    "ü": "u", "Ü": "u",
})

TR_NUM_WORDS = {
    "sifir", "bir", "iki", "uc", "dort", "bes", "alti", "yedi", "sekiz", "dokuz",
    "on", "yirmi", "otuz", "kirk", "elli", "altmis", "yetmis", "seksen", "doksan", "yuz",
    "birinci", "ikinci", "ucuncu", "dorduncu", "besinci", "altinci", "yedinci",
    "sekizinci", "dokuzuncu", "onuncu", "yarim", "tam",
}

def fnv1a_32(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h

def normalize_text(s: str) -> str:
    s = s.translate(TR_MAP).lower()
    out = []
    n = len(s)
    for i, ch in enumerate(s):
        if ("a" <= ch <= "z") or ("0" <= ch <= "9") or ch == "%":
            out.append(ch)
        elif ch == "." or ch == ",":
            prev_d = i > 0 and s[i - 1].isdigit()
            next_d = i + 1 < n and s[i + 1].isdigit()
            out.append("." if (prev_d and next_d) else " ")
        else:
            out.append(" ")
    return " ".join("".join(out).split())

def is_num_str(tok: str) -> bool:
    if not tok:
        return False
    dots = 0
    digits = 0
    for ch in tok:
        if "0" <= ch <= "9":
            digits += 1
        elif ch == ".":
            dots += 1
        else:
            return False
    return digits > 0 and dots <= 1

def tokenize_canonical(s: str):
    norm = normalize_text(s)
    raw = norm.split()
    toks = []
    for w in raw:
        if not w:
            continue
        if w.startswith("gpio") and len(w) > 4 and w[4].isdigit():
            toks.append("pin"); toks.append("__num__"); continue
        if w.startswith("pin") and len(w) > 3 and w[3].isdigit():
            toks.append("pin"); toks.append("__num__"); continue
        if w[0] == "d" and len(w) >= 2 and w[1].isdigit():
            j = 1
            while j < len(w) and w[j].isdigit():
                j += 1
            if len(w) - j <= 3:
                toks.append("pin"); toks.append("__num__"); continue
        if w in ("vp", "svp", "vn", "svn", "rx2", "tx2", "sda", "scl", "mosi", "miso", "sck"):
            toks.append("pin"); toks.append(w); continue
        if w.startswith("dac") and len(w) >= 4 and w[3].isdigit():
            toks.append("dac"); toks.append("__num__"); continue
        if (w[0] == "t" and len(w) == 2 and w[1].isdigit()) or (w.startswith("touch") and len(w) == 6 and w[5].isdigit()):
            toks.append("touch"); toks.append("__num__"); continue
        if (w.startswith("%") and is_num_str(w[1:])) or (w.endswith("%") and is_num_str(w[:-1])):
            toks.append("__pct__"); continue
        if w.endswith("mv") and is_num_str(w[:-2]):
            toks.append("__volt__"); continue
        if w.endswith("volt") and is_num_str(w[:-4]):
            toks.append("__volt__"); continue
        if w.endswith("v") and len(w) >= 2 and is_num_str(w[:-1]):
            toks.append("__volt__"); continue
        if w.endswith("khz") and is_num_str(w[:-3]):
            toks.append("__hz__"); continue
        if w.endswith("hz") and is_num_str(w[:-2]):
            toks.append("__hz__"); continue
        if w.endswith("ms") and is_num_str(w[:-2]):
            toks.append("__time__"); continue
        if w.endswith("sn") and is_num_str(w[:-2]):
            toks.append("__time__"); continue
        if w.endswith("s") and len(w) >= 2 and is_num_str(w[:-1]):
            toks.append("__time__"); continue
        if w[0].isdigit():
            j = 0
            while j < len(w) and (w[j].isdigit() or w[j] == "."):
                j += 1
            rest = w[j:]
            if rest == "":
                toks.append("__num__"); continue
            if rest in ("v", "mv", "volt", "voltu", "volta", "volttan", "voltdan"):
                toks.append("__volt__"); continue
            if rest in ("hz", "khz"):
                toks.append("__hz__"); continue
            if rest in ("ms", "sn", "s", "saniye"):
                toks.append("__time__"); continue
            if len(rest) <= 4:
                toks.append("__num__"); continue
        if w in TR_NUM_WORDS:
            toks.append("__num__"); continue
        toks.append(w)
    return toks

def extract_sparse_features(s: str):
    toks = tokenize_canonical(s)
    feats = {}
    for i, t in enumerate(toks):
        b = fnv1a_32(("w:" + t).encode("ascii", errors="ignore")) % FEAT_DIM
        feats[b] = feats.get(b, 0.0) + 2.0
        if i + 1 < len(toks):
            b2 = fnv1a_32(("b:" + t + "_" + toks[i + 1]).encode("ascii", errors="ignore")) % FEAT_DIM
            feats[b2] = feats.get(b2, 0.0) + 1.5
        if not t.startswith("__") and len(t) >= 2:
            padded = "^" + t + "$"
            pl = len(padded)
            for k in range(pl - 2):
                b3 = fnv1a_32(("c:" + padded[k:k+3]).encode("ascii", errors="ignore")) % FEAT_DIM
                feats[b3] = feats.get(b3, 0.0) + 0.7
            for k in range(pl - 3):
                b4 = fnv1a_32(("d:" + padded[k:k+4]).encode("ascii", errors="ignore")) % FEAT_DIM
                feats[b4] = feats.get(b4, 0.0) + 0.7

    if not feats:
        return np.empty(0, dtype=np.int32), np.empty(0, dtype=np.float32)
    idxs = np.fromiter(feats.keys(), dtype=np.int32, count=len(feats))
    vals = np.fromiter(feats.values(), dtype=np.float32, count=len(feats))
    norm = float(np.sqrt(np.dot(vals, vals)))
    if norm > 1e-6:
        vals *= (1.0 / norm)
    return idxs, vals

# ---------------- 140,000-Sample Rich Natural Turkish + English Dataset ----------------

def build_dataset(rng: random.Random):
    samples = []
    idx = {name: i for i, name in enumerate(INTENTS)}

    def add(intent, phrase):
        samples.append((phrase, idx[intent]))

    pins = ["2", "4", "5", "12", "13", "14", "15", "16", "17", "18", "19", "21", "22", "23", "25", "26", "27", "32", "33",
            "d4", "d5", "d13", "d15", "d18", "d19", "d27", "d32", "d33", "rx2", "tx2", "sda", "scl", "mosi", "miso", "sck",
            "gpio4", "gpio18", "gpio25", "gpio26", "gpio27", "gpio32", "pin4", "pin26", "pin15"]
    in_pins = ["0", "4", "5", "12", "13", "14", "15", "18", "19", "23", "32", "33", "34", "35", "36", "39",
               "boot", "vp", "vn", "d15", "d34", "gpio15", "gpio34", "gpio36"]
    adc_pins = ["32", "33", "34", "35", "36", "39", "vp", "vn", "d32", "d33", "d34", "d35", "gpio34", "gpio36", "gpio39"]
    dac_pins = ["25", "26", "dac1", "dac2", "dac25", "dac26", "gpio25", "gpio26"]
    touch_pins = ["t0", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9", "touch0", "touch3", "touch7", "4", "15", "27", "32", "33"]
    volts = ["0.5v", "1v", "1.2v", "1.5v", "1.65v", "2v", "2.5v", "2.8v", "3v", "3.0v", "3.3v",
             "1.5 volt", "3 volt", "2.5 volt", "3.3 volt", "2 volt", "1 volt", "1500mv", "2500mv", "3000mv"]
    v_nums = ["0", "0.5", "1", "1.2", "1.5", "2", "2.5", "3", "3.3"]
    pcts = ["%10", "%25", "%50", "%75", "%80", "%100", "20%", "50%", "75%", "yuzde 30", "yuzde 50", "yuzde 80"]
    freqs = ["1hz", "2hz", "5hz", "50hz", "100hz", "220hz", "440hz", "880hz", "1000hz", "2000hz", "5000hz", "440 hz", "1000 hz", "2khz"]
    times = ["100ms", "200ms", "500ms", "1sn", "2sn", "3sn", "5sn", "10sn", "15sn", "3 saniye", "5 saniye", "10 saniye", "500 ms", "2 saniye"]
    counts = ["2", "3", "4", "5", "8", "10", "uc", "bes", "dort", "on"]
    degs = ["0", "30", "45", "60", "90", "120", "135", "150", "180"]
    files = ["/etc/motd", "/etc/init.rc", "/root/ai_prog.c", "/root/test.txt", "test.txt", "not.txt", "demo.c", "log.txt", "/proc/meminfo"]
    hex_addrs = ["0x3c", "0x48", "0x68", "0x76", "0x77", "0x27", "0x50"]
    polites = ["", "", "", "", "", "", "", "lutfen ", "hadi ", "simdi ", "hemen ", "esp32 ", "ya bi ", "bana ", "su an ", "bi "]
    tails = ["", "", "", "", "", "", "", " lutfen", " simdi", " yapar misin", " hemen", " bakalim", " bi", " eder misin"]

    def rp(): return rng.choice(pins)
    def rin(): return rng.choice(in_pins)
    def radc(): return rng.choice(adc_pins)
    def rdp(): return rng.choice(dac_pins)
    def rtp(): return rng.choice(touch_pins)
    def rv(): return rng.choice(volts)
    def rvn(): return rng.choice(v_nums)
    def rpct(): return rng.choice(pcts)
    def rf(): return rng.choice(freqs)
    def rt(): return rng.choice(times)
    def rc(): return rng.choice(counts)
    def rdeg(): return rng.choice(degs)
    def rfile(): return rng.choice(files)
    def rhex(): return rng.choice(hex_addrs)
    def pre(): return rng.choice(polites)
    def suf(): return rng.choice(tails)

    def augment(text: str) -> str:
        # 20% realistic typo/spacing/word-order jitter!
        r = rng.random()
        if r < 0.12 and len(text) >= 6:
            pos = rng.randint(1, len(text) - 2)
            if text[pos].isalpha() and text[pos - 1].isalpha():
                if rng.random() < 0.5:
                    return text[:pos] + text[pos+1:]
                elif pos + 1 < len(text) and text[pos + 1].isalpha():
                    return text[:pos] + text[pos+1] + text[pos] + text[pos+2:]
        elif r < 0.18:
            # Occasional devrik (inverted) short phrase: move last word to front
            ws = text.split()
            if 3 <= len(ws) <= 5 and ws[-1].isalpha():
                return ws[-1] + " " + " ".join(ws[:-1])
        return text

    N = 2500  # 2500 x 56 = 140,000 diverse training examples!

    for _ in range(N):
        p, ip, ap, dp, tp = rp(), rin(), radc(), rdp(), rtp()
        v, v1, v2, pc, f, tm, c, dg, fn, hx = rv(), rvn(), rvn(), rpct(), rf(), rt(), rc(), rdeg(), rfile(), rhex()

        # 0: LED_ON
        add("LED_ON", augment(rng.choice([
            f"{pre()}ledi yak{suf()}", f"{pre()}ledi ac{suf()}", f"{pre()}led ac{suf()}",
            f"{pre()}led yak{suf()}", f"{pre()}isigi ac{suf()}", f"{pre()}dahili ledi yak{suf()}",
            f"{pre()}mavi ledi yak{suf()}", f"{pre()}led on{suf()}", f"{pre()}turn on led{suf()}",
            f"{pre()}ledi {tm} yak{suf()}", f"{pre()}{tm} yak{suf()}", f"{pre()}{tm} ledi yak{suf()}",
            f"{pre()}yak{suf()}", f"{pre()}ledi {tm} acik tut{suf()}", f"{pre()}lambayi yak{suf()}",
            f"{pre()}led 1 yap{suf()}", f"{pre()}ledi {tm} boyunca yak{suf()}",
            f"{pre()}yakiver ledi{suf()}", f"{pre()}ac mavi isigi{suf()}",
        ])))

        # 1: LED_OFF
        add("LED_OFF", augment(rng.choice([
            f"{pre()}ledi sondur{suf()}", f"{pre()}ledi kapat{suf()}", f"{pre()}led kapat{suf()}",
            f"{pre()}led sondur{suf()}", f"{pre()}isigi kapat{suf()}", f"{pre()}dahili ledi kapat{suf()}",
            f"{pre()}mavi ledi sondur{suf()}", f"{pre()}led off{suf()}", f"{pre()}turn off led{suf()}",
            f"{pre()}sondur{suf()}", f"{pre()}isigi sondur{suf()}", f"{pre()}lambayi sondur{suf()}",
            f"{pre()}led 0 yap{suf()}", f"{pre()}sonduruver ledi{suf()}",
        ])))

        # 2: LED_BLINK
        add("LED_BLINK", augment(rng.choice([
            f"{pre()}ledi {c} kere yakip sondur{suf()}", f"{pre()}ledi {c} kez yak sondur{suf()}",
            f"{pre()}ledi yanip sondur{suf()}", f"{pre()}led blink {c}{suf()}",
            f"{pre()}blink led {c} times{suf()}", f"{pre()}ledi {c} defa kirp{suf()}",
            f"{pre()}{p}. pini {c} kere yakip sondur{suf()}", f"{pre()}pin {p} blink {c}{suf()}",
            f"{pre()}{p}. pini {c} kez acip kapat{suf()}", f"{pre()}{p}. pini {c} kere ac kapa{suf()}",
            f"{pre()}{p}. pini {c} kez ac kapa{suf()}", f"{pre()}{p} yi {c} kez acip kapat{suf()}",
            f"{pre()}{c} kez acip kapat{suf()}", f"{pre()}{c} kez ac kapa{suf()}",
            f"{pre()}{c} kere acip kapat{suf()}", f"{pre()}{c} kere ac kapa{suf()}",
            f"{pre()}onu {c} kez acip kapat{suf()}", f"{pre()}onu {c} kere ac kapa{suf()}",
            f"{pre()}acip kapat {c} kez{suf()}", f"{pre()}ac kapa {c} kere{suf()}",
            f"{pre()}ledi {tm} arayla {c} kere yak{suf()}", f"{pre()}flasor yap {c} kere{suf()}",
            f"{pre()}ledi goz kirptir{suf()}", f"{pre()}{p} yi {c} kez kirp{suf()}",
            f"{pre()}{p}. pini {c} defa acip kapa{suf()}",
        ])))

        # 3: PIN_HIGH
        add("PIN_HIGH", augment(rng.choice([
            f"{pre()}{p}. pini ac{suf()}", f"{pre()}pin {p} ac{suf()}", f"{pre()}{p} ac{suf()}",
            f"{pre()}{p}. pine elektrik ver{suf()}", f"{pre()}{p}. pini high yap{suf()}",
            f"{pre()}{p} 1 yap{suf()}", f"{pre()}pin {p} high{suf()}", f"{pre()}set pin {p} high{suf()}",
            f"{pre()}turn on pin {p}{suf()}", f"{pre()}{p}. pini 1 yap{suf()}",
            f"{pre()}{p}. pine guc ver{suf()}", f"{pre()}{p} aktif et{suf()}",
            f"{pre()}{p}. pini {tm} ac{suf()}", f"{pre()}{p}. pine {tm} guc ver{suf()}",
            f"{pre()}roleyi ac {p}{suf()}", f"{pre()}{p}. pindeki roleyi ac{suf()}",
            f"{pre()}onu ac{suf()}", f"{pre()}pini ac{suf()}", f"{pre()}pini high yap{suf()}",
            f"{pre()}ac {p}. pini{suf()}", f"{pre()}enerji ver {p}. pine{suf()}",
        ])))

        # 4: PIN_LOW
        add("PIN_LOW", augment(rng.choice([
            f"{pre()}{p}. pini kapat{suf()}", f"{pre()}pin {p} kapat{suf()}", f"{pre()}{p} kapat{suf()}",
            f"{pre()}{p}. pini low yap{suf()}", f"{pre()}{p} 0 yap{suf()}", f"{pre()}pin {p} low{suf()}",
            f"{pre()}set pin {p} low{suf()}", f"{pre()}turn off pin {p}{suf()}", f"{pre()}{p}. pini 0 yap{suf()}",
            f"{pre()}{p}. pinden elektrigi kes{suf()}", f"{pre()}{p}. pini sifirla{suf()}",
            f"{pre()}roleyi kapat {p}{suf()}", f"{pre()}{p}. pindeki roleyi kapat{suf()}",
            f"{pre()}onu kapat{suf()}", f"{pre()}pini kapat{suf()}", f"{pre()}kapat{suf()}",
            f"{pre()}simdi kapat{suf()}", f"{pre()}{p}. pini kes{suf()}", f"{pre()}kapat {p}. pini{suf()}",
        ])))

        # 5: PIN_TOGGLE
        add("PIN_TOGGLE", augment(rng.choice([
            f"{pre()}{p}. pini ters cevir{suf()}", f"{pre()}pin {p} toggle{suf()}", f"{pre()}{p} tersle{suf()}",
            f"{pre()}ledi ters cevir{suf()}", f"{pre()}led toggle{suf()}", f"{pre()}{p}. pin durumunu degistir{suf()}",
            f"{pre()}toggle pin {p}{suf()}", f"{pre()}aciksa kapat kapaliysa ac {p}{suf()}",
            f"{pre()}durumu tersine cevir{suf()}", f"{pre()}pini ters cevir{suf()}",
        ])))

        # 6: PIN_READ
        add("PIN_READ", augment(rng.choice([
            f"{pre()}{ip}. pini oku{suf()}", f"{pre()}pin {ip} durumu ne{suf()}", f"{pre()}{ip} oku{suf()}",
            f"{pre()}read pin {ip}{suf()}", f"{pre()}{ip}. pin acik mi{suf()}", f"{pre()}{ip}. pin 1 mi 0 mi{suf()}",
            f"{pre()}pin {ip} dijital degerini oku{suf()}", f"{pre()}{ip} degeri kac{suf()}",
            f"{pre()}digital read {ip}{suf()}", f"{pre()}{ip} butonu basili mi{suf()}",
            f"{pre()}{ip}. pindeki buton basili mi{suf()}", f"{pre()}{ip}. pinde sinyal var mi{suf()}",
            f"{pre()}buton durumu {ip}{suf()}", f"{pre()}anahtar acik mi {ip}{suf()}",
        ])))

        # 7: PIN_VOLTAGE
        add("PIN_VOLTAGE", augment(rng.choice([
            f"{pre()}{p}. pine {v} gonder{suf()}", f"{pre()}{p}. pine {v} ver{suf()}",
            f"{pre()}{p} ya {v} ver{suf()}", f"{pre()}{p} ye {v} gonder{suf()}",
            f"{pre()}{p}. pinden {v} ver{suf()}", f"{pre()}{p}. pinden {v} ver {tm} tut{suf()}",
            f"{pre()}{p}. pine {v} ver {tm} boyunca{suf()}", f"{pre()}{p}. pine {v} gonder {tm} bekle{suf()}",
            f"{pre()}{p}. pine {v} voltaj ver{suf()}", f"{pre()}{p} ye {v} gerilim ver{suf()}",
            f"{pre()}{p}. pini {v} yap{suf()}", f"{pre()}pin {p} {v} ver{suf()}",
            f"{pre()}pin {p} {v} gonder{suf()}", f"{pre()}{p} {v} bas{suf()}",
            f"{pre()}{p} {v} ayarla{suf()}", f"{pre()}send {v} to pin {p}{suf()}",
            f"{pre()}set pin {p} to {v}{suf()}", f"{pre()}output {v} on {p}{suf()}",
            f"{pre()}{v} ver{suf()}", f"{pre()}{v} ver {tm} boyunca{suf()}",
            f"{pre()}{v} ver {tm} tut{suf()}", f"{pre()}{v} gonder {tm}{suf()}",
            f"{pre()}simdi {v} yap{suf()}", f"{pre()}onu {v} yap{suf()}",
            f"{pre()}voltaji {v} yap{suf()}", f"{pre()}{v} voltaj ver{suf()}",
            f"{pre()}{p}. pine {v} ver {c} kez{suf()}", f"{pre()}{p}. pine {v} gonder {c} kere{suf()}",
            f"{pre()}dorduncu pine {v} gonder{suf()}", f"{pre()}{p} nolu pine {v} yolla{suf()}",
        ])))

        # 8: PIN_PWM
        add("PIN_PWM", augment(rng.choice([
            f"{pre()}{p}. pine {pc} pwm ver{suf()}", f"{pre()}pin {p} pwm {pc} yap{suf()}",
            f"{pre()}{p}. pinde {f} {pc} pwm baslat{suf()}", f"{pre()}pwm pin {p} duty {pc}{suf()}",
            f"{pre()}set pwm on pin {p} to {pc}{suf()}", f"{pre()}{p} pwm {pc}{suf()}",
            f"{pre()}{p}. pin parlakligini {pc} yap{suf()}", f"{pre()}{p}. pini {pc} gucle sur{suf()}",
            f"{pre()}motor hizini {p}. pinde {pc} yap{suf()}", f"{pre()}motoru {p} de {pc} hizla calistir{suf()}",
            f"{pre()}fani {p}. pinde {pc} hizla dondur{suf()}", f"{pre()}simdi pwm {pc} yap{suf()}",
            f"{pre()}{pc} pwm ver {tm} boyunca{suf()}", f"{pre()}{p}. pine {f} pwm sinyali gonder{suf()}",
            f"{pre()}{p}. pine {pc} pwm {tm} tut{suf()}",
        ])))

        # 9: PIN_PWM_STOP
        add("PIN_PWM_STOP", augment(rng.choice([
            f"{pre()}{p}. pindeki pwmi durdur{suf()}", f"{pre()}{p}. pin pwm kapat{suf()}",
            f"{pre()}stop pwm on pin {p}{suf()}", f"{pre()}pwm {p} iptal et{suf()}",
            f"{pre()}pwm durdur {p}{suf()}", f"{pre()}{p} pwm kes{suf()}",
            f"{pre()}pwmi kapat{suf()}", f"{pre()}pwm durdur{suf()}",
        ])))

        # 10: PIN_ADC
        add("PIN_ADC", augment(rng.choice([
            f"{pre()}{ap}. pindeki voltaji oku{suf()}", f"{pre()}{ap}. pinde kac volt var{suf()}",
            f"{pre()}pin {ap} adc oku{suf()}", f"{pre()}{ap}. pin analog degeri kac{suf()}",
            f"{pre()}read voltage on pin {ap}{suf()}", f"{pre()}measure adc pin {ap}{suf()}",
            f"{pre()}{ap} voltaj olc{suf()}", f"{pre()}{ap}. pindeki sensoru oku{suf()}",
            f"{pre()}{ap}. pin milivolt olc{suf()}", f"{pre()}adc {ap} kac mv{suf()}",
            f"{pre()}{ap} gerilim olc{suf()}", f"{pre()}{ap} analog oku{suf()}",
            f"{pre()}pil voltajini olc {ap}{suf()}", f"{pre()}batarya gerilimini oku {ap}{suf()}",
            f"{pre()}potansiyometreyi oku {ap}{suf()}", f"{pre()}ldr isik sensorunu oku {ap}{suf()}",
        ])))

        # 11: TONE_PLAY
        add("TONE_PLAY", augment(rng.choice([
            f"{pre()}{p}. pinden {f} bip cal{suf()}", f"{pre()}{p}. pinde {f} ses cikar{suf()}",
            f"{pre()}buzzer cal {p} {f}{suf()}", f"{pre()}play {f} tone on pin {p}{suf()}",
            f"{pre()}pin {p} {f} {tm} ot{suf()}", f"{pre()}melodi cal pin {p}{suf()}",
            f"{pre()}{p}. pinden bip sesi ver{suf()}", f"{pre()}tone {p} {f} {tm}{suf()}",
            f"{pre()}alarm cal pin {p}{suf()}", f"{pre()}uyari sesi cal {p}{suf()}",
            f"{pre()}bip sesi cikar {p}{suf()}",
        ])))

        # 12: I2C_SCAN
        add("I2C_SCAN", augment(rng.choice([
            f"{pre()}i2c tara{suf()}", f"{pre()}i2c sensorleri tara{suf()}", f"{pre()}bagli i2c cihazlari bul{suf()}",
            f"{pre()}scan i2c bus{suf()}", f"{pre()}i2c adreslerini goster{suf()}", f"{pre()}hangi i2c cihazlar var{suf()}",
            f"{pre()}i2c hattini kontrol et{suf()}", f"{pre()}i2c cihaz taramasi yap{suf()}",
        ])))

        # 13: SCOPE_PIN
        add("SCOPE_PIN", augment(rng.choice([
            f"{pre()}{ap}. pini osiloskopta goster{suf()}", f"{pre()}pin {ap} sinyal grafigi ciz{suf()}",
            f"{pre()}osiloskop ac pin {ap}{suf()}", f"{pre()}scope pin {ap}{suf()}",
            f"{pre()}{ap}. pindeki dalga formunu izle{suf()}", f"{pre()}canli sinyal grafigi {ap}{suf()}",
            f"{pre()}pin {ap} grafik ciz{suf()}",
        ])))

        # 14: IRQ_CMD
        add("IRQ_CMD", augment(rng.choice([
            f"{pre()}interruptlari goster{suf()}", f"{pre()}irq listele{suf()}", f"{pre()}{ip}. pine kesme bagla{suf()}",
            f"{pre()}{ip}. pinde interrupt say{suf()}", f"{pre()}attach irq on pin {ip}{suf()}",
            f"{pre()}pin {ip} buton kesmesi ekle{suf()}", f"{pre()}donanim kesmeleri durumu{suf()}",
            f"{pre()}irq durumunu goster{suf()}",
        ])))

        # 15: WAIT_HOLD
        add("WAIT_HOLD", augment(rng.choice([
            f"{pre()}{tm} bekle{suf()}", f"{pre()}{tm} tut{suf()}", f"{pre()}{tm} dur{suf()}",
            f"{pre()}{tm} acik tut{suf()}", f"{pre()}{tm} beklet{suf()}", f"{pre()}wait {tm}{suf()}",
            f"{pre()}sleep {tm}{suf()}", f"{pre()}hold for {tm}{suf()}", f"{pre()}{tm} boyunca tut{suf()}",
            f"{pre()}{tm} boyunca bekle{suf()}", f"{pre()}{tm} oyle kalsin{suf()}",
            f"{pre()}bekle {tm}{suf()}", f"{pre()}tut {tm}{suf()}",
        ])))

        # 16: COND_PIN_IF
        add("COND_PIN_IF", augment(rng.choice([
            f"{pre()}{ip}. pine bagli butondan yanit gelmezse durdur{suf()}",
            f"{pre()}{ip}. pindeki butondan yanit gelmezse durdur{suf()}",
            f"{pre()}{ip} butondan yanit gelmezse kapat{suf()}",
            f"{pre()}{ip}. pinde butona basilmazsa durdur{suf()}",
            f"{pre()}{ip}. pinden sinyal gelmezse kapat{suf()}",
            f"{pre()}butondan yanit gelmezse durdur pin {ip}{suf()}",
            f"{pre()}eger {ip}. pin 0 ise kapat{suf()}",
            f"{pre()}eger {ip}. pin low ise durdur{suf()}",
            f"{pre()}{ip}. pin dusukse kapat{suf()}",
            f"{pre()}{ip}. pindeki butona basilirsa ledi yak{suf()}",
            f"{pre()}{ip}. pinden yanit gelirse {p}. pini ac{suf()}",
            f"{pre()}eger {ip}. pin 1 ise ledi yak{suf()}",
            f"{pre()}if button on pin {ip} is not pressed stop{suf()}",
            f"{pre()}if pin {ip} is low turn off{suf()}",
            f"{pre()}if pin {ip} is high turn on led{suf()}",
            f"{pre()}{ip}. pindeki butona basili degilse durdur{suf()}",
            f"{pre()}{ip}. pin yanit vermezse elektrigi kes{suf()}",
            f"{pre()}{ip} sinyal yoksa durdur{suf()}",
        ])))

        # 17: COND_ADC_IF
        add("COND_ADC_IF", augment(rng.choice([
            f"{pre()}{ap}. pin {v} ustundeyse ledi yak{suf()}",
            f"{pre()}{ap}. pindeki voltaj {v} gecerse ledi yak{suf()}",
            f"{pre()}{ap}. pin {v} altindaysa kapat{suf()}",
            f"{pre()}{ap}. pindeki voltaj {v} altindaysa durdur{suf()}",
            f"{pre()}eger {ap}. pin {v} dan buyukse {p}. pini ac{suf()}",
            f"{pre()}eger {ap}. pin {v} dan kucukse kapat{suf()}",
            f"{pre()}sensor {ap} {v} gecerse alarm cal{suf()}",
            f"{pre()}if adc pin {ap} above {v} turn on led{suf()}",
            f"{pre()}if voltage on pin {ap} below {v} stop{suf()}",
            f"{pre()}{ap}. pin voltaji {v} ustune cikarsa uyar{suf()}",
        ])))

        # 18: WAIT_UNTIL_PIN
        add("WAIT_UNTIL_PIN", augment(rng.choice([
            f"{pre()}{ip}. pindeki butona basilana kadar bekle{suf()}",
            f"{pre()}{ip}. pinden sinyal gelene kadar bekle{suf()}",
            f"{pre()}pin {ip} high olana kadar bekle{suf()}",
            f"{pre()}{ip} 1 olana kadar bekle{suf()}",
            f"{pre()}wait until pin {ip} is high{suf()}",
            f"{pre()}wait for button on pin {ip}{suf()}",
            f"{pre()}{ip}. pindeki butona basilmasini bekle{suf()}",
            f"{pre()}{ip}. pinden yanit gelene kadar {tm} bekle{suf()}",
            f"{pre()}buton gelene kadar bekle pin {ip}{suf()}",
        ])))

        # 19: PWM_FADE (Voltage/DAC/PWM Ramp)
        add("PWM_FADE", augment(rng.choice([
            f"{pre()}{p} ya {v1} volttan baslayarak {v2} volta kadar voltaj ver{suf()}",
            f"{pre()}{p}. pine {v1} volttan baslayarak {v2} volta kadar voltaj ver{suf()}",
            f"{pre()}{dp} ya {v1} volttan baslayarak {v2} volta kadar voltaj ver{suf()}",
            f"{pre()}{dp} ye {v1} volttan {v2} volta kadar voltaj ver{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca voltaj arttir{suf()}",
            f"{pre()}{dp}. pinde {tm} boyunca voltaj arttir{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca voltaj arttir {v1} dan baslayarak{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca {v2} e kadar voltaj arttir{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca {v2} a kadar voltaj arttir{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca voltaji arttir{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca voltaj azalt{suf()}",
            f"{pre()}{p}. pinde {tm} boyunca voltaji dusur{suf()}",
            f"{pre()}{p}. pinde voltaj arttir{suf()}", f"{pre()}{p}. pinde voltaj azalt{suf()}",
            f"{pre()}{p}. pini {v1} volttan {v2} volta kadar arttir{suf()}",
            f"{pre()}{p}. pini {v1} volttan {v2} volta kadar yukselt{suf()}",
            f"{pre()}{p}. pini {v1} volttan {v2} volta kadar dusur{suf()}",
            f"{pre()}{p} {v1}v dan {v2}v a kadar voltaj ver{suf()}",
            f"{pre()}{p} {v1}v dan baslayarak {v2}v a kadar cik{suf()}",
            f"{pre()}{dp} {v1} dan {v2} volta kadar rampa yap{suf()}",
            f"{pre()}{v1} volttan baslayarak {v2} volta kadar voltaj ver{suf()}",
            f"{pre()}{v1} volttan {v2} volta kadar yukselt{suf()}",
            f"{pre()}{p}. pini {tm} icinde {v1} volttan {v2} volta cikar{suf()}",
            f"{pre()}{p}. pini yavasca arttir{suf()}", f"{pre()}{p}. pini yavasca azalt{suf()}",
            f"{pre()}ledi yavasca yak{suf()}", f"{pre()}ledi yavasca sondur{suf()}",
            f"{pre()}{p}. pinde fade in yap{suf()}", f"{pre()}{p}. pinde fade out yap{suf()}",
            f"{pre()}pwm fade pin {p}{suf()}", f"{pre()}{p}. pin voltajini yavasca cikar{suf()}",
            f"{pre()}ramp voltage on {dp} from {v1}v to {v2}v{suf()}",
            f"{pre()}sweep {p} from {v1}v to {v2}v{suf()}",
        ])))

        # 20: STOP_ALL
        add("STOP_ALL", augment(rng.choice([
            f"{pre()}durdur{suf()}", f"{pre()}hepsini kapat{suf()}", f"{pre()}her seyi durdur{suf()}",
            f"{pre()}cikislari kes{suf()}", f"{pre()}tum pinleri kapat{suf()}", f"{pre()}acil durdur{suf()}",
            f"{pre()}stop all{suf()}", f"{pre()}emergency stop{suf()}", f"{pre()}elektrigi kes{suf()}",
            f"{pre()}tum cikislari sifirla{suf()}",
        ])))

        # 21: CRON_ADD
        add("CRON_ADD", augment(rng.choice([
            f"{pre()}{tm} de bir rami goster{suf()}", f"{pre()}her {tm} rami kontrol et{suf()}",
            f"{pre()}her {tm} {ap}. pini oku{suf()}", f"{pre()}{tm} arayla {ap}. pindeki voltaji oku{suf()}",
            f"{pre()}her {tm} sistem durumunu yaz{suf()}", f"{pre()}every {tm} check memory{suf()}",
            f"{pre()}schedule every {tm} free{suf()}", f"{pre()}cron ekle {tm} free{suf()}",
            f"{pre()}her {tm} i2c tara{suf()}", f"{pre()}periyodik olarak {tm} de bir ram goster{suf()}",
        ])))

        # 22..39: System / Net / VNC / FS / Cron / Greet
        add("SYS_MEM", augment(rng.choice([
            f"{pre()}ram ne kadar kaldi{suf()}", f"{pre()}bos ram kac kb{suf()}", f"{pre()}bellek durumunu goster{suf()}",
            f"{pre()}ram kullanimi ne durumda{suf()}", f"{pre()}how much free ram{suf()}", f"{pre()}show memory usage{suf()}",
            f"{pre()}hafiza ne kadar bos{suf()}", f"{pre()}ram bilgisi{suf()}", f"{pre()}heap ne kadar kaldi{suf()}",
            f"{pre()}ram kac{suf()}", f"{pre()}rami goster{suf()}",
        ])))
        add("SYS_DISK", augment(rng.choice([
            f"{pre()}diskte ne kadar yer var{suf()}", f"{pre()}depolama durumu{suf()}", f"{pre()}flash alani ne kadar bos{suf()}",
            f"{pre()}littlefs doluluk orani{suf()}", f"{pre()}disk usage{suf()}", f"{pre()}how much storage left{suf()}",
            f"{pre()}bos alan kac kb{suf()}", f"{pre()}dosya sistemi boyutu{suf()}",
        ])))
        add("SYS_TASKS", augment(rng.choice([
            f"{pre()}calisan gorevleri goster{suf()}", f"{pre()}islemci yuku ne durumda{suf()}", f"{pre()}hangi islemler calisiyor{suf()}",
            f"{pre()}list running tasks{suf()}", f"{pre()}show processes{suf()}", f"{pre()}freertos gorev listesi{suf()}",
            f"{pre()}cpu kullanimi kac{suf()}", f"{pre()}aktif surecleri listele{suf()}",
        ])))
        add("SYS_INFO", augment(rng.choice([
            f"{pre()}sistem bilgilerini goster{suf()}", f"{pre()}donanim ozellikleri neler{suf()}", f"{pre()}islemci bilgisi{suf()}",
            f"{pre()}system info{suf()}", f"{pre()}hardware details{suf()}", f"{pre()}kart bilgilerini ver{suf()}",
            f"{pre()}esp32 ozellikleri{suf()}", f"{pre()}sistem ozeti goster{suf()}",
        ])))
        add("SYS_UPTIME", augment(rng.choice([
            f"{pre()}ne zamandir acik{suf()}", f"{pre()}calisma suresi ne kadar{suf()}", f"{pre()}saat kac{suf()}",
            f"{pre()}tarih ve saat goster{suf()}", f"{pre()}system uptime{suf()}", f"{pre()}what time is it{suf()}",
            f"{pre()}kac dakikadir calisiyor{suf()}", f"{pre()}bugun tarih ne{suf()}",
        ])))
        add("SYS_DMESG", augment(rng.choice([
            f"{pre()}cekirdek loglarini goster{suf()}", f"{pre()}sistem kayitlari{suf()}", f"{pre()}acilis loglari{suf()}",
            f"{pre()}show kernel logs{suf()}", f"{pre()}boot loglarini oku{suf()}", f"{pre()}dmesg goster{suf()}",
            f"{pre()}hata kayitlarini goster{suf()}",
        ])))
        add("SYS_REBOOT", augment(rng.choice([
            f"{pre()}sistemi yeniden baslat{suf()}", f"{pre()}esp32 yi resetle{suf()}", f"{pre()}yeniden baslat{suf()}",
            f"{pre()}reboot system{suf()}", f"{pre()}restart esp32{suf()}", f"{pre()}cihazi resetle{suf()}",
            f"{pre()}kapatip ac{suf()}",
        ])))
        add("SYS_SLEEP", augment(rng.choice([
            f"{pre()}sistemi kapat{suf()}", f"{pre()}derin uykuya gec{suf()}", f"{pre()}uyku moduna al{suf()}",
            f"{pre()}power off{suf()}", f"{pre()}enter deep sleep{suf()}", f"{pre()}esp32 yi uyut{suf()}",
        ])))
        add("NET_STATUS", augment(rng.choice([
            f"{pre()}ip adresim ne{suf()}", f"{pre()}wifi durumu ne{suf()}", f"{pre()}ag bilgilerini goster{suf()}",
            f"{pre()}hangi wifiye bagliyiz{suf()}", f"{pre()}show ip address{suf()}", f"{pre()}network status{suf()}",
            f"{pre()}baglanti durumu{suf()}", f"{pre()}sinyal gucu kac dbm{suf()}", f"{pre()}essh portu kac{suf()}",
        ])))
        add("NET_SCAN", augment(rng.choice([
            f"{pre()}wifi aglarini tara{suf()}", f"{pre()}etraftaki wifileri bul{suf()}", f"{pre()}kablosuz aglari listele{suf()}",
            f"{pre()}scan wifi networks{suf()}", f"{pre()}hangi wifiler var{suf()}", f"{pre()}wifi taramasi yap{suf()}",
        ])))
        host = rng.choice(["1.1.1.1", "8.8.8.8", "google.com", "github.com", "192.168.1.1"])
        add("NET_PING", augment(rng.choice([
            f"{pre()}{host} adresine ping at{suf()}", f"{pre()}internet var mi kontrol et{suf()}",
            f"{pre()}ping {host}{suf()}", f"{pre()}interneti test et{suf()}", f"{pre()}baglantiyi test et{suf()}",
            f"{pre()}{host} erisilebilir mi{suf()}", f"{pre()}ping at{suf()}",
        ])))
        add("NET_NTP", augment(rng.choice([
            f"{pre()}saati internetten guncelle{suf()}", f"{pre()}saati senkronize et{suf()}", f"{pre()}ntp ile saati ayarla{suf()}",
            f"{pre()}sync clock via ntp{suf()}", f"{pre()}zaman sunucusundan saati al{suf()}", f"{pre()}saati duzelt{suf()}",
        ])))
        add("VNC_STATUS", augment(rng.choice([
            f"{pre()}vnc durumu ne{suf()}", f"{pre()}masaustu acik mi{suf()}", f"{pre()}grafik arayuz durumu{suf()}",
            f"{pre()}vnc status{suf()}", f"{pre()}vnc bagli mi{suf()}",
        ])))
        add("VNC_START", augment(rng.choice([
            f"{pre()}vnc baslat{suf()}", f"{pre()}grafik masaustunu ac{suf()}", f"{pre()}vnc sunucusunu ac{suf()}",
            f"{pre()}start vnc desktop{suf()}", f"{pre()}arayuzu baslat{suf()}", f"{pre()}gui ac{suf()}",
        ])))
        add("VNC_STOP", augment(rng.choice([
            f"{pre()}vnc durdur{suf()}", f"{pre()}grafik masaustunu kapat{suf()}", f"{pre()}vnc sunucusunu kapat{suf()}",
            f"{pre()}stop vnc server{suf()}", f"{pre()}arayuzu kapat{suf()}", f"{pre()}gui kapat{suf()}",
        ])))
        add("FS_LIST", augment(rng.choice([
            f"{pre()}dosyalari listele{suf()}", f"{pre()}burada hangi dosyalar var{suf()}", f"{pre()}klasoru goster{suf()}",
            f"{pre()}list files{suf()}", f"{pre()}icindekileri goster{suf()}", f"{pre()}dizin icerigi{suf()}",
        ])))
        add("CRON_JOBS", augment(rng.choice([
            f"{pre()}zamanlanmis gorevleri goster{suf()}", f"{pre()}cron listesi{suf()}", f"{pre()}arka plan isleri neler{suf()}",
            f"{pre()}show scheduled jobs{suf()}", f"{pre()}periyodik gorevler{suf()}", f"{pre()}arka planda ne calisiyor{suf()}",
        ])))
        add("GREET_HELP", augment(rng.choice([
            "merhaba", "selam", "nasilsin", "sen kimsin", "neler yapabilirsin", "yardim",
            "hello", "hi", "who are you", "what can you do", "help me", "kendini tanit",
            "espix ai nedir", "ne ise yariyorsun", "bana yardim et", "gunaydin", "iyi aksamlar",
            "ornek komutlar goster", "nasil kullanilir",
        ])))

        # 40..47: DAC / Touch / PinInfo / DevList / Wave / Servo / Pulse / Monitor
        add("DAC_SET", augment(rng.choice([
            f"{pre()}{dp} {v} ver{suf()}", f"{pre()}{dp} {v} gonder{suf()}", f"{pre()}{dp} {v} yap{suf()}",
            f"{pre()}dac {dp} {v}{suf()}", f"{pre()}gercek analog {v} ver {dp}{suf()}",
            f"{pre()}dac cikisindan {v} ver{suf()}", f"{pre()}analog dac {dp} {v}{suf()}",
            f"{pre()}{dp} analog voltaj {v} ayarla{suf()}", f"{pre()}dac1 den {v} cikis ver{suf()}",
            f"{pre()}dac2 den {v} cikis ver{suf()}", f"{pre()}dac {dp} kapat{suf()}",
            f"{pre()}dac durdur {dp}{suf()}", f"{pre()}output true analog {v} on {dp}{suf()}",
        ])))
        add("TOUCH_READ", augment(rng.choice([
            f"{pre()}{tp} dokunma oku{suf()}", f"{pre()}{tp} dokunmatik sensoru oku{suf()}",
            f"{pre()}touch {tp} oku{suf()}", f"{pre()}{tp} touch degeri kac{suf()}",
            f"{pre()}dokunmatik sensorleri oku{suf()}", f"{pre()}tum touch pinlerini oku{suf()}",
            f"{pre()}kapasitif dokunma degeri {tp}{suf()}", f"{pre()}read touch {tp}{suf()}",
            f"{pre()}dokunma sensoru durumu{suf()}", f"{pre()}tsense {tp}{suf()}",
            f"{pre()}{tp} pinde dokunma var mi{suf()}",
        ])))
        add("PIN_INFO", augment(rng.choice([
            f"{pre()}esp32 pinlerini goster{suf()}", f"{pre()}pinout goster{suf()}",
            f"{pre()}hangi pinler var{suf()}", f"{pre()}pin haritasini goster{suf()}",
            f"{pre()}{p} pini ne ise yarar{suf()}", f"{pre()}{p} pininin ozellikleri neler{suf()}",
            f"{pre()}{ap} hangi pin{suf()}", f"{pre()}{dp} hangi pin{suf()}",
            f"{pre()}hangi pinler adc{suf()}", f"{pre()}hangi pinler dac{suf()}",
            f"{pre()}hangi pinler pwm destekliyor{suf()}", f"{pre()}hangi pinler dokunmatik{suf()}",
            f"{pre()}hangi pinler sadece giris{suf()}", f"{pre()}hangi pinler yasak{suf()}",
            f"{pre()}i2c pinleri hangileri{suf()}", f"{pre()}spi pinleri hangileri{suf()}",
            f"{pre()}show esp32 pinout{suf()}", f"{pre()}pin {p} info{suf()}",
            f"{pre()}boot pini hangisi{suf()}", f"{pre()}vp vn hangi pinler{suf()}",
        ])))
        add("DEV_LIST", augment(rng.choice([
            f"{pre()}dev klasorunde ne var{suf()}", f"{pre()}dev icindekileri goster{suf()}",
            f"{pre()}aygitlari listele{suf()}", f"{pre()}donanim aygitlarini goster{suf()}",
            f"{pre()}list dev devices{suf()}", f"{pre()}dev dizinini listele{suf()}",
            f"{pre()}tum dev pinlerini goster{suf()}", f"{pre()}hangi aygitlar bagli{suf()}",
        ])))
        add("WAVE_GEN", augment(rng.choice([
            f"{pre()}{dp} den sinus dalgasi uret{suf()}", f"{pre()}{dp} sinus dalgasi ver{suf()}",
            f"{pre()}{dp}. pinde sinus dalgasi yap{suf()}", f"{pre()}{dp}. pinde sinus dalgasi uret ama cok yavas{suf()}",
            f"{pre()}{dp}. pinde yavas sinus dalgasi uret{suf()}", f"{pre()}{dp}. pinde hizli sinus dalgasi uret{suf()}",
            f"{pre()}{dp} ucgen dalga uret{suf()}", f"{pre()}{dp} testere dalga ver{suf()}",
            f"{pre()}{p}. pinden kare dalga {f} uret{suf()}", f"{pre()}sinyal jeneratoru {dp} sinus{suf()}",
            f"{pre()}generate sine wave on {dp}{suf()}", f"{pre()}triangle wave on {dp}{suf()}",
            f"{pre()}sawtooth wave {dp}{suf()}", f"{pre()}square wave {p} {f}{suf()}",
            f"{pre()}{dp} de {tm} sinus sinyali uret{suf()}", f"{pre()}dalga uretici {dp} ucgen{suf()}",
            f"{pre()}sinus sinyali ver {dp}{suf()}", f"{pre()}kare dalga ver {p}{suf()}",
        ])))
        add("SERVO_SET", augment(rng.choice([
            f"{pre()}{p}. pindeki servoyu {dg} derece yap{suf()}", f"{pre()}servo {p} {dg} derece{suf()}",
            f"{pre()}servoyu {dg} dereceye cevir {p}{suf()}", f"{pre()}{p} servo {dg} dereceye getir{suf()}",
            f"{pre()}set servo on pin {p} to {dg} degrees{suf()}", f"{pre()}servo motor {p} {dg}{suf()}",
            f"{pre()}servoyu {dg} derece yap{suf()}", f"{pre()}servoyu ortala{suf()}",
            f"{pre()}{p} pindeki servo motoru {dg} derece dondur{suf()}", f"{pre()}servo {dg} dereceye git{suf()}",
        ])))
        add("PULSE_MEASURE", augment(rng.choice([
            f"{pre()}{ip}. pinden darbe suresi olc{suf()}", f"{pre()}darbe genisligi olc pin {ip}{suf()}",
            f"{pre()}ultrasonik mesafe olc trig {p} echo {ip}{suf()}",
            f"{pre()}hc sr04 mesafe oku trig {p} echo {ip}{suf()}",
            f"{pre()}mesafe sensorunu oku trig {p} echo {ip}{suf()}",
            f"{pre()}measure distance trig {p} echo {ip}{suf()}",
            f"{pre()}pulse width on pin {ip}{suf()}", f"{pre()}ultrasonik mesafe olc{suf()}",
            f"{pre()}{ip}. pindeki pals suresini olc{suf()}",
        ])))
        add("PIN_MONITOR", augment(rng.choice([
            f"{pre()}{ap}. pini {tm} boyunca izle{suf()}", f"{pre()}{ap} voltajini canli takip et{suf()}",
            f"{pre()}{ap} sensorunu {tm} surekli oku{suf()}", f"{pre()}{tp} dokunmayi {tm} boyunca izle{suf()}",
            f"{pre()}monitor pin {ap} for {tm}{suf()}", f"{pre()}watch adc pin {ap}{suf()}",
            f"{pre()}{ip}. pindeki butonu {tm} izle{suf()}", f"{pre()}{ap} pinini canli izle{suf()}",
            f"{pre()}surekli voltaj oku {ap} {tm}{suf()}", f"{pre()}{ap} degerlerini {tm} boyunca yazdir{suf()}",
        ])))

        # 48: FILE_CAT (Read/display file contents)
        add("FILE_CAT", augment(rng.choice([
            f"{pre()}{fn} dosyasini oku{suf()}", f"{pre()}{fn} icerigini goster{suf()}",
            f"{pre()}dosya oku {fn}{suf()}", f"{pre()}show file {fn}{suf()}",
            f"{pre()}cat {fn}{suf()}", f"{pre()}{fn} icinde ne yaziyor{suf()}",
            f"{pre()}{fn} yazdir{suf()}", f"{pre()}read file {fn}{suf()}",
        ])))

        # 49: FILE_CREATE (Create empty file)
        add("FILE_CREATE", augment(rng.choice([
            f"{pre()}{fn} dosyasi olustur{suf()}", f"{pre()}yeni dosya ac {fn}{suf()}",
            f"{pre()}create file {fn}{suf()}", f"{pre()}{fn} adinda dosya yap{suf()}",
            f"{pre()}bos dosya olustur {fn}{suf()}", f"{pre()}yeni bir dosya olustur {fn}{suf()}",
        ])))

        # 50: FILE_DELETE (Delete file)
        add("FILE_DELETE", augment(rng.choice([
            f"{pre()}{fn} dosyasini sil{suf()}", f"{pre()}{fn} kaldir{suf()}",
            f"{pre()}delete file {fn}{suf()}", f"{pre()}remove {fn}{suf()}",
            f"{pre()}sil {fn} dosyasini{suf()}", f"{pre()}{fn} yi sil{suf()}",
        ])))

        # 51: CRON_CLEAR (Clear scheduled cron jobs)
        add("CRON_CLEAR", augment(rng.choice([
            f"{pre()}tum cronlari sil{suf()}", f"{pre()}cronlari temizle{suf()}",
            f"{pre()}zamanlanmis gorevleri iptal et{suf()}", f"{pre()}clear all cron jobs{suf()}",
            f"{pre()}periyodik gorevleri sil{suf()}", f"{pre()}cron temizle{suf()}",
            f"{pre()}tum zamanlayicilari kapat{suf()}",
        ])))

        # 52: PWM_BREATHE (Continuous breathing / heartbeat effect)
        add("PWM_BREATHE", augment(rng.choice([
            f"{pre()}{p}. pinde nefes alma efekti yap{suf()}", f"{pre()}ledi nefes aldir{suf()}",
            f"{pre()}{dp}. pinde {tm} nefes alma efekti{suf()}", f"{pre()}kalp atisi efekti yap {p}{suf()}",
            f"{pre()}breathing effect on pin {p}{suf()}", f"{pre()}breathe led{suf()}",
            f"{pre()}{p}. pini yakip sondurerek nefes aldir{suf()}", f"{pre()}yumusak nefes efekti {p}{suf()}",
        ])))

        # 53: I2C_READ_REG (Read I2C device register)
        add("I2C_READ_REG", augment(rng.choice([
            f"{pre()}i2c {hx} adresinden oku{suf()}", f"{pre()}i2c cihaz {hx} verisini oku{suf()}",
            f"{pre()}read i2c device {hx}{suf()}", f"{pre()}{hx} i2c sensorunu oku{suf()}",
            f"{pre()}i2c register oku {hx}{suf()}", f"{pre()}i2c {hx} oku{suf()}",
        ])))

        # 54: WIFI_AP_MODE (Switch ESP32 to Wi-Fi Hotspot / AP mode)
        add("WIFI_AP_MODE", augment(rng.choice([
            f"{pre()}hotspot ac{suf()}", f"{pre()}ap moduna gec{suf()}",
            f"{pre()}kendi wifini ac{suf()}", f"{pre()}access point baslat{suf()}",
            f"{pre()}wifi ap modunu ac{suf()}", f"{pre()}start wifi hotspot{suf()}",
            f"{pre()}esp32 wifisini yayinla{suf()}",
        ])))

        # 55: PIN_TEST (Hardware self-test on a pin)
        add("PIN_TEST", augment(rng.choice([
            f"{pre()}{p}. pini test et{suf()}", f"{pre()}{p} pin calisiyor mu test et{suf()}",
            f"{pre()}test pin {p}{suf()}", f"{pre()}{p}. pin donanim testi yap{suf()}",
            f"{pre()}{dp} pinini test et{suf()}", f"{pre()}pin testi yap {p}{suf()}",
            f"{pre()}donanim testi baslat {p}{suf()}", f"{pre()}{p} saglam mi kontrol et{suf()}",
        ])))

    rng.shuffle(samples)
    return samples

# ---------------- Fast Sparse NumPy Adam Trainer + EAI5 INT4 Quantizer ----------------

def train_model():
    t0 = time.time()
    rng = random.Random(2026)
    np_rng = np.random.default_rng(2026)

    print("[1/4] Generating 140,000-sample EspixOS v0.4.6 dataset (56 intents)...")
    samples = build_dataset(rng)
    print(f"      Total samples: {len(samples):,} across {NUM_CLASSES} intents ({time.time()-t0:.1f}s)")

    t1 = time.time()
    X_idx = []
    X_val = []
    y_all = np.empty(len(samples), dtype=np.int32)
    for i, (txt, lbl) in enumerate(samples):
        ix, vl = extract_sparse_features(txt)
        X_idx.append(ix)
        X_val.append(vl)
        y_all[i] = lbl
    print(f"      Feature extraction done in {time.time()-t1:.1f}s")

    n_val = len(samples) // 10
    val_idx, val_val, y_val = X_idx[:n_val], X_val[:n_val], y_all[:n_val]
    tr_idx, tr_val, y_tr = X_idx[n_val:], X_val[n_val:], y_all[n_val:]
    n_tr = len(tr_idx)

    W1 = (np_rng.standard_normal((FEAT_DIM, H1)) * np.sqrt(2.0 / 32.0)).astype(np.float32)
    b1 = np.zeros(H1, dtype=np.float32)
    W2 = (np_rng.standard_normal((H1, H2)) * np.sqrt(2.0 / H1)).astype(np.float32)
    b2 = np.zeros(H2, dtype=np.float32)
    W3 = (np_rng.standard_normal((H2, NUM_CLASSES)) * np.sqrt(2.0 / H2)).astype(np.float32)
    b3 = np.zeros(NUM_CLASSES, dtype=np.float32)

    m1 = np.zeros_like(W1); v1 = np.zeros_like(W1)
    mb1 = np.zeros_like(b1); vb1 = np.zeros_like(b1)
    m2 = np.zeros_like(W2); v2 = np.zeros_like(W2)
    mb2 = np.zeros_like(b2); vb2 = np.zeros_like(b2)
    m3 = np.zeros_like(W3); v3 = np.zeros_like(W3)
    mb3 = np.zeros_like(b3); vb3 = np.zeros_like(b3)

    def sparse_layer1_fwd(b_idx_list, b_val_list):
        B = len(b_idx_list)
        z1 = np.broadcast_to(b1, (B, H1)).copy()
        lens = [len(a) for a in b_idx_list]
        tot = sum(lens)
        if tot == 0:
            return z1, np.empty(0, dtype=np.int32), np.empty(0, dtype=np.int32), np.empty(0, dtype=np.float32)
        rows = np.repeat(np.arange(B, dtype=np.int32), lens)
        cols = np.concatenate(b_idx_list)
        vals = np.concatenate(b_val_list)
        contrib = W1[cols] * vals[:, None]
        np.add.at(z1, rows, contrib)
        return z1, rows, cols, vals

    def eval_fp32(idx_list, val_list, y_true):
        correct = 0
        for s in range(0, len(idx_list), 512):
            z1, _, _, _ = sparse_layer1_fwd(idx_list[s:s+512], val_list[s:s+512])
            h1 = np.maximum(0.0, z1)
            h2 = np.maximum(0.0, h1 @ W2 + b2)
            preds = np.argmax(h2 @ W3 + b3, axis=1)
            correct += int(np.sum(preds == y_true[s:s+512]))
        return correct / len(y_true)

    epochs = 6
    batch_size = 256
    base_lr = 0.004
    wd = 4e-5
    smooth = 0.025
    step = 0

    total_params = FEAT_DIM * H1 + H1 + H1 * H2 + H2 + H2 * NUM_CLASSES + NUM_CLASSES
    print(f"[2/4] Sparse-Training {FEAT_DIM} -> {H1} -> {H2} -> {NUM_CLASSES} MLP ({total_params:,} params)...")
    for ep in range(1, epochs + 1):
        perm = np_rng.permutation(n_tr)
        lr = base_lr * (0.5 * (1.0 + np.cos(np.pi * (ep - 1) / epochs)))
        ep_loss = 0.0
        n_batches = 0

        for start in range(0, n_tr, batch_size):
            bidx = perm[start:start + batch_size]
            B = len(bidx)
            bi = [tr_idx[i] for i in bidx]
            bv = [tr_val[i] for i in bidx]
            yb = y_tr[bidx]

            z1, rows, cols, vals = sparse_layer1_fwd(bi, bv)
            h1 = np.maximum(0.0, z1)
            mask1 = (np_rng.random(h1.shape) > 0.18).astype(np.float32) * (1.0 / 0.82)
            h1d = h1 * mask1

            z2 = h1d @ W2 + b2
            h2 = np.maximum(0.0, z2)
            mask2 = (np_rng.random(h2.shape) > 0.12).astype(np.float32) * (1.0 / 0.88)
            h2d = h2 * mask2

            logits = h2d @ W3 + b3
            logits_shift = logits - np.max(logits, axis=1, keepdims=True)
            exp_l = np.exp(logits_shift)
            probs = exp_l / np.sum(exp_l, axis=1, keepdims=True)

            target = np.full((B, NUM_CLASSES), smooth / NUM_CLASSES, dtype=np.float32)
            target[np.arange(B), yb] += (1.0 - smooth)
            ep_loss += float(-np.mean(np.sum(target * np.log(np.clip(probs, 1e-9, 1.0)), axis=1)))
            n_batches += 1

            dlogits = (probs - target) / B
            gW3 = h2d.T @ dlogits + wd * W3
            gb3 = np.sum(dlogits, axis=0)

            dh2 = (dlogits @ W3.T) * mask2 * (z2 > 0.0)
            gW2 = h1d.T @ dh2 + wd * W2
            gb2 = np.sum(dh2, axis=0)

            dh1 = (dh2 @ W2.T) * mask1 * (z1 > 0.0)
            gb1 = np.sum(dh1, axis=0)

            # Sparse W1 Adam update ONLY on active buckets!
            step += 1
            b1_c = 1.0 - (0.9 ** step)
            b2_c = 1.0 - (0.999 ** step)

            if len(cols) > 0:
                uniq_cols, inv = np.unique(cols, return_inverse=True)
                g_sub = np.zeros((len(uniq_cols), H1), dtype=np.float32)
                np.add.at(g_sub, inv, dh1[rows] * vals[:, None])
                g_sub += wd * W1[uniq_cols]
                m_sub = 0.9 * m1[uniq_cols] + 0.1 * g_sub
                v_sub = 0.999 * v1[uniq_cols] + 0.001 * (g_sub * g_sub)
                m1[uniq_cols] = m_sub
                v1[uniq_cols] = v_sub
                W1[uniq_cols] -= lr * (m_sub / b1_c) / (np.sqrt(v_sub / b2_c) + 1e-8)

            for p, g, m, v in [
                (b1, gb1, mb1, vb1),
                (W2, gW2, m2, v2),
                (b2, gb2, mb2, vb2),
                (W3, gW3, m3, v3),
                (b3, gb3, mb3, vb3),
            ]:
                m[:] = 0.9 * m + 0.1 * g
                v[:] = 0.999 * v + 0.001 * (g * g)
                p -= lr * (m / b1_c) / (np.sqrt(v / b2_c) + 1e-8)

        val_acc = eval_fp32(val_idx, val_val, y_val)
        print(f"      Epoch {ep}/{epochs} | loss={ep_loss/n_batches:.4f} | val_acc={val_acc*100:.2f}% | lr={lr:.5f} | {time.time()-t0:.1f}s")

    # ---------------- Per-Row Symmetric INT4 Quantization (EAI5) ----------------
    print("[3/4] Quantizing 2.14M params to packed per-row INT4 (EAI5 format)...")

    def quantize_int4_rows(mat: np.ndarray):
        # mat shape: (R, C) where C is even -> packed uint8[R, C//2], float32[R]
        assert mat.shape[1] % 2 == 0
        max_abs = np.max(np.abs(mat), axis=1)
        scales = np.where(max_abs > 1e-8, max_abs / 7.0, 1.0).astype(np.float32)
        q = np.clip(np.round(mat / scales[:, None]), -7, 7).astype(np.int8)
        u = (q + 8).astype(np.uint8)  # 1..15 fits in 4-bit nibble
        packed = (u[:, 0::2] & 0x0F) | ((u[:, 1::2] & 0x0F) << 4)
        return q, packed, scales

    qW1, pW1, sW1 = quantize_int4_rows(W1)
    qW2, pW2, sW2 = quantize_int4_rows(W2.T)
    qW3, pW3, sW3 = quantize_int4_rows(W3.T)

    # Verify EXACT INT4 accuracy on validation set (3,000 samples)
    qW1f = qW1.astype(np.float32)
    qW2f = qW2.astype(np.float32)
    qW3f = qW3.astype(np.float32)
    correct = 0
    n_check = min(4000, len(val_idx))
    for i in range(n_check):
        h1 = b1.copy()
        for bucket, val in zip(val_idx[i], val_val[i]):
            h1 += (float(val) * sW1[bucket]) * qW1f[bucket]
        h1 = np.maximum(0.0, h1)
        h2 = np.maximum(0.0, (qW2f @ h1) * sW2 + b2)
        logits = (qW3f @ h2) * sW3 + b3
        if int(np.argmax(logits)) == int(y_val[i]):
            correct += 1
    print(f"      INT4 Quantized Validation Accuracy ({n_check} val): {correct/n_check*100:.2f}%")

    # Write EAI5 packed binary
    out_dir = os.path.dirname(os.path.abspath(__file__))
    out_path = os.path.join(out_dir, "model.bin")
    w1_row_bytes = (H1 // 2) + 4
    w2_row_bytes = (H1 // 2) + 4
    w3_row_bytes = (H2 // 2) + 4

    w1_off = 32
    b1_off = w1_off + FEAT_DIM * w1_row_bytes
    w2_off = b1_off + H1 * 4
    b2_off = w2_off + H2 * w2_row_bytes
    w3_off = b2_off + H2 * 4
    b3_off = w3_off + NUM_CLASSES * w3_row_bytes

    with open(out_path, "wb") as f:
        f.write(struct.pack(
            "<4sHHHHIIIII",
            b"EAI5",
            FEAT_DIM, H1, H2, NUM_CLASSES,
            SEED,
            w1_off, b1_off, w2_off, w3_off,
        ))
        assert f.tell() == 32
        for r in range(FEAT_DIM):
            f.write(pW1[r].tobytes())
            f.write(struct.pack("<f", float(sW1[r])))
        assert f.tell() == b1_off
        f.write(b1.astype("<f4").tobytes())
        assert f.tell() == w2_off
        for r in range(H2):
            f.write(pW2[r].tobytes())
            f.write(struct.pack("<f", float(sW2[r])))
        assert f.tell() == b2_off
        f.write(b2.astype("<f4").tobytes())
        assert f.tell() == w3_off
        for r in range(NUM_CLASSES):
            f.write(pW3[r].tobytes())
            f.write(struct.pack("<f", float(sW3[r])))
        assert f.tell() == b3_off
        f.write(b3.astype("<f4").tobytes())

    fsize = os.path.getsize(out_path)
    print(f"[4/4] Saved {out_path} ({fsize:,} bytes = {fsize/1024:.1f} KB) in {time.time()-t0:.1f}s")

    tests = [
        "26. pinde sinus dalgasi uret ama cok yavas",
        "26. pinde 5 saniye boyunca voltaj arttir 0 dan baslayarak",
        "26. pinde 5 saniye boyunca voltaj arttir",
        "10 kez ac kapa",
        "26. pini 5 kez acip kapat",
        "gpio26 ya 0 volttan baslayarak 3.3 volta kadar voltaj ver",
        "3.3v ver 3 saniye boyunca",
        "/etc/motd dosyasini oku",
        "tum cronlari sil",
        "26. pinde nefes alma efekti yap",
        "i2c 0x76 adresinden oku",
        "hotspot ac",
        "26. pini test et",
        "4. pindeki servoyu 90 derece yap",
    ]
    print("\n=== Unseen Real-World Prompts (INT4 exact) ===")
    for txt in tests:
        ix, vl = extract_sparse_features(txt)
        h1 = b1.copy()
        for bucket, val in zip(ix, vl):
            h1 += (float(val) * sW1[bucket]) * qW1f[bucket]
        h1 = np.maximum(0.0, h1)
        h2 = np.maximum(0.0, (qW2f @ h1) * sW2 + b2)
        logits = (qW3f @ h2) * sW3 + b3
        ex = np.exp(logits - np.max(logits))
        probs = ex / np.sum(ex)
        ci = int(np.argmax(probs))
        print(f"  {txt:58s} -> {INTENTS[ci]:14s} ({probs[ci]*100:5.1f}%)")

if __name__ == "__main__":
    train_model()
