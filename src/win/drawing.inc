// Extra drawing commands on the canvas owned by graphics.c. All coordinates
// are logical pixels. Colors are sRGB; coverage is an independent scalar.
static bool coverage(float a) { return a >= 0 && a <= 1; }

static ID2D1Brush *paint(Canvas *c, uint32_t rgb, float alpha) {
    D2D1_COLOR_F value = color(rgb);
    value.a = alpha;
    ID2D1SolidColorBrush_SetColor(c->brush, &value);
    return (ID2D1Brush *)c->brush;
}

bool xf_clip(size_t id, float x, float y, float w, float h) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || c->clips == 32) return false;
    D2D1_RECT_F r = {x,y,x+w,y+h};
    ID2D1DCRenderTarget_PushAxisAlignedClip(c->target, &r, D2D1_ANTIALIAS_MODE_ALIASED);
    c->rounded[c->clips++] = false;
    return true;
}

bool xf_round_clip(size_t id, float x, float y, float w, float h, float radius) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || c->clips == 32 || !isfinite(radius) || radius < 0) return false;
    if (!radius) return xf_clip(id,x,y,w,h);
    radius = fminf(radius, fminf(w,h)*0.5f);
    D2D1_ROUNDED_RECT rect = {{x,y,x+w,y+h},radius,radius};
    ID2D1RoundedRectangleGeometry *mask = NULL;
    if (FAILED(ID2D1Factory_CreateRoundedRectangleGeometry(c->d2d,&rect,&mask))) return false;
    D2D1_LAYER_PARAMETERS params = {0};
    params.contentBounds = rect.rect;
    params.geometricMask = (ID2D1Geometry *)mask;
    params.maskTransform.m11 = params.maskTransform.m22 = params.opacity = 1;
    ID2D1DCRenderTarget_PushLayer(c->target,&params,NULL);
    ID2D1RoundedRectangleGeometry_Release(mask);
    c->rounded[c->clips++] = true;
    return true;
}

bool xf_pop(size_t id) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !c->clips) return false;
    pop_clip(c);
    return true;
}

bool xf_rect(size_t id, float x, float y, float w, float h, float r, float stroke,
             uint32_t rgb, float alpha) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || !isfinite(r) || r < 0 ||
        !isfinite(stroke) || stroke < 0 || !coverage(alpha)) return false;
    r = fminf(r, fminf(w,h)*0.5f);
    D2D1_ROUNDED_RECT rect = {{x,y,x+w,y+h},r,r};
    ID2D1Brush *brush = paint(c,rgb,alpha);
    if (stroke == 0) ID2D1DCRenderTarget_FillRoundedRectangle(c->target, &rect, brush);
    else ID2D1DCRenderTarget_DrawRoundedRectangle(c->target, &rect, brush, stroke, NULL);
    return true;
}

bool xf_line(size_t id, float x, float y, float x2, float y2, float stroke, uint32_t rgb, float alpha) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !isfinite(x) || !isfinite(y) || !isfinite(x2) || !isfinite(y2) ||
        !isfinite(stroke) || stroke <= 0 || !coverage(alpha)) return false;
    D2D1_POINT_2F a = {x,y}, b = {x2,y2};
    ID2D1DCRenderTarget_DrawLine(c->target, a, b, paint(c,rgb,alpha), stroke, NULL);
    return true;
}

bool xf_oval(size_t id, float x, float y, float rx, float ry, float stroke, uint32_t rgb, float alpha) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,rx,ry) || !coverage(alpha) || !isfinite(stroke) || stroke < 0) return false;
    D2D1_ELLIPSE ellipse = {{x,y},rx,ry};
    ID2D1Brush *brush = paint(c,rgb,alpha);
    if (stroke == 0) ID2D1DCRenderTarget_FillEllipse(c->target, &ellipse, brush);
    else ID2D1DCRenderTarget_DrawEllipse(c->target, &ellipse, brush, stroke, NULL);
    return true;
}

