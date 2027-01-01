/* XFrame's optional Windows GPU backend. The window belongs to the caller.
   Resource keys are process-unique and resolved only within the owning device
   on the creating thread. No native addresses escape to application code. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

typedef struct { const float *data; size_t length; } Floats;
typedef struct { const uint8_t *data; size_t length; } Bytes;
typedef struct { const uint16_t *data; size_t length; } Source;

typedef struct {
    ID3D11VertexShader *vs, *instance_vs;
    ID3D11PixelShader *ps;
    ID3D11InputLayout *layout, *instance_layout;
} Program;

// Three affine rows. The homogeneous row [0 0 0 1] never crosses the bus.
typedef struct { float row[3][4]; } Affine;
typedef struct { ID3D11Buffer *buffer; UINT valid; } Stream;
typedef struct {
    float *mesh;
    Affine *models;
    UINT capacity, count;
    Stream merged, instances;
} Batch;

enum { VERTICES = 1, SHADER = 2, TEXTURE = 3, BATCH = 4, BUCKETS = 64 };
enum { INDIVIDUAL, MERGED, INSTANCED };
typedef struct Resource Resource;
struct Resource {
    Resource *next;
    size_t id;
    uint32_t kind;
    union {
        struct { ID3D11Buffer *buffer; UINT count; Batch *batch; } vertices;
        Program program;
        struct { ID3D11Texture2D *image; ID3D11ShaderResourceView *view; UINT width, height; } texture;
    };
};

typedef struct Gpu Gpu;
struct Gpu {
    Gpu *next;
    size_t id;
    HWND window;
    HMODULE d3d, compiler;
    pD3DCompile compile;
    ID3D11Device *device;
    ID3D11DeviceContext *context;
    IDXGISwapChain *chain;
    ID3D11RenderTargetView *target;
    ID3D11DepthStencilView *depth;
    ID3D11DepthStencilState *depth_state;
    ID3D11Buffer *matrix;
    ID3D11SamplerState *sampler;
    UINT width, height;
    bool drawing;
    HRESULT lastPresent;
    uint64_t draw_calls, vertex_count, stream_bytes, constant_bytes;
    char shader_error[2048];
    Resource *resources[BUCKETS];
};

static _Thread_local Gpu *devices;
static LONG64 serial;

static bool checked(const char *what, HRESULT hr) {
    if (SUCCEEDED(hr)) return true;
    fprintf(stderr, "XFrame D3D11 %s failed (0x%08lx)\n", what, (unsigned long)hr);
    return false;
}

static Gpu *device_for(size_t id) {
    for (Gpu *d = devices; d; d = d->next)
        if (d->id == id) return d;
    return NULL;
}

// The XTS adapter resolves the original host token again on each use.
static Gpu *active(size_t id, size_t hwnd) {
    Gpu *d = device_for(id);
    return d && d->window == (HWND)hwnd ? d : NULL;
}

static Resource *lookup(Gpu *d, size_t id, uint32_t kind) {
    if (!d || !id) return NULL;
    for (Resource *r = d->resources[id % BUCKETS]; r; r = r->next)
        if (r->id == id && r->kind == kind) return r;
    return NULL;
}

static size_t publish(Gpu *d, Resource *r) {
    r->id = (size_t)InterlockedIncrement64(&serial);
    Resource **head = &d->resources[r->id % BUCKETS];
    r->next = *head;
    *head = r;
    return r->id;
}

static void discard_program(Program *p) {
    if (p->instance_layout) ID3D11InputLayout_Release(p->instance_layout);
    if (p->instance_vs) ID3D11VertexShader_Release(p->instance_vs);
    if (p->layout) ID3D11InputLayout_Release(p->layout);
    if (p->ps) ID3D11PixelShader_Release(p->ps);
    if (p->vs) ID3D11VertexShader_Release(p->vs);
}

static void discard_batch(Batch *b) {
    if (b->merged.buffer) ID3D11Buffer_Release(b->merged.buffer);
    if (b->instances.buffer) ID3D11Buffer_Release(b->instances.buffer);
    free(b->models);
    free(b->mesh);
    free(b);
}

static void discard_resource(Resource *r) {
    if (r->kind == VERTICES || r->kind == BATCH) {
        if (r->vertices.batch) discard_batch(r->vertices.batch);
        if (r->vertices.buffer) ID3D11Buffer_Release(r->vertices.buffer);
    } else if (r->kind == SHADER) {
        discard_program(&r->program);
    } else if (r->kind == TEXTURE) {
        if (r->texture.view) ID3D11ShaderResourceView_Release(r->texture.view);
        if (r->texture.image) ID3D11Texture2D_Release(r->texture.image);
    }
    free(r);
}

// The immediate context retains bound objects. The next draw binds a full set.
static void unbind(ID3D11DeviceContext *ctx, uint32_t kind) {
    if (kind == VERTICES || kind == BATCH) {
        UINT zero[2] = {0};
        ID3D11Buffer *none[2] = {NULL};
        ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 2, none, zero, zero);
    } else if (kind == SHADER) {
        ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_VSSetShader(ctx, NULL, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, NULL, NULL, 0);
    } else if (kind == TEXTURE) {
        ID3D11ShaderResourceView *none = NULL;
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &none);
    }
}

void xf_gpu_release(size_t id, size_t key, uint32_t kind) {
    Gpu *d = device_for(id);
    if (!d) return;
    Resource **slot = &d->resources[key % BUCKETS];
    while (*slot && (*slot)->id != key) slot = &(*slot)->next;
    if (!*slot || (*slot)->kind != kind) return;
    Resource *r = *slot;
    *slot = r->next;
    unbind(d->context, kind);
    discard_resource(r);
}

static void dispose_gpu(Gpu *d) {
    if (d->context) ID3D11DeviceContext_ClearState(d->context);
    for (size_t i = 0; i < BUCKETS; ++i) {
        while (d->resources[i]) {
            Resource *r = d->resources[i];
            d->resources[i] = r->next;
            discard_resource(r);
        }
    }
    if (d->target) ID3D11RenderTargetView_Release(d->target);
    if (d->depth) ID3D11DepthStencilView_Release(d->depth);
    if (d->depth_state) ID3D11DepthStencilState_Release(d->depth_state);
    if (d->sampler) ID3D11SamplerState_Release(d->sampler);
    if (d->matrix) ID3D11Buffer_Release(d->matrix);
    if (d->chain) IDXGISwapChain_Release(d->chain);
    if (d->context) {
        ID3D11DeviceContext_Flush(d->context);
        ID3D11DeviceContext_Release(d->context);
    }
    if (d->device) ID3D11Device_Release(d->device);
    if (d->compiler) FreeLibrary(d->compiler);
    if (d->d3d) FreeLibrary(d->d3d);
    free(d);
}

void xf_gpu_close(size_t id) {
    Gpu **slot = &devices;
    while (*slot && (*slot)->id != id) slot = &(*slot)->next;
    if (!*slot) return;
    Gpu *d = *slot;
    *slot = d->next;
    dispose_gpu(d);
}

static bool initialize(Gpu *d, bool software) {
    d->d3d = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    d->compiler = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d->d3d || !d->compiler) return false;
    d->compile = (pD3DCompile)GetProcAddress(d->compiler, "D3DCompile");
    PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN create =
        (PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN)GetProcAddress(d->d3d, "D3D11CreateDeviceAndSwapChain");
    if (!create || !d->compile) return false;
    DXGI_SWAP_CHAIN_DESC desc = {
        .BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2,
        .OutputWindow = d->window, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD
    };
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    D3D_DRIVER_TYPE driver = software ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    if (!checked("device and swap chain", create(NULL, driver, NULL, 0, &level, 1,
            D3D11_SDK_VERSION, &desc, &d->chain, &d->device, NULL, &d->context))) return false;
    IDXGIFactory *factory = NULL;
    if (!checked("factory", IDXGISwapChain_GetParent(d->chain, &IID_IDXGIFactory, (void **)&factory)))
        return false;
    HRESULT hr = IDXGIFactory_MakeWindowAssociation(factory, d->window, DXGI_MWA_NO_ALT_ENTER);
    IDXGIFactory_Release(factory);
    D3D11_BUFFER_DESC cb = {.ByteWidth = 64, .Usage = D3D11_USAGE_DEFAULT,
                            .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
    D3D11_DEPTH_STENCIL_DESC depth = {.DepthEnable = TRUE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL,
                                      .DepthFunc = D3D11_COMPARISON_LESS_EQUAL};
    D3D11_SAMPLER_DESC sampler = {
        .Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .MaxAnisotropy = 1,
        .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .ComparisonFunc = D3D11_COMPARISON_NEVER
    };
    return checked("window association", hr)
        && checked("depth state", ID3D11Device_CreateDepthStencilState(d->device, &depth, &d->depth_state))
        && checked("constant buffer", ID3D11Device_CreateBuffer(d->device, &cb, NULL, &d->matrix))
        && checked("sampler", ID3D11Device_CreateSamplerState(d->device, &sampler, &d->sampler));
}

size_t xf_gpu_create(size_t hwnd, bool software) {
    HWND window = (HWND)hwnd;
    if (!window || GetWindowThreadProcessId(window, NULL) != GetCurrentThreadId()) return 0;
    for (Gpu *p = devices; p; p = p->next)
        if (p->window == window) return 0;
    Gpu *d = calloc(1, sizeof *d);
    if (!d) return 0;
    d->window = window;
    if (!initialize(d, software)) { dispose_gpu(d); return 0; }
    d->id = (size_t)InterlockedIncrement64(&serial);
    d->next = devices;
    devices = d;
    return d->id;
}

// The XTS entry points use key zero only for creation. Validate the entire
// replacement before touching the current resource.
size_t xf_gpu_vertices(size_t id, size_t hwnd, size_t key, Floats data) {
    Gpu *d = active(id, hwnd);
    if (!d || !data.data || !data.length || data.length % 15 ||
        data.length > UINT32_MAX / sizeof(float)) return 0;
    Resource *r = lookup(d, key, VERTICES);
    if (key && (!r || data.length != (size_t)r->vertices.count * 5)) return 0;
    for (size_t i = 0; i < data.length; ++i)
        if (!isfinite(data.data[i])) return 0;
    if (key) {
        ID3D11DeviceContext_UpdateSubresource(d->context, (ID3D11Resource *)r->vertices.buffer,
                                             0, NULL, data.data, 0, 0);
        return key;
    }
    r = calloc(1, sizeof *r);
    if (!r) return 0;
    r->kind = VERTICES;
    r->vertices.count = (UINT)(data.length / 5);
    D3D11_BUFFER_DESC desc = {.ByteWidth = (UINT)(data.length * sizeof(float)),
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA init = {.pSysMem = data.data};
    if (!checked("vertices", ID3D11Device_CreateBuffer(d->device, &desc, &init, &r->vertices.buffer))) {
        discard_resource(r);
        return 0;
    }
    return publish(d, r);
}

static bool matches(UINT width, UINT height, Bytes rgba) {
    const UINT limit = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    return rgba.data && width && height && width <= limit && height <= limit
        && rgba.length == (size_t)width * height * 4;
}

size_t xf_gpu_texture(size_t id, size_t hwnd, uint32_t width, uint32_t height, Bytes rgba) {
    Gpu *d = active(id, hwnd);
    if (!d || !matches(width, height, rgba)) return 0;
    Resource *r = calloc(1, sizeof *r);
    if (!r) return 0;
    r->kind = TEXTURE;
    r->texture.width = width;
    r->texture.height = height;
    D3D11_TEXTURE2D_DESC desc = {
        .Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc.Count = 1,
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE
    };
    D3D11_SUBRESOURCE_DATA init = {.pSysMem = rgba.data, .SysMemPitch = width * 4};
    if (!checked("texture", ID3D11Device_CreateTexture2D(d->device, &desc, &init, &r->texture.image))
        || !checked("texture view", ID3D11Device_CreateShaderResourceView(d->device,
                            (ID3D11Resource *)r->texture.image, NULL, &r->texture.view))) {
        discard_resource(r);
        return 0;
    }
    return publish(d, r);
}

bool xf_gpu_update_texture(size_t id, size_t hwnd, size_t key, Bytes rgba) {
    Gpu *d = active(id, hwnd);
    Resource *r = lookup(d, key, TEXTURE);
    if (!r || !matches(r->texture.width, r->texture.height, rgba)) return false;
    ID3D11DeviceContext_UpdateSubresource(d->context, (ID3D11Resource *)r->texture.image,
                                         0, NULL, rgba.data, r->texture.width * 4, 0);
    return true;
}

static bool compile_stage(Gpu *d, const char *code, int length, const char *entry,
                          const char *profile, ID3DBlob **out) {
    ID3DBlob *log = NULL;
    HRESULT hr = d->compile(code, (SIZE_T)length, "XFrame.hlsl", NULL, NULL, entry, profile,
                            D3DCOMPILE_ENABLE_STRICTNESS, 0, out, &log);
    if (FAILED(hr)) {
        size_t n = log ? ID3D10Blob_GetBufferSize(log) : 0;
        if (n > sizeof d->shader_error - 64) n = sizeof d->shader_error - 64;
        const char *detail = n ? (const char *)ID3D10Blob_GetBufferPointer(log) : "";
        snprintf(d->shader_error, sizeof d->shader_error, "%s (0x%08lx) %.*s",
                 entry, (unsigned long)hr, (int)n, detail);
    }
    if (log) ID3D10Blob_Release(log);
    return SUCCEEDED(hr);
}

static bool shader_step(Gpu *d, const char *what, HRESULT hr) {
    if (SUCCEEDED(hr)) return true;
    snprintf(d->shader_error, sizeof d->shader_error, "%s failed (0x%08lx)", what, (unsigned long)hr);
    return false;
}

size_t xf_gpu_shader_error(size_t id, uint8_t *out, size_t capacity) {
    Gpu *d = device_for(id);
    if (!d || !out) return 0;
    size_t n = strlen(d->shader_error);
    if (n > capacity) n = capacity;
    memcpy(out, d->shader_error, n);
    return n;
}

static bool vertex_stage(Gpu *d, const char *code, int n, bool instances,
                         ID3D11VertexShader **shader, ID3D11InputLayout **layout) {
    const D3D11_INPUT_ELEMENT_DESC inputs[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"INSTANCE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"INSTANCE", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"INSTANCE", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1}
    };
    ID3DBlob *vs = NULL;
    bool ok = compile_stage(d, code, n, instances ? "instanceMain" : "vertexMain", "vs_5_0", &vs)
        && shader_step(d, "vertex shader", ID3D11Device_CreateVertexShader(d->device,
            ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, shader))
        && shader_step(d, "input layout", ID3D11Device_CreateInputLayout(d->device, inputs,
            instances ? 5 : 2, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), layout));
    if (vs) ID3D10Blob_Release(vs);
    return ok;
}

static bool build_program(Gpu *d, Source source, Program *p, bool instances) {
    if (!source.data || !source.length || source.length > INT_MAX) return false;
    const WCHAR *text = (const WCHAR *)source.data;
    int count = (int)source.length;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, count, NULL, 0, NULL, NULL);
    if (n <= 0) return false;
    char *code = malloc((size_t)n);
    if (!code) return false;
    ID3DBlob *ps = NULL;
    bool ok = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, count, code, n, NULL, NULL) == n
        && !memchr(code, 0, (size_t)n)
        && vertex_stage(d, code, n, false, &p->vs, &p->layout)
        && (!instances || vertex_stage(d, code, n, true, &p->instance_vs, &p->instance_layout))
        && compile_stage(d, code, n, "pixelMain", "ps_5_0", &ps)
        && shader_step(d, "pixel shader", ID3D11Device_CreatePixelShader(d->device,
            ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &p->ps));
    if (ps) ID3D10Blob_Release(ps);
    free(code);
    return ok;
}

size_t xf_gpu_shader(size_t id, size_t hwnd, size_t key, Source source, bool instances) {
    Gpu *d = active(id, hwnd);
    Resource *current = lookup(d, key, SHADER);
    if (!d || (key && !current)) return 0;
    strcpy(d->shader_error, "Invalid shader source or incompatible shader program");
    Program next = {0};
    if (current) instances = current->program.instance_vs != NULL;
    if (!build_program(d, source, &next, instances)) { discard_program(&next); return 0; }
    d->shader_error[0] = 0;
    if (current) {
        unbind(d->context, SHADER);
        discard_program(&current->program);
        current->program = next;
        return key;
    }
    Resource *r = calloc(1, sizeof *r);
    if (!r) { discard_program(&next); return 0; }
    r->kind = SHADER;
    r->program = next;
    return publish(d, r);
}

static bool resize_target(Gpu *d, UINT width, UINT height) {
    ID3D11DeviceContext_OMSetRenderTargets(d->context, 0, NULL, NULL);
    if (d->target) ID3D11RenderTargetView_Release(d->target);
    d->target = NULL;
    if (d->depth) ID3D11DepthStencilView_Release(d->depth);
    d->depth = NULL;
    if (!checked("resize", IDXGISwapChain_ResizeBuffers(d->chain, 0, width, height,
                                                        DXGI_FORMAT_UNKNOWN, 0))) return false;
    ID3D11Texture2D *back = NULL;
    if (!checked("back buffer", IDXGISwapChain_GetBuffer(d->chain, 0,
                                   &IID_ID3D11Texture2D, (void **)&back))) return false;
    HRESULT hr = ID3D11Device_CreateRenderTargetView(d->device, (ID3D11Resource *)back, NULL, &d->target);
    ID3D11Texture2D_Release(back);
    if (!checked("render target", hr)) return false;
    D3D11_TEXTURE2D_DESC desc = {
        .Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_D32_FLOAT, .SampleDesc.Count = 1,
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_DEPTH_STENCIL
    };
    ID3D11Texture2D *image = NULL;
    if (!checked("depth buffer", ID3D11Device_CreateTexture2D(d->device, &desc, NULL, &image)))
        return false;
    hr = ID3D11Device_CreateDepthStencilView(d->device, (ID3D11Resource *)image, NULL, &d->depth);
    ID3D11Texture2D_Release(image);
    if (!checked("depth view", hr)) return false;
    d->width = width;
    d->height = height;
    return true;
}

bool xf_gpu_begin(size_t id, size_t hwnd, uint32_t rgb) {
    Gpu *d = active(id, hwnd);
    RECT area;
    if (!d || d->drawing || IsIconic(d->window) || !GetClientRect(d->window, &area)
        || area.right <= 0 || area.bottom <= 0) return false;
    UINT width = (UINT)area.right, height = (UINT)area.bottom;
    if ((!d->target || !d->depth || width != d->width || height != d->height)
        && !resize_target(d, width, height)) return false;
    const float color[] = {((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f,
                           (rgb & 255) / 255.f, 1.f};
    D3D11_VIEWPORT viewport = {.Width = (float)width, .Height = (float)height, .MaxDepth = 1};
    ID3D11DeviceContext_RSSetViewports(d->context, 1, &viewport);
    ID3D11DeviceContext_OMSetDepthStencilState(d->context, d->depth_state, 0);
    ID3D11DeviceContext_OMSetRenderTargets(d->context, 1, &d->target, d->depth);
    ID3D11DeviceContext_ClearDepthStencilView(d->context, d->depth, D3D11_CLEAR_DEPTH, 1.f, 0);
    ID3D11DeviceContext_ClearRenderTargetView(d->context, d->target, color);
    d->draw_calls = d->vertex_count = d->stream_bytes = d->constant_bytes = 0;
    d->drawing = true;
    return true;
}

static bool read_matrix(float out[16], const uint8_t *matrix, size_t bytes) {
    if (!matrix || bytes != 64) return false;
    memcpy(out, matrix, 64);
#ifdef __SSE2__
    // All four binary32 exponents in a column must be finite. Testing the
    // bits also rejects signaling NaNs without a floating-point exception.
    const __m128i exponent = _mm_set1_epi32(0x7f800000);
    for (int i = 0; i < 16; i += 4) {
        __m128i column;
        memcpy(&column, out + i, sizeof column);
        __m128i bits = _mm_and_si128(column, exponent);
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(bits, exponent))) return false;
    }
#else
    for (int i = 0; i < 16; ++i)
        if (!isfinite(out[i])) return false;
#endif
    return true;
}

// All three paths bind the shared state once. Clear slot 1 on ordinary draws.
static void bind_mesh(Gpu *d, ID3D11Buffer *mesh, ID3D11Buffer *instances, Program *p,
                      ID3D11ShaderResourceView *image) {
    ID3D11DeviceContext *ctx = d->context;
    const UINT strides[] = {5 * sizeof(float), sizeof(Affine)}, offsets[] = {0, 0};
    ID3D11Buffer *buffers[] = {mesh, instances};
    ID3D11DeviceContext_IASetInputLayout(ctx, instances ? p->instance_layout : p->layout);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 2, buffers, strides, offsets);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &d->matrix);
    ID3D11DeviceContext_VSSetShader(ctx, instances ? p->instance_vs : p->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, p->ps, NULL, 0);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &d->sampler);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &image);
}

static void submit(Gpu *d, const float matrix[16], UINT vertices, UINT instances) {
    ID3D11DeviceContext_UpdateSubresource(d->context, (ID3D11Resource *)d->matrix, 0, NULL, matrix, 0, 0);
    if (instances) ID3D11DeviceContext_DrawInstanced(d->context, vertices, instances, 0, 0);
    else ID3D11DeviceContext_Draw(d->context, vertices, 0);
    ++d->draw_calls;
    d->constant_bytes += 64;
    d->vertex_count += (uint64_t)vertices * (instances ? instances : 1);
}

bool xf_gpu_draw(size_t id, size_t hwnd, size_t vertices, size_t shader, size_t texture,
                 const uint8_t *matrix, size_t bytes) {
    Gpu *d = active(id, hwnd);
    float m[16];
    if (!d || !d->drawing || !read_matrix(m, matrix, bytes)) return false;
    Resource *b = lookup(d, vertices, VERTICES);
    Resource *s = lookup(d, shader, SHADER);
    Resource *t = lookup(d, texture, TEXTURE);
    if (!b || !s || !t) return false;
    bind_mesh(d, b->vertices.buffer, NULL, &s->program, t->texture.view);
    submit(d, m, b->vertices.count, 0);
    return true;
}

size_t xf_gpu_batch(size_t id, size_t hwnd, Floats vertices, uint32_t capacity) {
    Gpu *d = active(id, hwnd);
    if (!d || !capacity || !vertices.length || vertices.length > UINT32_MAX / sizeof(float)
        || capacity > UINT32_MAX / (vertices.length * sizeof(float))) return 0;
    size_t key = xf_gpu_vertices(id, hwnd, 0, vertices);
    Resource *r = lookup(d, key, VERTICES);
    if (!r) return 0;
    Batch *b = calloc(1, sizeof *b);
    size_t mesh_bytes = vertices.length * sizeof(float);
    if (b) {
        b->mesh = malloc(mesh_bytes);
        b->models = malloc(capacity * sizeof(Affine));
    }
    if (!b || !b->mesh || !b->models) {
        if (b) discard_batch(b);
        xf_gpu_release(id, key, VERTICES);
        return 0;
    }
    memcpy(b->mesh, vertices.data, mesh_bytes);
    b->capacity = capacity;
    r->vertices.batch = b;
    r->kind = BATCH;
    return key;
}

bool xf_gpu_set_instance(size_t id, size_t hwnd, size_t key, uint32_t index,
                         const uint8_t *matrix, size_t bytes) {
    Resource *r = lookup(active(id, hwnd), key, BATCH);
    float m[16];
    if (!r || !read_matrix(m, matrix, bytes) || m[3] != 0 || m[7] != 0 || m[11] != 0 || m[15] != 1)
        return false;
    Batch *b = r->vertices.batch;
    if (index > b->count || index >= b->capacity) return false;
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col)
            b->models[index].row[row][col] = m[col * 4 + row];
    if (index == b->count) ++b->count;
    if (index < b->merged.valid) b->merged.valid = index;
    if (index < b->instances.valid) b->instances.valid = index;
    return true;
}

static void expand_mesh(float *out, const Batch *b, UINT vertices, UINT count) {
    for (UINT i = 0; i < count; ++i) {
        const Affine *m = &b->models[i];
        const float *p = b->mesh;
        for (UINT j = 0; j < vertices; ++j, p += 5, out += 5) {
            for (int row = 0; row < 3; ++row) {
                const float *a = m->row[row];
                out[row] = a[0] * p[0] + a[1] * p[1] + a[2] * p[2] + a[3];
            }
            out[3] = p[3];
            out[4] = p[4];
        }
    }
}

// Allocate each stream only if used. WRITE_DISCARD invalidates the whole
// buffer, so refresh the requested prefix even for a single dirty slot.
static bool upload(Gpu *d, Batch *b, UINT vertices, UINT count, bool instanced) {
    Stream *stream = instanced ? &b->instances : &b->merged;
    if (stream->valid >= count) return true;
    UINT stride = instanced ? sizeof(Affine) : vertices * 5 * sizeof(float);
    if (!stream->buffer) {
        D3D11_BUFFER_DESC desc = {.ByteWidth = b->capacity * stride, .Usage = D3D11_USAGE_DYNAMIC,
            .BindFlags = D3D11_BIND_VERTEX_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE};
        if (!checked("batch buffer", ID3D11Device_CreateBuffer(d->device, &desc, NULL, &stream->buffer)))
            return false;
    }
    ID3D11Resource *target = (ID3D11Resource *)stream->buffer;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (!checked("map batch", ID3D11DeviceContext_Map(d->context, target, 0,
                                                       D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    if (instanced) memcpy(mapped.pData, b->models, count * sizeof(Affine));
    else expand_mesh(mapped.pData, b, vertices, count);
    ID3D11DeviceContext_Unmap(d->context, target, 0);
    d->stream_bytes += (uint64_t)count * stride;
    stream->valid = count;
    return true;
}

static void compose(float out[16], const float camera[16], const Affine *model) {
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row)
            out[4 * col + row] = camera[row] * model->row[0][col]
                              + camera[4 + row] * model->row[1][col]
                              + camera[8 + row] * model->row[2][col]
                              + (col == 3 ? camera[12 + row] : 0);
}

bool xf_gpu_draw_batch(size_t id, size_t hwnd, size_t key, size_t shader, size_t texture,
                       const uint8_t *matrix, size_t bytes, uint32_t count, uint32_t mode) {
    Gpu *d = active(id, hwnd);
    float camera[16];
    if (!d || !d->drawing || mode > INSTANCED || !read_matrix(camera, matrix, bytes)) return false;
    Resource *r = lookup(d, key, BATCH);
    Resource *s = lookup(d, shader, SHADER);
    Resource *t = lookup(d, texture, TEXTURE);
    if (!r || !s || !t || (mode == INSTANCED && !s->program.instance_vs)) return false;
    Batch *b = r->vertices.batch;
    if (count > b->count) return false;
    if (!count) return true;
    UINT vertices = r->vertices.count;
    bool instanced = mode == INSTANCED;
    if (mode != INDIVIDUAL && !upload(d, b, vertices, count, instanced)) return false;
    bind_mesh(d, mode == MERGED ? b->merged.buffer : r->vertices.buffer,
              instanced ? b->instances.buffer : NULL, &s->program, t->texture.view);
    if (mode == INDIVIDUAL) {
        for (UINT i = 0; i < count; ++i) {
            float m[16];
            compose(m, camera, &b->models[i]);
            submit(d, m, vertices, 0);
        }
    } else {
        submit(d, camera, instanced ? vertices : vertices * count, instanced ? count : 0);
    }
    return true;
}

bool xf_gpu_end(size_t id, size_t hwnd) {
    Gpu *d = device_for(id);
    if (!d || !d->drawing) return false;
    d->drawing = false;
    if (d->window != (HWND)hwnd || !IsWindow(d->window)) return false;
    d->lastPresent = IDXGISwapChain_Present(d->chain, 1, 0);
    return checked("present", d->lastPresent);
}
