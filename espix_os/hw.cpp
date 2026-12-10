#include "hw.h"

#include <Arduino.h>
#include <Wire.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>

namespace hw {

static constexpr int MAX_IRQ_SLOTS = 6;
static constexpr int MAX_PWM_SLOTS = 8;

struct PwmSlot {
    int8_t  pin;
    uint8_t duty;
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
static bool sI2cReady = false;

bool isSafePin(int pin) {
    if (pin < 0 || pin > 39) return false;
    if (pin >= 6 && pin <= 11) return false; // SPI flash pins
    return true;
}

bool isSafeOutputPin(int pin) {
    return isSafePin(pin) && pin <= 33;
}

// ---------------- Hardware PWM (LEDC) ----------------

bool pwmSet(int pin, uint8_t duty, uint32_t freqHz) {
    if (!isSafeOutputPin(pin)) return false;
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
    ulTaskNotifyTake(pdTRUE, 0); // clear stale notification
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
