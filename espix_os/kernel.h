#pragma once

#include "espix_config.h"
#include <stdint.h>
#include <stddef.h>

struct UserRecord {
    char username[24];
    uint16_t uid;
    uint16_t gid;
    char home[48];
    uint8_t salt[16];
    uint8_t pw_hash[32]; // SHA256(salt || password)
    bool valid;
};

class Kernel {
public:
    void init();

    // Logging (dmesg ring buffer)
    void log(const char* subsys, const char* fmt, ...);
    size_t readDmesg(char* out, size_t maxLen);

    // Hostname & Identity
    const char* getHostname() const { return hostname_; }
    bool setHostname(const char* name);
    const uint8_t* getHostFingerprint() const { return hostFingerprint_; }
    void getHostFingerprintHex(char* outHex65) const;

    // Uptime & Time
    uint64_t uptimeMs() const;
    void formatUptime(char* out, size_t len) const;

    // User & Auth Management (/etc/shadow)
    bool findUser(const char* username, UserRecord& rec);
    bool verifyPassword(const char* username, const char* password);
    bool setUserPassword(const char* username, const char* newPassword);
    bool deleteUser(const char* username);
    void computeDeterministicDummySalt(const char* username, uint8_t outSalt[16]);

    // Wi-Fi configuration (/etc/wifi.conf)
    bool loadWifiConfig(char* ssid, size_t ssidLen, char* pass, size_t passLen, bool& apMode);
    bool saveWifiConfig(const char* ssid, const char* pass, bool apMode);
    bool connectSavedWifi();
    bool connectWifi(const char* ssid, const char* pass, uint32_t timeoutMs = 12000);
    bool startSoftAP(const char* ssid, const char* pass);

    // Session tracking
    void incSshSessions();
    void decSshSessions();
    int activeSshSessions() const;

    // Crypto helpers
    static void sha256(const uint8_t* data, size_t len, uint8_t out[32]);
    static void sha256Salted(const uint8_t salt[16], const char* text, uint8_t out[32]);
    static void hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen, uint8_t out[32]);
    static bool constTimeEq(const uint8_t* a, const uint8_t* b, size_t len);
    static void toHex(const uint8_t* in, size_t len, char* out);
    static bool fromHex(const char* hex, uint8_t* out, size_t outLen);

private:
    void initFilesystemLayout();
    void initHostKey();
    void initDefaultShadow();

    char hostname_[32] = ESPIX_DEFAULT_HOST;
    uint8_t hostFingerprint_[32] = {0};

    char dmesg_[DMESG_MAX_LINES][DMESG_LINE_LEN];
    size_t dmesgHead_ = 0;
    size_t dmesgCount_ = 0;

    volatile int sshSessions_ = 0;
    SemaphoreHandle_t lock_ = nullptr;
};

extern Kernel kernel;
