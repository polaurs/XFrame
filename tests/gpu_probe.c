/* This test translation unit replaces the ordinary GPU bridge. It reads only
   the application's own back buffer, before the flip. */
#include "../src/win/gpu.c"

static unsigned frames;
static LONG live, attached;

static ULONG STDMETHODCALLTYPE retain(IUnknown *self) {
    (void)self;
    return (ULONG)InterlockedIncrement(&live) + 1;
}

static ULONG STDMETHODCALLTYPE drop(IUnknown *self) {
    (void)self;
    return (ULONG)InterlockedDecrement(&live) + 1;
}

static HRESULT STDMETHODCALLTYPE query(IUnknown *self, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown)) return E_NOINTERFACE;
    *out = self;
    retain(self);
    return S_OK;
}

// D3D retains private interfaces until the *native* objects are destroyed.
// The sentinel itself has one permanent reference for this process.
static IUnknownVtbl methods = {query, retain, drop};
static IUnknown sentinel = {&methods};
static const GUID tag = {0x38bdec98, 0x9237, 0x4ba7, {0x85,0x52,0x02,0xa5,0x68,0x0b,0x6a,0x8d}};

static bool track(ID3D11DeviceChild *child) {
    if (FAILED(ID3D11DeviceChild_SetPrivateDataInterface(child, &tag, &sentinel))) return false;
    ++attached;
    return true;
}

static DWORD WINAPI foreign_thread(void *arg) {
    const size_t id = *(const size_t *)arg;
    if (device_for(id)) return 1;
    xf_gpu_close(id);
    return 0;
}

static bool isolated(size_t id) {
    HANDLE thread = CreateThread(NULL, 0, foreign_thread, &id, 0, NULL);
    if (!thread) return false;
    DWORD code = 1;
    bool ok = WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0
        && GetExitCodeThread(thread, &code) && code == 0;
    CloseHandle(thread);
    return ok && device_for(id);
}

bool xf_probe_watch(size_t id) {
    Gpu *d = device_for(id);
    if (!d || !isolated(id) || !track((ID3D11DeviceChild *)d->matrix) || !track((ID3D11DeviceChild *)d->sampler)
        || !track((ID3D11DeviceChild *)d->depth_state))
        return false;
    for (size_t i = 0; i < BUCKETS; ++i) {
        for (Resource *r = d->resources[i]; r; r = r->next) {
            if (r->kind == VERTICES) {
                if (!track((ID3D11DeviceChild *)r->vertices.buffer)) return false;
            } else if (r->kind == SHADER) {
                if (!track((ID3D11DeviceChild *)r->program.vs)
                    || !track((ID3D11DeviceChild *)r->program.ps)
                    || !track((ID3D11DeviceChild *)r->program.layout)) return false;
            } else if (r->kind == TEXTURE) {
                if (!track((ID3D11DeviceChild *)r->texture.image)
                    || !track((ID3D11DeviceChild *)r->texture.view)) return false;
            }
        }
    }
    return InterlockedCompareExchange(&live, 0, 0) == attached;
}

static bool resources_released(LONG expected) {
    for (int i = 0; i < 200 && InterlockedCompareExchange(&live, 0, 0) != 0; ++i) Sleep(5);
    LONG left = InterlockedCompareExchange(&live, 0, 0);
    printf("tracked %ld live %ld\n", attached, left);
    return !devices && attached == expected && left == 0;
}

bool xf_probe_clean(void) {
    return resources_released(26) && frames == 13;
}

bool xf_probe_adapter(size_t id, bool software) {
    Gpu *d = device_for(id);
    IDXGIDevice *device = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIAdapter1 *info = NULL;
    DXGI_ADAPTER_DESC1 desc;
    char name[512];
    bool ok = d && SUCCEEDED(ID3D11Device_QueryInterface(d->device, &IID_IDXGIDevice, (void **)&device))
        && SUCCEEDED(IDXGIDevice_GetAdapter(device, &adapter))
        && SUCCEEDED(IDXGIAdapter_QueryInterface(adapter, &IID_IDXGIAdapter1, (void **)&info))
        && SUCCEEDED(IDXGIAdapter1_GetDesc1(info, &desc))
        && !!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == software
        && WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof name, NULL, NULL) > 0;
    if (ok) printf("adapter %s %04x:%04x %s\n", software ? "WARP" : "hardware",
                   desc.VendorId, desc.DeviceId, name);
    if (info) IDXGIAdapter1_Release(info);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (device) IDXGIDevice_Release(device);
    return ok;
}

bool xf_probe_minimize(size_t id, bool minimize, bool visible) {
    Gpu *d = device_for(id);
    if (!d || (IsWindowVisible(d->window) != 0) != visible) return false;
    if (visible) {
        ShowWindow(d->window, minimize ? SW_SHOWMINNOACTIVE : SW_SHOWNOACTIVATE);
        return (IsIconic(d->window) != 0) == minimize;
    }
    RECT rect;
    return GetClientRect(d->window, &rect) &&
        PostMessageW(d->window, WM_SIZE, minimize ? SIZE_MINIMIZED : SIZE_RESTORED,
                     minimize ? 0 : MAKELPARAM(rect.right, rect.bottom)) != 0;
}

