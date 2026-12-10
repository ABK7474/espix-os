#include "editor.h"
#include "vfs.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

namespace {

static constexpr size_t VI_BUF_CAP   = 12288; // 12 KB max file size (single flat alloc)
static constexpr int    VI_VIEW_ROWS = 22;    // viewport text rows (24-row terminal: 22 text + 2 status)
static constexpr int    VI_VIEW_COLS = 74;    // text columns after line-number gutter

enum ViMode : uint8_t {
    MODE_NORMAL = 0,
    MODE_INSERT = 1,
    MODE_CMD    = 2
};

// Classic 1980s Gap Buffer: [0 .. gapStart) [GAP] [gapEnd .. cap)
class GapBuffer {
public:
    bool init(size_t cap) {
        buf_ = (char*)malloc(cap);
        if (!buf_) return false;
        cap_ = cap;
        gapStart_ = 0;
        gapEnd_ = cap;
        return true;
    }

    ~GapBuffer() {
        if (buf_) free(buf_);
    }

    size_t length() const { return cap_ - (gapEnd_ - gapStart_); }
    size_t freeSpace() const { return gapEnd_ - gapStart_; }

    char at(size_t idx) const {
        if (idx < gapStart_) return buf_[idx];
        return buf_[idx + (gapEnd_ - gapStart_)];
    }

    void moveGap(size_t pos) {
        size_t len = length();
        if (pos > len) pos = len;
        if (pos < gapStart_) {
            size_t n = gapStart_ - pos;
            gapEnd_ -= n;
            gapStart_ -= n;
            memmove(buf_ + gapEnd_, buf_ + gapStart_, n);
        } else if (pos > gapStart_) {
            size_t n = pos - gapStart_;
            memmove(buf_ + gapStart_, buf_ + gapEnd_, n);
            gapStart_ += n;
            gapEnd_ += n;
        }
    }

    bool insertChar(size_t pos, char c) {
        if (freeSpace() == 0) return false;
        moveGap(pos);
        buf_[gapStart_++] = c;
        return true;
    }

    bool deleteChar(size_t pos) {
        if (pos >= length()) return false;
        moveGap(pos);
        gapEnd_++;
        return true;
    }

    bool loadFromVfs(const char* absPath) {
        int n = vfs.readFile(absPath, (uint8_t*)buf_, cap_ - 1);
        if (n < 0) return false;
        // Strip \r in-place for clean Unix LF editing
        size_t w = 0;
        for (int i = 0; i < n; i++) {
            if (buf_[i] != '\r') buf_[w++] = buf_[i];
        }
        gapStart_ = w;
        gapEnd_ = cap_;
        return true;
    }

    bool saveToVfs(const char* absPath) {
        moveGap(length()); // makes [0 .. length()) contiguous!
        return vfs.writeFile(absPath, (const uint8_t*)buf_, length(), false);
    }

    // Navigation helpers over logical index
    size_t lineStart(size_t pos) const {
        while (pos > 0 && at(pos - 1) != '\n') pos--;
        return pos;
    }

    size_t lineEnd(size_t pos) const {
        size_t len = length();
        while (pos < len && at(pos) != '\n') pos++;
        return pos;
    }

    void posToLineCol(size_t pos, int& outLine, int& outCol) const {
        int line = 0, col = 0;
        for (size_t i = 0; i < pos && i < length(); i++) {
            if (at(i) == '\n') { line++; col = 0; }
            else col++;
        }
        outLine = line;
        outCol = col;
    }

    size_t lineColToPos(int targetLine, int targetCol) const {
        size_t len = length();
        int line = 0;
        size_t i = 0;
        while (i < len && line < targetLine) {
            if (at(i++) == '\n') line++;
        }
        int col = 0;
        while (i < len && at(i) != '\n' && col < targetCol) {
            i++; col++;
        }
        return i;
    }

