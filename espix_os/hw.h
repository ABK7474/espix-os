#pragma once

#include <stdint.h>
#include <stddef.h>

// ESP32 Hardware Abstraction Layer:
// Full Pin Registry, PWM (LEDC), True 8-bit Analog DAC (25/26),
// Capacitive Touch (T0..T9), I2C, Calibrated ADC, IRAM Interrupts, Pulse

namespace hw {

enum PinCap : uint16_t {
    PIN_CAP_IN    = 1 << 0,
    PIN_CAP_OUT   = 1 << 1,
    PIN_CAP_PWM   = 1 << 2,
    PIN_CAP_ADC1  = 1 << 3,  // Wi-Fi-safe calibrated ADC1 (32,33,34,35,36,39)
    PIN_CAP_ADC2  = 1 << 4,  // ADC2 (blocked while Wi-Fi active!)
    PIN_CAP_DAC   = 1 << 5,  // True 8-bit Analog DAC (25=DAC1, 26=DAC2)
    PIN_CAP_TOUCH = 1 << 6,  // Capacitive Touch T0..T9
    PIN_CAP_UART  = 1 << 7,
    PIN_CAP_I2C   = 1 << 8,
    PIN_CAP_SPI   = 1 << 9,
    PIN_CAP_STRAP = 1 << 10, // Boot strapping pin
};

struct EspPinInfo {
    uint8_t     gpio;
    uint16_t    caps;
    int8_t      touchCh; // 0..9 or -1
    int8_t      dacCh;   // 1..2 or -1
    const char* alias;   // Primary silkscreen label
    const char* note;    // Short Turkish/English hardware note
};

// Master ESP32-D0WD-V3 pin table (26 usable pins; 6..11 blocked SPI Flash)
const EspPinInfo* pinTable(size_t& outCount);
const EspPinInfo* findPin(int gpio);
int               touchChannelToGpio(int ch); // 0..9 -> GPIO or -1
int               resolvePinName(const char* name); // "d4","vp","dac1","boot","t0","sda",... -> GPIO or -1
size_t            formatPinout(char* out, size_t cap, int filterGpio = -1);

bool isSafePin(int pin);
bool isSafeOutputPin(int pin);

// Hardware PWM (LEDC, 8-bit duty 0..255)
bool pwmSet(int pin, uint8_t duty, uint32_t freqHz = 5000);
bool pwmStop(int pin);
int  pwmGetDuty(int pin); // returns 0..255 or -1 if not attached
bool tonePlay(int pin, uint32_t freqHz, uint32_t durationMs);

// True 8-bit Hardware Analog DAC (GPIO 25 = DAC1, GPIO 26 = DAC2; 0..255 => 0.00..3.30V DC)
bool dacSet(int pin, uint8_t val);
bool dacStop(int pin);
int  dacGet(int pin); // 0..255 or -1 if not active

// 50Hz Servo Motor Driver (0..180 deg via 12-bit LEDC 500..2500us pulse)
bool servoWrite(int pin, int angleDeg);

// Capacitive Touch Sensor (T0..T9)
int  touchReadPin(int pin);

// Calibrated ADC (millivolts via eFuse; Wi-Fi-safe on ADC1: 32..36, 39)
int  adcReadMv(int pin);

// I2C Bus
bool i2cInit(int sda = 21, int scl = 22, uint32_t freqHz = 100000);
bool i2cIsReady();
int  i2cReadReg(uint8_t addr, uint8_t reg, uint8_t* out, size_t len);
bool i2cWriteReg(uint8_t addr, uint8_t reg, const uint8_t* data, size_t len);

// Hardware IRAM Interrupts (Top-Half ISR + Bottom-Half Wait)
bool     irqAttach(int pin, int mode);
bool     irqDetach(int pin);
uint32_t irqCount(int pin);
void     irqReset(int pin);
int      irqWait(int pin, uint32_t timeoutMs);

// Microsecond pulse measurement (e.g. HC-SR04 ultrasonic)
uint32_t pulseInUs(int pin, int level, uint32_t timeoutUs);

} // namespace hw
