/* Private Windows renderer for the XTS facade. All resources are thread-affine.
   A canvas owns its drawing surface, never the host window. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct { const uint16_t *data; size_t len; } Text;
enum { FORMAT_COUNT = 32, IMAGE_COUNT = 4, LAYOUT_COUNT = 64 };
typedef struct {
    IDWriteTextLayout *run;
    uint16_t *text;
    size_t len;
    float size, height, width;
    unsigned face;
} Layout;
typedef struct {
    ID2D1BitmapBrush *brush;
    uint32_t width, height;
    size_t revision;
} Image;
typedef struct Canvas Canvas;
struct Canvas {
    Canvas *next;
    size_t id;
    HWND window;
    HDC dc;
    HBITMAP bitmap;
    HGDIOBJ original;
    int width, height;
    bool drawing;
    BYTE frame_opacity;
    ID2D1Factory *d2d;
    ID2D1DCRenderTarget *target;
    ID2D1SolidColorBrush *brush;
    IDWriteFactory *write;
    WCHAR family[64];
    IDWriteTextFormat *formats[FORMAT_COUNT];
    float sizes[FORMAT_COUNT];
    unsigned faces[FORMAT_COUNT];
    unsigned replace, replace_layout, clips;
    bool rounded[32];
    Layout layouts[LAYOUT_COUNT];
    Image images[IMAGE_COUNT];
    float scale;
};

static _Thread_local Canvas *canvases;
static LONG64 serial;

static Canvas *find_canvas(size_t id) {
    for (Canvas *c = canvases; c; c = c->next)
        if (c->id == id) return c;
    return NULL;
}

static D2D1_COLOR_F color(uint32_t rgb) {
    return (D2D1_COLOR_F){((rgb >> 16) & 255) / 255.f,
        ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, 1.f};
}

static void pop_clip(Canvas *c) {
    if (c->rounded[--c->clips]) ID2D1DCRenderTarget_PopLayer(c->target);
    else ID2D1DCRenderTarget_PopAxisAlignedClip(c->target);
}
static void clear_clips(Canvas *c) {
    while (c->clips) pop_clip(c);
}

static void dispose(Canvas *c) {
    clear_clips(c);
    for (unsigned i = 0; i < IMAGE_COUNT; ++i)
        if (c->images[i].brush) ID2D1BitmapBrush_Release(c->images[i].brush);
    for (unsigned i = 0; i < LAYOUT_COUNT; ++i) {
        if (c->layouts[i].run) IDWriteTextLayout_Release(c->layouts[i].run);
        free(c->layouts[i].text);
    }
    if (c->drawing) ID2D1DCRenderTarget_EndDraw(c->target, NULL, NULL);
    if (c->brush) ID2D1SolidColorBrush_Release(c->brush);
    if (c->target) ID2D1DCRenderTarget_Release(c->target);
    if (c->d2d) ID2D1Factory_Release(c->d2d);
    for (unsigned i = 0; i < FORMAT_COUNT; ++i)
        if (c->formats[i]) IDWriteTextFormat_Release(c->formats[i]);
    if (c->write) IDWriteFactory_Release(c->write);
    if (c->original) SelectObject(c->dc, c->original);
    if (c->bitmap) DeleteObject(c->bitmap);
    if (c->dc) DeleteDC(c->dc);
    free(c);
}

void xf_close(size_t id) {
    Canvas **slot = &canvases;
    while (*slot && (*slot)->id != id) slot = &(*slot)->next;
    if (!*slot) return;
    Canvas *c = *slot;
    *slot = c->next;
    dispose(c);
}

// Preserve the client dimensions when removing non-client chrome. Layered
// windows must be configured before the canvas chooses its render target.
bool xf_overlay(size_t handle, bool activate, bool taskbar, bool pass) {
    HWND w = (HWND)handle;
    if (!w || GetWindowThreadProcessId(w,NULL) != GetCurrentThreadId() ||
        IsWindowVisible(w) || (GetWindowLongPtrW(w,GWL_STYLE) & WS_CHILD)) return false;
    for (Canvas *c=canvases; c; c=c->next) if (c->window==w) return false;
    RECT box;
    if (!GetClientRect(w,&box) || box.right<=0 || box.bottom<=0) return false;
    LONG_PTR old = GetWindowLongPtrW(w,GWL_STYLE);
    LONG_PTR prev = GetWindowLongPtrW(w,GWL_EXSTYLE);
    LONG_PTR ext = WS_EX_LAYERED | (taskbar ? WS_EX_APPWINDOW : WS_EX_TOOLWINDOW);
    if (!activate) ext |= WS_EX_NOACTIVATE;
    if (pass) ext |= WS_EX_TRANSPARENT;
    SetLastError(0);
    if (!SetWindowLongPtrW(w,GWL_STYLE,WS_POPUP|WS_CLIPCHILDREN) && GetLastError()) return false;
    SetLastError(0);
    if ((!SetWindowLongPtrW(w,GWL_EXSTYLE,ext) && GetLastError()) ||
        !SetWindowPos(w,NULL,0,0,box.right,box.bottom,SWP_FRAMECHANGED|SWP_NOMOVE|SWP_NOACTIVATE|SWP_NOZORDER)) {
        SetWindowLongPtrW(w,GWL_EXSTYLE,prev);
        SetWindowLongPtrW(w,GWL_STYLE,old);
        return false;
    }
    return true;
}
bool xf_overlay_place(size_t handle, int32_t x, int32_t y, uint32_t width, uint32_t height, bool top) {
    HWND w = (HWND)handle;
    if (!w || GetWindowThreadProcessId(w,NULL) != GetCurrentThreadId() ||
        !(GetWindowLongPtrW(w,GWL_EXSTYLE) & WS_EX_LAYERED) || !width || !height ||
        width>32767 || height>32767 || (uint64_t)width*height>67108864 ||
        x>INT32_MAX-(int32_t)width || y>INT32_MAX-(int32_t)height) return false;
    return SetWindowPos(w,top?HWND_TOPMOST:HWND_NOTOPMOST,x,y,(int)width,(int)height,SWP_NOACTIVATE|SWP_NOOWNERZORDER)!=0;
}

size_t xf_create(size_t handle) {
    HWND hwnd = (HWND)handle;
    if (!hwnd || GetWindowThreadProcessId(hwnd, NULL) != GetCurrentThreadId()) return 0;
    Canvas *c = calloc(1, sizeof *c);
    if (!c) return 0;
    c->window = hwnd;
    c->dc = CreateCompatibleDC(NULL);
    D2D1_RENDER_TARGET_PROPERTIES props = {0};
    // A layered top-level window needs a CPU-addressable premultiplied DIB
    // every frame. Avoid a graphics device and read-back for this route.
    if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED)
        props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = props.dpiY = 96.f;
    D2D1_COLOR_F black = color(0);
    if (!c->dc ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &IID_ID2D1Factory, NULL, (void **)&c->d2d)) ||
        FAILED(ID2D1Factory_CreateDCRenderTarget(c->d2d, &props, &c->target)) ||
        FAILED(ID2D1DCRenderTarget_CreateSolidColorBrush(c->target, &black, NULL, &c->brush)) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, &IID_IDWriteFactory, (IUnknown **)&c->write))) {
        dispose(c);
        return 0;
    }
    ID2D1DCRenderTarget_SetTextAntialiasMode(c->target, D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    c->id = (size_t)InterlockedIncrement64(&serial);
    c->next = canvases;
    canvases = c;
    return c->id;
}

static bool resize(Canvas *c, int w, int h) {
    if (w <= 0 || h <= 0 || (uint64_t)w * h > 67108864) return false;
    if (w == c->width && h == c->height) return true;
    BITMAPINFO info = {0};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void *bits;
    HBITMAP image = CreateDIBSection(c->dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!image) return false;
    HGDIOBJ old = SelectObject(c->dc, image);
    if (!old || old == HGDI_ERROR) { DeleteObject(image); return false; }
    if (!c->original) c->original = old;
    if (c->bitmap) DeleteObject(c->bitmap);
    c->bitmap = image;
    c->width = w;
    c->height = h;
    return true;
}

bool xf_begin_scale(size_t id, size_t handle, uint32_t rgb, float alpha, float scale) {
    if (!isfinite(scale) || scale <= 0 || scale > 32 || !(alpha >= 0 && alpha <= 1)) return false;
    Canvas *c = find_canvas(id);
    RECT rect;
    if (!c || c->drawing || c->window != (HWND)handle ||
        !GetClientRect(c->window, &rect) || !resize(c, rect.right, rect.bottom) ||
        FAILED(ID2D1DCRenderTarget_BindDC(c->target, c->dc, &rect))) return false;
    D2D1_COLOR_F background = color(rgb);
    background.a = alpha;
    c->scale = scale;
    c->frame_opacity = 255;
    D2D1_MATRIX_3X2_F transform = { ._11 = scale, ._22 = scale };
    ID2D1DCRenderTarget_BeginDraw(c->target);
    ID2D1DCRenderTarget_SetTransform(c->target, &transform);
    ID2D1DCRenderTarget_Clear(c->target, &background);
    c->drawing = true;
    return true;
}

bool xf_begin(size_t id, size_t handle, uint32_t rgb) {
    return xf_begin_scale(id, handle, rgb, 1, 1);
}

static bool area(float x, float y, float w, float h) {
    return isfinite(x) && isfinite(y) && w > 0 && h > 0 && isfinite(x+w) && isfinite(y+h);
}

bool xf_fill(size_t id, float x, float y, float w, float h, float r, uint32_t rgb) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || !isfinite(r) || r < 0) return false;
    r = fminf(r, fminf(w,h) * 0.5f);
    D2D1_ROUNDED_RECT box = {{x,y,x+w,y+h}, r, r};
    D2D1_COLOR_F ink = color(rgb);
    ID2D1SolidColorBrush_SetColor(c->brush, &ink);
    ID2D1DCRenderTarget_FillRoundedRectangle(c->target, &box, (ID2D1Brush *)c->brush);
    return true;
}

// The family belongs to this canvas. The input is borrowed only for this call.
// Keep the built-in UI/icon cache intact while changing playback/content fonts.
bool xf_font_family(size_t id, Text text) {
    Canvas *c = find_canvas(id);
    if (!c || text.len >= 64 || (text.len && !text.data)) return false;
    for (size_t i = 0; i < text.len; ++i) if (text.data[i] < 32) return false;
    WCHAR next[64] = {0};
    if (text.len) memcpy(next, text.data, text.len * sizeof(WCHAR));
    if (!memcmp(next, c->family, sizeof(next))) return true;
    if (text.len) {
        IDWriteFontCollection *collection = NULL;
        if (FAILED(IDWriteFactory_GetSystemFontCollection(c->write, &collection, FALSE))) return false;
        UINT32 index = 0;
        BOOL exists = FALSE;
        HRESULT result = IDWriteFontCollection_FindFamilyName(collection, next, &index, &exists);
        IDWriteFontCollection_Release(collection);
        if (FAILED(result) || !exists) return false;
    }
    memcpy(c->family, next, sizeof(next));
    for (unsigned i = 0; i < FORMAT_COUNT; ++i) if (c->faces[i] & 64) {
        if (c->formats[i]) IDWriteTextFormat_Release(c->formats[i]);
        c->formats[i] = NULL; c->sizes[i] = 0; c->faces[i] = 0;
    }
    for (unsigned i = 0; i < LAYOUT_COUNT; ++i) if (c->layouts[i].face & 64) {
        Layout *entry = &c->layouts[i];
        if (entry->run) IDWriteTextLayout_Release(entry->run);
        free(entry->text);
        *entry = (Layout){0};
    }
    return true;
}

static IDWriteTextFormat *font(Canvas *c, float size, unsigned face) {
    for (unsigned i = 0; i < FORMAT_COUNT; ++i)
        if (c->sizes[i] == size && c->faces[i] == face) return c->formats[i];
    IDWriteTextFormat *format = NULL;
    const WCHAR *name = (face & 2) ? L"Segoe MDL2 Assets" : ((face & 4) ? L"Segoe UI" : L"Microsoft YaHei UI");
    if ((face & 64) && !(face & 6) && c->family[0]) name = c->family;
    if (FAILED(IDWriteFactory_CreateTextFormat(c->write, name, NULL,
            (face & 1) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_MEDIUM,
            (face & 32) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            size, L"zh-CN", &format))) return NULL;
    if (FAILED(IDWriteTextFormat_SetWordWrapping(format, DWRITE_WORD_WRAPPING_NO_WRAP)) ||
        FAILED(IDWriteTextFormat_SetParagraphAlignment(format, DWRITE_PARAGRAPH_ALIGNMENT_CENTER))) {
        IDWriteTextFormat_Release(format);
        return NULL;
    }
    unsigned i = c->replace++ % FORMAT_COUNT;
    c->faces[i] = face;
    if (c->formats[i]) IDWriteTextFormat_Release(c->formats[i]);
    c->formats[i] = format;
    c->sizes[i] = size;
    return format;
}

bool xf_text(size_t id, Text text, float x, float y, float w, float h, float size, uint32_t rgb) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || !isfinite(size) || size <= 0 ||
        text.len > UINT32_MAX || (text.len && !text.data)) return false;
    if (!text.len) return true;
    IDWriteTextFormat *format = font(c, size, 0);
    if (!format) return false;
    D2D1_RECT_F rect = {x,y,x+w,y+h};
    D2D1_COLOR_F ink = color(rgb);
    ID2D1SolidColorBrush_SetColor(c->brush, &ink);
    ID2D1DCRenderTarget_DrawText(c->target, (const WCHAR *)text.data, (UINT32)text.len, format,
        &rect, (ID2D1Brush *)c->brush, D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
    return true;
}

#include "drawing.inc"

/* Applied by the compositor to this frame and its mirrors, without
   mutating the premultiplied pixels or changing the window style. */
