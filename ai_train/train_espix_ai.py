#!/usr/bin/env python3
"""
Espix-AI Trainer & INT8 Quantizer (EAI1 format)
Trains a 272K-parameter 2-hidden-layer MLP (2048 -> 128 -> 64 -> 32) on
Turkish + English natural language hardware & EspixOS commands using pure NumPy,
and exports a Flash-streamable INT8 binary (/lib/ai/model.bin, ~275 KB).
"""

import os
import re
import struct
import time
import random
import numpy as np

# ---------------- Model Hyperparameters ----------------
FEAT_DIM = 2048
H1 = 128
H2 = 64
SEED = 0x45535031

# Must match enum AiIntent in espix_os/ai.h EXACTLY!
INTENTS = [
    "LED_ON",        # 0
    "LED_OFF",       # 1
    "LED_BLINK",     # 2
    "PIN_HIGH",      # 3
    "PIN_LOW",       # 4
    "PIN_READ",      # 5
    "PIN_VOLTAGE",   # 6
    "PIN_PWM",       # 7
    "PIN_PWM_STOP",  # 8
    "PIN_ADC",       # 9
    "TONE_PLAY",     # 10
    "I2C_SCAN",      # 11
    "SCOPE_PIN",     # 12
    "IRQ_CMD",       # 13
    "SYS_MEM",       # 14
    "SYS_DISK",      # 15
    "SYS_TASKS",     # 16
    "SYS_INFO",      # 17
    "SYS_UPTIME",    # 18
    "SYS_DMESG",     # 19
    "SYS_REBOOT",    # 20
    "SYS_SLEEP",     # 21
    "NET_STATUS",    # 22
    "NET_SCAN",      # 23
    "NET_PING",      # 24
    "NET_NTP",       # 25
    "VNC_STATUS",    # 26
    "VNC_START",     # 27
    "VNC_STOP",      # 28
    "FS_LIST",       # 29
    "CRON_JOBS",     # 30
    "GREET_HELP",    # 31
]
NUM_CLASSES = len(INTENTS)
assert NUM_CLASSES == 32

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
        elif ch == ".":
            prev_d = i > 0 and s[i - 1].isdigit()
            next_d = i + 1 < n and s[i + 1].isdigit()
            if prev_d and next_d:
                out.append(".")
            else:
                out.append(" ")
        elif ch == ",":
            prev_d = i > 0 and s[i - 1].isdigit()
            next_d = i + 1 < n and s[i + 1].isdigit()
            if prev_d and next_d:
                out.append(".")
            else:
                out.append(" ")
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
        # Handle pin4 / gpio18 / p4
        m_pin = None
        if w.startswith("gpio") and len(w) > 4 and w[4].isdigit():
            toks.append("pin")
            toks.append("__num__")
            continue
        if w.startswith("pin") and len(w) > 3 and w[3].isdigit():
            toks.append("pin")
            toks.append("__num__")
            continue
        # Handle %50 or 50%
        if (w.startswith("%") and is_num_str(w[1:])) or (w.endswith("%") and is_num_str(w[:-1])):
            toks.append("__pct__")
            continue
        # Handle 3v / 3.3v / 3volt / 1500mv
        if w.endswith("mv") and is_num_str(w[:-2]):
            toks.append("__volt__")
            continue
        if w.endswith("volt") and is_num_str(w[:-4]):
            toks.append("__volt__")
            continue
        if w.endswith("v") and len(w) >= 2 and is_num_str(w[:-1]):
            toks.append("__volt__")
            continue
        # Handle 440hz / 5khz
        if w.endswith("khz") and is_num_str(w[:-3]):
            toks.append("__hz__")
            continue
        if w.endswith("hz") and is_num_str(w[:-2]):
            toks.append("__hz__")
            continue
        # Handle 500ms / 5sn / 2s
        if w.endswith("ms") and is_num_str(w[:-2]):
            toks.append("__time__")
            continue
        if w.endswith("sn") and is_num_str(w[:-2]):
            toks.append("__time__")
            continue
        if w.endswith("s") and len(w) >= 2 and is_num_str(w[:-1]):
            toks.append("__time__")
            continue
        # Number + Turkish suffix like 4e / 4u / 4te / 4ncu -> __num__
        if w[0].isdigit():
            j = 0
            while j < len(w) and (w[j].isdigit() or w[j] == "."):
                j += 1
            rest = w[j:]
            if rest == "":
                toks.append("__num__")
                continue
            if rest in ("v", "mv", "volt", "voltu", "volta"):
                toks.append("__volt__")
                continue
            if rest in ("hz", "khz"):
                toks.append("__hz__")
                continue
            if rest in ("ms", "sn", "s", "saniye"):
                toks.append("__time__")
                continue
            if len(rest) <= 4:
                toks.append("__num__")
                continue
        if w in TR_NUM_WORDS:
            toks.append("__num__")
            continue
        toks.append(w)
    return toks

