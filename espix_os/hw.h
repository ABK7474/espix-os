#pragma once

#include <stdint.h>
#include <stddef.h>

// ESP32 Hardware Abstraction Layer: PWM (LEDC), I2C, Calibrated ADC, IRAM Interrupts, Pulse

namespace hw {

bool isSafePin(int pin);
bool isSafeOutputPin(int pin);

// Hardware PWM (LEDC, 8-bit duty 0..255)
bool pwmSet(int pin, uint8_t duty, uint32_t freqHz = 5000);
bool pwmStop(int pin);
int  pwmGetDuty(int pin); // returns 0..255 or -1 if not attached
bool tonePlay(int pin, uint32_t freqHz, uint32_t durationMs);

// Calibrated ADC (millivolts via eFuse)
int  adcReadMv(int pin);

// I2C Bus
bool i2cInit(int sda = 21, int scl = 22, uint32_t freqHz = 100000);
bool i2cIsReady();
int  i2cReadReg(uint8_t addr, uint8_t reg, uint8_t* out, size_t len);
bool i2cWriteReg(uint8_t addr, uint8_t reg, const uint8_t* data, size_t len);

// Hardware IRAM Interrupts (Top-Half ISR + Bottom-Half Wait)
// mode: 1 = RISING, 2 = FALLING, 3 = CHANGE
bool     irqAttach(int pin, int mode);
bool     irqDetach(int pin);
uint32_t irqCount(int pin);
void     irqReset(int pin);
// Sleeps at 0% CPU until next edge on pin or timeoutMs expires. Returns 1 if triggered, 0 on timeout.
int      irqWait(int pin, uint32_t timeoutMs);

// Microsecond pulse measurement (e.g. HC-SR04 ultrasonic)
uint32_t pulseInUs(int pin, int level, uint32_t timeoutUs);

} // namespace hw