bool xf_overlay_opacity(size_t id, float opacity) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !(opacity >= 0 && opacity <= 1) ||
        !(GetWindowLongPtrW(c->window,GWL_EXSTYLE) & WS_EX_LAYERED)) return false;
    c->frame_opacity = (BYTE)(opacity * 255.f + .5f);
    return true;
}

static bool layered_frame(Canvas *c, HWND window) {
    POINT origin = {0,0};
    SIZE size = {c->width,c->height};
    BLENDFUNCTION blend = {AC_SRC_OVER,0,c->frame_opacity,AC_SRC_ALPHA};
    return UpdateLayeredWindow(window, NULL, NULL, &size, c->dc, &origin, 0, &blend, ULW_ALPHA) != 0;
}

/* Publish a completed frame to a second layered surface on this UI thread.
   Do not take ownership of, move, resize, activate or restyle the target. */
bool xf_overlay_mirror(size_t id, size_t handle) {
    Canvas *c = find_canvas(id);
    HWND target = (HWND)handle;
    RECT r;
    if (!c || c->drawing || !c->bitmap || !target || c->window==target ||
        GetWindowThreadProcessId(target,NULL)!=GetCurrentThreadId() ||
        !(GetWindowLongPtrW(target,GWL_EXSTYLE)&WS_EX_LAYERED) ||
        !GetClientRect(target,&r) || r.right!=c->width || r.bottom!=c->height) return false;
    return layered_frame(c,target);
}

bool xf_end(size_t id, size_t handle) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing) return false;
    c->drawing = false;
    bool balanced = c->clips == 0;
    clear_clips(c);
    if (FAILED(ID2D1DCRenderTarget_EndDraw(c->target, NULL, NULL)) ||
        !balanced || c->window != (HWND)handle || !IsWindow(c->window)) return false;
    if (GetWindowLongPtrW(c->window, GWL_EXSTYLE) & WS_EX_LAYERED) return layered_frame(c,c->window);
    HDC dest = GetDC(c->window);
    if (!dest) return false;
    BOOL ok = BitBlt(dest, 0, 0, c->width, c->height, c->dc, 0, 0, SRCCOPY);
    ReleaseDC(c->window, dest);
    return ok != 0;
}