bool xf_probe_presented(size_t id) {
    Gpu *d = device_for(id);
    return d && d->lastPresent == S_OK;
}

// The full viewport and both half-viewports have even dimensions. No texel
// boundary passes through a pixel center. All four channels must match exactly.
static bool expected(UINT index, UINT x, UINT y, UINT width, UINT height, const uint8_t *pixel) {
    static const uint8_t clear[] = {17, 34, 51, 255};
    static const uint8_t first[4][4] = {
        {233,14,51,255}, {29,188,87,200}, {26,49,227,135}, {255,184,1,0}
    };
    static const uint8_t second[4][4] = {
        {9,67,132,21}, {101,27,208,254}, {196,7,98,71}, {48,241,63,179}
    };
    bool right = x >= width / 2;
    if (!index || (index == 6 && right)) return memcmp(pixel, clear, 4) == 0;
    if (index == 6 || index == 7) {
        width /= 2;
        x %= width;
    }
    bool updated = index >= 2 && index <= 9 && !(index == 7 && right);
    bool mirrored = index >= 3 && index <= 9;
    bool swapped = index >= 4 && index <= 9;
    UINT corner = 2 * (y >= height / 2) + ((x >= width / 2) != mirrored);
    const uint8_t *p = updated ? second[corner] : first[corner];
    return pixel[0] == p[swapped ? 2 : 0] && pixel[1] == p[1]
        && pixel[2] == p[swapped ? 0 : 2] && pixel[3] == p[3];
}

typedef bool (*PixelCheck)(UINT, UINT, UINT, UINT, UINT, const uint8_t *);
static bool readback(Gpu *d, UINT index, FILE *capture, PixelCheck verify) {
    if (!d || !d->drawing || !d->target) return false;
    ID3D11Texture2D *back = NULL, *copy = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(d->chain, 0, &IID_ID3D11Texture2D, (void **)&back))) return false;
    bool ok = false;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(back, &desc);
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.Width != d->width ||
        desc.Height != d->height || desc.SampleDesc.Count != 1) goto done;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(d->device, &desc, NULL, &copy))) goto done;
    ID3D11DeviceContext_CopyResource(d->context, (ID3D11Resource *)copy, (ID3D11Resource *)back);
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(ID3D11DeviceContext_Map(d->context, (ID3D11Resource *)copy,
                                       0, D3D11_MAP_READ, 0, &map))) goto done;
    ok = map.RowPitch >= 4 * desc.Width;
    if (capture) {
        uint32_t size[] = {desc.Width, desc.Height};
        ok = ok && fwrite(size, sizeof size, 1, capture) == 1;
    }
    for (UINT y = 0; y < desc.Height && ok; ++y) {
        const uint8_t *row = (const uint8_t *)map.pData + (size_t)y * map.RowPitch;
        if (capture) {
            ok = fwrite(row, 4, desc.Width, capture) == desc.Width;
            continue;
        }
        for (UINT x = 0; x < desc.Width; ++x) {
            const uint8_t *p = row + 4 * x;
            if (!verify(index, x, y, desc.Width, desc.Height, p)) {
                fprintf(stderr, "frame %u pixel (%u,%u) got %u %u %u %u\n",
                        index, x, y, p[0], p[1], p[2], p[3]);
                ok = false;
                break;
            }
        }
    }
    ID3D11DeviceContext_Unmap(d->context, (ID3D11Resource *)copy, 0);
done:
    if (copy) ID3D11Texture2D_Release(copy);
    ID3D11Texture2D_Release(back);
    return ok;
}

bool xf_probe_frame(size_t id, uint32_t index) {
    Gpu *d = device_for(id);
    UINT width = index == 11 ? 200 : index < 8 ? 328 : 184;
    UINT height = index == 11 ? 120 : index < 8 ? 184 : 328;
    if (!d || index != frames || d->width != width || d->height != height ||
        !readback(d, index, NULL, expected)) return false;
    if (index == 0 || index == 8 || index == 11 || index == 12) {
        if (!track((ID3D11DeviceChild *)d->target) || !track((ID3D11DeviceChild *)d->depth)) return false;
    }
    ++frames;
    printf("frame %u %ux%u ok\n", index, width, height);
    return true;
}

bool xf_probe_capture(size_t id, bool night) {
    Gpu *d = device_for(id);
    if (!d || frames > 1 || night != (frames == 1)) return false;
    ++frames;
    FILE *file = fopen(night ? "night.rgba" : "day.rgba", "wb");
    if (!file) return false;
    bool ok = readback(d, 0, file, NULL);
    if (fclose(file) != 0 || !ok) return false;
    if (!IsWindowVisible(d->window)) return true;
    // Exercise the ordinary application's input path. Only post to our own HWND.
    if (!night) {
        return PostMessageW(d->window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(20, 20))
            && PostMessageW(d->window, WM_LBUTTONUP, 0, MAKELPARAM(20, 20));
    }
    return PostMessageW(d->window, WM_KEYDOWN, VK_ESCAPE, 1)
        && PostMessageW(d->window, WM_KEYUP, VK_ESCAPE, 0xc0000001);
}
