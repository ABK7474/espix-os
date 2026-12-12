#include "vfs.h"
#include "kernel.h"
#include "hw.h"

#include <LittleFS.h>
#include <WiFi.h>
#include <esp_chip_info.h>
#include <esp_mac.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <stdio.h>

VFS vfs;

static bool isValidGpio(int pin) {
    // Safe ESP32 GPIOs (exclude flash SPI pins 6-11)
    if (pin < 0 || pin > 39) return false;
    if (pin >= 6 && pin <= 11) return false;
    return true;
}

static bool isOutputGpio(int pin) {
    return isValidGpio(pin) && pin <= 33;
}

bool VFS::init() {
    if (!LittleFS.begin(true, "/littlefs", 10, "spiffs")) {
        return false;
    }
    return true;
}

void VFS::normalizePath(const char* cwd, const char* input, char* out, size_t outLen) {
    char combined[SHELL_MAX_PATH * 2];
    if (!input || !input[0]) {
        strncpy(combined, (cwd && cwd[0]) ? cwd : "/", sizeof(combined) - 1);
    } else if (input[0] == '/') {
        strncpy(combined, input, sizeof(combined) - 1);
    } else if (input[0] == '~' && (input[1] == '\0' || input[1] == '/')) {
        snprintf(combined, sizeof(combined), "/root%s", input + 1);
    } else {
        if (strcmp(cwd, "/") == 0) {
            snprintf(combined, sizeof(combined), "/%s", input);
        } else {
            snprintf(combined, sizeof(combined), "%s/%s", cwd, input);
        }
    }
    combined[sizeof(combined) - 1] = '\0';

    const char* parts[16];
    int depth = 0;
    char* saveptr = nullptr;
    char* tok = strtok_r(combined, "/", &saveptr);
    while (tok) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0') {
            // skip
        } else if (strcmp(tok, "..") == 0) {
            if (depth > 0) depth--;
        } else {
            if (depth < 16) parts[depth++] = tok;
        }
        tok = strtok_r(nullptr, "/", &saveptr);
    }

    if (depth == 0) {
        strncpy(out, "/", outLen);
        out[outLen - 1] = '\0';
        return;
    }

    size_t pos = 0;
    for (int i = 0; i < depth; i++) {
        size_t l = strlen(parts[i]);
        if (pos + 1 + l >= outLen) break;
        out[pos++] = '/';
        memcpy(out + pos, parts[i], l);
        pos += l;
    }
    out[pos] = '\0';
}

bool VFS::isProcPath(const char* p) const {
    return strcmp(p, "/proc") == 0 || strncmp(p, "/proc/", 6) == 0;
}

bool VFS::isDevPath(const char* p) const {
    return strcmp(p, "/dev") == 0 || strncmp(p, "/dev/", 5) == 0;
}

