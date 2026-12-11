#include "kernel.h"
#include "vfs.h"

#include <WiFi.h>
#include <LittleFS.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <esp_system.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <esp_random.h>
#include <esp_chip_info.h>
#include <mbedtls/sha256.h>
#include <mbedtls/md.h>

Kernel kernel;

void Kernel::init() {
    lock_ = xSemaphoreCreateMutex();
    memset(dmesg_, 0, sizeof(dmesg_));

    esp_chip_info_t ci;
    esp_chip_info(&ci);
    log("kernel", "%s %s (%s) booting on %d core(s) @ %lu MHz",
        ESPIX_NAME, ESPIX_VERSION, ESPIX_ARCH, ci.cores, (unsigned long)getCpuFrequencyMhz());
    log("kernel", "Free heap: %lu B, Flash: %lu KB",
        (unsigned long)ESP.getFreeHeap(), (unsigned long)(ESP.getFlashChipSize() / 1024));

    if (!vfs.init()) {
        log("vfs", "LittleFS mount failed!");
    } else {
        log("vfs", "LittleFS mounted (%lu/%lu KB used)",
            (unsigned long)(LittleFS.usedBytes() / 1024),
            (unsigned long)(LittleFS.totalBytes() / 1024));
        initFilesystemLayout();
    }

    // Load hostname
    char buf[64];
    int n = vfs.readFile("/etc/hostname", (uint8_t*)buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
            buf[--n] = '\0';
        }
        if (n > 0) {
            strncpy(hostname_, buf, sizeof(hostname_) - 1);
            hostname_[sizeof(hostname_) - 1] = '\0';
        }
    }

    initHostKey();
    initDefaultShadow();

    pinMode(ESPIX_LED_PIN, OUTPUT);
    digitalWrite(ESPIX_LED_PIN, LOW);
    log("dev", "Registered /dev/led (GPIO%d), /dev/gpio*, /dev/adc*", ESPIX_LED_PIN);
}