// Coordinates are interleaved x/y pairs. Build one geometry per path so that
// rounded vertices, joints and sub-pixel coverage share a single rasterization.
typedef struct { const float *data; size_t len; } FloatSpan;
bool xf_path(size_t id, FloatSpan xy, size_t count, bool closed, float stroke, uint32_t rgb, float alpha) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !isfinite(stroke) || stroke < 0 || !coverage(alpha) ||
        !xy.data || count < 2 || count > 65536 || count > xy.len/2 ||
        (stroke == 0 && (!closed || count < 3))) return false;
    for (size_t i = 0; i < count*2; ++i) if (!isfinite(xy.data[i])) return false;
    ID2D1PathGeometry *path = NULL;
    ID2D1GeometrySink *sink = NULL;
    if (FAILED(ID2D1Factory_CreatePathGeometry(c->d2d,&path))) return false;
    HRESULT result = ID2D1PathGeometry_Open(path,&sink);
    if (SUCCEEDED(result)) {
        D2D1_POINT_2F point = {xy.data[0],xy.data[1]};
        ID2D1GeometrySink_BeginFigure(sink,point,stroke == 0 ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        for (size_t i = 1; i < count; ++i) {
            point = (D2D1_POINT_2F){xy.data[2*i],xy.data[2*i+1]};
            ID2D1GeometrySink_AddLine(sink,point);
        }
        ID2D1GeometrySink_EndFigure(sink,closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        result = ID2D1GeometrySink_Close(sink);
        ID2D1GeometrySink_Release(sink);
    }
    if (SUCCEEDED(result)) {
        ID2D1Brush *brush = paint(c,rgb,alpha);
        if (stroke == 0) ID2D1DCRenderTarget_FillGeometry(c->target,(ID2D1Geometry *)path,brush,NULL);
        else ID2D1DCRenderTarget_DrawGeometry(c->target,(ID2D1Geometry *)path,brush,stroke,NULL);
    }
    ID2D1PathGeometry_Release(path);
    return SUCCEEDED(result);
}

// Two-stop gradients. A radial gradient fades to transparent within an ellipse.
bool xf_gradient(size_t id, float x, float y, float w, float h, float r,
                 uint32_t start, uint32_t end, float alpha, bool radial) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || !coverage(alpha) || !isfinite(r) || r < 0) return false;
    D2D1_GRADIENT_STOP stops[] = {{0.f,color(start)}, {1.f,color(end)}};
    stops[0].color.a = alpha;
    stops[1].color.a = radial ? 0 : alpha;
    ID2D1GradientStopCollection *list = NULL;
    ID2D1RenderTarget *target = (ID2D1RenderTarget *)c->target;
    HRESULT hr = target->lpVtbl->CreateGradientStopCollection(target, stops, 2, D2D1_GAMMA_2_2,
                                                             D2D1_EXTEND_MODE_CLAMP, &list);
    if (FAILED(hr)) return false;
    if (radial) {
        D2D1_RADIAL_GRADIENT_BRUSH_PROPERTIES props = {{x,y},{0,0},w,h};
        ID2D1RadialGradientBrush *brush = NULL;
        hr = ID2D1DCRenderTarget_CreateRadialGradientBrush(c->target, &props, NULL, list, &brush);
        if (SUCCEEDED(hr)) {
            D2D1_ELLIPSE ellipse = {{x,y},w,h};
            ID2D1DCRenderTarget_FillEllipse(c->target, &ellipse, (ID2D1Brush *)brush);
            ID2D1RadialGradientBrush_Release(brush);
        }
    } else {
        D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props = {{x,y},{x+w,y+h}};
        ID2D1LinearGradientBrush *brush = NULL;
        hr = ID2D1DCRenderTarget_CreateLinearGradientBrush(c->target, &props, NULL, list, &brush);
        if (SUCCEEDED(hr)) {
            r = fminf(r, fminf(w,h)*0.5f);
            D2D1_ROUNDED_RECT box = {{x,y,x+w,y+h},r,r};
            ID2D1DCRenderTarget_FillRoundedRectangle(c->target, &box, (ID2D1Brush *)brush);
            ID2D1LinearGradientBrush_Release(brush);
        }
    }
    ID2D1GradientStopCollection_Release(list);
    return SUCCEEDED(hr);
}

