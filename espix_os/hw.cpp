#include "hw.h"

#include <Arduino.h>
#include <Wire.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

namespace hw {

static constexpr int MAX_IRQ_SLOTS = 6;
static constexpr int MAX_PWM_SLOTS = 8;

// Complete ESP32-D0WD-V3 Usable Pin Table (stored in Flash RODATA, 0 B RAM)
static const EspPinInfo kEspPins[] = {
    { 0, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH|PIN_CAP_STRAP, 1, -1, "BOOT",      "BOOT butonu / T1 / strapping"},
    { 1, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_UART,                                        -1, -1, "TX0",       "USB Seri TX0 (konsol)"},
    { 2, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH|PIN_CAP_STRAP, 2, -1, "LED",       "Dahili mavi LED / T2 / strapping"},
    { 3, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_UART,                                        -1, -1, "RX0",       "USB Seri RX0 (konsol)"},
    { 4, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH,               0, -1, "D4",        "Genel GPIO / PWM / T0"},
    { 5, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_SPI|PIN_CAP_STRAP,               -1, -1, "SS",        "VSPI CS/SS / PWM / strapping"},
    {12, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH|PIN_CAP_STRAP, 5, -1, "D12",       "HSPI MISO / T5 / strapping(dikkat)"},
    {13, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH,               4, -1, "D13",       "HSPI MOSI / PWM / T4"},
    {14, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH,               6, -1, "D14",       "HSPI SCK / PWM / T6"},
    {15, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH|PIN_CAP_STRAP, 3, -1, "D15",       "HSPI CS / PWM / T3 / strapping"},
    {16, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_UART,                            -1, -1, "RX2",       "UART2 RX2 / genel GPIO / PWM"},
    {17, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_UART,                            -1, -1, "TX2",       "UART2 TX2 / genel GPIO / PWM"},
    {18, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_SPI,                             -1, -1, "SCK",       "VSPI SCK / genel GPIO / PWM"},
    {19, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_SPI,                             -1, -1, "MISO",      "VSPI MISO / genel GPIO / PWM"},
    {21, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_I2C,                             -1, -1, "SDA",       "Varsayilan I2C SDA / PWM"},
    {22, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_I2C,                             -1, -1, "SCL",       "Varsayilan I2C SCL / PWM"},
    {23, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_SPI,                             -1, -1, "MOSI",      "VSPI MOSI / genel GPIO / PWM"},
    {25, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_DAC,                -1,  1, "DAC1",      "Gercek 8-bit Analog DAC1 (0-3.3V)"},
    {26, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_DAC,                -1,  2, "DAC2",      "Gercek 8-bit Analog DAC2 (0-3.3V)"},
    {27, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC2|PIN_CAP_TOUCH,               7, -1, "D27",       "Genel GPIO / PWM / T7"},
    {32, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC1|PIN_CAP_TOUCH,               9, -1, "D32",       "ADC1 (Wi-Fi uyumlu) / PWM / T9"},
    {33, PIN_CAP_IN|PIN_CAP_OUT|PIN_CAP_PWM|PIN_CAP_ADC1|PIN_CAP_TOUCH,               8, -1, "D33",       "ADC1 (Wi-Fi uyumlu) / PWM / T8"},
    {34, PIN_CAP_IN|PIN_CAP_ADC1,                                                    -1, -1, "D34",       "Sadece giris / ADC1 (Wi-Fi uyumlu)"},
    {35, PIN_CAP_IN|PIN_CAP_ADC1,                                                    -1, -1, "D35",       "Sadece giris / ADC1 (Wi-Fi uyumlu)"},
    {36, PIN_CAP_IN|PIN_CAP_ADC1,                                                    -1, -1, "VP",        "Sadece giris / SVP / ADC1_CH0"},
    {39, PIN_CAP_IN|PIN_CAP_ADC1,                                                    -1, -1, "VN",        "Sadece giris / SVN / ADC1_CH3"},
};

static constexpr size_t kEspPinCount = sizeof(kEspPins) / sizeof(kEspPins[0]);

struct PwmSlot {
    int8_t   pin;
    uint8_t  duty;
    uint32_t freq;
};

struct IrqSlot {
    int8_t pin;
    volatile uint32_t count;
    volatile uint64_t lastUs;
    volatile TaskHandle_t waiter;
};

static PwmSlot sPwm[MAX_PWM_SLOTS] = {
    {-1,0,0},{-1,0,0},{-1,0,0},{-1,0,0},{-1,0,0},{-1,0,0},{-1,0,0},{-1,0,0}
};
static IrqSlot sIrq[MAX_IRQ_SLOTS] = {
    {-1,0,0,nullptr},{-1,0,0,nullptr},{-1,0,0,nullptr},
    {-1,0,0,nullptr},{-1,0,0,nullptr},{-1,0,0,nullptr}
};
static int16_t sDacVal[2] = {-1, -1}; // index 0 -> GPIO25 (DAC1), index 1 -> GPIO26 (DAC2)
static bool sI2cReady = false;

const EspPinInfo* pinTable(size_t& outCount) {
    outCount = kEspPinCount;
    return kEspPins;
}

const EspPinInfo* findPin(int gpio) {
    for (size_t i = 0; i < kEspPinCount; i++) {
        if (kEspPins[i].gpio == gpio) return &kEspPins[i];
    }
    return nullptr;
}

int touchChannelToGpio(int ch) {
    for (size_t i = 0; i < kEspPinCount; i++) {
        if (kEspPins[i].touchCh == ch) return kEspPins[i].gpio;
    }
    return -1;
}

int resolvePinName(const char* raw) {
    if (!raw || !raw[0]) return -1;
    char w[24];
    size_t n = 0;
    for (; raw[n] && n + 1 < sizeof(w); n++) {
        w[n] = (char)tolower((unsigned char)raw[n]);
    }
    w[n] = '\0';

    // Strip common trailing Turkish case suffixes on pin names (e.g. gpio26ya, pin4e, d4u, dac1e)
    if (n >= 3 && strncmp(w, "gpio", 4) == 0 && isdigit((unsigned char)w[4])) {
        size_t j = 4;
        while (j < n && isdigit((unsigned char)w[j])) j++;
        w[j] = '\0'; n = j;
    } else if (n >= 4 && strncmp(w, "pin", 3) == 0 && isdigit((unsigned char)w[3])) {
        size_t j = 3;
        while (j < n && isdigit((unsigned char)w[j])) j++;
        w[j] = '\0'; n = j;
    } else if (n >= 2 && w[0] == 'd' && isdigit((unsigned char)w[1])) {
        size_t j = 1;
        while (j < n && isdigit((unsigned char)w[j])) j++;
        if (n - j <= 3) { w[j] = '\0'; n = j; }
    } else if (n >= 4 && strncmp(w, "dac", 3) == 0 && isdigit((unsigned char)w[3])) {
        size_t j = 3;
        while (j < n && isdigit((unsigned char)w[j])) j++;
        if (n - j <= 3) { w[j] = '\0'; n = j; }
    }

    // Direct aliases on ESP32 silkscreen
    if (strcmp(w, "boot") == 0) return 0;
    if (strcmp(w, "tx0") == 0 || strcmp(w, "tx") == 0) return 1;
    if (strcmp(w, "led") == 0) return 2;
    if (strcmp(w, "rx0") == 0 || strcmp(w, "rx") == 0) return 3;
    if (strcmp(w, "ss") == 0 || strcmp(w, "cs") == 0 || strcmp(w, "vspi_ss") == 0) return 5;
    if (strcmp(w, "rx2") == 0) return 16;
    if (strcmp(w, "tx2") == 0) return 17;
    if (strcmp(w, "sck") == 0 || strcmp(w, "clk") == 0 || strcmp(w, "vspi_sck") == 0) return 18;
    if (strcmp(w, "miso") == 0 || strcmp(w, "vspi_miso") == 0) return 19;
    if (strcmp(w, "sda") == 0 || strcmp(w, "i2c_sda") == 0) return 21;
    if (strcmp(w, "scl") == 0 || strcmp(w, "i2c_scl") == 0) return 22;
    if (strcmp(w, "mosi") == 0 || strcmp(w, "vspi_mosi") == 0) return 23;
    if (strcmp(w, "dac1") == 0 || strcmp(w, "dac25") == 0) return 25;
    if (strcmp(w, "dac2") == 0 || strcmp(w, "dac26") == 0) return 26;
    if (strcmp(w, "vp") == 0 || strcmp(w, "svp") == 0) return 36;
    if (strcmp(w, "vn") == 0 || strcmp(w, "svn") == 0) return 39;

    // t0..t9 / touch0..touch9
    if (w[0] == 't' && n == 2 && isdigit((unsigned char)w[1])) {
        return touchChannelToGpio(w[1] - '0');
    }
    if (strncmp(w, "touch", 5) == 0 && n == 6 && isdigit((unsigned char)w[5])) {
        return touchChannelToGpio(w[5] - '0');
    }

    // d4 / gpio4 / pin4 / adc34 / pwm4
    const char* numPart = nullptr;
    if (strncmp(w, "gpio", 4) == 0 && isdigit((unsigned char)w[4])) numPart = w + 4;
    else if (strncmp(w, "pin", 3) == 0 && isdigit((unsigned char)w[3])) numPart = w + 3;
    else if (strncmp(w, "adc", 3) == 0 && isdigit((unsigned char)w[3])) numPart = w + 3;
    else if (strncmp(w, "pwm", 3) == 0 && isdigit((unsigned char)w[3])) numPart = w + 3;
    else if (w[0] == 'd' && n >= 2 && isdigit((unsigned char)w[1])) numPart = w + 1;
    else if (isdigit((unsigned char)w[0])) numPart = w;

    if (numPart) {
        int p = atoi(numPart);
        if (findPin(p) != nullptr) return p;
    }
    return -1;
}

size_t formatPinout(char* out, size_t cap, int filterGpio) {
    if (!out || cap < 32) return 0;
    size_t pos = 0;
    if (filterGpio >= 0) {
        if (filterGpio >= 6 && filterGpio <= 11) {
            return (size_t)snprintf(out, cap,
                "GPIO%d: [ENGELLI] Dahili SPI Flash pini! Kullanilamaz.\n", filterGpio);
        }
        const EspPinInfo* p = findPin(filterGpio);
        if (!p) {
            return (size_t)snprintf(out, cap, "GPIO%d: ESP32 uzerinde mevcut degil.\n", filterGpio);
        }
        pos += snprintf(out + pos, cap - pos,
            "GPIO%u (%s): %s\n"
            "  Yetenekler: %s%s%s%s%s%s%s%s%s%s%s\n"
            "  /dev/: /dev/gpio%u",
            p->gpio, p->alias, p->note,
            (p->caps & PIN_CAP_IN)    ? "IN "    : "",
            (p->caps & PIN_CAP_OUT)   ? "OUT "   : "",
            (p->caps & PIN_CAP_PWM)   ? "PWM "   : "",
            (p->caps & PIN_CAP_ADC1)  ? "ADC1 "  : "",
            (p->caps & PIN_CAP_ADC2)  ? "ADC2(WiFi-kapali) " : "",
            (p->caps & PIN_CAP_DAC)   ? "DAC(Gercek-Analog) " : "",
            (p->caps & PIN_CAP_TOUCH) ? "TOUCH " : "",
            (p->caps & PIN_CAP_UART)  ? "UART "  : "",
            (p->caps & PIN_CAP_I2C)   ? "I2C "   : "",
            (p->caps & PIN_CAP_SPI)   ? "SPI "   : "",
            (p->caps & PIN_CAP_STRAP) ? "STRAP " : "",
            p->gpio);
        if (p->caps & PIN_CAP_PWM)   pos += snprintf(out + pos, cap - pos, " /dev/pwm%u", p->gpio);
        if (p->caps & PIN_CAP_ADC1)  pos += snprintf(out + pos, cap - pos, " /dev/adc%u", p->gpio);
        if (p->dacCh > 0)            pos += snprintf(out + pos, cap - pos, " /dev/dac%d /dev/dac%u", p->dacCh, p->gpio);
        if (p->touchCh >= 0)         pos += snprintf(out + pos, cap - pos, " /dev/touch%d", p->touchCh);
        pos += snprintf(out + pos, cap - pos, "\n");
        return pos;
    }

    pos += snprintf(out + pos, cap - pos,
        "GPIO  ALIAS  YETENEKLER                  ACIKLAMA\n"
        "----  -----  --------------------------  -------------------------------\n");
    for (size_t i = 0; i < kEspPinCount && pos + 80 < cap; i++) {
        const EspPinInfo& p = kEspPins[i];
        char caps[32] = "";
        if (p.caps & PIN_CAP_IN)    strcat(caps, "IN ");
        if (p.caps & PIN_CAP_OUT)   strcat(caps, "OUT ");
        if (p.caps & PIN_CAP_PWM)   strcat(caps, "PWM ");
        if (p.caps & PIN_CAP_ADC1)  strcat(caps, "ADC1 ");
        if (p.caps & PIN_CAP_DAC)   strcat(caps, "DAC ");
        if (p.caps & PIN_CAP_TOUCH) strcat(caps, "TCH ");
        if (p.caps & PIN_CAP_I2C)   strcat(caps, "I2C ");
        if (p.caps & PIN_CAP_SPI)   strcat(caps, "SPI ");
        if (p.caps & PIN_CAP_UART)  strcat(caps, "UART");
        pos += snprintf(out + pos, cap - pos, "GPIO%-2u %-5s  %-26s  %s\n",
                        p.gpio, p.alias, caps, p.note);
    }
    if (pos + 64 < cap) {
        pos += snprintf(out + pos, cap - pos,
            "NOT: GPIO6-11 SPI Flash (engelli). ADC1 (32-36,39) Wi-Fi acikken calisir.\n");
    }
    return pos;
}

bool isSafePin(int pin) {
    return findPin(pin) != nullptr;
}

bool isSafeOutputPin(int pin) {
    const EspPinInfo* p = findPin(pin);
    return p && (p->caps & PIN_CAP_OUT);
}

// ---------------- Hardware PWM (LEDC) ----------------

bool pwmSet(int pin, uint8_t duty, uint32_t freqHz) {
    if (!isSafeOutputPin(pin)) return false;
    if (pin == 25 || pin == 26) dacStop(pin);
    if (freqHz < 10) freqHz = 10;
    if (freqHz > 40000) freqHz = 40000;

    int slot = -1;
    for (int i = 0; i < MAX_PWM_SLOTS; i++) {
        if (sPwm[i].pin == pin) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_PWM_SLOTS; i++) {
            if (sPwm[i].pin < 0) { slot = i; break; }
        }
    }
    if (slot < 0) return false;

