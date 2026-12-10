#include "gfx.h"

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

const uint8_t kGfxPalette[16][3] = {
    { 13,  17,  23}, // 0  COL_BLACK
    { 15,  61,  76}, // 1  COL_DESKTOP
    { 27,  79, 114}, // 2  COL_NAVY
    { 14, 116, 144}, // 3  COL_TITLE
    {216, 222, 233}, // 4  COL_WINBG
    {248, 250, 252}, // 5  COL_HILITE
    {100, 116, 139}, // 6  COL_SHADOW
    { 30,  41,  59}, // 7  COL_BORDER
    { 11,  18,  32}, // 8  COL_TERMBG
    { 34, 197,  94}, // 9  COL_GREEN
    { 56, 189, 248}, // 10 COL_CYAN
    {250, 204,  21}, // 11 COL_YELLOW
    {239,  68,  68}, // 12 COL_RED
    {251, 146,  60}, // 13 COL_ORANGE
    {168,  85, 247}, // 14 COL_PURPLE
    {255, 255, 255}, // 15 COL_WHITE
};

// Classic 5x7 ASCII bitmap font (0x20..0x7E, 5 columns per glyph, bit0=top..bit6=bottom) = 475 bytes in Flash!
static const uint8_t kFont5x7[95][5] PROGMEM = {
    {0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x00,0x00,0x5F,0x00,0x00}, // '!'
    {0x00,0x07,0x00,0x07,0x00}, // '"'
    {0x14,0x7F,0x14,0x7F,0x14}, // '#'
    {0x24,0x2A,0x7F,0x2A,0x12}, // '$'
    {0x23,0x13,0x08,0x64,0x62}, // '%'
    {0x36,0x49,0x55,0x22,0x50}, // '&'
    {0x00,0x05,0x03,0x00,0x00}, // '\''
    {0x00,0x1C,0x22,0x41,0x00}, // '('
    {0x00,0x41,0x22,0x1C,0x00}, // ')'
    {0x14,0x08,0x3E,0x08,0x14}, // '*'
    {0x08,0x08,0x3E,0x08,0x08}, // '+'
    {0x00,0x50,0x30,0x00,0x00}, // ','
    {0x08,0x08,0x08,0x08,0x08}, // '-'
    {0x00,0x60,0x60,0x00,0x00}, // '.'
    {0x20,0x10,0x08,0x04,0x02}, // '/'
    {0x3E,0x51,0x49,0x45,0x3E}, // '0'
    {0x00,0x42,0x7F,0x40,0x00}, // '1'
    {0x42,0x61,0x51,0x49,0x46}, // '2'
    {0x21,0x41,0x45,0x4B,0x31}, // '3'
    {0x18,0x14,0x12,0x7F,0x10}, // '4'
    {0x27,0x45,0x45,0x45,0x39}, // '5'
    {0x3C,0x4A,0x49,0x49,0x30}, // '6'
    {0x01,0x71,0x09,0x05,0x03}, // '7'
    {0x36,0x49,0x49,0x49,0x36}, // '8'
    {0x06,0x49,0x49,0x29,0x1E}, // '9'
    {0x00,0x36,0x36,0x00,0x00}, // ':'
    {0x00,0x56,0x36,0x00,0x00}, // ';'
    {0x08,0x14,0x22,0x41,0x00}, // '<'
    {0x14,0x14,0x14,0x14,0x14}, // '='
    {0x00,0x41,0x22,0x14,0x08}, // '>'
    {0x02,0x01,0x51,0x09,0x06}, // '?'
    {0x32,0x49,0x79,0x41,0x3E}, // '@'
    {0x7E,0x11,0x11,0x11,0x7E}, // 'A'
    {0x7F,0x49,0x49,0x49,0x36}, // 'B'
    {0x3E,0x41,0x41,0x41,0x22}, // 'C'
    {0x7F,0x41,0x41,0x22,0x1C}, // 'D'
    {0x7F,0x49,0x49,0x49,0x41}, // 'E'
    {0x7F,0x09,0x09,0x09,0x01}, // 'F'
    {0x3E,0x41,0x49,0x49,0x7A}, // 'G'
    {0x7F,0x08,0x08,0x08,0x7F}, // 'H'
    {0x00,0x41,0x7F,0x41,0x00}, // 'I'
    {0x20,0x40,0x41,0x3F,0x01}, // 'J'
    {0x7F,0x08,0x14,0x22,0x41}, // 'K'
    {0x7F,0x40,0x40,0x40,0x40}, // 'L'
    {0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
    {0x7F,0x04,0x08,0x10,0x7F}, // 'N'
    {0x3E,0x41,0x41,0x41,0x3E}, // 'O'
    {0x7F,0x09,0x09,0x09,0x06}, // 'P'
    {0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
    {0x7F,0x09,0x19,0x29,0x46}, // 'R'
    {0x46,0x49,0x49,0x49,0x31}, // 'S'
    {0x01,0x01,0x7F,0x01,0x01}, // 'T'
    {0x3F,0x40,0x40,0x40,0x3F}, // 'U'
    {0x1F,0x20,0x40,0x20,0x1F}, // 'V'
    {0x3F,0x40,0x38,0x40,0x3F}, // 'W'
    {0x63,0x14,0x08,0x14,0x63}, // 'X'
    {0x07,0x08,0x70,0x08,0x07}, // 'Y'
    {0x61,0x51,0x49,0x45,0x43}, // 'Z'
    {0x00,0x7F,0x41,0x41,0x00}, // '['
    {0x02,0x04,0x08,0x10,0x20}, // '\\'
    {0x00,0x41,0x41,0x7F,0x00}, // ']'
    {0x04,0x02,0x01,0x02,0x04}, // '^'
    {0x40,0x40,0x40,0x40,0x40}, // '_'
    {0x00,0x01,0x02,0x04,0x00}, // '`'
    {0x20,0x54,0x54,0x54,0x78}, // 'a'
    {0x7F,0x48,0x44,0x44,0x38}, // 'b'
    {0x38,0x44,0x44,0x44,0x20}, // 'c'
    {0x38,0x44,0x44,0x48,0x7F}, // 'd'
    {0x38,0x54,0x54,0x54,0x18}, // 'e'
    {0x08,0x7E,0x09,0x01,0x02}, // 'f'
    {0x0C,0x52,0x52,0x52,0x3E}, // 'g'
    {0x7F,0x08,0x04,0x04,0x78}, // 'h'
    {0x00,0x44,0x7D,0x40,0x00}, // 'i'
    {0x20,0x40,0x44,0x3D,0x00}, // 'j'
    {0x7F,0x10,0x28,0x44,0x00}, // 'k'
    {0x00,0x41,0x7F,0x40,0x00}, // 'l'
    {0x7C,0x04,0x18,0x04,0x78}, // 'm'
    {0x7C,0x08,0x04,0x04,0x78}, // 'n'
    {0x38,0x44,0x44,0x44,0x38}, // 'o'
    {0x7C,0x14,0x14,0x14,0x08}, // 'p'
    {0x08,0x14,0x14,0x18,0x7C}, // 'q'
    {0x7C,0x08,0x04,0x04,0x08}, // 'r'
    {0x48,0x54,0x54,0x54,0x20}, // 's'
    {0x04,0x3F,0x44,0x40,0x20}, // 't'
    {0x3C,0x40,0x40,0x20,0x7C}, // 'u'
    {0x1C,0x20,0x40,0x20,0x1C}, // 'v'
    {0x3C,0x40,0x30,0x40,0x3C}, // 'w'
    {0x44,0x28,0x10,0x28,0x44}, // 'x'
    {0x0C,0x50,0x50,0x50,0x3C}, // 'y'
    {0x44,0x64,0x54,0x4C,0x44}, // 'z'
    {0x00,0x08,0x36,0x41,0x00}, // '{'
    {0x00,0x00,0x7F,0x00,0x00}, // '|'
    {0x00,0x41,0x36,0x08,0x00}, // '}'
    {0x08,0x04,0x08,0x10,0x08}, // '~'
};

bool Gfx4::init() {
    if (fb_) return true;
    fb_ = (uint8_t*)malloc(GFX_FB_BYTES);
    if (!fb_) return false;
    memset(fb_, 0, GFX_FB_BYTES);
    markAllDirty();
    return true;
}

void Gfx4::freeBuffer() {
    if (fb_) {
        free(fb_);
        fb_ = nullptr;
    }
    dirty_ = false;
}

void Gfx4::markDirty(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w; if (x1 > GFX_W) x1 = GFX_W;
    int y1 = y + h; if (y1 > GFX_H) y1 = GFX_H;
    if (x0 >= x1 || y0 >= y1) return;
    if (!dirty_) {
        dx0_ = x0; dy0_ = y0; dx1_ = x1; dy1_ = y1;
        dirty_ = true;
    } else {
        if (x0 < dx0_) dx0_ = x0;
        if (y0 < dy0_) dy0_ = y0;
        if (x1 > dx1_) dx1_ = x1;
        if (y1 > dy1_) dy1_ = y1;
    }
}

void Gfx4::markAllDirty() {
    dx0_ = 0; dy0_ = 0; dx1_ = GFX_W; dy1_ = GFX_H;
    dirty_ = true;
}

void Gfx4::getDirty(int& x, int& y, int& w, int& h) const {
    x = dx0_; y = dy0_; w = dx1_ - dx0_; h = dy1_ - dy0_;
}

void Gfx4::clear(uint8_t col) {
    if (!fb_) return;
    uint8_t c = col & 0x0F;
    memset(fb_, (uint8_t)((c << 4) | c), GFX_FB_BYTES);
    markAllDirty();
}

void Gfx4::setPixel(int x, int y, uint8_t col) {
    if (!fb_ || (unsigned)x >= (unsigned)GFX_W || (unsigned)y >= (unsigned)GFX_H) return;
    size_t idx = ((size_t)y * GFX_W + (size_t)x) >> 1;
    uint8_t c = col & 0x0F;
    if (x & 1) fb_[idx] = (fb_[idx] & 0xF0) | c;
    else       fb_[idx] = (fb_[idx] & 0x0F) | (uint8_t)(c << 4);
}

uint8_t Gfx4::getPixel(int x, int y) const {
    if (!fb_ || (unsigned)x >= (unsigned)GFX_W || (unsigned)y >= (unsigned)GFX_H) return 0;
    size_t idx = ((size_t)y * GFX_W + (size_t)x) >> 1;
    return (x & 1) ? (fb_[idx] & 0x0F) : ((fb_[idx] >> 4) & 0x0F);
}

void Gfx4::drawHLine(int x, int y, int w, uint8_t col) {
    if (!fb_ || (unsigned)y >= (unsigned)GFX_H || w <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w; if (x1 > GFX_W) x1 = GFX_W;
    if (x0 >= x1) return;
    uint8_t c = col & 0x0F;
    uint8_t pair = (uint8_t)((c << 4) | c);
    int cx = x0;
    if (cx & 1) { setPixel(cx++, y, c); }
    int pairs = (x1 - cx) >> 1;
    if (pairs > 0) {
        size_t off = ((size_t)y * GFX_W + (size_t)cx) >> 1;
        memset(fb_ + off, pair, (size_t)pairs);
        cx += pairs * 2;
    }
    if (cx < x1) setPixel(cx, y, c);
    markDirty(x0, y, x1 - x0, 1);
}

void Gfx4::drawVLine(int x, int y, int h, uint8_t col) {
    if (!fb_ || (unsigned)x >= (unsigned)GFX_W || h <= 0) return;
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h; if (y1 > GFX_H) y1 = GFX_H;
    if (y0 >= y1) return;
    for (int cy = y0; cy < y1; cy++) setPixel(x, cy, col);
    markDirty(x, y0, 1, y1 - y0);
}

void Gfx4::fillRect(int x, int y, int w, int h, uint8_t col) {
    if (!fb_ || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w; if (x1 > GFX_W) x1 = GFX_W;
    int y1 = y + h; if (y1 > GFX_H) y1 = GFX_H;
    if (x0 >= x1 || y0 >= y1) return;
    for (int cy = y0; cy < y1; cy++) drawHLine(x0, cy, x1 - x0, col);
    markDirty(x0, y0, x1 - x0, y1 - y0);
}

void Gfx4::drawRect(int x, int y, int w, int h, uint8_t col) {
    if (w <= 0 || h <= 0) return;
    drawHLine(x, y, w, col);
    drawHLine(x, y + h - 1, w, col);
    drawVLine(x, y, h, col);
    drawVLine(x + w - 1, y, h, col);
}

void Gfx4::drawLine(int x0, int y0, int x1, int y1, uint8_t col) {
    int dx = abs(x1 - x0), dy = -abs(y1 - y0);
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    int minX = x0 < x1 ? x0 : x1, maxX = x0 > x1 ? x0 : x1;
    int minY = y0 < y1 ? y0 : y1, maxY = y0 > y1 ? y0 : y1;
    while (true) {
        setPixel(x0, y0, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    markDirty(minX, minY, maxX - minX + 1, maxY - minY + 1);
}

void Gfx4::drawBevel(int x, int y, int w, int h, uint8_t fillCol, bool sunken) {
    fillRect(x, y, w, h, fillCol);
    uint8_t tl = sunken ? COL_SHADOW : COL_HILITE;
    uint8_t br = sunken ? COL_HILITE : COL_SHADOW;
    drawHLine(x, y, w - 1, tl);
    drawVLine(x, y, h - 1, tl);
    drawHLine(x, y + h - 1, w, br);
    drawVLine(x + w - 1, y, h, br);
}

void Gfx4::drawButton(int x, int y, int w, int h, const char* label, uint8_t fillCol, uint8_t textCol, bool pressed) {
    drawBevel(x, y, w, h, fillCol, pressed);
    if (label && label[0]) {
        int tw = (int)strlen(label) * 6 - 1;
        int tx = x + (w - tw) / 2 + (pressed ? 1 : 0);
        int ty = y + (h - 7) / 2 + (pressed ? 1 : 0);
        drawText(tx, ty, label, textCol);
    }
}

void Gfx4::drawChar(int x, int y, char ch, uint8_t fg, int8_t bg) {
    if (!fb_) return;
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t* glyph = kFont5x7[ch - 32];
    for (int col = 0; col < 5; col++) {
        uint8_t bits = pgm_read_byte(&glyph[col]);
        for (int row = 0; row < 7; row++) {
            if (bits & (1 << row)) setPixel(x + col, y + row, fg);
            else if (bg >= 0)      setPixel(x + col, y + row, (uint8_t)bg);
        }
    }
    if (bg >= 0) {
        for (int row = 0; row < 7; row++) setPixel(x + 5, y + row, (uint8_t)bg);
    }
    markDirty(x, y, 6, 7);
}

void Gfx4::drawText(int x, int y, const char* s, uint8_t fg, int8_t bg, int maxChars) {
    if (!s) return;
    int cx = x;
    int count = 0;
    while (*s && count < maxChars) {
        drawChar(cx, y, *s++, fg, bg);
        cx += 6;
        count++;
    }
}

void Gfx4::drawCursor(int x, int y) {
    // Crisp 10x12 classic arrow cursor (black outline, white fill)
    static const char* kCur[12] = {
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
    for (int r = 0; r < 12; r++) {
        for (int c = 0; c < 10; c++) {
            char p = kCur[r][c];
            if (p == 'X') setPixel(x + c, y + r, COL_BLACK);
            else if (p == '.') setPixel(x + c, y + r, COL_WHITE);
        }
    }
    markDirty(x, y, 10, 12);
}