static Layout *layout(Canvas *c, Text text, float size, unsigned face, float height) {
    if (text.len == 0 || !text.data || text.len > 16384 || !isfinite(size) || size <= 0 ||
        !isfinite(height) || height <= 0) return NULL;
    size_t bytes = sizeof(uint16_t) * text.len;
    for (unsigned i = 0; i < LAYOUT_COUNT; ++i) {
        Layout *l = c->layouts + i;
        if (l->len == text.len && l->size == size && l->height == height && l->face == face &&
            !memcmp(l->text, text.data, bytes)) return l;
    }
    IDWriteTextFormat *format = font(c, size, face);
    IDWriteTextLayout *run = NULL;
    if (!format || FAILED(IDWriteFactory_CreateTextLayout(c->write, (const WCHAR *)text.data,
            (UINT32)text.len, format, 1048576.f, height, &run))) return NULL;
    DWRITE_TEXT_METRICS m;
    uint16_t *copy = malloc(bytes);
    if (!copy || FAILED(IDWriteTextLayout_GetMetrics(run, &m))) {
        IDWriteTextLayout_Release(run);
        free(copy);
        return NULL;
    }
    memcpy(copy, text.data, bytes);
    Layout *l = c->layouts + (c->replace_layout++ % LAYOUT_COUNT);
    if (l->run) IDWriteTextLayout_Release(l->run);
    free(l->text);
    *l = (Layout){run,copy,text.len,size,height,m.widthIncludingTrailingWhitespace,face};
    return l;
}

float xf_measure(size_t id, Text text, float size, unsigned face) {
    Canvas *c = find_canvas(id);
    Layout *l = c ? layout(c,text,size,face,2*size) : NULL;
    return l ? l->width : 0;
}

// Fractional UTF-16 offset, resolved through the shaped cluster instead of
// multiplying character count by an average glyph width.
static float caret(Layout *l, float pos) {
    if (pos <= 0) return 0;
    if (pos >= (float)l->len) return l->width;
    DWRITE_HIT_TEST_METRICS m;
    float x,y;
    if (FAILED(IDWriteTextLayout_HitTestTextPosition(l->run, (UINT32)pos, FALSE, &x, &y, &m))) return 0;
    return x + m.width * (pos - m.textPosition) / (m.length ? m.length : 1);
}

bool xf_label(size_t id, Text text, float x, float y, float w, float h, float size, unsigned style,
              uint32_t rgb, float alpha, uint32_t highlight, float cursor, float scroll) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || !area(x,y,w,h) || !coverage(alpha) || !isfinite(cursor) ||
        !isfinite(scroll) || !isfinite(size) || size <= 0) return false;
    if (!text.len) return true;
    Layout *l = layout(c,text,size,style & 103,h);
    if (!l) return false;
    float lit = caret(l,cursor);
    float offset = 0;
    if (l->width <= w) {
        if (style & 8) offset = (w - l->width) * 0.5f;
        if (style & 16) offset = w - l->width;
    } else {
        float wanted = scroll < 0 ? (lit - w * 0.58f) : scroll;
        offset = -fminf(l->width - w, fmaxf(0,wanted));
    }
    D2D1_POINT_2F start = {x + offset,y};
    if (!xf_clip(id,x,y,w,h)) return false;
    ID2D1DCRenderTarget_DrawTextLayout(c->target, start, l->run, paint(c,rgb,alpha), D2D1_DRAW_TEXT_OPTIONS_NONE);
    if (lit > 0 && lit + offset > 0) {
        D2D1_RECT_F rect = {x,y,fminf(x+w, start.x + lit),y+h};
        ID2D1DCRenderTarget_PushAxisAlignedClip(c->target, &rect, D2D1_ANTIALIAS_MODE_ALIASED);
        ID2D1DCRenderTarget_DrawTextLayout(c->target, start, l->run, paint(c,highlight,alpha), D2D1_DRAW_TEXT_OPTIONS_NONE);
        ID2D1DCRenderTarget_PopAxisAlignedClip(c->target);
    }
    return xf_pop(id);
}