    if (sPwm[slot].pin != pin || sPwm[slot].freq != freqHz) {
        if (sPwm[slot].pin == pin) ledcDetach((uint8_t)pin);
        if (!ledcAttach((uint8_t)pin, freqHz, 8)) return false;
        sPwm[slot].pin = (int8_t)pin;
        sPwm[slot].freq = freqHz;
    }
    ledcWrite((uint8_t)pin, duty);
    sPwm[slot].duty = duty;
    return true;
}

bool pwmStop(int pin) {
    if (!isSafeOutputPin(pin)) return false;
    for (int i = 0; i < MAX_PWM_SLOTS; i++) {
        if (sPwm[i].pin == pin) {
            ledcDetach((uint8_t)pin);
            sPwm[i].pin = -1;
            sPwm[i].duty = 0;
            sPwm[i].freq = 0;
            pinMode(pin, OUTPUT);
            digitalWrite(pin, LOW);
            return true;
        }
    }
    return false;
}

int pwmGetDuty(int pin) {
    for (int i = 0; i < MAX_PWM_SLOTS; i++) {
        if (sPwm[i].pin == pin) return sPwm[i].duty;
    }
    return -1;
}

bool tonePlay(int pin, uint32_t freqHz, uint32_t durationMs) {
    if (!isSafeOutputPin(pin) || freqHz < 20 || freqHz > 20000) return false;
    if (!pwmSet(pin, 128, freqHz)) return false;
    if (durationMs > 0) {
        if (durationMs > 5000) durationMs = 5000;
        vTaskDelay(pdMS_TO_TICKS(durationMs));
        pwmStop(pin);
    }
    return true;
}

