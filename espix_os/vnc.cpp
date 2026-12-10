#include "vnc.h"
#include "gfx.h"
#include "kernel.h"
#include "vfs.h"
#include "hw.h"
#include "jobs.h"
#include "shell.h"
#include "ecc.h"

#include <WiFi.h>
#include <lwip/sockets.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <memory>

VncServer vncServer;

namespace {

// ==================== Low-level Socket & RFB Helpers ====================

static bool vncSendAll(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int r = send(fd, data + sent, len - sent, 0);
        if (r <= 0) {
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            return false;
        }
        sent += (size_t)r;
    }
    return true;
}

static bool vncRecvAll(int fd, uint8_t* data, size_t len, uint32_t timeoutMs) {
    size_t got = 0;
    uint32_t start = millis();
    while (got < len) {
        struct timeval tv{0, 50000};
        fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
        int sel = select(fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel < 0) return false;
        if (sel == 0) {
            if (timeoutMs > 0 && (millis() - start) >= timeoutMs) return false;
            continue;
        }
        int r = recv(fd, data + got, len - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void putBe16(uint8_t* p, uint16_t v) { p[0] = (v >> 8) & 0xFF; p[1] = v & 0xFF; }
static void putBe32(uint8_t* p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;  p[3] = v & 0xFF;
}
static uint16_t getBe16(const uint8_t* p) { return ((uint16_t)p[0] << 8) | p[1]; }
static uint32_t getBe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

struct RfbPixelFormat {
    uint8_t  bpp = 16;
    uint8_t  depth = 16;
    uint8_t  bigEndian = 0;
    uint8_t  trueColor = 1;
    uint16_t rMax = 31;
    uint16_t gMax = 63;
    uint16_t bMax = 31;
    uint8_t  rShift = 11;
    uint8_t  gShift = 5;
    uint8_t  bShift = 0;
};

// Classic 10x12 hardware-sprite arrow cursor overlay (zero framebuffer trails!)
static const char* kSpriteCur[12] = {
    "X         ",
    "XX        ",
    "X.X       ",
    "X..X      ",
    "X...X     ",
    "X....X    ",
    "X.....X   ",
    "X......X  ",
    "X...XXXX  ",
    "X..X.X    ",
    "XX  X.X   ",
    "     XX   "
};

// ==================== EspixOS 0.4.0 Desktop State ====================

enum AppId : uint8_t {
    APP_NONE  = 0,
    APP_TERM  = 1,
    APP_GPIO  = 2,
    APP_FILES = 3,
    APP_SYS   = 4
};

static constexpr int TERM_ROWS = 15;
static constexpr int TERM_COLS = 54;
static constexpr int SCOPE_PTS = 80;
static constexpr int MAX_FM_ITEMS = 20;

static const uint8_t kGuiPins[6] = {2, 4, 5, 12, 13, 14};
static const char*   kGuiPinNames[6] = {"GPIO2 LED", "GPIO4", "GPIO5", "GPIO12", "GPIO13", "GPIO14"};

struct DesktopState {
    Gfx4 gfx;
    RfbPixelFormat pf;
    uint32_t palLut[16];
    uint8_t rowBuf[GFX_W * 4]; // max 400 * 4B = 1600B scanline encode buffer

    // Mouse & window drag state
    int mx = 200, my = 120;
    bool leftDown = false;
    bool dragging = false;
    int dragOffX = 0, dragOffY = 0;

    // Active window geometry
    AppId activeApp = APP_TERM;
    int wx = 58, wy = 10, ww = 336, wh = 198;

    // Terminal state
    char termLines[TERM_ROWS][TERM_COLS + 1];
    int  termCount = 0;
    char termInput[64];
    int  termInLen = 0;
    BufferIO termCap;
    std::unique_ptr<Shell> shell;

    // Scope state
    uint16_t scopeMv[SCOPE_PTS];
    int scopeHead = 0;

    // File manager state
    char fmDir[SHELL_MAX_PATH];
    VfsEntry fmItems[MAX_FM_ITEMS];
    int fmCount = 0;
    int fmSel = 0;
    char fmStatus[52];

    bool updateRequested = false;
    uint32_t lastTickMs = 0;

    void rebuildPalette() {
        for (int i = 0; i < 16; i++) {
            uint32_t r = (uint32_t)kGfxPalette[i][0] * pf.rMax / 255u;
            uint32_t g = (uint32_t)kGfxPalette[i][1] * pf.gMax / 255u;
            uint32_t b = (uint32_t)kGfxPalette[i][2] * pf.bMax / 255u;
            palLut[i] = (r << pf.rShift) | (g << pf.gShift) | (b << pf.bShift);
        }
    }

    void termPushLine(const char* s) {
        if (termCount < TERM_ROWS) {
            strncpy(termLines[termCount], s, TERM_COLS);
            termLines[termCount][TERM_COLS] = '\0';
            termCount++;
        } else {
            memmove(termLines[0], termLines[1], (TERM_ROWS - 1) * (TERM_COLS + 1));
            strncpy(termLines[TERM_ROWS - 1], s, TERM_COLS);
            termLines[TERM_ROWS - 1][TERM_COLS] = '\0';
        }
    }

    void termAppendClean(const String& raw) {
        // Strip ANSI escape sequences and wrap lines to TERM_COLS
        char line[TERM_COLS + 1];
        int lp = 0;
        const char* p = raw.c_str();
        while (*p) {
            if (*p == '\x1b' && p[1] == '[') {
                p += 2;
                while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) p++;
                if (*p) p++;
                continue;
            }
            if (*p == '\r') { p++; continue; }
            if (*p == '\n') {
                line[lp] = '\0';
                termPushLine(line);
                lp = 0;
                p++;
                continue;
            }
            if (*p >= 32 && *p < 127) {
                line[lp++] = *p;
                if (lp >= TERM_COLS) {
                    line[lp] = '\0';
                    termPushLine(line);
                    lp = 0;
                }
            }
            p++;
        }
        if (lp > 0) {
            line[lp] = '\0';
            termPushLine(line);
        }
    }

    void execTermCmd(const char* cmd) {
        char echoBuf[TERM_COLS + 1];
        snprintf(echoBuf, sizeof(echoBuf), "# %s", cmd);
        termPushLine(echoBuf);
        if (!shell) return;
        termCap.buffer = "";
        shell->execLine(cmd);
        if (termCap.buffer.length() > 0) termAppendClean(termCap.buffer);
    }

    void loadFmDir() {
        fmCount = 0;
        if (strcmp(fmDir, "/") != 0) {
            VfsEntry up{}; strcpy(up.name, ".."); up.type = VfsEntryType::DIR;
            fmItems[fmCount++] = up;
        }
        vfs.listDir(fmDir, [&](const VfsEntry& ve) {
            if (fmCount < MAX_FM_ITEMS) fmItems[fmCount++] = ve;
        });
        if (fmSel >= fmCount) fmSel = fmCount > 0 ? fmCount - 1 : 0;
    }

    bool init() {
        if (!gfx.init()) return false;
        memset(termLines, 0, sizeof(termLines));
        memset(termInput, 0, sizeof(termInput));
        memset(scopeMv, 0, sizeof(scopeMv));
        strcpy(fmDir, "/root");
        fmStatus[0] = '\0';
        rebuildPalette();

        shell.reset(new Shell(&termCap, "vnc0", "root"));
        termPushLine("EspixOS 0.4.0 Native VNC Desktop (400x240 16-col)");
        termPushLine("Type any Linux cmd + Enter, or click taskbar apps.");
        loadFmDir();
        redrawAll();
        return true;
    }

    void drawDesktopWallpaper() {
        gfx.fillRect(0, 0, GFX_W, GFX_H - 20, COL_DESKTOP);
        // Subtle 1980s grid dots
        for (int y = 10; y < GFX_H - 24; y += 20) {
            for (int x = 10; x < GFX_W; x += 20) {
                gfx.setPixel(x, y, COL_NAVY);
            }
        }
        // Desktop icons on left strip (x=6..50)
        const char* icons[4] = {"TERM", "GPIO", "FILE", "SYS"};
        const uint8_t icCols[4] = {COL_TERMBG, COL_GREEN, COL_YELLOW, COL_PURPLE};
        for (int i = 0; i < 4; i++) {
            int iy = 12 + i * 48;
            gfx.drawBevel(10, iy, 36, 26, icCols[i], false);
            gfx.drawRect(10, iy, 36, 26, COL_BORDER);
            gfx.drawText(16, iy + 9, icons[i], (i == 0) ? COL_CYAN : COL_BLACK);
            gfx.drawText(15, iy + 29, icons[i], COL_WHITE);
        }
    }

    void drawTaskbar() {
        int ty = GFX_H - 20;
        gfx.drawBevel(0, ty, GFX_W, 20, COL_WINBG, false);
        const char* tabs[4] = {"TERM", "GPIO", "FILE", "SYS"};
        for (int i = 0; i < 4; i++) {
            bool act = (activeApp == (AppId)(i + 1));
            gfx.drawButton(4 + i * 46, ty + 2, 43, 16, tabs[i],
                           act ? COL_TITLE : COL_WINBG, act ? COL_WHITE : COL_BLACK, act);
        }
        char info[40];
        char up[16];
        kernel.formatUptime(up, sizeof(up));
        snprintf(info, sizeof(info), "RAM:%luK %s", (unsigned long)(ESP.getFreeHeap() / 1024), up);
        gfx.drawBevel(200, ty + 2, 196, 16, COL_TERMBG, true);
        gfx.drawText(205, ty + 6, info, COL_GREEN, -1, 31);
    }

    void drawWindowFrame(const char* title) {
        gfx.drawBevel(wx, wy, ww, wh, COL_WINBG, false);
        gfx.drawRect(wx, wy, ww, wh, COL_BORDER);
        // Titlebar
        gfx.fillRect(wx + 2, wy + 2, ww - 4, 15, COL_TITLE);
        gfx.drawText(wx + 6, wy + 6, title, COL_WHITE, -1, 46);
        // Close [X] button
        gfx.drawButton(wx + ww - 16, wy + 3, 13, 13, "X", COL_RED, COL_WHITE, false);
    }

    void drawTermApp() {
        drawWindowFrame("Espix Terminal (69 cmds)");
        int cx = wx + 4, cy = wy + 19, cw = ww - 8, ch = wh - 23;
        gfx.drawBevel(cx, cy, cw, ch, COL_TERMBG, true);

        for (int i = 0; i < termCount; i++) {
            gfx.drawText(cx + 4, cy + 4 + i * 10, termLines[i], COL_WINBG, -1, TERM_COLS);
        }
        // Input prompt bar at bottom of terminal
        int py = cy + ch - 13;
        gfx.drawHLine(cx + 2, py - 2, cw - 4, COL_BORDER);
        char promptLine[72];
        snprintf(promptLine, sizeof(promptLine), "root:%s# %s_", shell ? shell->cwd() : "/", termInput);
        gfx.drawText(cx + 4, py + 2, promptLine, COL_CYAN, -1, TERM_COLS);
    }

    void drawGpioApp() {
        drawWindowFrame("Hardware Control & ADC34 Scope");
        int bx = wx + 8, by = wy + 24;

        // 6 clickable GPIO toggle buttons (2 rows x 3 cols)
        for (int i = 0; i < 6; i++) {
            int col = i % 3;
            int row = i / 3;
            int x = bx + col * 108;
            int y = by + row * 28;
            int pin = kGuiPins[i];
            int v = digitalRead(pin);
            char lbl[18];
            snprintf(lbl, sizeof(lbl), "%s:%s", kGuiPinNames[i], v ? "ON" : "OFF");
            gfx.drawButton(x, y, 102, 22, lbl, v ? COL_GREEN : COL_WINBG, v ? COL_BLACK : COL_BLACK, false);
        }

        // PWM slider for GPIO2 LED (y = by + 62)
        int py = by + 64;
        int duty = hw::pwmGetDuty(2);
        if (duty < 0) duty = 0;
        char plbl[32];
        snprintf(plbl, sizeof(plbl), "LED PWM2: %3d/255", duty);
        gfx.drawText(bx, py + 4, plbl, COL_BLACK);
        int barX = bx + 112, barW = 160;
        gfx.drawBevel(barX, py, barW, 16, COL_TERMBG, true);
        int fillW = (duty * (barW - 4)) / 255;
        if (fillW > 0) gfx.fillRect(barX + 2, py + 2, fillW, 12, COL_ORANGE);
        gfx.drawButton(barX + barW + 6, py, 38, 16, "OFF", COL_RED, COL_WHITE, false);

        // Live ADC34 pixel oscilloscope (y = by + 88, h = 76)
        int sx = bx, sy = by + 88, sw = ww - 16, sh = 76;
        gfx.drawBevel(sx, sy, sw, sh, COL_TERMBG, true);
        for (int gx = sx + 20; gx < sx + sw - 2; gx += 32) gfx.drawVLine(gx, sy + 2, sh - 4, COL_BORDER);
        gfx.drawHLine(sx + 2, sy + sh / 2, sw - 4, COL_BORDER);

        int lastMv = scopeMv[(scopeHead + SCOPE_PTS - 1) % SCOPE_PTS];
        char slbl[44];
        snprintf(slbl, sizeof(slbl), "ADC34: %4d mV   ADC35: %4d mV", lastMv, hw::adcReadMv(35));
        gfx.drawText(sx + 6, sy + 4, slbl, COL_YELLOW);

        int prevX = -1, prevY = -1;
        for (int i = 0; i < SCOPE_PTS; i++) {
            int mv = scopeMv[(scopeHead + i) % SCOPE_PTS];
            int px = sx + 4 + (i * (sw - 8)) / (SCOPE_PTS - 1);
            int pyv = sy + sh - 5 - (mv * (sh - 20)) / 3300;
            if (pyv < sy + 14) pyv = sy + 14;
            if (pyv > sy + sh - 4) pyv = sy + sh - 4;
            if (prevX >= 0) gfx.drawLine(prevX, prevY, px, pyv, COL_GREEN);
            prevX = px; prevY = pyv;
        }
    }

    void drawFilesApp() {
        char title[48];
        snprintf(title, sizeof(title), "File Manager - %.30s", fmDir);
        drawWindowFrame(title);
        int lx = wx + 6, ly = wy + 22, lw = ww - 12, lh = 128;
        gfx.drawBevel(lx, ly, lw, lh, COL_TERMBG, true);

        int maxRows = 12;
        for (int i = 0; i < fmCount && i < maxRows; i++) {
            int ry = ly + 4 + i * 10;
            bool sel = (i == fmSel);
            if (sel) gfx.fillRect(lx + 2, ry - 1, lw - 4, 9, COL_TITLE);
            const VfsEntry& ve = fmItems[i];
            char row[56];
            if (ve.type == VfsEntryType::DIR) snprintf(row, sizeof(row), "[DIR] %-34.34s", ve.name);
            else snprintf(row, sizeof(row), "      %-28.28s %6uB", ve.name, (unsigned)ve.size);
            uint8_t col = sel ? COL_WHITE : (ve.type == VfsEntryType::DIR ? COL_YELLOW : COL_WINBG);
            gfx.drawText(lx + 5, ry, row, col, -1, 52);
        }

        // Action buttons
        int by = ly + lh + 6;
        gfx.drawButton(lx,       by, 64, 18, "Open",    COL_WINBG, COL_BLACK);
        gfx.drawButton(lx + 70,  by, 74, 18, "Compile", COL_CYAN,  COL_BLACK);
        gfx.drawButton(lx + 150, by, 64, 18, "Run",     COL_GREEN, COL_BLACK);
        gfx.drawButton(lx + 220, by, 64, 18, "Delete",  COL_RED,   COL_WHITE);

        if (fmStatus[0]) {
            gfx.drawText(lx, by + 23, fmStatus, COL_NAVY, -1, 52);
        }
    }

    void drawSysApp() {
        drawWindowFrame("System Monitor & Jobs");
        int x = wx + 8, y = wy + 24;

        size_t hTot = ESP.getHeapSize(), hFree = ESP.getFreeHeap(), hUsed = hTot - hFree;
        size_t fTot = vfs.totalBytes(), fUsed = vfs.usedBytes();
        char b1[48], b2[48];
        snprintf(b1, sizeof(b1), "RAM: %lu/%lu KB used (%lu KB free)",
                 (unsigned long)(hUsed / 1024), (unsigned long)(hTot / 1024), (unsigned long)(hFree / 1024));
        gfx.drawText(x, y, b1, COL_BLACK);
        gfx.drawBevel(x, y + 10, ww - 16, 14, COL_TERMBG, true);
        gfx.fillRect(x + 2, y + 12, (int)((hUsed * (size_t)(ww - 20)) / (hTot ? hTot : 1)), 10, COL_CYAN);

        snprintf(b2, sizeof(b2), "LittleFS: %lu/%lu KB used", (unsigned long)(fUsed / 1024), (unsigned long)(fTot / 1024));
        gfx.drawText(x, y + 30, b2, COL_BLACK);
        gfx.drawBevel(x, y + 40, ww - 16, 14, COL_TERMBG, true);
        gfx.fillRect(x + 2, y + 42, (int)((fUsed * (size_t)(ww - 20)) / (fTot ? fTot : 1)), 10, COL_GREEN);

        // Network info
        wifi_mode_t wm = WiFi.getMode();
        String ip = (wm == WIFI_AP) ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
        char net[56];
        snprintf(net, sizeof(net), "Host: %s  IP: %s  Tasks: %u",
                 kernel.getHostname(), ip.c_str(), (unsigned)uxTaskGetNumberOfTasks());
        gfx.drawText(x, y + 62, net, COL_NAVY);

        // Background Jobs panel
        int jy = y + 78;
        gfx.drawText(x, jy, "Background Jobs (run 'cmd &' in Terminal):", COL_BLACK);
        gfx.drawBevel(x, jy + 10, ww - 16, 54, COL_TERMBG, true);
        BgJobInfo jobs[MAX_BG_JOBS];
        int nj = jobManager.list(jobs);
        if (nj == 0) {
            gfx.drawText(x + 6, jy + 18, "(no active background jobs)", COL_SHADOW);
        } else {
            for (int i = 0; i < nj; i++) {
                char jl[48];
                snprintf(jl, sizeof(jl), "[%d] %s", jobs[i].id, jobs[i].cmd);
                gfx.drawText(x + 6, jy + 14 + i * 11, jl, COL_GREEN, -1, 48);
            }
        }

        // Control buttons
        gfx.drawButton(x,       jy + 70, 90, 18, "Kill Job #1", COL_ORANGE, COL_BLACK);
        gfx.drawButton(x + 98,  jy + 70, 80, 18, "Refresh",     COL_WINBG,  COL_BLACK);
        gfx.drawButton(x + 186, jy + 70, 80, 18, "Reboot",      COL_RED,    COL_WHITE);
    }

    void redrawAll() {
        drawDesktopWallpaper();
        if (activeApp == APP_TERM) drawTermApp();
        else if (activeApp == APP_GPIO) drawGpioApp();
        else if (activeApp == APP_FILES) drawFilesApp();
        else if (activeApp == APP_SYS) drawSysApp();
        drawTaskbar();
    }

    void handleClick(int x, int y) {
        // 1. Taskbar clicks (y >= GFX_H - 20)
        if (y >= GFX_H - 20) {
            for (int i = 0; i < 4; i++) {
                int tx = 4 + i * 46;
                if (x >= tx && x < tx + 43) {
                    activeApp = (AppId)(i + 1);
                    if (activeApp == APP_FILES) loadFmDir();
                    redrawAll();
                    return;
                }
            }
            return;
        }

        // 2. Desktop icon clicks on left strip (when not covered by window)
        bool inWin = (activeApp != APP_NONE && x >= wx && x < wx + ww && y >= wy && y < wy + wh);
        if (!inWin && x >= 8 && x <= 48) {
            for (int i = 0; i < 4; i++) {
                int iy = 12 + i * 48;
                if (y >= iy && y < iy + 38) {
                    activeApp = (AppId)(i + 1);
                    if (activeApp == APP_FILES) loadFmDir();
                    redrawAll();
                    return;
                }
            }
            return;
        }

        if (!inWin) return;

        // 3. Window close [X] button
        if (x >= wx + ww - 16 && x < wx + ww - 3 && y >= wy + 3 && y < wy + 16) {
            activeApp = APP_NONE;
            redrawAll();
            return;
        }

        // 4. Titlebar drag start
        if (y >= wy + 2 && y < wy + 17) {
            dragging = true;
            dragOffX = x - wx;
            dragOffY = y - wy;
            return;
        }

        // 5. App-specific click handlers
        if (activeApp == APP_GPIO) {
            int bx = wx + 8, by = wy + 24;
            for (int i = 0; i < 6; i++) {
                int rx = bx + (i % 3) * 108;
                int ry = by + (i / 3) * 28;
                if (x >= rx && x < rx + 102 && y >= ry && y < ry + 22) {
                    int pin = kGuiPins[i];
                    if (hw::pwmGetDuty(pin) >= 0) hw::pwmStop(pin);
                    pinMode(pin, OUTPUT);
                    digitalWrite(pin, digitalRead(pin) ? LOW : HIGH);
                    redrawAll();
                    return;
                }
            }
            int py = by + 64, barX = bx + 112, barW = 160;
            if (y >= py && y < py + 16) {
                if (x >= barX && x < barX + barW) {
                    int duty = ((x - barX) * 255) / (barW - 1);
                    if (duty < 0) duty = 0; if (duty > 255) duty = 255;
                    hw::pwmSet(2, (uint8_t)duty, 5000);
                    redrawAll();
                    return;
                }
                if (x >= barX + barW + 6 && x < barX + barW + 44) {
                    hw::pwmStop(2);
                    redrawAll();
                    return;
                }
            }
        } else if (activeApp == APP_FILES) {
            int lx = wx + 6, ly = wy + 22, lw = ww - 12, lh = 128;
            if (x >= lx && x < lx + lw && y >= ly + 4 && y < ly + lh) {
                int idx = (y - (ly + 4)) / 10;
                if (idx >= 0 && idx < fmCount) {
                    fmSel = idx;
                    fmStatus[0] = '\0';
                    redrawAll();
                }
                return;
            }
            int by = ly + lh + 6;
            if (y >= by && y < by + 18 && fmSel < fmCount) {
                const VfsEntry& ve = fmItems[fmSel];
                char target[SHELL_MAX_PATH];
                VFS::normalizePath(fmDir, ve.name, target, sizeof(target));
                if (x >= lx && x < lx + 64) { // Open
                    if (ve.type == VfsEntryType::DIR) {
                        strncpy(fmDir, target, sizeof(fmDir) - 1);
                        fmSel = 0; fmStatus[0] = '\0';
                        loadFmDir();
                    } else {
                        String content = vfs.readFileString(target);
                        activeApp = APP_TERM;
                        termPushLine(target);
                        termAppendClean(content.substring(0, 600));
                    }
                    redrawAll();
                } else if (x >= lx + 70 && x < lx + 144) { // Compile
                    if (ve.type == VfsEntryType::FILE) {
                        char stem[32], dst[SHELL_MAX_PATH];
                        strncpy(stem, ve.name, sizeof(stem) - 1); stem[sizeof(stem) - 1] = '\0';
                        char* dot = strrchr(stem, '.'); if (dot) *dot = '\0';
                        snprintf(dst, sizeof(dst), "/bin/%s", stem);
                        termCap.buffer = "";
                        int rc = shell ? eccCompileFile(*shell, target, dst) : 1;
                        snprintf(fmStatus, sizeof(fmStatus), rc == 0 ? "Compiled -> %s" : "Compile error (see Term)", dst);
                        if (rc != 0) termAppendClean(termCap.buffer);
                        redrawAll();
                    }
                } else if (x >= lx + 150 && x < lx + 214) { // Run
                    if (ve.type == VfsEntryType::FILE) {
                        activeApp = APP_TERM;
                        char cmd[SHELL_MAX_PATH + 8];
                        if (strstr(ve.name, ".c")) snprintf(cmd, sizeof(cmd), "run %s", target);
                        else snprintf(cmd, sizeof(cmd), "%s", target);
                        execTermCmd(cmd);
                        redrawAll();
                    }
                } else if (x >= lx + 220 && x < lx + 284) { // Delete
                    if (strcmp(ve.name, "..") != 0 && vfs.remove(target, false)) {
                        snprintf(fmStatus, sizeof(fmStatus), "Deleted %s", ve.name);
                        loadFmDir();
                        redrawAll();
                    }
                }
            }
        } else if (activeApp == APP_SYS) {
            int x0 = wx + 8, jy = wy + 24 + 78;
            if (y >= jy + 70 && y < jy + 88) {
                if (x >= x0 && x < x0 + 90) {
                    BgJobInfo jobs[MAX_BG_JOBS];
                    if (jobManager.list(jobs) > 0) jobManager.kill(jobs[0].id);
                    redrawAll();
                } else if (x >= x0 + 98 && x < x0 + 178) {
                    redrawAll();
                } else if (x >= x0 + 186 && x < x0 + 266) {
                    ESP.restart();
                }
            }
        }
    }

    void handleKey(uint32_t keysym) {
        if (activeApp != APP_TERM) return;
        if (keysym == 0xFF0D || keysym == '\r' || keysym == '\n') {
            termInput[termInLen] = '\0';
            if (termInLen > 0) {
                execTermCmd(termInput);
                termInLen = 0;
                termInput[0] = '\0';
            }
            redrawAll();
        } else if (keysym == 0xFF08 || keysym == 0x7F) {
            if (termInLen > 0) {
                termInput[--termInLen] = '\0';
                redrawAll();
            }
        } else if (keysym >= 32 && keysym <= 126 && termInLen < (int)sizeof(termInput) - 1) {
            termInput[termInLen++] = (char)keysym;
            termInput[termInLen] = '\0';
            redrawAll();
        }
    }

    // Stream dirty rect to VNC client with on-the-fly sprite cursor compositing!
    bool sendDirtyRect(int fd) {
        if (!gfx.hasDirty()) return true;
        int rx, ry, rw, rh;
        gfx.getDirty(rx, ry, rw, rh);
        if (rw <= 0 || rh <= 0) { gfx.clearDirty(); return true; }

        uint8_t hdr[16];
        hdr[0] = 0; hdr[1] = 0;            // FramebufferUpdate
        putBe16(hdr + 2, 1);               // 1 rectangle
        putBe16(hdr + 4, (uint16_t)rx);
        putBe16(hdr + 6, (uint16_t)ry);
        putBe16(hdr + 8, (uint16_t)rw);
        putBe16(hdr + 10, (uint16_t)rh);
        putBe32(hdr + 12, 0);              // Raw encoding
        if (!vncSendAll(fd, hdr, sizeof(hdr))) return false;

        int bytesPerPx = (pf.bpp == 8) ? 1 : (pf.bpp == 32 ? 4 : 2);
        size_t rowBytes = (size_t)rw * (size_t)bytesPerPx;

        for (int y = ry; y < ry + rh; y++) {
            uint8_t* dst = rowBuf;
            int curRow = y - my;
            bool curOnRow = (curRow >= 0 && curRow < 12);

            for (int x = rx; x < rx + rw; x++) {
                uint8_t c4 = gfx.getPixel(x, y);
                if (curOnRow) {
                    int curCol = x - mx;
                    if (curCol >= 0 && curCol < 10) {
                        char sp = kSpriteCur[curRow][curCol];
                        if (sp == 'X') c4 = COL_BLACK;
                        else if (sp == '.') c4 = COL_WHITE;
                    }
                }
                uint32_t px = palLut[c4 & 0x0F];
                if (bytesPerPx == 2) {
                    if (pf.bigEndian) { dst[0] = (px >> 8) & 0xFF; dst[1] = px & 0xFF; }
                    else              { dst[0] = px & 0xFF; dst[1] = (px >> 8) & 0xFF; }
                    dst += 2;
                } else if (bytesPerPx == 4) {
                    if (pf.bigEndian) {
                        dst[0] = (px >> 24) & 0xFF; dst[1] = (px >> 16) & 0xFF;
                        dst[2] = (px >> 8) & 0xFF;  dst[3] = px & 0xFF;
                    } else {
                        dst[0] = px & 0xFF;         dst[1] = (px >> 8) & 0xFF;
                        dst[2] = (px >> 16) & 0xFF; dst[3] = (px >> 24) & 0xFF;
                    }
                    dst += 4;
                } else {
                    *dst++ = (uint8_t)(px & 0xFF);
                }
            }
            if (!vncSendAll(fd, rowBuf, rowBytes)) return false;
        }
        gfx.clearDirty();
        return true;
    }
};

} // namespace

void VncServer::clientTask(void* arg) {
    int fd = (int)(intptr_t)arg;
    vncServer.clientActive_ = true;
    kernel.log("vnc", "VNC client connected (allocating 400x240 16-col desktop)");

    do {
        // 1. RFB 3.3 Handshake
        const char* ver = "RFB 003.003\n";
        if (!vncSendAll(fd, (const uint8_t*)ver, 12)) break;
        uint8_t cver[12];
        if (!vncRecvAll(fd, cver, 12, 8000)) break;
        if (memcmp(cver, "RFB ", 4) != 0) break;

        // Security Type 1 (None) — standard RFB 3.3
        uint8_t sec[4];
        putBe32(sec, 1);
        if (!vncSendAll(fd, sec, 4)) break;

        // ClientInit (1B shared flag)
        uint8_t clientInit = 0;
        if (!vncRecvAll(fd, &clientInit, 1, 8000)) break;

        // Allocate desktop state & 48KB 4-bit framebuffer ONLY now!
        std::unique_ptr<DesktopState> ds(new DesktopState());
        if (!ds || !ds->init()) {
            kernel.log("vnc", "Out of RAM for 400x240 framebuffer!");
            break;
        }

        // ServerInit: W(2) + H(2) + PixelFormat(16) + NameLen(4) + Name
        const char* dname = "EspixOS 0.4.0 Desktop";
        size_t nlen = strlen(dname);
        uint8_t sinit[24 + 32];
        memset(sinit, 0, sizeof(sinit));
        putBe16(sinit + 0, GFX_W);
        putBe16(sinit + 2, GFX_H);
        sinit[4]  = ds->pf.bpp;
        sinit[5]  = ds->pf.depth;
        sinit[6]  = ds->pf.bigEndian;
        sinit[7]  = ds->pf.trueColor;
        putBe16(sinit + 8,  ds->pf.rMax);
        putBe16(sinit + 10, ds->pf.gMax);
        putBe16(sinit + 12, ds->pf.bMax);
        sinit[14] = ds->pf.rShift;
        sinit[15] = ds->pf.gShift;
        sinit[16] = ds->pf.bShift;
        putBe32(sinit + 20, (uint32_t)nlen);
        memcpy(sinit + 24, dname, nlen);
        if (!vncSendAll(fd, sinit, 24 + nlen)) break;

        // Main RFB Event + Render Loop
        bool alive = true;
        while (alive && vncServer.running_) {
            struct timeval tv{0, 40000}; // 40ms poll (~25 Hz)
            fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
            int sel = select(fd + 1, &rfds, nullptr, nullptr, &tv);
            if (sel < 0) break;

            if (sel > 0) {
                uint8_t msgType = 0;
                if (!vncRecvAll(fd, &msgType, 1, 2000)) break;

                if (msgType == 0) { // SetPixelFormat
                    uint8_t buf[19];
                    if (!vncRecvAll(fd, buf, 19, 3000)) break;
                    ds->pf.bpp       = buf[3];
                    ds->pf.depth     = buf[4];
                    ds->pf.bigEndian = buf[5];
                    ds->pf.trueColor = buf[6];
                    ds->pf.rMax      = getBe16(buf + 7);
                    ds->pf.gMax      = getBe16(buf + 9);
                    ds->pf.bMax      = getBe16(buf + 11);
                    ds->pf.rShift    = buf[13];
                    ds->pf.gShift    = buf[14];
                    ds->pf.bShift    = buf[15];
                    ds->rebuildPalette();
                    ds->gfx.markAllDirty();
                } else if (msgType == 2) { // SetEncodings
                    uint8_t hdr[3];
                    if (!vncRecvAll(fd, hdr, 3, 3000)) break;
                    uint16_t cnt = getBe16(hdr + 1);
                    uint8_t skip[4];
                    for (uint16_t i = 0; i < cnt; i++) {
                        if (!vncRecvAll(fd, skip, 4, 3000)) { alive = false; break; }
                    }
                } else if (msgType == 3) { // FramebufferUpdateRequest
                    uint8_t buf[9];
                    if (!vncRecvAll(fd, buf, 9, 3000)) break;
                    bool incremental = (buf[0] != 0);
                    if (!incremental) ds->gfx.markAllDirty();
                    ds->updateRequested = true;
                } else if (msgType == 4) { // KeyEvent
                    uint8_t buf[7];
                    if (!vncRecvAll(fd, buf, 7, 3000)) break;
                    bool down = (buf[0] != 0);
                    uint32_t keysym = getBe32(buf + 3);
                    if (down) ds->handleKey(keysym);
                } else if (msgType == 5) { // PointerEvent
                    uint8_t buf[5];
                    if (!vncRecvAll(fd, buf, 5, 3000)) break;
                    bool btn = (buf[0] & 1) != 0;
                    int nx = getBe16(buf + 1);
                    int ny = getBe16(buf + 3);
                    if (nx >= GFX_W) nx = GFX_W - 1;
                    if (ny >= GFX_H) ny = GFX_H - 1;

                    if (nx != ds->mx || ny != ds->my) {
                        ds->gfx.markDirty(ds->mx, ds->my, 10, 12);
                        ds->mx = nx; ds->my = ny;
                        ds->gfx.markDirty(ds->mx, ds->my, 10, 12);
                    }
                    if (btn && !ds->leftDown) {
                        ds->handleClick(nx, ny);
                    } else if (!btn && ds->leftDown) {
                        ds->dragging = false;
                    } else if (btn && ds->dragging) {
                        int nwx = nx - ds->dragOffX;
                        int nwy = ny - ds->dragOffY;
                        if (nwx < 0) nwx = 0; if (nwx > GFX_W - ds->ww) nwx = GFX_W - ds->ww;
                        if (nwy < 0) nwy = 0; if (nwy > GFX_H - 20 - ds->wh) nwy = GFX_H - 20 - ds->wh;
                        if (nwx != ds->wx || nwy != ds->wy) {
                            ds->wx = nwx; ds->wy = nwy;
                            ds->redrawAll();
                        }
                    }
                    ds->leftDown = btn;
                } else if (msgType == 6) { // ClientCutText
                    uint8_t hdr[7];
                    if (!vncRecvAll(fd, hdr, 7, 3000)) break;
                    uint32_t clen = getBe32(hdr + 3);
                    uint8_t tmp[64];
                    while (clen > 0 && alive) {
                        size_t chunk = clen > sizeof(tmp) ? sizeof(tmp) : clen;
                        if (!vncRecvAll(fd, tmp, chunk, 3000)) { alive = false; break; }
                        clen -= (uint32_t)chunk;
                    }
                } else {
                    break; // unknown RFB opcode
                }
            }

            // Periodic live refresh for Oscilloscope (250ms) and Taskbar/SysMon (1000ms)
            uint32_t now = millis();
            uint32_t period = (ds->activeApp == APP_GPIO) ? 250 : 1000;
            if (now - ds->lastTickMs >= period) {
                ds->lastTickMs = now;
                if (ds->activeApp == APP_GPIO) {
                    ds->scopeMv[ds->scopeHead] = (uint16_t)hw::adcReadMv(34);
                    ds->scopeHead = (ds->scopeHead + 1) % SCOPE_PTS;
                    ds->drawGpioApp();
                } else if (ds->activeApp == APP_SYS) {
                    ds->drawSysApp();
                }
                ds->drawTaskbar();
            }

            if (ds->updateRequested && ds->gfx.hasDirty()) {
                if (!ds->sendDirtyRect(fd)) break;
                ds->updateRequested = false;
            }
        }
        // DesktopState unique_ptr frees 48KB framebuffer + Shell 100% here!
    } while (false);

    shutdown(fd, SHUT_RDWR);
    close(fd);
    vncServer.clientActive_ = false;
    kernel.log("vnc", "VNC client disconnected (48KB framebuffer freed)");
    vTaskDelete(nullptr);
}

void VncServer::acceptTask(void* arg) {
    VncServer* self = (VncServer*)arg;
    while (self->running_) {
        struct timeval tv{0, 200000};
        fd_set rfds; FD_ZERO(&rfds); FD_SET(self->listenFd_, &rfds);
        int sel = select(self->listenFd_ + 1, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        struct sockaddr_in ca{};
        socklen_t clen = sizeof(ca);
        int cfd = accept(self->listenFd_, (struct sockaddr*)&ca, &clen);
        if (cfd < 0) continue;

        if (self->clientActive_) {
            close(cfd); // 1 active VNC desktop at a time (keeps RAM lean)
            continue;
        }
        int one = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        if (xTaskCreatePinnedToCore(clientTask, "vnc_gui", 8192, (void*)(intptr_t)cfd, 2, nullptr, 1) != pdPASS) {
            close(cfd);
        }
    }
    if (self->listenFd_ >= 0) {
        close(self->listenFd_);
        self->listenFd_ = -1;
    }
    vTaskDelete(nullptr);
}

bool VncServer::start(uint16_t port) {
    if (running_) return true;
    port_ = port;

    listenFd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listenFd_ < 0) return false;
    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);

    if (bind(listenFd_, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(listenFd_, 1) < 0) {
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    running_ = true;
    xTaskCreatePinnedToCore(acceptTask, "vncd", 3072, this, 1, nullptr, 0);
    kernel.log("vnc", "RFB 3.3 VNC Desktop listening on TCP :%u (400x240, 0B idle FB)", port_);
    return true;
}

void VncServer::stop() {
    running_ = false;
    kernel.log("vnc", "VNC server stopped");
}