void Kernel::initFilesystemLayout() {
    const char* dirs[] = {"/bin", "/etc", "/home", "/lib", "/lib/ai", "/root", "/tmp", "/var", "/var/log"};
    for (const char* d : dirs) {
        if (!LittleFS.exists(d)) {
            LittleFS.mkdir(d);
        }
    }

    if (!LittleFS.exists("/etc/hostname")) {
        vfs.writeFile("/etc/hostname", (const uint8_t*)(ESPIX_DEFAULT_HOST "\n"), strlen(ESPIX_DEFAULT_HOST) + 1, false);
    }

    bool writeDefaultMotd = !LittleFS.exists("/etc/motd");
    if (!writeDefaultMotd) {
        String curMotd = vfs.readFileString("/etc/motd");
        // Auto-refresh stock ASCII banner when OS version or tagline changes
        if (curMotd.indexOf("|_|   v") >= 0 &&
            (curMotd.indexOf("v" ESPIX_VERSION) < 0 || curMotd.indexOf("'dash'") >= 0)) {
            writeDefaultMotd = true;
        }
    }
    if (writeDefaultMotd) {
        const char* motd =
            "\r\n"
            "\x1b[1;36m  _____            _       ___  ____  \r\n"
            " | ____|___ _ __  (_)_  __/ _ \\/ ___| \r\n"
            " |  _| / __| '_ \\ | \\ \\/ / | | \\___ \\ \r\n"
            " | |___\\__ \\ |_) || |>  <| |_| |___) |\r\n"
            " |_____|___/ .__/ |_/_/\\_\\\\___/|____/ \r\n"
            "           |_|   v" ESPIX_VERSION " (ESP32)\x1b[0m\r\n"
            "Type 'help' for commands, 'ai' for Edge-AI, 'vnc' for GUI.\r\n\r\n";
        vfs.writeFile("/etc/motd", (const uint8_t*)motd, strlen(motd), false);
    }

    if (!LittleFS.exists("/etc/init.rc")) {
        const char* initrc =
            "# EspixOS startup script (/etc/init.rc)\n"
            "# Executed automatically at boot\n"
            "echo EspixOS init complete.\n";
        vfs.writeFile("/etc/init.rc", (const uint8_t*)initrc, strlen(initrc), false);
    }

    if (!LittleFS.exists("/root/welcome.sh")) {
        const char* demo =
            "# Sample EspixOS shell script\n"
            "echo \"=== System Summary ===\"\n"
            "uname -a\n"
            "uptime\n"
            "free -h\n";
        vfs.writeFile("/root/welcome.sh", (const uint8_t*)demo, strlen(demo), false);
    }

    if (!LittleFS.exists("/root/cube3d.c")) {
        const char* cubeDemo =
            "// 1980s Fixed-Point 3D Cube (120B 1-bit framebuffer)\n"
            "// Compile: ecc /root/cube3d.c   Run: cube3d\n"
            "int fb[32]; int vx[8]; int vy[8]; int vz[8];\n"
            "int px[8]; int py[8]; int ea[12]; int eb[12];\n"
            "int clear_fb(){ int i; for(i=0;i<30;i+=1) fb[i]=0; return 0; }\n"
            "int plot(int x,int y){\n"
            "  if(x<0||x>=48||y<0||y>=20) return 0;\n"
            "  int k=y*48+x; fb[k>>5]=fb[k>>5]|(1<<(k&31)); return 0;\n"
            "}\n"
            "int line(int x0,int y0,int x1,int y1){\n"
            "  int dx=abs(x1-x0); int dy=-abs(y1-y0);\n"
            "  int sx=-1; if(x0<x1) sx=1; int sy=-1; if(y0<y1) sy=1;\n"
            "  int err=dx+dy; int e2;\n"
            "  while(1){\n"
            "    plot(x0,y0); if(x0==x1&&y0==y1) break;\n"
            "    e2=err*2; if(e2>=dy){err+=dy;x0+=sx;} if(e2<=dx){err+=dx;y0+=sy;}\n"
            "  } return 0;\n"
            "}\n"
            "int main(){\n"
            "  vx[0]=-100;vy[0]=-100;vz[0]=-100; vx[1]=100;vy[1]=-100;vz[1]=-100;\n"
            "  vx[2]=100;vy[2]=100;vz[2]=-100;   vx[3]=-100;vy[3]=100;vz[3]=-100;\n"
            "  vx[4]=-100;vy[4]=-100;vz[4]=100;  vx[5]=100;vy[5]=-100;vz[5]=100;\n"
            "  vx[6]=100;vy[6]=100;vz[6]=100;    vx[7]=-100;vy[7]=100;vz[7]=100;\n"
            "  ea[0]=0;eb[0]=1;ea[1]=1;eb[1]=2;ea[2]=2;eb[2]=3;ea[3]=3;eb[3]=0;\n"
            "  ea[4]=4;eb[4]=5;ea[5]=5;eb[5]=6;ea[6]=6;eb[6]=7;ea[7]=7;eb[7]=4;\n"
            "  ea[8]=0;eb[8]=4;ea[9]=1;eb[9]=5;ea[10]=2;eb[10]=6;ea[11]=3;eb[11]=7;\n"
            "  cls(); int a=0; int b=0; int i; int r; int c;\n"
            "  while(1){\n"
            "    int k=getc(); if(k=='q'||k=='Q') break;\n"
            "    clear_fb(); int sa=sin256(a); int ca=cos256(a);\n"
            "    int sb=sin256(b); int cb=cos256(b);\n"
            "    for(i=0;i<8;i+=1){\n"
            "      int x1=(vx[i]*ca-vz[i]*sa)>>8; int z1=(vx[i]*sa+vz[i]*ca)>>8;\n"
            "      int y2=(vy[i]*cb-z1*sb)>>8; int z2=(vy[i]*sb+z1*cb)>>8;\n"
            "      px[i]=24+(x1*48)/(z2+340); py[i]=10+(y2*24)/(z2+340);\n"
            "    }\n"
            "    for(i=0;i<12;i+=1) line(px[ea[i]],py[ea[i]],px[eb[i]],py[eb[i]]);\n"
            "    xy(1,1); color(6); prints(\"EspixOS 3D Cube (120B FB) q=quit\"); color(2);\n"
            "    for(r=0;r<20;r+=1){ xy(1,r+2); for(c=0;c<48;c+=1){\n"
            "      int idx=r*48+c; if((fb[idx>>5]>>(idx&31))&1) putc('#'); else putc(' ');\n"
            "    }}\n"
            "    a=(a+6)%360; b=(b+4)%360; sleep(45);\n"
            "  }\n"
            "  color(0); cls(); return 0;\n"
            "}\n";
        vfs.writeFile("/root/cube3d.c", (const uint8_t*)cubeDemo, strlen(cubeDemo), false);
    }
}