// Four independent image slots per canvas. Input is borrowed BGRA8 premultiplied,
// top-down, tightly packed. CreateBitmap snapshots the buffer before returning.
bool xf_upload(size_t id, unsigned slot, size_t revision, const uint8_t *src,
               size_t bytes, uint32_t width, uint32_t height) {
    Canvas *c = find_canvas(id);
    if (!c || slot >= IMAGE_COUNT || !src || !width || !height || width > 8192 || height > 8192 ||
        bytes < (uint64_t)width * height * 4) return false;
    Image *image = c->images + slot;
    if (revision && image->brush && image->revision == revision &&
        image->width == width && image->height == height) return true;
    ID2D1Bitmap *bitmap = NULL;
    D2D1_BITMAP_PROPERTIES props = {{DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED},96.f,96.f};
    D2D1_SIZE_U dims = {width,height};
    if (FAILED(ID2D1DCRenderTarget_CreateBitmap(c->target,dims,src,width*4,&props,&bitmap))) return false;
    ID2D1BitmapBrush *brush = NULL;
    ID2D1RenderTarget *target = (ID2D1RenderTarget *)c->target;
    HRESULT hr = target->lpVtbl->CreateBitmapBrush(target,bitmap,NULL,NULL,&brush);
    ID2D1Bitmap_Release(bitmap);
    if (FAILED(hr)) return false;
    if (image->brush) ID2D1BitmapBrush_Release(image->brush);
    *image = (Image){brush,width,height,revision};
    return true;
}

bool xf_image(size_t id, unsigned slot, float x, float y, float w, float h, float r, float angle, float alpha) {
    Canvas *c = find_canvas(id);
    if (!c || !c->drawing || slot >= IMAGE_COUNT || !area(x,y,w,h) || !isfinite(r) || r < 0 ||
        !coverage(alpha) || !isfinite(angle)) return false;
    Image *img = c->images + slot;
    if (!img->brush) return false;
    const float zoom = fmaxf(w/img->width,h/img->height);
    float a = cosf(angle)*zoom, b = sinf(angle)*zoom;
    D2D1_MATRIX_3X2_F m = { .m11 = a, .m12 = b, .m21 = -b, .m22 = a,
        .dx = x + (w - img->width*a + img->height*b)*0.5f,
        .dy = y + (h - img->width*b - img->height*a)*0.5f };
    ID2D1BitmapBrush_SetTransform(img->brush,&m);
    ID2D1BitmapBrush_SetOpacity(img->brush,alpha);
    r = fminf(r, fminf(w,h)*0.5f);
    D2D1_ROUNDED_RECT rect = {{x,y,x+w,y+h},r,r};
    ID2D1DCRenderTarget_FillRoundedRectangle(c->target,&rect,(ID2D1Brush *)img->brush);
    return true;
}

// Borrow a read-only view of this canvas, never of the desktop. Valid after end
// and only up to the next begin or close on the owning thread.
const uint8_t *xf_frame(size_t id, uint32_t *width, uint32_t *height) {
    Canvas *c = find_canvas(id);
    DIBSECTION data = {0};
    if (!width || !height || !c || c->drawing || !c->bitmap ||
        GetObjectW(c->bitmap, sizeof(data), &data) != sizeof(data) ||
        data.dsBm.bmWidthBytes != c->width * 4 || !data.dsBm.bmBits) return NULL;
    GdiFlush();
    *width = (uint32_t)c->width;
    *height = (uint32_t)c->height;
    return (const uint8_t *)data.dsBm.bmBits;
}