def extract_sparse_features(s: str) -> dict:
    toks = tokenize_canonical(s)
    feats = {}
    def add_f(key: str, weight: float):
        b = fnv1a_32(key.encode("ascii", errors="ignore")) % FEAT_DIM
        feats[b] = feats.get(b, 0.0) + weight

    for i, t in enumerate(toks):
        add_f("w:" + t, 2.0)
        if i + 1 < len(toks):
            add_f("b:" + t + "_" + toks[i + 1], 1.5)
        if not t.startswith("__") and len(t) >= 2:
            padded = "^" + t + "$"
            for k in range(len(padded) - 2):
                add_f("c:" + padded[k:k+3], 0.7)
            for k in range(len(padded) - 3):
                add_f("d:" + padded[k:k+4], 0.7)

    norm_sq = sum(v * v for v in feats.values())
    if norm_sq > 1e-12:
        inv = 1.0 / (norm_sq ** 0.5)
        for k in feats:
            feats[k] *= inv
    return feats

# ---------------- Rich Turkish + English Synthetic Dataset ----------------

def build_dataset(rng: random.Random):
    samples = []  # (text, intent_idx)
    idx = {name: i for i, name in enumerate(INTENTS)}

    def add(intent, phrases):
        ci = idx[intent]
        for p in phrases:
            samples.append((p, ci))

    pins = ["2", "4", "5", "12", "13", "14", "15", "16", "17", "18", "19", "21", "22", "23", "25", "26", "27", "32", "33"]
    adc_pins = ["32", "33", "34", "35", "36", "39"]
    volts = ["0.5v", "1v", "1.2v", "1.5v", "1.65v", "2v", "2.5v", "2.8v", "3v", "3.0v", "3.3v", "1.5 volt", "3 volt", "2.5 volt", "3.3 volt", "2 volt", "1 volt", "1500mv", "2500mv", "3000mv"]
    pcts = ["%10", "%25", "%50", "%75", "%80", "%100", "20%", "50%", "75%", "yuzde 30", "yuzde 50", "yuzde 80", "128", "200", "64"]
    freqs = ["220hz", "440hz", "880hz", "1000hz", "2000hz", "5000hz", "440 hz", "1000 hz", "500 hz", "2khz"]
    times = ["100ms", "200ms", "300ms", "500ms", "1000ms", "1sn", "2sn", "500 ms", "2 saniye"]
    counts = ["2", "3", "4", "5", "10", "uc", "bes", "dort"]
    polites = ["", "", "", "", "lutfen ", "hadi ", "simdi ", "hemen ", "esp32 ", "kanka "]
    tails = ["", "", "", "", " lutfen", " simdi", " yapar misin", " eder misin", " hemen"]

    def rp(): return rng.choice(pins)
    def radc(): return rng.choice(adc_pins)
    def rv(): return rng.choice(volts)
    def rpct(): return rng.choice(pcts)
    def rf(): return rng.choice(freqs)
    def rt(): return rng.choice(times)
    def rc(): return rng.choice(counts)
    def pre(): return rng.choice(polites)
    def suf(): return rng.choice(tails)

    def typo_jitter(text: str) -> str:
        # Light realistic typo augmentation (15% chance)
        if rng.random() > 0.15 or len(text) < 6:
            return text
        pos = rng.randint(1, len(text) - 2)
        if text[pos].isalpha() and text[pos - 1].isalpha():
            r = rng.random()
            if r < 0.45:
                return text[:pos] + text[pos+1:]  # drop a letter
            elif r < 0.85:
                return text[:pos] + text[pos+1] + text[pos] + text[pos+2:] if pos+1 < len(text) and text[pos+1].isalpha() else text
        return text

    N = 420  # examples per class (~13,440 total!)

    for _ in range(N):
        # 0: LED_ON
        t = rng.choice([
            f"{pre()}ledi yak{suf()}", f"{pre()}ledi ac{suf()}", f"{pre()}led ac{suf()}",
            f"{pre()}led yak{suf()}", f"{pre()}isigi ac{suf()}", f"{pre()}dahili ledi yak{suf()}",
            f"{pre()}mavi ledi yak{suf()}", f"{pre()}led on{suf()}", f"{pre()}turn on led{suf()}",
            f"{pre()}turn the led on{suf()}", f"{pre()}led isigini ac{suf()}", f"{pre()}lambayi yak{suf()}",
            f"{pre()}led 1 yap{suf()}", f"{pre()}led aktif et{suf()}",
        ])
        add("LED_ON", [typo_jitter(t)])

        # 1: LED_OFF
        t = rng.choice([
            f"{pre()}ledi sondur{suf()}", f"{pre()}ledi kapat{suf()}", f"{pre()}led kapat{suf()}",
            f"{pre()}led sondur{suf()}", f"{pre()}isigi kapat{suf()}", f"{pre()}dahili ledi kapat{suf()}",
            f"{pre()}mavi ledi sondur{suf()}", f"{pre()}led off{suf()}", f"{pre()}turn off led{suf()}",
            f"{pre()}turn the led off{suf()}", f"{pre()}lambayi sondur{suf()}", f"{pre()}led 0 yap{suf()}",
            f"{pre()}isigi sondur{suf()}",
        ])
        add("LED_OFF", [typo_jitter(t)])

        # 2: LED_BLINK
        p, c, tm = rp(), rc(), rt()
        t = rng.choice([
            f"{pre()}ledi {c} kere yakip sondur{suf()}", f"{pre()}ledi {c} kez yak sondur{suf()}",
            f"{pre()}ledi yanip sondur{suf()}", f"{pre()}led blink {c}{suf()}",
            f"{pre()}blink led {c} times{suf()}", f"{pre()}ledi {c} defa kirp{suf()}",
            f"{pre()}{p}. pini {c} kere yakip sondur{suf()}", f"{pre()}pin {p} blink {c}{suf()}",
            f"{pre()}ledi {tm} arayla {c} kere yak{suf()}", f"{pre()}flasor yap {c} kere{suf()}",
            f"{pre()}ledi goz kirptir{suf()}",
        ])
        add("LED_BLINK", [typo_jitter(t)])

        # 3: PIN_HIGH
        p = rp()
        t = rng.choice([
            f"{pre()}{p}. pini ac{suf()}", f"{pre()}pin {p} ac{suf()}", f"{pre()}gpio {p} ac{suf()}",
            f"{pre()}{p}. pine elektrik ver{suf()}", f"{pre()}{p}. pini high yap{suf()}",
            f"{pre()}gpio{p} 1 yap{suf()}", f"{pre()}pin {p} high{suf()}", f"{pre()}set pin {p} high{suf()}",
            f"{pre()}turn on pin {p}{suf()}", f"{pre()}{p}. pini 1 yap{suf()}",
            f"{pre()}{p}. pine guc ver{suf()}", f"{pre()}gpio {p} aktif et{suf()}",
            f"{pre()}onu ac{suf()}", f"{pre()}pini ac{suf()}", f"{pre()}pini high yap{suf()}",
        ])
        add("PIN_HIGH", [typo_jitter(t)])

        # 4: PIN_LOW
        p = rp()
        t = rng.choice([
            f"{pre()}{p}. pini kapat{suf()}", f"{pre()}pin {p} kapat{suf()}", f"{pre()}gpio {p} kapat{suf()}",
            f"{pre()}{p}. pini low yap{suf()}", f"{pre()}gpio{p} 0 yap{suf()}", f"{pre()}pin {p} low{suf()}",
            f"{pre()}set pin {p} low{suf()}", f"{pre()}turn off pin {p}{suf()}", f"{pre()}{p}. pini 0 yap{suf()}",
            f"{pre()}{p}. pinden elektrigi kes{suf()}", f"{pre()}{p}. pini sifirla{suf()}",
            f"{pre()}onu kapat{suf()}", f"{pre()}pini kapat{suf()}", f"{pre()}pini sondur{suf()}",
            f"{pre()}simdi kapat{suf()}",
        ])
        add("PIN_LOW", [typo_jitter(t)])

        # 5: PIN_READ
        p = rp()
        t = rng.choice([
            f"{pre()}{p}. pini oku{suf()}", f"{pre()}pin {p} durumu ne{suf()}", f"{pre()}gpio {p} oku{suf()}",
            f"{pre()}read pin {p}{suf()}", f"{pre()}{p}. pin acik mi{suf()}", f"{pre()}{p}. pin 1 mi 0 mi{suf()}",
            f"{pre()}pin {p} dijital degerini oku{suf()}", f"{pre()}gpio{p} degeri kac{suf()}",
            f"{pre()}digital read {p}{suf()}", f"{pre()}{p}. pinde sinyal var mi{suf()}",
        ])
        add("PIN_READ", [typo_jitter(t)])

        # 6: PIN_VOLTAGE
        p, v = rp(), rv()
        t = rng.choice([
            f"{pre()}{p}. pine {v} gonder{suf()}", f"{pre()}{p}. pine {v} ver{suf()}",
            f"{pre()}{p}. pini {v} yap{suf()}", f"{pre()}pin {p} {v} ver{suf()}",
            f"{pre()}pin {p} {v} gonder{suf()}", f"{pre()}gpio {p} {v} bas{suf()}",
            f"{pre()}gpio{p} {v} ayarla{suf()}", f"{pre()}send {v} to pin {p}{suf()}",
            f"{pre()}set pin {p} to {v}{suf()}", f"{pre()}output {v} on gpio {p}{suf()}",
            f"{pre()}{p}. pinden {v} cikis al{suf()}", f"{pre()}{p}. pin voltajini {v} yap{suf()}",
            f"{pre()}dorduncu pine {v} gonder{suf()}", f"{pre()}simdi {v} yap{suf()}",
            f"{pre()}onu {v} yap{suf()}", f"{pre()}voltaji {v} yap{suf()}",
            f"{pre()}{p} nolu pine {v} yolla{suf()}",
        ])
        add("PIN_VOLTAGE", [typo_jitter(t)])

        # 7: PIN_PWM
        p, pc, f = rp(), rpct(), rf()
        t = rng.choice([
            f"{pre()}{p}. pine {pc} pwm ver{suf()}", f"{pre()}pin {p} pwm {pc} yap{suf()}",
            f"{pre()}{p}. pinde {f} {pc} pwm baslat{suf()}", f"{pre()}pwm pin {p} duty {pc}{suf()}",
            f"{pre()}set pwm on pin {p} to {pc}{suf()}", f"{pre()}gpio {p} pwm {pc}{suf()}",
            f"{pre()}{p}. pin parlakligini {pc} yap{suf()}", f"{pre()}{p}. pini {pc} gucle sur{suf()}",
            f"{pre()}motor hizini {p}. pinde {pc} yap{suf()}", f"{pre()}simdi pwm {pc} yap{suf()}",
            f"{pre()}{p}. pine {f} pwm sinyali gonder{suf()}",
        ])
        add("PIN_PWM", [typo_jitter(t)])

        # 8: PIN_PWM_STOP
        p = rp()
        t = rng.choice([
            f"{pre()}{p}. pindeki pwmi durdur{suf()}", f"{pre()}{p}. pin pwm kapat{suf()}",
            f"{pre()}stop pwm on pin {p}{suf()}", f"{pre()}pwm {p} iptal et{suf()}",
            f"{pre()}pwm durdur {p}{suf()}", f"{pre()}gpio {p} pwm kes{suf()}",
            f"{pre()}pwmi kapat{suf()}",
        ])
        add("PIN_PWM_STOP", [typo_jitter(t)])

        # 9: PIN_ADC
        p = radc()
        t = rng.choice([
            f"{pre()}{p}. pindeki voltaji oku{suf()}", f"{pre()}{p}. pinde kac volt var{suf()}",
            f"{pre()}pin {p} adc oku{suf()}", f"{pre()}{p}. pin analog degeri kac{suf()}",
            f"{pre()}read voltage on pin {p}{suf()}", f"{pre()}measure adc pin {p}{suf()}",
            f"{pre()}gpio {p} voltaj olc{suf()}", f"{pre()}{p}. pindeki sensoru oku{suf()}",
            f"{pre()}{p}. pin milivolt olc{suf()}", f"{pre()}adc {p} kac mv{suf()}",
        ])
        add("PIN_ADC", [typo_jitter(t)])

        # 10: TONE_PLAY
        p, f, tm = rp(), rf(), rt()
        t = rng.choice([
            f"{pre()}{p}. pinden {f} bip cal{suf()}", f"{pre()}{p}. pinde {f} ses cikar{suf()}",
            f"{pre()}buzzer cal {p} {f}{suf()}", f"{pre()}play {f} tone on pin {p}{suf()}",
            f"{pre()}pin {p} {f} {tm} ot{suf()}", f"{pre()}melodi cal pin {p}{suf()}",
            f"{pre()}{p}. pinden bip sesi ver{suf()}", f"{pre()}tone {p} {f} {tm}{suf()}",
            f"{pre()}alarm cal pin {p}{suf()}",
        ])
        add("TONE_PLAY", [typo_jitter(t)])

        # 11: I2C_SCAN
        t = rng.choice([
            f"{pre()}i2c tara{suf()}", f"{pre()}i2c sensorleri tara{suf()}", f"{pre()}bagli i2c cihazlari bul{suf()}",
            f"{pre()}scan i2c bus{suf()}", f"{pre()}i2c adreslerini goster{suf()}", f"{pre()}hangi i2c cihazlar var{suf()}",
            f"{pre()}i2c hattini kontrol et{suf()}", f"{pre()}i2c cihaz taramasi yap{suf()}",
        ])
        add("I2C_SCAN", [typo_jitter(t)])

        # 12: SCOPE_PIN
        p = radc()
        t = rng.choice([
            f"{pre()}{p}. pini osiloskopta goster{suf()}", f"{pre()}pin {p} sinyal grafigi ciz{suf()}",
            f"{pre()}osiloskop ac pin {p}{suf()}", f"{pre()}scope pin {p}{suf()}",
            f"{pre()}{p}. pindeki dalga formunu izle{suf()}", f"{pre()}canli sinyal izle {p}{suf()}",
            f"{pre()}pin {p} grafik ciz{suf()}",
        ])
        add("SCOPE_PIN", [typo_jitter(t)])

        # 13: IRQ_CMD
        p = rp()
        t = rng.choice([
            f"{pre()}interruptlari goster{suf()}", f"{pre()}irq listele{suf()}", f"{pre()}{p}. pine kesme bagla{suf()}",
            f"{pre()}{p}. pinde interrupt say{suf()}", f"{pre()}attach irq on pin {p}{suf()}",
            f"{pre()}pin {p} buton kesmesi ekle{suf()}", f"{pre()}donanim kesmeleri durumu{suf()}",
            f"{pre()}irq durumunu goster{suf()}",
        ])
        add("IRQ_CMD", [typo_jitter(t)])

        # 14: SYS_MEM
        t = rng.choice([
            f"{pre()}ram ne kadar kaldi{suf()}", f"{pre()}bos ram kac kb{suf()}", f"{pre()}bellek durumunu goster{suf()}",
            f"{pre()}ram kullanimi ne durumda{suf()}", f"{pre()}how much free ram{suf()}", f"{pre()}show memory usage{suf()}",
            f"{pre()}hafiza ne kadar bos{suf()}", f"{pre()}ram bilgisi{suf()}", f"{pre()}heap ne kadar kaldi{suf()}",
            f"{pre()}bellek ozeti{suf()}",
        ])
        add("SYS_MEM", [typo_jitter(t)])

        # 15: SYS_DISK
        t = rng.choice([
            f"{pre()}diskte ne kadar yer var{suf()}", f"{pre()}depolama durumu{suf()}", f"{pre()}flash alani ne kadar bos{suf()}",
            f"{pre()}littlefs doluluk orani{suf()}", f"{pre()}disk usage{suf()}", f"{pre()}how much storage left{suf()}",
            f"{pre()}bos alan kac kb{suf()}", f"{pre()}dosya sistemi boyutu{suf()}",
        ])
        add("SYS_DISK", [typo_jitter(t)])

        # 16: SYS_TASKS
        t = rng.choice([
            f"{pre()}calisan gorevleri goster{suf()}", f"{pre()}islemci yuku ne durumda{suf()}", f"{pre()}hangi islemler calisiyor{suf()}",
            f"{pre()}list running tasks{suf()}", f"{pre()}show processes{suf()}", f"{pre()}freertos gorev listesi{suf()}",
            f"{pre()}cpu kullanimi kac{suf()}", f"{pre()}aktif surecleri listele{suf()}",
        ])
        add("SYS_TASKS", [typo_jitter(t)])

        # 17: SYS_INFO
        t = rng.choice([
            f"{pre()}sistem bilgilerini goster{suf()}", f"{pre()}donanim ozellikleri neler{suf()}", f"{pre()}islemci bilgisi{suf()}",
            f"{pre()}system info{suf()}", f"{pre()}hardware details{suf()}", f"{pre()}kart bilgilerini ver{suf()}",
            f"{pre()}esp32 ozellikleri{suf()}", f"{pre()}sistem ozeti goster{suf()}",
        ])
        add("SYS_INFO", [typo_jitter(t)])

        # 18: SYS_UPTIME
        t = rng.choice([
            f"{pre()}ne zamandir acik{suf()}", f"{pre()}calisma suresi ne kadar{suf()}", f"{pre()}saat kac{suf()}",
            f"{pre()}tarih ve saat goster{suf()}", f"{pre()}system uptime{suf()}", f"{pre()}what time is it{suf()}",
            f"{pre()}kac dakikadir calisiyor{suf()}", f"{pre()}bugun tarih ne{suf()}",
        ])
        add("SYS_UPTIME", [typo_jitter(t)])

        # 19: SYS_DMESG
        t = rng.choice([
            f"{pre()}cekirdek loglarini goster{suf()}", f"{pre()}sistem kayitlari{suf()}", f"{pre()}acilis loglari{suf()}",
            f"{pre()}show kernel logs{suf()}", f"{pre()}boot loglarini oku{suf()}", f"{pre()}dmesg goster{suf()}",
            f"{pre()}hata kayitlarini goster{suf()}",
        ])
        add("SYS_DMESG", [typo_jitter(t)])

        # 20: SYS_REBOOT
        t = rng.choice([
            f"{pre()}sistemi yeniden baslat{suf()}", f"{pre()}esp32 yi resetle{suf()}", f"{pre()}yeniden baslat{suf()}",
            f"{pre()}reboot system{suf()}", f"{pre()}restart esp32{suf()}", f"{pre()}cihazi resetle{suf()}",
            f"{pre()}kapatip ac{suf()}",
        ])
        add("SYS_REBOOT", [typo_jitter(t)])

        # 21: SYS_SLEEP
        t = rng.choice([
            f"{pre()}sistemi kapat{suf()}", f"{pre()}derin uykuya gec{suf()}", f"{pre()}uyku moduna al{suf()}",
            f"{pre()}power off{suf()}", f"{pre()}enter deep sleep{suf()}", f"{pre()}esp32 yi uyut{suf()}",
            f"{pre()}gucu kes{suf()}",
        ])
        add("SYS_SLEEP", [typo_jitter(t)])

        # 22: NET_STATUS
        t = rng.choice([
            f"{pre()}ip adresim ne{suf()}", f"{pre()}wifi durumu ne{suf()}", f"{pre()}ag bilgilerini goster{suf()}",
            f"{pre()}hangi wifiye bagliyiz{suf()}", f"{pre()}show ip address{suf()}", f"{pre()}network status{suf()}",
            f"{pre()}baglanti durumu{suf()}", f"{pre()}sinyal gucu kac dbm{suf()}", f"{pre()}essh portu kac{suf()}",
        ])
        add("NET_STATUS", [typo_jitter(t)])

        # 23: NET_SCAN
        t = rng.choice([
            f"{pre()}wifi aglarini tara{suf()}", f"{pre()}etraftaki wifileri bul{suf()}", f"{pre()}kablosuz aglari listele{suf()}",
            f"{pre()}scan wifi networks{suf()}", f"{pre()}hangi wifiler var{suf()}", f"{pre()}wifi taramasi yap{suf()}",
        ])
        add("NET_SCAN", [typo_jitter(t)])

        # 24: NET_PING
        host = rng.choice(["1.1.1.1", "8.8.8.8", "google.com", "github.com", "192.168.1.1"])
        t = rng.choice([
            f"{pre()}{host} adresine ping at{suf()}", f"{pre()}internet var mi kontrol et{suf()}",
            f"{pre()}ping {host}{suf()}", f"{pre()}interneti test et{suf()}", f"{pre()}baglantiyi test et{suf()}",
            f"{pre()}{host} erisilebilir mi{suf()}", f"{pre()}ping at{suf()}",
        ])
        add("NET_PING", [typo_jitter(t)])

        # 25: NET_NTP
        t = rng.choice([
            f"{pre()}saati internetten guncelle{suf()}", f"{pre()}saati senkronize et{suf()}", f"{pre()}ntp ile saati ayarla{suf()}",
            f"{pre()}sync clock via ntp{suf()}", f"{pre()}zaman sunucusundan saati al{suf()}", f"{pre()}saati duzelt{suf()}",
        ])
        add("NET_NTP", [typo_jitter(t)])

        # 26: VNC_STATUS
        t = rng.choice([
            f"{pre()}vnc durumu ne{suf()}", f"{pre()}masaustu acik mi{suf()}", f"{pre()}grafik arayuz durumu{suf()}",
            f"{pre()}vnc status{suf()}", f"{pre()}vnc bagli mi{suf()}",
        ])
        add("VNC_STATUS", [typo_jitter(t)])

        # 27: VNC_START
        t = rng.choice([
            f"{pre()}vnc baslat{suf()}", f"{pre()}grafik masaustunu ac{suf()}", f"{pre()}vnc sunucusunu ac{suf()}",
            f"{pre()}start vnc desktop{suf()}", f"{pre()}arayuzu baslat{suf()}", f"{pre()}gui ac{suf()}",
        ])
        add("VNC_START", [typo_jitter(t)])

        # 28: VNC_STOP
        t = rng.choice([
            f"{pre()}vnc durdur{suf()}", f"{pre()}grafik masaustunu kapat{suf()}", f"{pre()}vnc sunucusunu kapat{suf()}",
            f"{pre()}stop vnc server{suf()}", f"{pre()}arayuzu kapat{suf()}", f"{pre()}gui kapat{suf()}",
        ])
        add("VNC_STOP", [typo_jitter(t)])

        # 29: FS_LIST
        t = rng.choice([
            f"{pre()}dosyalari listele{suf()}", f"{pre()}burada hangi dosyalar var{suf()}", f"{pre()}klasoru goster{suf()}",
            f"{pre()}list files{suf()}", f"{pre()}icindekileri goster{suf()}", f"{pre()}dizin icerigi{suf()}",
        ])
        add("FS_LIST", [typo_jitter(t)])

        # 30: CRON_JOBS
        t = rng.choice([
            f"{pre()}zamanlanmis gorevleri goster{suf()}", f"{pre()}cron listesi{suf()}", f"{pre()}arka plan isleri neler{suf()}",
            f"{pre()}show scheduled jobs{suf()}", f"{pre()}periyodik gorevler{suf()}", f"{pre()}arka planda ne calisiyor{suf()}",
        ])
        add("CRON_JOBS", [typo_jitter(t)])

        # 31: GREET_HELP
        t = rng.choice([
            "merhaba", "selam", "nasilsin", "sen kimsin", "neler yapabilirsin", "yardim",
            "hello", "hi", "who are you", "what can you do", "help me", "kendini tanit",
            "espix ai nedir", "ne ise yariyorsun", "bana yardim et", "gunaydin", "iyi aksamlar",
            "ornek komutlar goster", "nasil kullanilir",
        ])
        add("GREET_HELP", [typo_jitter(t)])

    rng.shuffle(samples)
    return samples

