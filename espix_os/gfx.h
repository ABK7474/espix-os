#pragma once

#include <stdint.h>
#include <stddef.h>

// 400x240 4-bit (16-color) packed framebuffer = 48,000 bytes (allocated ONLY while VNC client connected!)
static constexpr int GFX_W = 400;
static constexpr int GFX_H = 240;
static constexpr size_t GFX_FB_BYTES = (GFX_W * GFX_H) / 2;

enum GfxColor : uint8_t {
    COL_BLACK    = 0,  // #0D1117
    COL_DESKTOP  = 1,  // #0F3D4C (retro dark teal wallpaper)
    COL_NAVY     = 2,  // #1B4F72 (inactive title / header)
    COL_TITLE    = 3,  // #0E7490 (active window titlebar)
    COL_WINBG    = 4,  // #D8DEE9 (classic light gray window face)
    COL_HILITE   = 5,  // #F8FAFC (3D bevel top/left highlight)
    COL_SHADOW   = 6,  // #64748B (3D bevel bottom/right shadow)
    COL_BORDER   = 7,  // #1E293B (dark frame border)
    COL_TERMBG   = 8,  // #0B1220 (terminal / scope canvas)
    COL_GREEN    = 9,  // #22C55E (active LED / scope trace)
    COL_CYAN     = 10, // #38BDF8 (accent / prompt)
    COL_YELLOW   = 11, // #FACC15 (highlight / folders)
    COL_RED      = 12, // #EF4444 (close button / alerts)
    COL_ORANGE   = 13, // #FB923C (PWM bar)
    COL_PURPLE   = 14, // #A855F7 (secondary accent)
    COL_WHITE    = 15  // #FFFFFF (pure white text)
};

// 16-color RGB888 palette (R, G, B)
extern const uint8_t kGfxPalette[16][3];

class Gfx4 {
public:
    ~Gfx4() { freeBuffer(); }
    bool init();
    void freeBuffer();
    bool ready() const { return fb_ != nullptr; }

    void clear(uint8_t col);
    void setPixel(int x, int y, uint8_t col);
    uint8_t getPixel(int x, int y) const;

    void fillRect(int x, int y, int w, int h, uint8_t col);
    void drawRect(int x, int y, int w, int h, uint8_t col);
    void drawHLine(int x, int y, int w, uint8_t col);
    void drawVLine(int x, int y, int h, uint8_t col);
    void drawLine(int x0, int y0, int x1, int y1, uint8_t col);

    // Classic 1980s/90s 3D beveled panel / button
    void drawBevel(int x, int y, int w, int h, uint8_t fillCol, bool sunken = false);
    void drawButton(int x, int y, int w, int h, const char* label, uint8_t fillCol, uint8_t textCol, bool pressed = false);

    // 5x7 crisp bitmap font (6x8 cell)
    void drawChar(int x, int y, char ch, uint8_t fg, int8_t bg = -1);
    void drawText(int x, int y, const char* s, uint8_t fg, int8_t bg = -1, int maxChars = 999);

    // Classic arrow mouse cursor (drawn on top or blitted during send)
    void drawCursor(int x, int y);

    // Dirty rectangle tracking
    void markDirty(int x, int y, int w, int h);
    void markAllDirty();
    bool hasDirty() const { return dirty_; }
    void getDirty(int& x, int& y, int& w, int& h) const;
    void clearDirty() { dirty_ = false; }

    const uint8_t* rawBuffer() const { return fb_; }

private:
    uint8_t* fb_ = nullptr;
    bool dirty_ = false;
    int dx0_ = 0, dy0_ = 0, dx1_ = 0, dy1_ = 0;
};
