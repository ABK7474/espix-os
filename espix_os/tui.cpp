#include "tui.h"
#include "kernel.h"
#include "vfs.h"
#include "hw.h"
#include "jobs.h"
#include "editor.h"
#include "ecc.h"

#include <WiFi.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <memory>

namespace {

static constexpr int MAX_TUI_FILES = 24;
static constexpr int TUI_LIST_ROWS = 13;

struct HwPinItem {
    uint8_t pin;
    const char* label;
};

static const HwPinItem kHwPins[] = {
    {2,  "GPIO2 (LED)"},
    {4,  "GPIO4"},
    {5,  "GPIO5"},
    {12, "GPIO12"},
    {13, "GPIO13"},
    {14, "GPIO14"},
};
static constexpr int NUM_HW_PINS = sizeof(kHwPins) / sizeof(kHwPins[0]);

struct TuiState {
    char dir[SHELL_MAX_PATH];
    VfsEntry entries[MAX_TUI_FILES];
    int entryCount = 0;
    int fileSel = 0;
    int fileTop = 0;
    int hwSel = 0;
    int focus = 0; // 0 = Files, 1 = Hardware
    char msg[72] = {0};
};

static void loadDir(TuiState& st) {
    st.entryCount = 0;
    if (strcmp(st.dir, "/") != 0) {
        VfsEntry up{};
        strcpy(up.name, "..");
        up.type = VfsEntryType::DIR;
        st.entries[st.entryCount++] = up;
    }
    vfs.listDir(st.dir, [&](const VfsEntry& ve) {
        if (st.entryCount < MAX_TUI_FILES) {
            st.entries[st.entryCount++] = ve;
        }
    });
    if (st.fileSel >= st.entryCount) st.fileSel = st.entryCount > 0 ? st.entryCount - 1 : 0;
    if (st.fileTop > st.fileSel) st.fileTop = st.fileSel;
}

static void drawBar(char* out, size_t outLen, size_t used, size_t total, int width) {
    int fill = (total > 0) ? (int)((used * (size_t)width) / total) : 0;
    if (fill > width) fill = width;
    size_t p = 0;
    if (p < outLen - 1) out[p++] = '[';
    for (int i = 0; i < width && p < outLen - 2; i++) {
        out[p++] = (i < fill) ? '#' : '-';
    }
    if (p < outLen - 1) out[p++] = ']';
    out[p] = '\0';
}

static void drawDashboard(SessionIO* io, const TuiState& st) {
    io->writeStr("\x1b[?25l\x1b[H");

    // Row 1: Top Header
    char up[24];
    kernel.formatUptime(up, sizeof(up));
    wifi_mode_t wm = WiFi.getMode();
    String ip = (wm == WIFI_AP) ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
    io->printf("\x1b[1;37;44m %s %s TUI  |  up %s  |  %s  |  SSH:%d  BG:%d \x1b[0m\x1b[K\r\n",
               ESPIX_NAME, ESPIX_VERSION, up, ip.c_str(),
               kernel.activeSshSessions(), jobManager.activeCount());

    // Row 2: Live RAM & LittleFS Bars
    size_t hTot = ESP.getHeapSize(), hFree = ESP.getFreeHeap(), hUsed = hTot - hFree;
    size_t fTot = vfs.totalBytes(), fUsed = vfs.usedBytes();
    char ramBar[16], fsBar[16];
    drawBar(ramBar, sizeof(ramBar), hUsed, hTot, 10);
    drawBar(fsBar, sizeof(fsBar), fUsed, fTot, 10);
    io->printf("\x1b[36m RAM:\x1b[0m %s %3lu/%3luKB free   \x1b[36mFS:\x1b[0m %s %4lu/%4luKB\x1b[K\r\n",
               ramBar, (unsigned long)(hFree / 1024), (unsigned long)(hTot / 1024),
               fsBar, (unsigned long)(fUsed / 1024), (unsigned long)(fTot / 1024));

    // Row 3: Pane headers
    const char* fHdr = (st.focus == 0) ? "\x1b[1;30;46m" : "\x1b[1;37;40m";
    const char* hHdr = (st.focus == 1) ? "\x1b[1;30;46m" : "\x1b[1;37;40m";
    io->printf("%s FILES: %-28.28s \x1b[0m  %s HARDWARE & JOBS                    \x1b[0m\x1b[K\r\n",
               fHdr, st.dir, hHdr);

    BgJobInfo jobs[MAX_BG_JOBS];
    int nJobs = jobManager.list(jobs);

    // Rows 4..16: Split pane body (13 rows)
    for (int r = 0; r < TUI_LIST_ROWS; r++) {
        // Left pane: File list
        int fi = st.fileTop + r;
        if (fi < st.entryCount) {
            const VfsEntry& ve = st.entries[fi];
            bool sel = (st.focus == 0 && fi == st.fileSel);
            const char* tag = (ve.type == VfsEntryType::DIR) ? "DIR"
                            : (ve.type == VfsEntryType::DEVICE) ? "DEV"
                            : (ve.type == VfsEntryType::VIRTUAL_FILE) ? "PRC" : "   ";
            if (sel) io->writeStr("\x1b[7m");
            if (ve.type == VfsEntryType::DIR) io->writeStr("\x1b[1;34m");
            else if (ve.type == VfsEntryType::DEVICE) io->writeStr("\x1b[33m");
            io->printf(" %-21.21s %3s %6uB ", ve.name, tag, (unsigned)ve.size);
            io->writeStr("\x1b[0m");
        } else {
            io->writeStr("                                     ");
        }

        io->writeStr(" \x1b[90m|\x1b[0m ");

        // Right pane: Hardware pins (rows 0..5), ADC (rows 6..7), Jobs header (row 8), Jobs (rows 9..12)
        if (r < NUM_HW_PINS) {
            int pin = kHwPins[r].pin;
            int val = digitalRead(pin);
            int pwm = hw::pwmGetDuty(pin);
            bool sel = (st.focus == 1 && r == st.hwSel);
            if (sel) io->writeStr("\x1b[7m");
            if (pwm >= 0) {
                io->printf(" %-12s PWM:%3d/255 ", kHwPins[r].label, pwm);
            } else {
                io->printf(" %-12s %s%-4s\x1b[0m%s         ",
                           kHwPins[r].label,
                           val ? "\x1b[1;32m" : "\x1b[90m",
                           val ? "HIGH" : "LOW",
                           sel ? "\x1b[7m" : "");
            }
            io->writeStr("\x1b[0m");
        } else if (r == 6) {
            io->printf(" \x1b[33mADC34:\x1b[0m %4d mV   \x1b[33mADC35:\x1b[0m %4d mV",
                       hw::adcReadMv(34), hw::adcReadMv(35));
        } else if (r == 7) {
            io->writeStr(" \x1b[90m----------------------------------\x1b[0m");
        } else if (r == 8) {
            io->printf(" \x1b[1;36mBACKGROUND JOBS (%d/%d)\x1b[0m  (k:kill)", nJobs, MAX_BG_JOBS);
        } else {
            int ji = r - 9;
            if (ji < nJobs) {
                uint32_t sec = ((uint32_t)kernel.uptimeMs() - jobs[ji].startMs) / 1000;
                io->printf(" [%d] %-18.18s %lus", jobs[ji].id, jobs[ji].cmd, (unsigned long)sec);
            } else if (ji == 0 && nJobs == 0) {
                io->writeStr(" \x1b[90m(none - run 'cmd &' in shell)\x1b[0m");
            }
        }
        io->writeStr("\x1b[K\r\n");
    }

    // Row 17: Divider & status message
    io->writeStr("\x1b[90m------------------------------------------------------------------------------\x1b[0m\x1b[K\r\n");
    if (st.msg[0]) {
        io->printf("\x1b[1;33m %s\x1b[0m\x1b[K\r\n", st.msg);
    } else {
        io->writeStr(" Ready.\x1b[K\r\n");
    }

    // Row 19: Keybar
    io->writeStr("\x1b[1;30;47m Tab:Pane  Up/Dn:Move  Enter:Open/Toggle  c:Compile  r:Run  +/-:PWM  q:Quit \x1b[0m\x1b[K");
}

} // namespace

