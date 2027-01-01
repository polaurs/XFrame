// Read the framework's own offscreen bitmap only. No desktop capture.
#include "../src/win/graphics.c"

bool xf_verify(size_t id, uint32_t width, uint32_t height) {
    Canvas *c = find_canvas(id);
    if (!c || c->drawing || c->width != (int)width || c->height != (int)height) return false;
    COLORREF bg = RGB(12, 20, 28);
    if (GetPixel(c->dc, 8, 8) != bg || GetPixel(c->dc, 20, 20) != RGB(32, 210, 144) ||
        GetPixel(c->dc, width-1, height-1) != bg) return false;
    unsigned lit = 0;
    for (int y = 40; y < 80; ++y)
        for (int x = 8; x < 140; ++x) {
            COLORREF p = GetPixel(c->dc, x, y);
            if (p != CLR_INVALID && GetRValue(p) > 128) ++lit;
        }
    return lit > 32;
}
