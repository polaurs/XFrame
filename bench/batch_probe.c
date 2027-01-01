// Real device and draw calls, no desktop capture. The correctness run uses
// pipeline statistics and staging readback. The timing run has neither.
#include "../tests/gpu_probe.c"
#include <inttypes.h>

bool xf_equal_models(size_t id, size_t a, size_t b, uint32_t count) {
    Gpu *d = device_for(id);
    Resource *x = lookup(d, a, BATCH), *y = lookup(d, b, BATCH);
    if (!x || !y || a == b) return false;
    Batch *left = x->vertices.batch, *right = y->vertices.batch;
    return left->count == count && right->count == count &&
           !memcmp(left->models, right->models, count * sizeof(Affine));
}

static bool grid_pixel(UINT frame, UINT x, UINT y, UINT width, UINT height, const uint8_t *pixel) {
    static const uint8_t bg[] = {17, 34, 51, 255};
    static const uint8_t texels[][4] = {
        {255,49,96,255}, {254,193,90,211}, {11,204,180,156}, {65,134,251,7}
    };
    if (width != 1024 || height != 1024) return false;
    UINT index = (y / 8) * 128 + x / 8;
    UINT left = 1 + 2 * (frame % 2), px = x % 8, py = y % 8;
    if (index >= frame / 2 || px < left || px >= left + 4 || py < 2 || py >= 6)
        return !memcmp(pixel, bg, 4);
    bool right = px >= left + 2, bottom = py >= 4;
    UINT uv = index % 2 ? 2 * right + !bottom : 2 * bottom + right;
    return !memcmp(pixel, texels[uv], 4);
}

bool xf_check_prefix(size_t id, uint32_t count, size_t uploads) {
    Gpu *d = device_for(id);
    return d && d->drawing && d->draw_calls == (count != 0) && d->constant_bytes == 64 * d->draw_calls
        && d->vertex_count == count * 6 && d->stream_bytes == uploads
        && readback(d, count * 2, NULL, grid_pixel);
}

bool xf_watch_batch(size_t id, size_t batch, size_t shader) {
    Gpu *d = device_for(id);
    Resource *r = lookup(d, batch, BATCH), *s = lookup(d, shader, SHADER);
    if (!r || !s || !isolated(id)) return false;
    Batch *b = r->vertices.batch;
    ID3D11DeviceChild *objects[] = {
        (ID3D11DeviceChild *)r->vertices.buffer, (ID3D11DeviceChild *)b->merged.buffer,
        (ID3D11DeviceChild *)b->instances.buffer, (ID3D11DeviceChild *)s->program.vs,
        (ID3D11DeviceChild *)s->program.layout, (ID3D11DeviceChild *)s->program.ps,
        (ID3D11DeviceChild *)s->program.instance_vs, (ID3D11DeviceChild *)s->program.instance_layout
    };
    for (size_t i = 0; i < sizeof objects / sizeof *objects; ++i)
        if (!objects[i] || !track(objects[i])) return false;
    return InterlockedCompareExchange(&live, 0, 0) == attached;
}

bool xf_batch_clean(void) {
    return resources_released(8);
}

static ID3D11Query *span, *first, *last, *stats;
static LARGE_INTEGER frequency, prepare, prepared, submitted;
static bool measure;

// Check every lane on unaligned input. Compare against the portable path
// with both signs of zero, subnormal, finite, infinity and NaN bit patterns.
static bool matrix_checks(void) {
    const uint32_t values[] = {0, 1, 0x007fffff, 0x00800000, 0x3f800000, 0x7f7fffff,
                               0x7f800000, 0x7f800001, 0x7fc00000, 0x7fffffff};
    uint8_t bytes[65] = {0};
    float out[16];
    if (read_matrix(out, NULL, 64) || read_matrix(out, bytes, 63)) return false;
    for (int lane = 0; lane < 16; ++lane) {
        for (size_t i = 0; i < sizeof values / sizeof *values; ++i) {
            for (uint32_t sign = 0; sign < 2; ++sign) {
                uint32_t bits = values[i] | (sign << 31);
                float x;
                memcpy(&x, &bits, 4);
                memcpy(bytes + 1 + lane * 4, &bits, 4);
                bool ok = read_matrix(out, bytes + 1, 64);
                if (ok != !!isfinite(x) || (ok && memcmp(out, bytes + 1, 64))) return false;
            }
        }
        memset(bytes + 1 + lane * 4, 0, 4);
    }
    return true;
}

static bool query_create(Gpu *d, D3D11_QUERY kind, ID3D11Query **out) {
    D3D11_QUERY_DESC desc = {.Query = kind};
    return checked("query", ID3D11Device_CreateQuery(d->device, &desc, out));
}

