// Replace only the final present in this test build. The application uses
// the ordinary XFrame API and contains no capture hooks.
#define xf_gpu_end present_tiles
#include "gpu_probe.c"
#undef xf_gpu_end

bool xf_gpu_end(size_t id, size_t hwnd) {
    Gpu *d = device_for(id);
    static const char *paths[] = {"instanced.rgba", "individual.rgba", "merged.rgba"};
    static const UINT uploads[] = {2560 * 48, 0, 2560 * 120};
    if (!d || frames >= 3 || d->vertex_count != 6 * 2560 || d->stream_bytes != uploads[frames]
        || d->draw_calls != (frames == 1 ? 2560 : 1) || d->constant_bytes != 64 * d->draw_calls) return false;
    FILE *file = fopen(paths[frames], "wb");
    if (!file) return false;
    bool ok = readback(d, 0, file, NULL);
    if (fclose(file) != 0 || !ok || !present_tiles(id, hwnd)) return false;
    ++frames;
    if (!IsWindowVisible(d->window)) return true;
    if (frames < 3) {
        return PostMessageW(d->window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(20, 20))
            && PostMessageW(d->window, WM_LBUTTONUP, 0, MAKELPARAM(20, 20));
    }
    return PostMessageW(d->window, WM_KEYDOWN, VK_ESCAPE, 1)
        && PostMessageW(d->window, WM_KEYUP, VK_ESCAPE, 0xc0000001);
}