    int totalLines() const {
        int lines = 1;
        for (size_t i = 0; i < length(); i++) {
            if (at(i) == '\n') lines++;
        }
        return lines;
    }

private:
    char*  buf_ = nullptr;
    size_t cap_ = 0;
    size_t gapStart_ = 0;
    size_t gapEnd_ = 0;
};

static void drawScreen(SessionIO* io, const GapBuffer& gb, const char* path,
                       size_t cursor, int topLine, ViMode mode, bool dirty,
                       const char* cmdBuf, const char* statusMsg) {
    int curLine = 0, curCol = 0;
    gb.posToLineCol(cursor, curLine, curCol);

    // Hide cursor & home
    io->writeStr("\x1b[?25l\x1b[H");

    // Advance to topLine
    size_t len = gb.length();
    size_t idx = 0;
    int line = 0;
    while (idx < len && line < topLine) {
        if (gb.at(idx++) == '\n') line++;
    }

    char rowBuf[128];
    for (int r = 0; r < VI_VIEW_ROWS; r++) {
        int displayLine = topLine + r;
        if (idx <= len && (displayLine == 0 || idx < len || (idx == len && displayLine < gb.totalLines()))) {
            int n = snprintf(rowBuf, sizeof(rowBuf), "\x1b[90m%3d \x1b[0m", displayLine + 1);
            io->writeBytes((const uint8_t*)rowBuf, (size_t)n);

            int col = 0;
            size_t outPos = 0;
            while (idx < len) {
                char c = gb.at(idx++);
                if (c == '\n') break;
                if (col < VI_VIEW_COLS) {
                    if (c == '\t') {
                        int sp = 4 - (col % 4);
                        while (sp-- > 0 && col < VI_VIEW_COLS && outPos < sizeof(rowBuf) - 1) {
                            rowBuf[outPos++] = ' ';
                            col++;
                        }
                    } else if (c >= 32 && c < 127 && outPos < sizeof(rowBuf) - 1) {
                        rowBuf[outPos++] = c;
                        col++;
                    }
                }
            }
            if (outPos > 0) io->writeBytes((const uint8_t*)rowBuf, outPos);
            io->writeStr("\x1b[K\r\n");
        } else {
            io->writeStr("\x1b[34m~\x1b[0m\x1b[K\r\n");
        }
    }

    // Status bar (row 23)
    const char* modeName = (mode == MODE_INSERT) ? "INSERT" : (mode == MODE_CMD) ? "COMMAND" : "NORMAL";
    const char* modeBg   = (mode == MODE_INSERT) ? "\x1b[1;30;42m" : (mode == MODE_CMD) ? "\x1b[1;30;43m" : "\x1b[1;37;44m";
    io->printf("%s %s \x1b[0;7m %s%s  %uB  Ln %d,Col %d \x1b[0m\x1b[K\r\n",
               modeBg, modeName, path, dirty ? " [+]" : "",
               (unsigned)gb.length(), curLine + 1, curCol + 1);

    // Command / help line (row 24)
    if (mode == MODE_CMD) {
        io->printf(":%s\x1b[K", cmdBuf);
        // Position cursor on command line
        io->printf("\x1b[%d;%dH\x1b[?25h", VI_VIEW_ROWS + 2, (int)strlen(cmdBuf) + 2);
    } else {
        if (statusMsg && statusMsg[0]) {
            io->printf("\x1b[33m%s\x1b[0m\x1b[K", statusMsg);
        } else {
            io->writeStr("\x1b[90mi:insert  Esc:normal  dd:del-line  :w :q :wq  Ctrl+S:save\x1b[0m\x1b[K");
        }
        int screenRow = (curLine - topLine) + 1;
        int screenCol = (curCol < VI_VIEW_COLS ? curCol : VI_VIEW_COLS) + 5;
        io->printf("\x1b[%d;%dH\x1b[?25h", screenRow, screenCol);
    }
}

} // namespace