VfsEntryType VFS::stat(const char* absPath, size_t* outSize) {
    if (outSize) *outSize = 0;
    if (!absPath || absPath[0] != '/') return VfsEntryType::NONE;
    if (strcmp(absPath, "/") == 0 || strcmp(absPath, "/proc") == 0 || strcmp(absPath, "/dev") == 0) {
        return VfsEntryType::DIR;
    }
    if (isProcPath(absPath)) {
        const char* name = absPath + 6;
        if (strcmp(name, "uptime") == 0 || strcmp(name, "meminfo") == 0 ||
            strcmp(name, "cpuinfo") == 0 || strcmp(name, "version") == 0 ||
            strcmp(name, "tasks") == 0 || strcmp(name, "net") == 0 ||
            strcmp(name, "dmesg") == 0) {
            return VfsEntryType::VIRTUAL_FILE;
        }
        return VfsEntryType::NONE;
    }
    if (isDevPath(absPath)) {
        const char* name = absPath + 5;
        if (strcmp(name, "null") == 0 || strcmp(name, "zero") == 0 ||
            strcmp(name, "random") == 0 || strcmp(name, "pinout") == 0 ||
            strcmp(name, "led") == 0 || strcmp(name, "boot") == 0 ||
            strcmp(name, "vp") == 0 || strcmp(name, "vn") == 0 ||
            strcmp(name, "sda") == 0 || strcmp(name, "scl") == 0 ||
            strcmp(name, "rx2") == 0 || strcmp(name, "tx2") == 0 ||
            strcmp(name, "dac1") == 0 || strcmp(name, "dac2") == 0 ||
            strcmp(name, "dac25") == 0 || strcmp(name, "dac26") == 0) {
            return VfsEntryType::DEVICE;
        }
        if (strncmp(name, "gpio", 4) == 0 && isdigit((unsigned char)name[4])) {
            if (hw::findPin(atoi(name + 4)) != nullptr) return VfsEntryType::DEVICE;
        }
        if (strncmp(name, "adc", 3) == 0 && isdigit((unsigned char)name[3])) {
            const hw::EspPinInfo* p = hw::findPin(atoi(name + 3));
            if (p && (p->caps & (hw::PIN_CAP_ADC1 | hw::PIN_CAP_ADC2))) return VfsEntryType::DEVICE;
        }
        if (strncmp(name, "pwm", 3) == 0 && isdigit((unsigned char)name[3])) {
            const hw::EspPinInfo* p = hw::findPin(atoi(name + 3));
            if (p && (p->caps & hw::PIN_CAP_PWM)) return VfsEntryType::DEVICE;
        }
        if (strncmp(name, "touch", 5) == 0 && isdigit((unsigned char)name[5])) {
            if (hw::touchChannelToGpio(atoi(name + 5)) >= 0) return VfsEntryType::DEVICE;
        }
        return VfsEntryType::NONE;
    }

    if (!LittleFS.exists(absPath)) return VfsEntryType::NONE;
    File f = LittleFS.open(absPath, "r");
    if (!f) return VfsEntryType::NONE;
    bool dir = f.isDirectory();
    if (outSize) *outSize = dir ? 0 : f.size();
    f.close();
    return dir ? VfsEntryType::DIR : VfsEntryType::FILE;
}

bool VFS::exists(const char* absPath) {
    return stat(absPath) != VfsEntryType::NONE;
}

bool VFS::isDir(const char* absPath) {
    return stat(absPath) == VfsEntryType::DIR;
}