void Kernel::initHostKey() {
    uint8_t secret[32];
    if (vfs.readFile("/etc/host_key", secret, sizeof(secret)) != sizeof(secret)) {
        esp_fill_random(secret, sizeof(secret));
        vfs.writeFile("/etc/host_key", secret, sizeof(secret), false);
        log("essh", "Generated new persistent host key (/etc/host_key)");
    }
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    uint8_t material[38];
    memcpy(material, secret, 32);
    memcpy(material + 32, mac, 6);
    sha256(material, sizeof(material), hostFingerprint_);

    char fpHex[65];
    toHex(hostFingerprint_, 32, fpHex);
    fpHex[16] = '\0';
    log("essh", "Host fingerprint: %s...", fpHex);
}

void Kernel::initDefaultShadow() {
    UserRecord rec;
    if (!findUser(ESPIX_DEFAULT_USER, rec)) {
        setUserPassword(ESPIX_DEFAULT_USER, ESPIX_DEFAULT_PASS);
        log("auth", "Initialized /etc/shadow (default root password set)");
    }
}

void Kernel::log(const char* subsys, const char* fmt, ...) {
    char msg[DMESG_LINE_LEN];
    char body[DMESG_LINE_LEN - 24];

    va_list args;
    va_start(args, fmt);
    vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);

    uint64_t ms = uptimeMs();
    unsigned long sec = (unsigned long)(ms / 1000);
    unsigned long rem = (unsigned long)(ms % 1000);
    snprintf(msg, sizeof(msg), "[%4lu.%03lu] %s: %s", sec, rem, subsys, body);

    if (lock_) xSemaphoreTake(lock_, portMAX_DELAY);
    strncpy(dmesg_[dmesgHead_], msg, DMESG_LINE_LEN - 1);
    dmesg_[dmesgHead_][DMESG_LINE_LEN - 1] = '\0';
    dmesgHead_ = (dmesgHead_ + 1) % DMESG_MAX_LINES;
    if (dmesgCount_ < DMESG_MAX_LINES) dmesgCount_++;
    if (lock_) xSemaphoreGive(lock_);
}

size_t Kernel::readDmesg(char* out, size_t maxLen) {
    if (!out || maxLen == 0) return 0;
    size_t pos = 0;
    if (lock_) xSemaphoreTake(lock_, portMAX_DELAY);
    size_t start = (dmesgHead_ + DMESG_MAX_LINES - dmesgCount_) % DMESG_MAX_LINES;
    for (size_t i = 0; i < dmesgCount_; i++) {
        const char* line = dmesg_[(start + i) % DMESG_MAX_LINES];
        size_t l = strlen(line);
        if (pos + l + 2 >= maxLen) break;
        memcpy(out + pos, line, l);
        pos += l;
        out[pos++] = '\n';
    }
    if (lock_) xSemaphoreGive(lock_);
    out[pos] = '\0';
    return pos;
}

bool Kernel::setHostname(const char* name) {
    if (!name || !name[0] || strlen(name) >= sizeof(hostname_)) return false;
    strncpy(hostname_, name, sizeof(hostname_) - 1);
    hostname_[sizeof(hostname_) - 1] = '\0';
    char buf[40];
    int len = snprintf(buf, sizeof(buf), "%s\n", hostname_);
    WiFi.setHostname(hostname_);
    return vfs.writeFile("/etc/hostname", (const uint8_t*)buf, len, false);
}

void Kernel::getHostFingerprintHex(char* outHex65) const {
    toHex(hostFingerprint_, 32, outHex65);
}