int runViEditor(Shell& sh, const char* absPath) {
    SessionIO* io = sh.rawIo();
    if (!io->isInteractive()) {
        sh.io()->writeLine("vi: requires interactive terminal");
        return 1;
    }

    GapBuffer gb;
    if (!gb.init(VI_BUF_CAP)) {
        sh.io()->writeLine("vi: out of memory");
        return 1;
    }

    bool existed = gb.loadFromVfs(absPath);
    size_t cursor = 0;
    int topLine = 0;
    int desiredCol = 0;
    ViMode mode = MODE_NORMAL;
    bool dirty = false;
    bool running = true;
    char cmdBuf[48] = {0};
    size_t cmdLen = 0;
    char statusMsg[80];
    snprintf(statusMsg, sizeof(statusMsg), existed ? "\"%s\" %uB" : "\"%s\" [New File]", absPath, (unsigned)gb.length());
    char pendingNormal = 0;

    auto syncScroll = [&]() {
        int line = 0, col = 0;
        gb.posToLineCol(cursor, line, col);
        if (line < topLine) topLine = line;
        if (line >= topLine + VI_VIEW_ROWS) topLine = line - VI_VIEW_ROWS + 1;
        if (topLine < 0) topLine = 0;
    };

    auto moveUpDown = [&](int delta) {
        int line = 0, col = 0;
        gb.posToLineCol(cursor, line, col);
        int target = line + delta;
        if (target < 0) target = 0;
        int maxL = gb.totalLines() - 1;
        if (target > maxL) target = maxL;
        cursor = gb.lineColToPos(target, desiredCol);
    };

    int pushedKey = -1;
    io->writeStr("\x1b[2J");

    while (running && io->isConnected()) {
        syncScroll();
        drawScreen(io, gb, absPath, cursor, topLine, mode, dirty, cmdBuf, statusMsg);

        int c;
        if (pushedKey >= 0) {
            c = pushedKey;
            pushedKey = -1;
        } else {
            c = io->readByte(200);
        }
        if (c == -1) continue;
        if (c == -2) break;

        statusMsg[0] = '\0';

        // Ctrl+S quick save in any mode
        if (c == 0x13) {
            if (gb.saveToVfs(absPath)) {
                dirty = false;
                snprintf(statusMsg, sizeof(statusMsg), "Written %uB to %s", (unsigned)gb.length(), absPath);
            } else {
                snprintf(statusMsg, sizeof(statusMsg), "Error writing %s", absPath);
            }
            continue;
        }

        // Escape sequence (arrows / Esc key)
        if (c == 0x1B) {
            int c1 = io->readByte(25);
            if (c1 == '[') {
                int c2 = io->readByte(30);
                if (c2 == 'A') { moveUpDown(-1); }
                else if (c2 == 'B') { moveUpDown(+1); }
                else if (c2 == 'C') {
                    if (cursor < gb.length()) { cursor++; int l; gb.posToLineCol(cursor, l, desiredCol); }
                } else if (c2 == 'D') {
                    if (cursor > 0) { cursor--; int l; gb.posToLineCol(cursor, l, desiredCol); }
                } else if (c2 == 'H') { cursor = gb.lineStart(cursor); desiredCol = 0; }
                else if (c2 == 'F') { cursor = gb.lineEnd(cursor); int l; gb.posToLineCol(cursor, l, desiredCol); }
                else if (c2 == '3') {
                    int c3 = io->readByte(30);
                    if (c3 == '~' && gb.deleteChar(cursor)) dirty = true;
                } else if (c2 == '5') {
                    io->readByte(30);
                    moveUpDown(-(VI_VIEW_ROWS - 2));
                } else if (c2 == '6') {
                    io->readByte(30);
                    moveUpDown(VI_VIEW_ROWS - 2);
                }
            } else {
                // Plain ESC (or fast Esc+<key> like Esc:wq) -> return to NORMAL and replay c1
                if (mode == MODE_INSERT && cursor > 0 && gb.at(cursor - 1) != '\n') cursor--;
                mode = MODE_NORMAL;
                pendingNormal = 0;
                cmdLen = 0; cmdBuf[0] = '\0';
                if (c1 >= 0) pushedKey = c1;
            }
            continue;
        }

        if (mode == MODE_CMD) {
            if (c == '\r' || c == '\n') {
                cmdBuf[cmdLen] = '\0';
                if (strcmp(cmdBuf, "q") == 0) {
                    if (dirty) snprintf(statusMsg, sizeof(statusMsg), "Unsaved changes! Use :q! or :wq");
                    else running = false;
                } else if (strcmp(cmdBuf, "q!") == 0) {
                    running = false;
                } else if (strcmp(cmdBuf, "w") == 0) {
                    if (gb.saveToVfs(absPath)) {
                        dirty = false;
                        snprintf(statusMsg, sizeof(statusMsg), "Written %uB", (unsigned)gb.length());
                    } else snprintf(statusMsg, sizeof(statusMsg), "Write failed!");
                } else if (strcmp(cmdBuf, "wq") == 0 || strcmp(cmdBuf, "x") == 0) {
                    if (gb.saveToVfs(absPath)) { dirty = false; running = false; }
                    else snprintf(statusMsg, sizeof(statusMsg), "Write failed!");
                } else if (cmdBuf[0] >= '0' && cmdBuf[0] <= '9') {
                    int ln = atoi(cmdBuf) - 1;
                    if (ln < 0) ln = 0;
                    cursor = gb.lineColToPos(ln, 0);
                    desiredCol = 0;
                } else if (cmdBuf[0]) {
                    snprintf(statusMsg, sizeof(statusMsg), "Unknown command :%s", cmdBuf);
                }
                mode = MODE_NORMAL;
                cmdLen = 0; cmdBuf[0] = '\0';
            } else if ((c == 0x7F || c == 0x08)) {
                if (cmdLen > 0) cmdBuf[--cmdLen] = '\0';
                else mode = MODE_NORMAL;
            } else if (c >= 32 && c < 127 && cmdLen < sizeof(cmdBuf) - 1) {
                cmdBuf[cmdLen++] = (char)c;
                cmdBuf[cmdLen] = '\0';
            }
            continue;
        }

        if (mode == MODE_INSERT) {
            if (c == 0x03) { // Ctrl+C -> normal mode
                mode = MODE_NORMAL;
                continue;
            }
            if (c == '\r' || c == '\n') {
                if (gb.insertChar(cursor, '\n')) { cursor++; dirty = true; desiredCol = 0; }
            } else if (c == 0x7F || c == 0x08) {
                if (cursor > 0 && gb.deleteChar(cursor - 1)) {
                    cursor--; dirty = true;
                    int l; gb.posToLineCol(cursor, l, desiredCol);
                }
            } else if (c == '\t') {
                for (int k = 0; k < 2; k++) {
                    if (gb.insertChar(cursor, ' ')) { cursor++; dirty = true; }
                }
                int l; gb.posToLineCol(cursor, l, desiredCol);
            } else if (c >= 32 && c < 127) {
                if (gb.insertChar(cursor, (char)c)) {
                    cursor++; dirty = true;
                    int l; gb.posToLineCol(cursor, l, desiredCol);
                } else {
                    snprintf(statusMsg, sizeof(statusMsg), "Buffer full (%uB max)", (unsigned)VI_BUF_CAP);
                }
            }
            continue;
        }

        // MODE_NORMAL
        if (pendingNormal == 'd') {
            pendingNormal = 0;
            if (c == 'd') {
                // Delete current line
                size_t ls = gb.lineStart(cursor);
                size_t le = gb.lineEnd(cursor);
                if (le < gb.length() && gb.at(le) == '\n') le++;
                while (le > ls) { gb.deleteChar(ls); le--; }
                cursor = ls;
                if (cursor > gb.length()) cursor = gb.length();
                dirty = true;
                desiredCol = 0;
            }
            continue;
        }
        if (pendingNormal == 'g') {
            pendingNormal = 0;
            if (c == 'g') { cursor = 0; desiredCol = 0; }
            continue;
        }

        switch (c) {
            case 'h': if (cursor > 0 && gb.at(cursor - 1) != '\n') { cursor--; int l; gb.posToLineCol(cursor, l, desiredCol); } break;
            case 'l': if (cursor < gb.length() && gb.at(cursor) != '\n') { cursor++; int l; gb.posToLineCol(cursor, l, desiredCol); } break;
            case 'j': moveUpDown(+1); break;
            case 'k': moveUpDown(-1); break;
            case '0': cursor = gb.lineStart(cursor); desiredCol = 0; break;
            case '$': cursor = gb.lineEnd(cursor); { int l; gb.posToLineCol(cursor, l, desiredCol); } break;
            case 'G': cursor = gb.lineColToPos(gb.totalLines() - 1, 0); desiredCol = 0; break;
            case 'g': pendingNormal = 'g'; break;
            case 'd': pendingNormal = 'd'; break;
            case 'i': mode = MODE_INSERT; break;
            case 'I': cursor = gb.lineStart(cursor); mode = MODE_INSERT; break;
            case 'a': if (cursor < gb.length() && gb.at(cursor) != '\n') cursor++; mode = MODE_INSERT; break;
            case 'A': cursor = gb.lineEnd(cursor); mode = MODE_INSERT; break;
            case 'o':
                cursor = gb.lineEnd(cursor);
                if (gb.insertChar(cursor, '\n')) { cursor++; dirty = true; }
                mode = MODE_INSERT;
                break;
            case 'O':
                cursor = gb.lineStart(cursor);
                if (gb.insertChar(cursor, '\n')) { dirty = true; }
                mode = MODE_INSERT;
                break;
            case 'x':
                if (cursor < gb.length() && gb.at(cursor) != '\n') {
                    gb.deleteChar(cursor);
                    dirty = true;
                }
                break;
            case ':':
                mode = MODE_CMD;
                cmdLen = 0; cmdBuf[0] = '\0';
                break;
            case 0x18: // Ctrl+X fallback quit if clean
                if (!dirty) running = false;
                else snprintf(statusMsg, sizeof(statusMsg), "Unsaved! Ctrl+S to save or :q! to force quit");
                break;
            default:
                break;
        }
    }

    io->writeStr("\x1b[2J\x1b[H\x1b[?25h");
    return 0;
}