// ---------------- True 8-bit Analog DAC (GPIO 25 & 26) ----------------

bool dacSet(int pin, uint8_t val) {
    if (pin != 25 && pin != 26) return false;
    pwmStop(pin);
    dacWrite((uint8_t)pin, val);
    sDacVal[pin == 25 ? 0 : 1] = val;
    return true;
}

bool dacStop(int pin) {
    if (pin != 25 && pin != 26) return false;
    int idx = (pin == 25) ? 0 : 1;
    if (sDacVal[idx] < 0) return false;
    dacDisable((uint8_t)pin);
    sDacVal[idx] = -1;
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    return true;
}

int dacGet(int pin) {
    if (pin != 25 && pin != 26) return -1;
    return sDacVal[pin == 25 ? 0 : 1];
}

// ---------------- 50Hz Servo Driver (12-bit LEDC) ----------------

bool servoWrite(int pin, int angleDeg) {
    if (!isSafeOutputPin(pin)) return false;
    if (pin == 25 || pin == 26) dacStop(pin);
    if (angleDeg < 0) angleDeg = 0;
    if (angleDeg > 180) angleDeg = 180;
    // Clear any 8-bit PWM slot on this pin first
    for (int i = 0; i < MAX_PWM_SLOTS; i++) {
        if (sPwm[i].pin == pin) { sPwm[i].pin = -1; sPwm[i].duty = 0; sPwm[i].freq = 0; }
    }
    ledcDetach((uint8_t)pin);
    if (!ledcAttach((uint8_t)pin, 50, 12)) return false;
    // 500us (102/4096) -> 0 deg, 2500us (512/4096) -> 180 deg at 50Hz (20000us)
    uint32_t duty12 = 102 + (uint32_t)((angleDeg * 410) / 180);
    ledcWrite((uint8_t)pin, duty12);
    return true;
}

