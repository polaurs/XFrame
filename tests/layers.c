#include "../src/win/graphics.c"

bool same_frame(size_t id, const uint8_t *pixels) {
    uint32_t w=0,h=0;
    return pixels && pixels==xf_frame(id,&w,&h) && w==320 && h==180;
}

bool verify_surface(size_t id) {
    Canvas *c = find_canvas(id);
    DIBSECTION info;
    GdiFlush();
    if (!c || c->drawing || c->frame_opacity!=128 || c->width != 320 || c->height != 180 ||
        !GetObjectW(c->bitmap,sizeof info,&info)) return false;
    LONG_PTR styles = GetWindowLongPtrW(c->window,GWL_EXSTYLE);
    LONG_PTR wanted = WS_EX_LAYERED|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE;
    if ((styles & wanted)!=wanted || (styles & WS_EX_TRANSPARENT)) return false;
    const DWORD *px = info.dsBm.bmBits;
    if (px[0] != 0 || (px[20*320+24]>>24) < 125 || (px[20*320+24]>>24) > 130 ||
        px[20*320+70] || px[20*320+120] != 0xff00ff00u) return false;
    unsigned green = 0, white = 0;
    for (int y=80; y<140; ++y) for (int x=4; x<300; ++x) {
        DWORD p = px[y*320+x];
        if (((p>>8)&255) > 180) {
            if ((p&255) < 20) ++green; else ++white;
        }
    }
    if (green<=20 || white<=20 || xf_overlay_mirror(id,0) ||
        xf_overlay_mirror(id,(size_t)c->window)) return false;
    HWND peer=CreateWindowExW(WS_EX_LAYERED|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,L"STATIC",L"",
        WS_POPUP,0,0,319,180,NULL,NULL,GetModuleHandleW(NULL),NULL);
    if (!peer) return false;
    bool ok=!xf_overlay_mirror(id,(size_t)peer) &&
        SetWindowPos(peer,NULL,0,0,320,180,SWP_NOZORDER|SWP_NOACTIVATE) &&
        xf_overlay_mirror(id,(size_t)peer) && !IsWindowVisible(peer);
    DestroyWindow(peer);
    return ok;
}

bool default_opacity(size_t id) {
    Canvas *c=find_canvas(id);
    return c && c->drawing && c->frame_opacity==255 && !xf_overlay_opacity(id,NAN);
}