int VFS::readProc(const char* absPath, uint8_t* buf, size_t maxLen) {
    if (maxLen == 0) return 0;
    const char* name = absPath + 6;
    char* out = (char*)buf;

    if (strcmp(name, "version") == 0) {
        return snprintf(out, maxLen, "%s version %s (%s) (GCC %s) FreeRTOS/%s\n",
                        ESPIX_NAME, ESPIX_VERSION, ESPIX_ARCH, __VERSION__, tskKERNEL_VERSION_NUMBER);
    }
    if (strcmp(name, "uptime") == 0) {
        uint64_t ms = kernel.uptimeMs();
        char fmt[32];
        kernel.formatUptime(fmt, sizeof(fmt));
        return snprintf(out, maxLen, "%lu.%03lu s (up %s)\n",
                        (unsigned long)(ms / 1000), (unsigned long)(ms % 1000), fmt);
    }
    if (strcmp(name, "meminfo") == 0) {
        size_t totalHeap = ESP.getHeapSize();
        size_t freeHeap = ESP.getFreeHeap();
        size_t minFree = ESP.getMinFreeHeap();
        size_t maxAlloc = ESP.getMaxAllocHeap();
        size_t fsTotal = totalBytes();
        size_t fsUsed = usedBytes();
        return snprintf(out, maxLen,
            "HeapTotal:      %7lu B (%lu KB)\n"
            "HeapFree:       %7lu B (%lu KB)\n"
            "HeapUsed:       %7lu B (%lu KB)\n"
            "HeapMinFree:    %7lu B (%lu KB)\n"
            "HeapMaxBlock:   %7lu B (%lu KB)\n"
            "FlashSize:      %7lu KB\n"
            "LittleFSTotal:  %7lu KB\n"
            "LittleFSUsed:   %7lu KB\n"
            "LittleFSFree:   %7lu KB\n",
            (unsigned long)totalHeap, (unsigned long)(totalHeap / 1024),
            (unsigned long)freeHeap, (unsigned long)(freeHeap / 1024),
            (unsigned long)(totalHeap - freeHeap), (unsigned long)((totalHeap - freeHeap) / 1024),
            (unsigned long)minFree, (unsigned long)(minFree / 1024),
            (unsigned long)maxAlloc, (unsigned long)(maxAlloc / 1024),
            (unsigned long)(ESP.getFlashChipSize() / 1024),
            (unsigned long)(fsTotal / 1024),
            (unsigned long)(fsUsed / 1024),
            (unsigned long)((fsTotal - fsUsed) / 1024));
    }
    if (strcmp(name, "cpuinfo") == 0) {
        esp_chip_info_t ci;
        esp_chip_info(&ci);
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        return snprintf(out, maxLen,
            "Architecture:   %s\n"
            "Model:          ESP32 (rev %d.%d)\n"
            "Cores:          %d\n"
            "Clock:          %lu MHz\n"
            "Features:       %s%s%s\n"
            "Flash:          %lu MB (%s)\n"
            "MAC:            %02x:%02x:%02x:%02x:%02x:%02x\n"
            "SDK:            %s\n",
            ESPIX_ARCH, ci.revision / 100, ci.revision % 100,
            ci.cores, (unsigned long)getCpuFrequencyMhz(),
            (ci.features & CHIP_FEATURE_WIFI_BGN) ? "WiFi " : "",
            (ci.features & CHIP_FEATURE_BT) ? "BT " : "",
            (ci.features & CHIP_FEATURE_BLE) ? "BLE " : "",
            (unsigned long)(ESP.getFlashChipSize() / (1024 * 1024)),
            (ci.features & CHIP_FEATURE_EMB_FLASH) ? "embedded" : "external",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
            ESP.getSdkVersion());
    }
    if (strcmp(name, "tasks") == 0) {
        UBaseType_t count = uxTaskGetNumberOfTasks();
        TaskStatus_t* tasks = (TaskStatus_t*)malloc(count * sizeof(TaskStatus_t));
        if (!tasks) return -1;
        uint32_t totalRunTime = 0;
        UBaseType_t actual = uxTaskGetSystemState(tasks, count, &totalRunTime);
        int pos = snprintf(out, maxLen, "%-4s %-16s %-5s %-4s %-7s %-5s\n",
                           "PID", "NAME", "STATE", "PRIO", "STKFREE", "CPU%");
        for (UBaseType_t i = 0; i < actual && pos < (int)maxLen - 48; i++) {
            const char* st = "?";
            switch (tasks[i].eCurrentState) {
                case eRunning:   st = "RUN"; break;
                case eReady:     st = "RDY"; break;
                case eBlocked:   st = "BLK"; break;
                case eSuspended: st = "SUS"; break;
                case eDeleted:   st = "DEL"; break;
                default: break;
            }
            unsigned pct = (totalRunTime > 0) ? (unsigned)((tasks[i].ulRunTimeCounter * 100ULL) / totalRunTime) : 0;
            pos += snprintf(out + pos, maxLen - pos, "%-4u %-16s %-5s %-4u %-7u %3u%%\n",
                            (unsigned)tasks[i].xTaskNumber,
                            tasks[i].pcTaskName,
                            st,
                            (unsigned)tasks[i].uxCurrentPriority,
                            (unsigned)(tasks[i].usStackHighWaterMark * sizeof(StackType_t)),
                            pct);
        }
        free(tasks);
        return pos;
    }
    if (strcmp(name, "net") == 0) {
        wifi_mode_t m = WiFi.getMode();
        const char* modeStr = (m == WIFI_STA) ? "STA" : (m == WIFI_AP) ? "AP" : (m == WIFI_AP_STA) ? "AP+STA" : "OFF";
        String ip = (m == WIFI_AP) ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
        String ssid = (m == WIFI_AP) ? WiFi.softAPSSID() : WiFi.SSID();
        return snprintf(out, maxLen,
            "Hostname:       %s\n"
            "Mode:           %s\n"
            "SSID:           %s\n"
            "Status:         %s\n"
            "IPv4:           %s\n"
            "Gateway:        %s\n"
            "Netmask:        %s\n"
            "RSSI:           %d dBm\n"
            "MAC:            %s\n"
            "E-SSH Port:     %d\n"
            "SSH Sessions:   %d/%d\n",
            kernel.getHostname(),
            modeStr,
            ssid.c_str(),
            (m == WIFI_AP || WiFi.status() == WL_CONNECTED) ? "UP" : "DOWN",
            ip.c_str(),
            (m == WIFI_AP) ? ip.c_str() : WiFi.gatewayIP().toString().c_str(),
            (m == WIFI_AP) ? "255.255.255.0" : WiFi.subnetMask().toString().c_str(),
            (m == WIFI_STA && WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0,
            (m == WIFI_AP) ? WiFi.softAPmacAddress().c_str() : WiFi.macAddress().c_str(),
            ESSH_DEFAULT_PORT,
            kernel.activeSshSessions(), ESSH_MAX_SESSIONS);
    }
    if (strcmp(name, "dmesg") == 0) {
        return (int)kernel.readDmesg(out, maxLen);
    }
    return -1;
}

int VFS::readDev(const char* absPath, uint8_t* buf, size_t maxLen) {
    const char* name = absPath + 5;
    if (strcmp(name, "null") == 0) return 0;
    if (strcmp(name, "zero") == 0) {
        size_t n = maxLen < 64 ? maxLen : 64;
        memset(buf, 0, n);
        return (int)n;
    }
    if (strcmp(name, "random") == 0) {
        size_t n = maxLen < 32 ? maxLen : 32;
        esp_fill_random(buf, n);
        return (int)n;
    }
    if (strcmp(name, "pinout") == 0) {
        return (int)hw::formatPinout((char*)buf, maxLen, -1);
    }
    if (strcmp(name, "led") == 0) {
        return snprintf((char*)buf, maxLen, "%d\n", digitalRead(ESPIX_LED_PIN));
    }
    if (strcmp(name, "boot") == 0) {
        pinMode(0, INPUT_PULLUP);
        return snprintf((char*)buf, maxLen, "%d\n", digitalRead(0));
    }
    if (strcmp(name, "vp") == 0) {
        return snprintf((char*)buf, maxLen, "%d mV\n", hw::adcReadMv(36));
    }
    if (strcmp(name, "vn") == 0) {
        return snprintf((char*)buf, maxLen, "%d mV\n", hw::adcReadMv(39));
    }
    if (strcmp(name, "sda") == 0) return snprintf((char*)buf, maxLen, "%d\n", digitalRead(21));
    if (strcmp(name, "scl") == 0) return snprintf((char*)buf, maxLen, "%d\n", digitalRead(22));
    if (strcmp(name, "rx2") == 0) return snprintf((char*)buf, maxLen, "%d\n", digitalRead(16));
    if (strcmp(name, "tx2") == 0) return snprintf((char*)buf, maxLen, "%d\n", digitalRead(17));
    if (strcmp(name, "dac1") == 0 || strcmp(name, "dac25") == 0) {
        int v = hw::dacGet(25);
        return snprintf((char*)buf, maxLen, "%d (%.2fV)\n", v < 0 ? 0 : v, v < 0 ? 0.0f : (v * 3.3f / 255.0f));
    }
    if (strcmp(name, "dac2") == 0 || strcmp(name, "dac26") == 0) {
        int v = hw::dacGet(26);
        return snprintf((char*)buf, maxLen, "%d (%.2fV)\n", v < 0 ? 0 : v, v < 0 ? 0.0f : (v * 3.3f / 255.0f));
    }
    if (strncmp(name, "touch", 5) == 0 && isdigit((unsigned char)name[5])) {
        int pin = hw::touchChannelToGpio(atoi(name + 5));
        if (pin < 0) return -1;
        return snprintf((char*)buf, maxLen, "%d (GPIO%d)\n", hw::touchReadPin(pin), pin);
    }
    if (strncmp(name, "gpio", 4) == 0 && isdigit((unsigned char)name[4])) {
        int pin = atoi(name + 4);
        if (!hw::findPin(pin)) return -1;
        return snprintf((char*)buf, maxLen, "%d\n", digitalRead(pin));
    }
    if (strncmp(name, "adc", 3) == 0 && isdigit((unsigned char)name[3])) {
        int pin = atoi(name + 3);
        const hw::EspPinInfo* p = hw::findPin(pin);
        if (!p) return -1;
        return snprintf((char*)buf, maxLen, "%d mV\n", hw::adcReadMv(pin));
    }
    if (strncmp(name, "pwm", 3) == 0 && isdigit((unsigned char)name[3])) {
        int pin = atoi(name + 3);
        if (!hw::isSafeOutputPin(pin)) return -1;
        int duty = hw::pwmGetDuty(pin);
        return snprintf((char*)buf, maxLen, "%d\n", duty < 0 ? 0 : duty);
    }
    return -1;
}

bool VFS::writeDev(const char* absPath, const uint8_t* data, size_t len) {
    const char* name = absPath + 5;
    if (strcmp(name, "null") == 0 || strcmp(name, "zero") == 0) return true;
    if (len == 0) return false;
    auto parseDacVal = [&](const uint8_t* d, size_t l) -> int {
        char tmp[16];
        size_t n = l < 15 ? l : 15;
        memcpy(tmp, d, n); tmp[n] = '\0';
        if (strchr(tmp, 'v') || strchr(tmp, 'V') || strchr(tmp, '.')) {
            float v = strtof(tmp, nullptr);
            if (v < 0.0f) v = 0.0f;
            if (v > 3.3f) v = 3.3f;
            return (int)((v / 3.3f) * 255.0f + 0.5f);
        }
        int val = atoi(tmp);
        if (val < 0) val = 0;
        if (val > 255) val = 255;
        return val;
    };
    if (strcmp(name, "dac1") == 0 || strcmp(name, "dac25") == 0) {
        return hw::dacSet(25, (uint8_t)parseDacVal(data, len));
    }
    if (strcmp(name, "dac2") == 0 || strcmp(name, "dac26") == 0) {
        return hw::dacSet(26, (uint8_t)parseDacVal(data, len));
    }
    if (strcmp(name, "led") == 0) {
        int v = (data[0] == '1' || data[0] == 'h' || data[0] == 'H') ? HIGH : LOW;
        hw::pwmStop(ESPIX_LED_PIN);
        pinMode(ESPIX_LED_PIN, OUTPUT);
        digitalWrite(ESPIX_LED_PIN, v);
        return true;
    }
    int aliasPin = -1;
    if (strcmp(name, "sda") == 0) aliasPin = 21;
    else if (strcmp(name, "scl") == 0) aliasPin = 22;
    else if (strcmp(name, "rx2") == 0) aliasPin = 16;
    else if (strcmp(name, "tx2") == 0) aliasPin = 17;
    if (aliasPin >= 0) {
        int v = (data[0] == '1' || data[0] == 'h' || data[0] == 'H') ? HIGH : LOW;
        hw::pwmStop(aliasPin);
        pinMode(aliasPin, OUTPUT);
        digitalWrite(aliasPin, v);
        return true;
    }
    if (strncmp(name, "gpio", 4) == 0 && isdigit((unsigned char)name[4])) {
        int pin = atoi(name + 4);
        if (!hw::isSafeOutputPin(pin)) return false;
        int v = (data[0] == '1' || data[0] == 'h' || data[0] == 'H') ? HIGH : LOW;
        hw::pwmStop(pin);
        if (pin == 25 || pin == 26) hw::dacStop(pin);
        pinMode(pin, OUTPUT);
        digitalWrite(pin, v);
        return true;
    }
    if (strncmp(name, "pwm", 3) == 0 && isdigit((unsigned char)name[3])) {
        int pin = atoi(name + 3);
        if (!hw::isSafeOutputPin(pin)) return false;
        char tmp[16];
        size_t n = len < 15 ? len : 15;
        memcpy(tmp, data, n); tmp[n] = '\0';
        int duty = atoi(tmp);
        if (duty <= 0) { hw::pwmStop(pin); return true; }
        if (duty > 255) duty = 255;
        return hw::pwmSet(pin, (uint8_t)duty, 5000);
    }
    return false;
}

int VFS::readFile(const char* absPath, uint8_t* buf, size_t maxLen) {
    if (!absPath || !buf) return -1;
    if (isProcPath(absPath)) return readProc(absPath, buf, maxLen);
    if (isDevPath(absPath))  return readDev(absPath, buf, maxLen);

    File f = LittleFS.open(absPath, "r");
    if (!f || f.isDirectory()) {
        if (f) f.close();
        return -1;
    }
    int n = f.read(buf, maxLen);
    f.close();
    return n;
}

String VFS::readFileString(const char* absPath, bool* ok) {
    if (ok) *ok = false;
    if (isProcPath(absPath) || isDevPath(absPath)) {
        char* buf = (char*)malloc(4096);
        if (!buf) return "";
        int n = readFile(absPath, (uint8_t*)buf, 4095);
        if (n < 0) { free(buf); return ""; }
        buf[n] = '\0';
        String res(buf);
        free(buf);
        if (ok) *ok = true;
        return res;
    }
    File f = LittleFS.open(absPath, "r");
    if (!f || f.isDirectory()) {
        if (f) f.close();
        return "";
    }
    size_t sz = f.size();
    if (sz > 32768) sz = 32768;
    String res;
    res.reserve(sz + 1);
    char chunk[256];
    size_t total = 0;
    while (total < sz && f.available()) {
        int r = f.read((uint8_t*)chunk, min(sizeof(chunk) - 1, sz - total));
        if (r <= 0) break;
        chunk[r] = '\0';
        res += chunk;
        total += r;
    }
    f.close();
    if (ok) *ok = true;
    return res;
}

bool VFS::writeFile(const char* absPath, const uint8_t* data, size_t len, bool append) {
    if (!absPath) return false;
    if (isProcPath(absPath)) return false;
    if (isDevPath(absPath)) return writeDev(absPath, data, len);

    File f = LittleFS.open(absPath, append ? "a" : "w");
    if (!f) return false;
    size_t written = (len > 0) ? f.write(data, len) : 0;
    f.close();
    return written == len;
}

bool VFS::mkdir(const char* absPath) {
    if (!absPath || isProcPath(absPath) || isDevPath(absPath)) return false;
    return LittleFS.mkdir(absPath);
}

bool VFS::removeRecursive(const char* absPath) {
    File f = LittleFS.open(absPath, "r");
    if (!f) return false;
    if (!f.isDirectory()) {
        f.close();
        return LittleFS.remove(absPath);
    }
    File child = f.openNextFile();
    while (child) {
        String cp = child.path();
        bool isD = child.isDirectory();
        child.close();
        if (isD) removeRecursive(cp.c_str());
        else LittleFS.remove(cp.c_str());
        child = f.openNextFile();
    }
    f.close();
    return LittleFS.rmdir(absPath);
}

bool VFS::remove(const char* absPath, bool recursive) {
    if (!absPath || strcmp(absPath, "/") == 0 || isProcPath(absPath) || isDevPath(absPath)) return false;
    if (isDir(absPath)) {
        return recursive ? removeRecursive(absPath) : LittleFS.rmdir(absPath);
    }
    return LittleFS.remove(absPath);
}

bool VFS::rename(const char* oldAbs, const char* newAbs) {
    if (!oldAbs || !newAbs || isProcPath(oldAbs) || isDevPath(oldAbs) || isProcPath(newAbs) || isDevPath(newAbs)) {
        return false;
    }
    return LittleFS.rename(oldAbs, newAbs);
}

bool VFS::copy(const char* srcAbs, const char* dstAbs) {
    if (isProcPath(srcAbs) || isDevPath(srcAbs)) {
        bool ok = false;
        String s = readFileString(srcAbs, &ok);
        if (!ok) return false;
        return writeFile(dstAbs, (const uint8_t*)s.c_str(), s.length(), false);
    }
    File src = LittleFS.open(srcAbs, "r");
    if (!src || src.isDirectory()) { if (src) src.close(); return false; }
    File dst = LittleFS.open(dstAbs, "w");
    if (!dst) { src.close(); return false; }
    uint8_t buf[512];
    while (src.available()) {
        int r = src.read(buf, sizeof(buf));
        if (r <= 0) break;
        dst.write(buf, r);
    }
    src.close();
    dst.close();
    return true;
}

bool VFS::listDir(const char* absPath, std::function<void(const VfsEntry&)> cb) {
    if (!absPath) return false;

    if (strcmp(absPath, "/proc") == 0) {
        const char* entries[] = {"cpuinfo", "dmesg", "meminfo", "net", "tasks", "uptime", "version"};
        for (const char* e : entries) {
            VfsEntry ve{};
            strncpy(ve.name, e, sizeof(ve.name) - 1);
            ve.type = VfsEntryType::VIRTUAL_FILE;
            ve.size = 0;
            cb(ve);
        }
        return true;
    }

    if (strcmp(absPath, "/dev") == 0) {
        auto emitDev = [&](const char* nm) {
            VfsEntry ve{};
            strncpy(ve.name, nm, sizeof(ve.name) - 1);
            ve.type = VfsEntryType::DEVICE;
            ve.size = 0;
            cb(ve);
        };
        const char* fixed[] = {
            "boot", "dac1", "dac2", "led", "null", "pinout",
            "random", "rx2", "scl", "sda", "tx2", "vn", "vp", "zero"
        };
        for (const char* e : fixed) emitDev(e);

        size_t pcnt = 0;
        const hw::EspPinInfo* pins = hw::pinTable(pcnt);
        char nm[16];
        for (size_t i = 0; i < pcnt; i++) {
            snprintf(nm, sizeof(nm), "gpio%u", pins[i].gpio);
            emitDev(nm);
        }
        for (size_t i = 0; i < pcnt; i++) {
            if (pins[i].caps & hw::PIN_CAP_ADC1) {
                snprintf(nm, sizeof(nm), "adc%u", pins[i].gpio);
                emitDev(nm);
            }
        }
        emitDev("dac25");
        emitDev("dac26");
        for (size_t i = 0; i < pcnt; i++) {
            if (pins[i].caps & hw::PIN_CAP_PWM) {
                snprintf(nm, sizeof(nm), "pwm%u", pins[i].gpio);
                emitDev(nm);
            }
        }
        for (int t = 0; t <= 9; t++) {
            snprintf(nm, sizeof(nm), "touch%d", t);
            emitDev(nm);
        }
        return true;
    }

    if (strcmp(absPath, "/") == 0) {
        VfsEntry procE{"proc", VfsEntryType::DIR, 0};
        VfsEntry devE{"dev", VfsEntryType::DIR, 0};
        cb(devE);
        cb(procE);
    }

    File dir = LittleFS.open(absPath, "r");
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        return false;
    }
    File entry = dir.openNextFile();
    while (entry) {
        VfsEntry ve{};
        const char* full = entry.name();
        const char* slash = strrchr(full, '/');
        const char* base = slash ? (slash + 1) : full;
        if (strcmp(absPath, "/") == 0 && (strcmp(base, "proc") == 0 || strcmp(base, "dev") == 0)) {
            entry.close();
            entry = dir.openNextFile();
            continue;
        }
        strncpy(ve.name, base, sizeof(ve.name) - 1);
        ve.type = entry.isDirectory() ? VfsEntryType::DIR : VfsEntryType::FILE;
        ve.size = entry.isDirectory() ? 0 : entry.size();
        cb(ve);
        entry.close();
        entry = dir.openNextFile();
    }
    dir.close();
    return true;
}

size_t VFS::totalBytes() const {
    return LittleFS.totalBytes();
}

size_t VFS::usedBytes() const {
    return LittleFS.usedBytes();
}