uint64_t Kernel::uptimeMs() const {
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

void Kernel::formatUptime(char* out, size_t len) const {
    uint64_t sec = uptimeMs() / 1000ULL;
    uint32_t days = sec / 86400; sec %= 86400;
    uint32_t hrs  = sec / 3600;  sec %= 3600;
    uint32_t mins = sec / 60;    sec %= 60;
    if (days > 0) {
        snprintf(out, len, "%lud %02lu:%02lu:%02lu", (unsigned long)days, (unsigned long)hrs, (unsigned long)mins, (unsigned long)sec);
    } else {
        snprintf(out, len, "%02lu:%02lu:%02lu", (unsigned long)hrs, (unsigned long)mins, (unsigned long)sec);
    }
}

bool Kernel::findUser(const char* username, UserRecord& rec) {
    memset(&rec, 0, sizeof(rec));
    if (!username || !username[0]) return false;

    char buf[1024];
    int n = vfs.readFile("/etc/shadow", (uint8_t*)buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';

    char* saveptr = nullptr;
    char* line = strtok_r(buf, "\r\n", &saveptr);
    while (line) {
        // Format: username:uid:gid:home:salt32hex:hash64hex
        char* p1 = strchr(line, ':'); if (!p1) { line = strtok_r(nullptr, "\r\n", &saveptr); continue; }
        *p1++ = '\0';
        if (strcmp(line, username) == 0) {
            char* p2 = strchr(p1, ':'); if (!p2) break; *p2++ = '\0';
            char* p3 = strchr(p2, ':'); if (!p3) break; *p3++ = '\0';
            char* p4 = strchr(p3, ':'); if (!p4) break; *p4++ = '\0';
            char* p5 = strchr(p4, ':'); if (!p5) break; *p5++ = '\0';

            strncpy(rec.username, line, sizeof(rec.username) - 1);
            rec.uid = (uint16_t)atoi(p1);
            rec.gid = (uint16_t)atoi(p2);
            strncpy(rec.home, p3, sizeof(rec.home) - 1);
            if (fromHex(p4, rec.salt, 16) && fromHex(p5, rec.pw_hash, 32)) {
                rec.valid = true;
                return true;
            }
            break;
        }
        line = strtok_r(nullptr, "\r\n", &saveptr);
    }
    return false;
}

bool Kernel::verifyPassword(const char* username, const char* password) {
    UserRecord rec;
    if (!findUser(username, rec)) return false;
    uint8_t calc[32];
    sha256Salted(rec.salt, password, calc);
    return constTimeEq(calc, rec.pw_hash, 32);
}

bool Kernel::setUserPassword(const char* username, const char* newPassword) {
    if (!username || !newPassword) return false;
    uint8_t salt[16];
    uint8_t hash[32];
    esp_fill_random(salt, sizeof(salt));
    sha256Salted(salt, newPassword, hash);

    char saltHex[33], hashHex[65];
    toHex(salt, 16, saltHex);
    toHex(hash, 32, hashHex);

    // Preserve other users if any, replace matching user
    char existing[1024] = {0};
    int n = vfs.readFile("/etc/shadow", (uint8_t*)existing, sizeof(existing) - 1);
    String out;
    bool replaced = false;

    if (n > 0) {
        existing[n] = '\0';
        char* saveptr = nullptr;
        char* line = strtok_r(existing, "\r\n", &saveptr);
        while (line) {
            char copy[192];
            strncpy(copy, line, sizeof(copy) - 1);
            copy[sizeof(copy) - 1] = '\0';
            char* colon = strchr(copy, ':');
            if (colon) {
                *colon = '\0';
                if (strcmp(copy, username) == 0) {
                    uint16_t uid = (strcmp(username, "root") == 0) ? 0 : 1000;
                    String home = (uid == 0) ? "/root" : (String("/home/") + username);
                    out += String(username) + ":" + String(uid) + ":" + String(uid) + ":" + home + ":" + saltHex + ":" + hashHex + "\n";
                    replaced = true;
                } else {
                    out += String(line) + "\n";
                }
            }
            line = strtok_r(nullptr, "\r\n", &saveptr);
        }
    }

    if (!replaced) {
        uint16_t uid = (strcmp(username, "root") == 0) ? 0 : 1000;
        String home = (uid == 0) ? "/root" : (String("/home/") + username);
        if (uid != 0 && !vfs.exists(home.c_str())) vfs.mkdir(home.c_str());
        out += String(username) + ":" + String(uid) + ":" + String(uid) + ":" + home + ":" + saltHex + ":" + hashHex + "\n";
    }

    return vfs.writeFile("/etc/shadow", (const uint8_t*)out.c_str(), out.length(), false);
}

bool Kernel::deleteUser(const char* username) {
    if (!username || !username[0] || strcmp(username, "root") == 0) return false;
    char existing[1024] = {0};
    int n = vfs.readFile("/etc/shadow", (uint8_t*)existing, sizeof(existing) - 1);
    if (n <= 0) return false;
    existing[n] = '\0';

    String out;
    bool found = false;
    char* saveptr = nullptr;
    char* line = strtok_r(existing, "\r\n", &saveptr);
    while (line) {
        char copy[192];
        strncpy(copy, line, sizeof(copy) - 1);
        copy[sizeof(copy) - 1] = '\0';
        char* colon = strchr(copy, ':');
        if (colon) {
            *colon = '\0';
            if (strcmp(copy, username) == 0) {
                found = true;
            } else {
                out += String(line) + "\n";
            }
        }
        line = strtok_r(nullptr, "\r\n", &saveptr);
    }
    if (!found) return false;
    return vfs.writeFile("/etc/shadow", (const uint8_t*)out.c_str(), out.length(), false);
}

void Kernel::computeDeterministicDummySalt(const char* username, uint8_t outSalt[16]) {
    uint8_t digest[32];
    hmacSha256(hostFingerprint_, 32, (const uint8_t*)username, strlen(username), digest);
    memcpy(outSalt, digest, 16);
}

bool Kernel::loadWifiConfig(char* ssid, size_t ssidLen, char* pass, size_t passLen, bool& apMode) {
    char buf[256];
    int n = vfs.readFile("/etc/wifi.conf", (uint8_t*)buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';
    ssid[0] = '\0';
    pass[0] = '\0';
    apMode = false;

    char* saveptr = nullptr;
    char* line = strtok_r(buf, "\r\n", &saveptr);
    while (line) {
        if (strncmp(line, "mode=", 5) == 0) {
            apMode = (strcmp(line + 5, "ap") == 0);
        } else if (strncmp(line, "ssid=", 5) == 0) {
            strncpy(ssid, line + 5, ssidLen - 1);
            ssid[ssidLen - 1] = '\0';
        } else if (strncmp(line, "pass=", 5) == 0) {
            strncpy(pass, line + 5, passLen - 1);
            pass[passLen - 1] = '\0';
        }
        line = strtok_r(nullptr, "\r\n", &saveptr);
    }
    return ssid[0] != '\0';
}

bool Kernel::saveWifiConfig(const char* ssid, const char* pass, bool apMode) {
    char buf[256];
    int len = snprintf(buf, sizeof(buf), "mode=%s\nssid=%s\npass=%s\n",
                       apMode ? "ap" : "sta", ssid ? ssid : "", pass ? pass : "");
    return vfs.writeFile("/etc/wifi.conf", (const uint8_t*)buf, len, false);
}

bool Kernel::connectSavedWifi() {
    char ssid[64], pass[64];
    bool apMode = false;
    if (!loadWifiConfig(ssid, sizeof(ssid), pass, sizeof(pass), apMode)) {
        log("wifi", "No /etc/wifi.conf found; starting default AP 'EspixOS-AP'");
        return startSoftAP("EspixOS-AP", "espix1234");
    }
    if (apMode) {
        return startSoftAP(ssid, pass);
    }
    if (!connectWifi(ssid, pass, 10000)) {
        log("wifi", "Saved STA failed, falling back to AP 'EspixOS-AP'");
        return startSoftAP("EspixOS-AP", "espix1234");
    }
    return true;
}

bool Kernel::connectWifi(const char* ssid, const char* pass, uint32_t timeoutMs) {
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(hostname_);
    WiFi.begin(ssid, pass);
    log("wifi", "Connecting to STA '%s'...", ssid);

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeoutMs) {
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (WiFi.status() == WL_CONNECTED) {
        log("wifi", "Connected! IP: %s (RSSI %d dBm)",
            WiFi.localIP().toString().c_str(), WiFi.RSSI());
        return true;
    }
    log("wifi", "Connection to '%s' timed out", ssid);
    return false;
}

bool Kernel::startSoftAP(const char* ssid, const char* pass) {
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_AP);
    bool ok = WiFi.softAP(ssid, (pass && strlen(pass) >= 8) ? pass : nullptr);
    if (ok) {
        log("wifi", "SoftAP '%s' active, IP: %s", ssid, WiFi.softAPIP().toString().c_str());
    } else {
        log("wifi", "Failed to start SoftAP '%s'", ssid);
    }
    return ok;
}

void Kernel::incSshSessions() {
    if (lock_) xSemaphoreTake(lock_, portMAX_DELAY);
    sshSessions_++;
    if (lock_) xSemaphoreGive(lock_);
}

void Kernel::decSshSessions() {
    if (lock_) xSemaphoreTake(lock_, portMAX_DELAY);
    if (sshSessions_ > 0) sshSessions_--;
    if (lock_) xSemaphoreGive(lock_);
}

int Kernel::activeSshSessions() const {
    return sshSessions_;
}

void Kernel::sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, data, len);
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

void Kernel::sha256Salted(const uint8_t salt[16], const char* text, uint8_t out[32]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, salt, 16);
    mbedtls_sha256_update(&ctx, (const uint8_t*)text, strlen(text));
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

void Kernel::hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen, uint8_t out[32]) {
    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md_hmac(md, key, keyLen, data, dataLen, out);
}

bool Kernel::constTimeEq(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= (a[i] ^ b[i]);
    return diff == 0;
}

void Kernel::toHex(const uint8_t* in, size_t len, char* out) {
    static const char* lut = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = lut[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = lut[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

bool Kernel::fromHex(const char* hex, uint8_t* out, size_t outLen) {
    if (!hex || strlen(hex) < outLen * 2) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < outLen; i++) {
        int hi = nib(hex[i * 2]);
        int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}