// ---------------- Capacitive Touch (T0..T9) ----------------

int touchReadPin(int pin) {
    const EspPinInfo* p = findPin(pin);
    if (!p || p->touchCh < 0) return -1;
    return (int)touchRead((uint8_t)pin);
}

// ---------------- Calibrated ADC ----------------

int adcReadMv(int pin) {
    if (!isSafePin(pin)) return -1;
    return (int)analogReadMilliVolts((uint8_t)pin);
}

// ---------------- I2C Bus ----------------

bool i2cInit(int sda, int scl, uint32_t freqHz) {
    if (!isSafePin(sda) || !isSafePin(scl)) return false;
    Wire.end();
    if (!Wire.begin(sda, scl, freqHz)) return false;
    sI2cReady = true;
    return true;
}

bool i2cIsReady() {
    return sI2cReady;
}

int i2cReadReg(uint8_t addr, uint8_t reg, uint8_t* out, size_t len) {
    if (!sI2cReady) i2cInit(21, 22, 100000);
    if (!out || len == 0) return -1;
    Wire.beginTransmission(addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return -1;
    size_t got = Wire.requestFrom(addr, (uint8_t)len);
    size_t i = 0;
    while (i < got && Wire.available()) {
        out[i++] = (uint8_t)Wire.read();
    }
    return (int)i;
}

bool i2cWriteReg(uint8_t addr, uint8_t reg, const uint8_t* data, size_t len) {
    if (!sI2cReady) i2cInit(21, 22, 100000);
    Wire.beginTransmission(addr);
    Wire.write(reg);
    for (size_t i = 0; i < len; i++) Wire.write(data[i]);
    return Wire.endTransmission(true) == 0;
}

// ---------------- Real IRAM Hardware Interrupts ----------------

static void IRAM_ATTR isrHandler(void* arg) {
    IrqSlot* sl = (IrqSlot*)arg;
    sl->count++;
    sl->lastUs = (uint64_t)esp_timer_get_time();
    TaskHandle_t w = sl->waiter;
    if (w) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(w, &woken);
        if (woken) portYIELD_FROM_ISR();
    }
}