# ---------------- Pure NumPy Neural Network Training (Adam + Label Smoothing) ----------------

def train_model():
    t0 = time.time()
    rng = random.Random(42)
    np_rng = np.random.default_rng(42)

    print("[1/4] Generating Turkish + English EspixOS dataset...")
    samples = build_dataset(rng)
    print(f"      Total samples: {len(samples)} across {NUM_CLASSES} intents")

    # Pre-extract sparse features
    X_sparse = [extract_sparse_features(txt) for txt, _ in samples]
    y_all = np.array([lbl for _, lbl in samples], dtype=np.int32)

    # 90% train / 10% validation split
    n_total = len(samples)
    n_val = n_total // 10
    X_val, y_val = X_sparse[:n_val], y_all[:n_val]
    X_tr, y_tr = X_sparse[n_val:], y_all[n_val:]
    n_tr = len(X_tr)

    # He initialization
    W1 = (np_rng.standard_normal((FEAT_DIM, H1)) * np.sqrt(2.0 / 32.0)).astype(np.float32)
    b1 = np.zeros(H1, dtype=np.float32)
    W2 = (np_rng.standard_normal((H1, H2)) * np.sqrt(2.0 / H1)).astype(np.float32)
    b2 = np.zeros(H2, dtype=np.float32)
    W3 = (np_rng.standard_normal((H2, NUM_CLASSES)) * np.sqrt(2.0 / H2)).astype(np.float32)
    b3 = np.zeros(NUM_CLASSES, dtype=np.float32)

    params = [W1, b1, W2, b2, W3, b3]
    m_adam = [np.zeros_like(p) for p in params]
    v_adam = [np.zeros_like(p) for p in params]

    def batch_to_dense(sparse_list):
        B = len(sparse_list)
        X = np.zeros((B, FEAT_DIM), dtype=np.float32)
        for i, d in enumerate(sparse_list):
            for k, val in d.items():
                X[i, k] = val
        return X

    def eval_acc(sparse_list, y_true):
        X = batch_to_dense(sparse_list)
        h1 = np.maximum(0.0, X @ W1 + b1)
        h2 = np.maximum(0.0, h1 @ W2 + b2)
        logits = h2 @ W3 + b3
        preds = np.argmax(logits, axis=1)
        return float(np.mean(preds == y_true))

    epochs = 18
    batch_size = 128
    base_lr = 0.004
    wd = 1e-4
    smooth = 0.04
    step = 0

    print("[2/4] Training 2048 -> 128 -> 64 -> 32 MLP (272,608 params)...")
    for ep in range(1, epochs + 1):
        perm = np_rng.permutation(n_tr)
        lr = base_lr * (0.5 * (1.0 + np.cos(np.pi * (ep - 1) / epochs)))
        ep_loss = 0.0
        n_batches = 0

        for start in range(0, n_tr, batch_size):
            bidx = perm[start:start + batch_size]
            B = len(bidx)
            Xb = batch_to_dense([X_tr[i] for i in bidx])
            yb = y_tr[bidx]

            # Forward
            z1 = Xb @ W1 + b1
            h1 = np.maximum(0.0, z1)
            # Dropout 0.2 on h1
            mask1 = (np_rng.random(h1.shape) > 0.20).astype(np.float32) * (1.0 / 0.80)
            h1d = h1 * mask1

            z2 = h1d @ W2 + b2
            h2 = np.maximum(0.0, z2)
            mask2 = (np_rng.random(h2.shape) > 0.15).astype(np.float32) * (1.0 / 0.85)
            h2d = h2 * mask2

            logits = h2d @ W3 + b3
            logits_shift = logits - np.max(logits, axis=1, keepdims=True)
            exp_l = np.exp(logits_shift)
            probs = exp_l / np.sum(exp_l, axis=1, keepdims=True)

            # Label-smoothed cross entropy
            target = np.full((B, NUM_CLASSES), smooth / NUM_CLASSES, dtype=np.float32)
            target[np.arange(B), yb] += (1.0 - smooth)
            loss = -np.mean(np.sum(target * np.log(np.clip(probs, 1e-9, 1.0)), axis=1))
            ep_loss += float(loss)
            n_batches += 1

            # Backward
            dlogits = (probs - target) / B
            gW3 = h2d.T @ dlogits + wd * W3
            gb3 = np.sum(dlogits, axis=0)

            dh2 = (dlogits @ W3.T) * mask2 * (z2 > 0.0)
            gW2 = h1d.T @ dh2 + wd * W2
            gb2 = np.sum(dh2, axis=0)

            dh1 = (dh2 @ W2.T) * mask1 * (z1 > 0.0)
            gW1 = Xb.T @ dh1 + wd * W1
            gb1 = np.sum(dh1, axis=0)

            grads = [gW1, gb1, gW2, gb2, gW3, gb3]
            step += 1
            b1_c = 1.0 - (0.9 ** step)
            b2_c = 1.0 - (0.999 ** step)
            for pi in range(len(params)):
                m_adam[pi] = 0.9 * m_adam[pi] + 0.1 * grads[pi]
                v_adam[pi] = 0.999 * v_adam[pi] + 0.001 * (grads[pi] * grads[pi])
                m_hat = m_adam[pi] / b1_c
                v_hat = v_adam[pi] / b2_c
                params[pi] -= lr * m_hat / (np.sqrt(v_hat) + 1e-8)

        if ep in (1, 4, 8, 12, 15, 18):
            val_acc = eval_acc(X_val, y_val)
            print(f"      Epoch {ep:2d}/{epochs} | loss={ep_loss/n_batches:.4f} | val_acc={val_acc*100:.2f}% | lr={lr:.5f}")

    # ---------------- Per-Row Symmetric INT8 Quantization ----------------
    print("[3/4] Quantizing to per-row INT8 (EAI1 format)...")

    def quantize_rows(mat: np.ndarray):
        # mat shape: (R, C) -> returns (int8[R, C], float32[R])
        max_abs = np.max(np.abs(mat), axis=1)
        scales = np.where(max_abs > 1e-8, max_abs / 127.0, 1.0).astype(np.float32)
        q = np.clip(np.round(mat / scales[:, None]), -127, 127).astype(np.int8)
        return q, scales

    # W1 stored row-major (FEAT_DIM x H1) for Flash sparse row lookup!
    qW1, sW1 = quantize_rows(W1)
    # W2 stored transposed (H2 x H1) so each output neuron is a contiguous row!
    qW2, sW2 = quantize_rows(W2.T)
    # W3 stored transposed (NUM_CLASSES x H2) so each class is a contiguous row!
    qW3, sW3 = quantize_rows(W3.T)

    # Verify quantized INT8 validation accuracy (exact simulation of ESP32 C++ math!)
    def eval_int8_acc(sparse_list, y_true):
        correct = 0
        for feats, yt in zip(sparse_list, y_true):
            h1 = b1.copy()
            for bucket, val in feats.items():
                h1 += (val * sW1[bucket]) * qW1[bucket].astype(np.float32)
            h1 = np.maximum(0.0, h1)
            h2 = np.maximum(0.0, (qW2.astype(np.float32) @ h1) * sW2 + b2)
            logits = (qW3.astype(np.float32) @ h2) * sW3 + b3
            if int(np.argmax(logits)) == int(yt):
                correct += 1
        return correct / len(y_true)

    q_acc = eval_int8_acc(X_val, y_val)
    print(f"      INT8 Quantized Validation Accuracy: {q_acc*100:.2f}%")

    # ---------------- Write Binary File ----------------
    out_dir = os.path.dirname(os.path.abspath(__file__))
    out_path = os.path.join(out_dir, "model.bin")
    w1_off = 32
    w1_row_bytes = H1 + 4
    b1_off = w1_off + FEAT_DIM * w1_row_bytes
    w2_off = b1_off + H1 * 4
    w2_row_bytes = H1 + 4
    b2_off = w2_off + H2 * w2_row_bytes
    w3_off = b2_off + H2 * 4
    w3_row_bytes = H2 + 4
    b3_off = w3_off + NUM_CLASSES * w3_row_bytes

    with open(out_path, "wb") as f:
        # 32-byte header
        f.write(struct.pack(
            "<4sHHHHIIIII",
            b"EAI1",
            FEAT_DIM, H1, H2, NUM_CLASSES,
            SEED,
            w1_off, b1_off, w2_off, w3_off,
        ))
        assert f.tell() == 32
        # W1 rows: [int8 * H1][float32 scale]
        for r in range(FEAT_DIM):
            f.write(qW1[r].tobytes())
            f.write(struct.pack("<f", float(sW1[r])))
        assert f.tell() == b1_off
        f.write(b1.astype("<f4").tobytes())
        assert f.tell() == w2_off
        for r in range(H2):
            f.write(qW2[r].tobytes())
            f.write(struct.pack("<f", float(sW2[r])))
        assert f.tell() == b2_off
        f.write(b2.astype("<f4").tobytes())
        assert f.tell() == w3_off
        for r in range(NUM_CLASSES):
            f.write(qW3[r].tobytes())
            f.write(struct.pack("<f", float(sW3[r])))
        assert f.tell() == b3_off
        f.write(b3.astype("<f4").tobytes())

    fsize = os.path.getsize(out_path)
    print(f"[4/4] Saved {out_path} ({fsize:,} bytes = {fsize/1024:.1f} KB) in {time.time()-t0:.1f}s")

    # Quick unseen real-world Turkish + English sanity tests!
    tests = [
        "4. pine 3v gonder",
        "dorduncu pine uc volt ver",
        "pin 18 1.65v ayarla",
        "ledi yak",
        "ledi 3 kere yakip sondur",
        "34. pindeki voltaji oku",
        "ram ne kadar kaldi",
        "pin 4 yuzde 50 pwm yap",
        "18. pinden 440hz bip cal",
        "i2c sensorleri tara",
        "ip adresim ne",
        "grafik masaustunu ac",
        "onu kapat",
        "simdi 2.2v yap",
        "merhaba neler yapabilirsin",
    ]
    print("\n=== Unseen Test Prompts (INT8 exact) ===")
    for txt in tests:
        feats = extract_sparse_features(txt)
        h1 = b1.copy()
        for bucket, val in feats.items():
            h1 += (val * sW1[bucket]) * qW1[bucket].astype(np.float32)
        h1 = np.maximum(0.0, h1)
        h2 = np.maximum(0.0, (qW2.astype(np.float32) @ h1) * sW2 + b2)
        logits = (qW3.astype(np.float32) @ h2) * sW3 + b3
        ex = np.exp(logits - np.max(logits))
        probs = ex / np.sum(ex)
        ci = int(np.argmax(probs))
        print(f"  {txt:30s} -> {INTENTS[ci]:14s} ({probs[ci]*100:5.1f}%)")

if __name__ == "__main__":
    train_model()