bool xf_batch_setup(size_t id, bool timed) {
    Gpu *d = device_for(id);
    measure = timed;
    if (!d) return false;
    if (!timed) return matrix_checks() && query_create(d, D3D11_QUERY_PIPELINE_STATISTICS, &stats);
    if (!QueryPerformanceFrequency(&frequency) || !frequency.QuadPart) return false;
    printf("qpc %lld\n", (long long)frequency.QuadPart);
    return query_create(d, D3D11_QUERY_TIMESTAMP_DISJOINT, &span)
        && query_create(d, D3D11_QUERY_TIMESTAMP, &first)
        && query_create(d, D3D11_QUERY_TIMESTAMP, &last);
}

void xf_batch_stop(void) {
    if (stats) ID3D11Query_Release(stats);
    if (first) ID3D11Query_Release(first);
    if (last) ID3D11Query_Release(last);
    if (span) ID3D11Query_Release(span);
}

static void query_start(Gpu *d, ID3D11Query *q) {
    ID3D11DeviceContext_Begin(d->context, (ID3D11Asynchronous *)q);
}

static void query_end(Gpu *d, ID3D11Query *q) {
    ID3D11DeviceContext_End(d->context, (ID3D11Asynchronous *)q);
}

static bool query_read(Gpu *d, ID3D11Query *q, void *out, UINT size) {
    ULONGLONG start = GetTickCount64();
    for (;;) {
        HRESULT hr = ID3D11DeviceContext_GetData(d->context, (ID3D11Asynchronous *)q,
                                                 out, size, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK) return true;
        if (hr != S_FALSE || GetTickCount64() - start > 5000) return false;
        SwitchToThread();
    }
}

void xf_batch_prepare(void) {
    if (measure) QueryPerformanceCounter(&prepare);
}

void xf_batch_start(size_t id) {
    Gpu *d = device_for(id);
    if (!measure) { query_start(d, stats); return; }
    QueryPerformanceCounter(&prepared);
    query_start(d, span);
    query_end(d, first);
    QueryPerformanceCounter(&submitted);
}

bool xf_batch_finish(size_t id, uint32_t count, uint32_t mode, uint32_t step,
                     bool dynamic, uint32_t round) {
    LARGE_INTEGER done = {0};
    if (measure) QueryPerformanceCounter(&done);
    Gpu *d = device_for(id);
    if (!d || !d->drawing) return false;
    if (measure) {
        query_end(d, last);
        query_end(d, span);
    } else query_end(d, stats);
    uint64_t calls = mode == INDIVIDUAL ? count : 1;
    uint64_t bytes = mode == INDIVIDUAL || (!dynamic && round) ? 0
                   : (uint64_t)count * (mode == INSTANCED ? 48 : 120);
    if (d->draw_calls != calls || d->constant_bytes != 64 * calls ||
        d->stream_bytes != bytes || d->vertex_count != count * 6) {
        fprintf(stderr, "bad counters %u %u %u: %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
                count, mode, round, d->draw_calls, d->constant_bytes, d->stream_bytes, d->vertex_count);
        return false;
    }
    if (!measure) {
        D3D11_QUERY_DATA_PIPELINE_STATISTICS pipeline;
        if (!readback(d, count * 2 + step, NULL, grid_pixel)
            || !query_read(d, stats, &pipeline, sizeof pipeline)
            || pipeline.IAVertices != count * 6 || pipeline.IAPrimitives != count * 2) return false;
        printf("checked %u %d %u %u %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
               count, dynamic, round, mode, d->draw_calls, d->constant_bytes, d->stream_bytes);
        return true;
    }
    // This is not a throughput/FPS test. Present once without vsync and drain
    // each query outside both timed intervals, before reusing it.
    d->drawing = false;
    if (!checked("benchmark present", IDXGISwapChain_Present(d->chain, 0, 0))) return false;
    ID3D11DeviceContext_Flush(d->context);
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT interval;
    UINT64 a, b;
    if (!query_read(d, span, &interval, sizeof interval)
        || !query_read(d, first, &a, sizeof a) || !query_read(d, last, &b, sizeof b)) return false;
    bool valid = !interval.Disjoint && interval.Frequency && b >= a;
    printf("sample %u %d %u %u %lld %lld %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n",
           count, dynamic, round, mode, (long long)(prepared.QuadPart - prepare.QuadPart),
           (long long)(done.QuadPart - submitted.QuadPart), (uint64_t)(valid ? b - a : 0),
           (uint64_t)(valid ? interval.Frequency : 0), d->draw_calls, d->constant_bytes, d->stream_bytes);
    return true;
}