static int findIrqSlot(int pin) {
    for (int i = 0; i < MAX_IRQ_SLOTS; i++) {
        if (sIrq[i].pin == pin) return i;
    }
    return -1;
}

bool irqAttach(int pin, int mode) {
    if (!isSafePin(pin)) return false;
    int idx = findIrqSlot(pin);
    if (idx < 0) {
        for (int i = 0; i < MAX_IRQ_SLOTS; i++) {
            if (sIrq[i].pin < 0) { idx = i; break; }
        }
    }
    if (idx < 0) return false;

    if (sIrq[idx].pin == pin) detachInterrupt((uint8_t)pin);

    int ardMode = RISING;
    if (mode == 2) ardMode = FALLING;
    else if (mode == 3) ardMode = CHANGE;

    sIrq[idx].pin = (int8_t)pin;
    sIrq[idx].count = 0;
    sIrq[idx].lastUs = 0;
    sIrq[idx].waiter = nullptr;

    pinMode(pin, (ardMode == FALLING) ? INPUT_PULLUP : INPUT);
    attachInterruptArg((uint8_t)pin, isrHandler, &sIrq[idx], ardMode);
    return true;
}

bool irqDetach(int pin) {
    int idx = findIrqSlot(pin);
    if (idx < 0) return false;
    detachInterrupt((uint8_t)pin);
    sIrq[idx].pin = -1;
    sIrq[idx].count = 0;
    sIrq[idx].waiter = nullptr;
    return true;
}

uint32_t irqCount(int pin) {
    int idx = findIrqSlot(pin);
    if (idx < 0) return 0;
    return sIrq[idx].count;
}

void irqReset(int pin) {
    int idx = findIrqSlot(pin);
    if (idx >= 0) sIrq[idx].count = 0;
}

int irqWait(int pin, uint32_t timeoutMs) {
    int idx = findIrqSlot(pin);
    if (idx < 0) return -1;
    ulTaskNotifyTake(pdTRUE, 0);
    sIrq[idx].waiter = xTaskGetCurrentTaskHandle();
    uint32_t got = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeoutMs));
    sIrq[idx].waiter = nullptr;
    return got > 0 ? 1 : 0;
}

uint32_t pulseInUs(int pin, int level, uint32_t timeoutUs) {
    if (!isSafePin(pin)) return 0;
    if (timeoutUs == 0 || timeoutUs > 100000) timeoutUs = 30000;
    return (uint32_t)pulseIn((uint8_t)pin, level ? HIGH : LOW, timeoutUs);
}

} // namespace hw