int runTuiDashboard(Shell& sh) {
    SessionIO* io = sh.rawIo();
    if (!io->isInteractive()) {
        sh.io()->writeLine("dash: requires interactive terminal");
        return 1;
    }

    TuiState* st = new TuiState();
    if (!st) { sh.io()->writeLine("dash: out of memory"); return 1; }
    strncpy(st->dir, sh.cwd(), sizeof(st->dir) - 1);
    st->dir[sizeof(st->dir) - 1] = '\0';
    loadDir(*st);

    io->writeStr("\x1b[2J");
    bool running = true;
    uint32_t lastRefresh = 0;

    while (running && io->isConnected()) {
        uint32_t now = millis();
        if (now - lastRefresh >= 600) {
            drawDashboard(io, *st);
            lastRefresh = now;
        }

        int c = io->readByte(150);
        if (c == -1) continue;
        if (c == -2 || c == 0x03 || c == 'q' || c == 'Q') {
            running = false;
            break;
        }

        st->msg[0] = '\0';
        lastRefresh = 0; // force immediate redraw on keypress

        if (c == '\t') {
            st->focus = 1 - st->focus;
            continue;
        }

        // Arrow keys
        if (c == 0x1B) {
            int c1 = io->readByte(25);
            if (c1 == '[') {
                int c2 = io->readByte(25);
                if (c2 == 'A') c = 'k';
                else if (c2 == 'B') c = 'j';
            } else continue;
        }

        if (st->focus == 0) {
            // File Manager Pane
            if (c == 'k' && st->fileSel > 0) {
                st->fileSel--;
                if (st->fileSel < st->fileTop) st->fileTop = st->fileSel;
            } else if (c == 'j' && st->fileSel < st->entryCount - 1) {
                st->fileSel++;
                if (st->fileSel >= st->fileTop + TUI_LIST_ROWS) st->fileTop = st->fileSel - TUI_LIST_ROWS + 1;
            } else if (c == 0x7F || c == 0x08) {
                char parent[SHELL_MAX_PATH];
                VFS::normalizePath(st->dir, "..", parent, sizeof(parent));
                strncpy(st->dir, parent, sizeof(st->dir) - 1);
                st->fileSel = 0; st->fileTop = 0;
                loadDir(*st);
            } else if ((c == '\r' || c == '\n') && st->fileSel < st->entryCount) {
                const VfsEntry& ve = st->entries[st->fileSel];
                char target[SHELL_MAX_PATH];
                VFS::normalizePath(st->dir, ve.name, target, sizeof(target));
                if (ve.type == VfsEntryType::DIR) {
                    strncpy(st->dir, target, sizeof(st->dir) - 1);
                    st->fileSel = 0; st->fileTop = 0;
                    loadDir(*st);
                } else if (eccIsBinary(target)) {
                    io->writeStr("\x1b[2J\x1b[H\x1b[?25h");
                    eccRunFile(sh, target);
                    io->writeStr("\r\n\x1b[90m[Press any key to return to dash]\x1b[0m");
                    while (io->isConnected() && io->readByte(100) == -1) {}
                    io->writeStr("\x1b[2J");
                } else if (ve.type == VfsEntryType::FILE) {
                    runViEditor(sh, target);
                    io->writeStr("\x1b[2J");
                    loadDir(*st);
                } else {
                    bool ok = false;
                    String content = vfs.readFileString(target, &ok);
                    io->writeStr("\x1b[2J\x1b[H\x1b[?25h");
                    io->printf("\x1b[1;36m=== %s ===\x1b[0m\r\n%s\r\n\x1b[90m[Press any key]\x1b[0m",
                               target, ok ? content.c_str() : "(read error)");
                    while (io->isConnected() && io->readByte(100) == -1) {}
                    io->writeStr("\x1b[2J");
                }
            } else if (c == 'c' && st->fileSel < st->entryCount) {
                const VfsEntry& ve = st->entries[st->fileSel];
                if (ve.type == VfsEntryType::FILE) {
                    char src[SHELL_MAX_PATH], dst[SHELL_MAX_PATH], stem[40];
                    VFS::normalizePath(st->dir, ve.name, src, sizeof(src));
                    strncpy(stem, ve.name, sizeof(stem) - 1); stem[sizeof(stem) - 1] = '\0';
                    char* dot = strrchr(stem, '.'); if (dot) *dot = '\0';
                    snprintf(dst, sizeof(dst), "/bin/%s", stem);
                    BufferIO cap;
                    std::unique_ptr<Shell> tmp(new Shell(&cap, "dash", sh.user()));
                    int rc = tmp ? eccCompileFile(*tmp, src, dst) : 1;
                    if (rc == 0) snprintf(st->msg, sizeof(st->msg), "Compiled -> %s", dst);
                    else snprintf(st->msg, sizeof(st->msg), "Compile error: %.52s", cap.buffer.c_str());
                }
            } else if (c == 'r' && st->fileSel < st->entryCount) {
                const VfsEntry& ve = st->entries[st->fileSel];
                if (ve.type == VfsEntryType::FILE) {
                    char target[SHELL_MAX_PATH];
                    VFS::normalizePath(st->dir, ve.name, target, sizeof(target));
                    io->writeStr("\x1b[2J\x1b[H\x1b[?25h");
                    if (eccIsBinary(target)) eccRunFile(sh, target);
                    else if (strstr(ve.name, ".c")) {
                        if (eccCompileFile(sh, target, "/tmp/_dash.epx") == 0) {
                            eccRunFile(sh, "/tmp/_dash.epx");
                            vfs.remove("/tmp/_dash.epx", false);
                        }
                    } else {
                        sh.execScript(target);
                    }
                    io->writeStr("\r\n\x1b[90m[Press any key to return to dash]\x1b[0m");
                    while (io->isConnected() && io->readByte(100) == -1) {}
                    io->writeStr("\x1b[2J");
                }
            }
        } else {
            // Hardware & Jobs Pane
            if (c == 'k' && st->hwSel > 0) st->hwSel--;
            else if (c == 'j' && st->hwSel < NUM_HW_PINS - 1) st->hwSel++;
            else if (c == ' ' || c == '\r' || c == '\n') {
                int pin = kHwPins[st->hwSel].pin;
                if (hw::pwmGetDuty(pin) >= 0) hw::pwmStop(pin);
                pinMode(pin, OUTPUT);
                int nv = digitalRead(pin) ? LOW : HIGH;
                digitalWrite(pin, nv);
                snprintf(st->msg, sizeof(st->msg), "%s -> %s", kHwPins[st->hwSel].label, nv ? "HIGH" : "LOW");
            } else if (c == '+' || c == '=') {
                int pin = kHwPins[st->hwSel].pin;
                int cur = hw::pwmGetDuty(pin);
                int nv = (cur < 0) ? 32 : (cur + 32 > 255 ? 255 : cur + 32);
                hw::pwmSet(pin, (uint8_t)nv, 5000);
                snprintf(st->msg, sizeof(st->msg), "%s PWM -> %d/255", kHwPins[st->hwSel].label, nv);
            } else if (c == '-') {
                int pin = kHwPins[st->hwSel].pin;
                int cur = hw::pwmGetDuty(pin);
                int nv = (cur <= 32) ? 0 : (cur - 32);
                if (nv == 0) { hw::pwmStop(pin); snprintf(st->msg, sizeof(st->msg), "%s PWM stopped", kHwPins[st->hwSel].label); }
                else { hw::pwmSet(pin, (uint8_t)nv, 5000); snprintf(st->msg, sizeof(st->msg), "%s PWM -> %d/255", kHwPins[st->hwSel].label, nv); }
            } else if (c == 'x' || c == 'K') {
                BgJobInfo jobs[MAX_BG_JOBS];
                if (jobManager.list(jobs) > 0) {
                    jobManager.kill(jobs[0].id);
                    snprintf(st->msg, sizeof(st->msg), "Sent kill to job [%d]", jobs[0].id);
                }
            }
        }
    }

    delete st;
    io->writeStr("\x1b[2J\x1b[H\x1b[?25h");
    return 0;
}
