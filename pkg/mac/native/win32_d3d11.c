#if defined(_WIN32)
#include "win32_internal.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <stdio.h>

static const GUID NK_IID_IDXGIDevice = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
static const GUID NK_IID_IDXGIFactory2 = { 0x50c83a1c, 0xe072, 0x4c48, { 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0 } };
static const GUID NK_IID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };

/* Object tags for u64 handles passed across the Blood FFI boundary. */
enum {
    NK_D3D_DEVICE = 1,
    NK_D3D_QUEUE = 2,
    NK_D3D_LIBRARY = 3,
    NK_D3D_PIPELINE = 4,
    NK_D3D_BUFFER = 5,
    NK_D3D_TEXTURE = 6,
    NK_D3D_COMMANDS = 7,
    NK_D3D_PASS = 8,
};

enum {
    NK_PX_COVERAGE = 0,
    NK_PX_COLOR = 1,
    NK_PX_SUMS = 2,
};

enum {
    NK_DRAW_OVER = 0,
    NK_DRAW_ADD = 1,
    NK_DRAW_MAX = 2,
    NK_DRAW_REPLACE = 3,
};

typedef struct NkD3dObj {
    uint32_t kind;
} NkD3dObj;

typedef struct NkD3dDevice {
    NkD3dObj hdr;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    CRITICAL_SECTION lock;
    LONG refs;
    ID3D11SamplerState *samplers[4];
    ID3D11RasterizerState *raster;
    ID3D11DepthStencilState *no_depth;
    ID3D11BlendState *blends[4];
    ID3D11Buffer *cb_frame;  /* b0: 16 bytes */
    ID3D11Buffer *cb_dots;   /* b1: 64 bytes */
    ID3D11Buffer *cb_draw;   /* b2: 32 bytes (uint4 buf_off, uint base_instance, uint3 pad) */
    uint32_t max_tex;
    uint64_t mem_bytes;
    int lost;
} NkD3dDevice;

typedef struct NkD3dQueue {
    NkD3dObj hdr;
    NkD3dDevice *owner;
} NkD3dQueue;

typedef struct NkD3dLibrary {
    NkD3dObj hdr;
    NkD3dDevice *owner;
    char *source;
    size_t source_len;
} NkD3dLibrary;

typedef struct NkD3dPipeline {
    NkD3dObj hdr;
    NkD3dDevice *owner;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    uint32_t blend;
} NkD3dPipeline;

typedef struct NkD3dBuffer {
    NkD3dObj hdr;
    NkD3dDevice *owner;
    ID3D11Buffer *gpu_buf;
    ID3D11ShaderResourceView *srv;
    uint8_t *cpu_data;
    size_t size;
    int dirty;
} NkD3dBuffer;

typedef struct NkD3dTexture {
    NkD3dObj hdr;
    NkD3dDevice *owner;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;
    uint32_t format;
    uint32_t w;
    uint32_t h;
    uint32_t mips;
    uint32_t is_target;
    uint64_t bytes;
    int owned_by_swapchain;
} NkD3dTexture;

typedef struct NkD3dCommands {
    NkD3dObj hdr;
    NkD3dDevice *owner;
    ID3D11Query *done_query;
    uint32_t state; /* 0 working, 1 completed, 2 failed */
    int waited;
    uint64_t start_ns;
    uint64_t end_ns;
} NkD3dCommands;

typedef struct NkD3dPass {
    NkD3dObj hdr;
    NkD3dDevice *owner;
    NkD3dTexture *target;
    NkD3dBuffer *heap_buf;
    uint32_t buf_off[4]; /* slots 1..4 */
    int offsets_dirty;
} NkD3dPass;

/* Window-owned D3D11 swapchain state. */
static NkD3dDevice *g_win_dev = NULL;
static NkD3dQueue *g_win_queue = NULL;
static IDXGISwapChain1 *g_swapchain = NULL;
static NkD3dTexture g_backbuffer;
static uint32_t g_swap_w = 0;
static uint32_t g_swap_h = 0;
static char g_last_err[2048];
static size_t g_last_err_len = 0;

static uint64_t qpc_now_ns(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)freq.QuadPart);
}

static void set_last_err(const char *msg, size_t len) {
    if (!msg || len == 0) {
        g_last_err[0] = 0;
        g_last_err_len = 0;
        return;
    }
    if (len >= sizeof(g_last_err)) len = sizeof(g_last_err) - 1;
    memcpy(g_last_err, msg, len);
    g_last_err[len] = 0;
    g_last_err_len = len;
}

static DXGI_FORMAT dxgi_format_of(uint32_t format) {
    switch (format) {
        case NK_PX_COVERAGE: return DXGI_FORMAT_R8_UNORM;
        case NK_PX_SUMS: return DXGI_FORMAT_R16_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

static uint32_t pixel_bytes_of(uint32_t format) {
    switch (format) {
        case NK_PX_COVERAGE: return 1;
        case NK_PX_SUMS: return 2;
        default: return 4;
    }
}

static void dev_addref(NkD3dDevice *d) {
    if (d) InterlockedIncrement(&d->refs);
}

static void dev_release(NkD3dDevice *d) {
    if (!d) return;
    if (InterlockedDecrement(&d->refs) != 0) return;
    for (int i = 0; i < 4; i++) {
        if (d->samplers[i]) ID3D11SamplerState_Release(d->samplers[i]);
        if (d->blends[i]) ID3D11BlendState_Release(d->blends[i]);
    }
    if (d->raster) ID3D11RasterizerState_Release(d->raster);
    if (d->no_depth) ID3D11DepthStencilState_Release(d->no_depth);
    if (d->cb_frame) ID3D11Buffer_Release(d->cb_frame);
    if (d->cb_dots) ID3D11Buffer_Release(d->cb_dots);
    if (d->cb_draw) ID3D11Buffer_Release(d->cb_draw);
    if (d->ctx) ID3D11DeviceContext_Release(d->ctx);
    if (d->dev) ID3D11Device_Release(d->dev);
    DeleteCriticalSection(&d->lock);
    free(d);
}

static ID3D11Buffer *make_cb(ID3D11Device *dev, UINT bytes) {
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = (bytes + 15u) & ~15u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *buf = NULL;
    if (FAILED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &buf))) return NULL;
    return buf;
}

static void write_cb(ID3D11DeviceContext *ctx, ID3D11Buffer *cb, const void *data, size_t bytes) {
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        memcpy(map.pData, data, bytes);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb, 0);
    }
}

static NkD3dDevice *create_d3d_device(void) {
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    HRESULT hr = D3D11CreateDevice(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags,
        levels, 4, D3D11_SDK_VERSION, &dev, &got, &ctx
    );
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            NULL, D3D_DRIVER_TYPE_WARP, NULL, flags,
            levels, 4, D3D11_SDK_VERSION, &dev, &got, &ctx
        );
    }
    if (FAILED(hr) || !dev || !ctx) {
        if (ctx) ID3D11DeviceContext_Release(ctx);
        if (dev) ID3D11Device_Release(dev);
        return NULL;
    }

    NkD3dDevice *d = (NkD3dDevice *)calloc(1, sizeof(*d));
    if (!d) {
        ID3D11DeviceContext_Release(ctx);
        ID3D11Device_Release(dev);
        return NULL;
    }
    d->hdr.kind = NK_D3D_DEVICE;
    d->dev = dev;
    d->ctx = ctx;
    d->refs = 1;
    d->max_tex = got >= D3D_FEATURE_LEVEL_11_0 ? 16384u : 8192u;
    InitializeCriticalSection(&d->lock);

    static const D3D11_TEXTURE_ADDRESS_MODE addr_modes[4] = {
        D3D11_TEXTURE_ADDRESS_CLAMP,
        D3D11_TEXTURE_ADDRESS_WRAP,
        D3D11_TEXTURE_ADDRESS_MIRROR,
        D3D11_TEXTURE_ADDRESS_BORDER,
    };
    for (int i = 0; i < 4; i++) {
        D3D11_SAMPLER_DESC sd;
        memset(&sd, 0, sizeof(sd));
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = addr_modes[i];
        sd.AddressV = addr_modes[i];
        sd.AddressW = addr_modes[i];
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(ID3D11Device_CreateSamplerState(dev, &sd, &d->samplers[i]))) {
            dev_release(d);
            return NULL;
        }
    }

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(ID3D11Device_CreateRasterizerState(dev, &rd, &d->raster))) {
        dev_release(d);
        return NULL;
    }

    D3D11_DEPTH_STENCIL_DESC dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    if (FAILED(ID3D11Device_CreateDepthStencilState(dev, &dsd, &d->no_depth))) {
        dev_release(d);
        return NULL;
    }

    for (uint32_t b = 0; b < 4; b++) {
        D3D11_BLEND_DESC bd;
        memset(&bd, 0, sizeof(bd));
        D3D11_RENDER_TARGET_BLEND_DESC *rt = &bd.RenderTarget[0];
        rt->RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        rt->BlendEnable = (b != NK_DRAW_REPLACE) ? TRUE : FALSE;
        rt->SrcBlend = D3D11_BLEND_ONE;
        rt->SrcBlendAlpha = D3D11_BLEND_ONE;
        rt->DestBlend = (b == NK_DRAW_OVER) ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_ONE;
        rt->DestBlendAlpha = rt->DestBlend;
        rt->BlendOp = (b == NK_DRAW_MAX) ? D3D11_BLEND_OP_MAX : D3D11_BLEND_OP_ADD;
        rt->BlendOpAlpha = rt->BlendOp;
        if (FAILED(ID3D11Device_CreateBlendState(dev, &bd, &d->blends[b]))) {
            dev_release(d);
            return NULL;
        }
    }

    d->cb_frame = make_cb(dev, 16);
    d->cb_dots = make_cb(dev, 64);
    d->cb_draw = make_cb(dev, 32);
    if (!d->cb_frame || !d->cb_dots || !d->cb_draw) {
        dev_release(d);
        return NULL;
    }
    return d;
}

/* ---- Core GPU interface (mirrors pkg/mac/metal.blood) ---- */

uint64_t nk_d3d_new_device(void) {
    NkD3dDevice *d = create_d3d_device();
    return (uint64_t)(uintptr_t)d;
}

uint64_t nk_d3d_new_queue(uint64_t dev_h) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE) return 0;
    NkD3dQueue *q = (NkD3dQueue *)calloc(1, sizeof(*q));
    if (!q) return 0;
    q->hdr.kind = NK_D3D_QUEUE;
    q->owner = d;
    dev_addref(d);
    return (uint64_t)(uintptr_t)q;
}

uint64_t nk_d3d_new_library(uint64_t dev_h, const uint8_t *src, size_t len) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE || !src || len == 0) return 0;
    set_last_err(NULL, 0);
    NkD3dLibrary *lib = (NkD3dLibrary *)calloc(1, sizeof(*lib));
    if (!lib) return 0;
    lib->source = (char *)malloc(len + 1);
    if (!lib->source) {
        free(lib);
        return 0;
    }
    memcpy(lib->source, src, len);
    lib->source[len] = 0;
    lib->source_len = len;
    lib->hdr.kind = NK_D3D_LIBRARY;
    lib->owner = d;
    dev_addref(d);
    return (uint64_t)(uintptr_t)lib;
}

uint32_t nk_d3d_last_error(uint8_t *out, size_t cap) {
    if (!out || cap == 0 || g_last_err_len == 0) return 0;
    size_t n = g_last_err_len < cap ? g_last_err_len : cap;
    memcpy(out, g_last_err, n);
    return (uint32_t)n;
}

uint64_t nk_d3d_new_pipeline(
    uint64_t lib_h,
    const uint8_t *vs_name, size_t vs_len,
    const uint8_t *ps_name, size_t ps_len,
    uint32_t format, uint32_t blend
) {
    (void)format;
    NkD3dLibrary *lib = (NkD3dLibrary *)(uintptr_t)lib_h;
    if (!lib || lib->hdr.kind != NK_D3D_LIBRARY || blend >= 4) return 0;
    if (vs_len == 0 || vs_len >= 128 || ps_len == 0 || ps_len >= 128) return 0;

    char vs_ep[128], ps_ep[128];
    memcpy(vs_ep, vs_name, vs_len); vs_ep[vs_len] = 0;
    memcpy(ps_ep, ps_name, ps_len); ps_ep[ps_len] = 0;

    ID3DBlob *vs_blob = NULL, *ps_blob = NULL, *err_blob = NULL;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;

    HRESULT hr = D3DCompile(lib->source, lib->source_len, "napkin.hlsl", NULL, NULL, vs_ep, "vs_5_0", flags, 0, &vs_blob, &err_blob);
    if (FAILED(hr) || !vs_blob) {
        if (err_blob) {
            set_last_err((const char *)ID3D10Blob_GetBufferPointer(err_blob), ID3D10Blob_GetBufferSize(err_blob));
            ID3D10Blob_Release(err_blob);
        }
        if (vs_blob) ID3D10Blob_Release(vs_blob);
        return 0;
    }
    if (err_blob) { ID3D10Blob_Release(err_blob); err_blob = NULL; }

    hr = D3DCompile(lib->source, lib->source_len, "napkin.hlsl", NULL, NULL, ps_ep, "ps_5_0", flags, 0, &ps_blob, &err_blob);
    if (FAILED(hr) || !ps_blob) {
        if (err_blob) {
            set_last_err((const char *)ID3D10Blob_GetBufferPointer(err_blob), ID3D10Blob_GetBufferSize(err_blob));
            ID3D10Blob_Release(err_blob);
        }
        ID3D10Blob_Release(vs_blob);
        if (ps_blob) ID3D10Blob_Release(ps_blob);
        return 0;
    }
    if (err_blob) ID3D10Blob_Release(err_blob);

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    hr = ID3D11Device_CreateVertexShader(lib->owner->dev, ID3D10Blob_GetBufferPointer(vs_blob), ID3D10Blob_GetBufferSize(vs_blob), NULL, &vs);
    if (SUCCEEDED(hr)) {
        hr = ID3D11Device_CreatePixelShader(lib->owner->dev, ID3D10Blob_GetBufferPointer(ps_blob), ID3D10Blob_GetBufferSize(ps_blob), NULL, &ps);
    }
    ID3D10Blob_Release(vs_blob);
    ID3D10Blob_Release(ps_blob);
    if (FAILED(hr) || !vs || !ps) {
        if (vs) ID3D11VertexShader_Release(vs);
        if (ps) ID3D11PixelShader_Release(ps);
        return 0;
    }

    NkD3dPipeline *p = (NkD3dPipeline *)calloc(1, sizeof(*p));
    if (!p) {
        ID3D11VertexShader_Release(vs);
        ID3D11PixelShader_Release(ps);
        return 0;
    }
    p->hdr.kind = NK_D3D_PIPELINE;
    p->owner = lib->owner;
    dev_addref(p->owner);
    p->vs = vs;
    p->ps = ps;
    p->blend = blend;
    return (uint64_t)(uintptr_t)p;
}

uint64_t nk_d3d_new_buffer(uint64_t dev_h, uint64_t bytes) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE || bytes == 0 || bytes > 0x40000000ULL) return 0;
    size_t aligned = (size_t)((bytes + 15ULL) & ~15ULL);

    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = (UINT)aligned;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

    ID3D11Buffer *gpu_buf = NULL;
    if (FAILED(ID3D11Device_CreateBuffer(d->dev, &bd, NULL, &gpu_buf)) || !gpu_buf) return 0;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx.FirstElement = 0;
    sd.BufferEx.NumElements = (UINT)(aligned / 4);
    sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;

    ID3D11ShaderResourceView *srv = NULL;
    if (FAILED(ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)gpu_buf, &sd, &srv)) || !srv) {
        ID3D11Buffer_Release(gpu_buf);
        return 0;
    }

    uint8_t *cpu_data = (uint8_t *)calloc(1, aligned);
    if (!cpu_data) {
        ID3D11ShaderResourceView_Release(srv);
        ID3D11Buffer_Release(gpu_buf);
        return 0;
    }

    NkD3dBuffer *b = (NkD3dBuffer *)calloc(1, sizeof(*b));
    if (!b) {
        free(cpu_data);
        ID3D11ShaderResourceView_Release(srv);
        ID3D11Buffer_Release(gpu_buf);
        return 0;
    }
    b->hdr.kind = NK_D3D_BUFFER;
    b->owner = d;
    dev_addref(d);
    b->gpu_buf = gpu_buf;
    b->srv = srv;
    b->cpu_data = cpu_data;
    b->size = aligned;
    b->dirty = 1;
    InterlockedExchangeAdd64((volatile LONG64 *)&d->mem_bytes, (LONG64)aligned);
    return (uint64_t)(uintptr_t)b;
}

uint64_t nk_d3d_buffer_addr(uint64_t buf_h) {
    NkD3dBuffer *b = (NkD3dBuffer *)(uintptr_t)buf_h;
    if (!b || b->hdr.kind != NK_D3D_BUFFER) return 0;
    b->dirty = 1;
    return (uint64_t)(uintptr_t)b->cpu_data;
}

uint64_t nk_d3d_buffer_len(uint64_t buf_h) {
    NkD3dBuffer *b = (NkD3dBuffer *)(uintptr_t)buf_h;
    if (!b || b->hdr.kind != NK_D3D_BUFFER) return 0;
    return (uint64_t)b->size;
}

uint64_t nk_d3d_new_texture(uint64_t dev_h, uint32_t format, uint32_t w, uint32_t h, uint32_t mips, uint32_t target) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE) return 0;
    if (w == 0 || h == 0 || w > d->max_tex || h > d->max_tex) return 0;

    DXGI_FORMAT fmt = dxgi_format_of(format);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = mips ? 0 : 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (target || mips) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (mips) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

    ID3D11Texture2D *tex = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &tex)) || !tex) return 0;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Format = fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = (UINT)-1;

    ID3D11ShaderResourceView *srv = NULL;
    if (FAILED(ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)tex, &sd, &srv)) || !srv) {
        ID3D11Texture2D_Release(tex);
        return 0;
    }

    ID3D11RenderTargetView *rtv = NULL;
    if (target) {
        if (FAILED(ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)tex, NULL, &rtv)) || !rtv) {
            ID3D11ShaderResourceView_Release(srv);
            ID3D11Texture2D_Release(tex);
            return 0;
        }
    }

    NkD3dTexture *t = (NkD3dTexture *)calloc(1, sizeof(*t));
    if (!t) {
        if (rtv) ID3D11RenderTargetView_Release(rtv);
        ID3D11ShaderResourceView_Release(srv);
        ID3D11Texture2D_Release(tex);
        return 0;
    }
    t->hdr.kind = NK_D3D_TEXTURE;
    t->owner = d;
    dev_addref(d);
    t->tex = tex;
    t->srv = srv;
    t->rtv = rtv;
    t->format = format;
    t->w = w;
    t->h = h;
    t->mips = mips ? 1 : 0;
    t->is_target = target ? 1 : 0;
    uint64_t bytes = (uint64_t)w * (uint64_t)h * (uint64_t)pixel_bytes_of(format);
    if (mips) bytes = bytes * 4 / 3;
    t->bytes = bytes;
    InterlockedExchangeAdd64((volatile LONG64 *)&d->mem_bytes, (LONG64)bytes);
    return (uint64_t)(uintptr_t)t;
}

uint32_t nk_d3d_write_texture(uint64_t tex_h, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *bytes, size_t len) {
    NkD3dTexture *t = (NkD3dTexture *)(uintptr_t)tex_h;
    if (!t || t->hdr.kind != NK_D3D_TEXTURE || !bytes || t->is_target) return 0;
    uint32_t bpp = pixel_bytes_of(t->format);
    if (w == 0 || h == 0 || (uint64_t)x + w > t->w || (uint64_t)y + h > t->h) return 0;
    if (len < (uint64_t)w * (uint64_t)h * (uint64_t)bpp) return 0;

    D3D11_BOX box = { x, y, 0, x + w, y + h, 1 };
    EnterCriticalSection(&t->owner->lock);
    ID3D11DeviceContext_UpdateSubresource(t->owner->ctx, (ID3D11Resource *)t->tex, 0, &box, bytes, w * bpp, 0);
    LeaveCriticalSection(&t->owner->lock);
    return 1;
}

uint32_t nk_d3d_write_words(uint64_t tex_h, uint32_t w, uint32_t h, const uint32_t *words, size_t count) {
    NkD3dTexture *t = (NkD3dTexture *)(uintptr_t)tex_h;
    if (!t || t->hdr.kind != NK_D3D_TEXTURE || !words || t->is_target) return 0;
    if (pixel_bytes_of(t->format) != 4) return 0;
    if (w == 0 || h == 0 || w > t->w || h > t->h) return 0;
    if (count < (uint64_t)w * (uint64_t)h) return 0;
    return nk_d3d_write_texture(tex_h, 0, 0, w, h, (const uint8_t *)words, count * 4);
}

uint32_t nk_d3d_read_texture(uint64_t tex_h, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, size_t len) {
    NkD3dTexture *t = (NkD3dTexture *)(uintptr_t)tex_h;
    if (!t || t->hdr.kind != NK_D3D_TEXTURE || !out) return 0;
    uint32_t bpp = pixel_bytes_of(t->format);
    if (w == 0 || h == 0 || (uint64_t)x + w > t->w || (uint64_t)y + h > t->h) return 0;
    if (len < (uint64_t)w * (uint64_t)h * (uint64_t)bpp) return 0;

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = dxgi_format_of(t->format);
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D *stage = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(t->owner->dev, &td, NULL, &stage)) || !stage) return 0;

    D3D11_BOX box = { x, y, 0, x + w, y + h, 1 };
    uint32_t ok = 0;
    EnterCriticalSection(&t->owner->lock);
    ID3D11DeviceContext_CopySubresourceRegion(t->owner->ctx, (ID3D11Resource *)stage, 0, 0, 0, 0, (ID3D11Resource *)t->tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(ID3D11DeviceContext_Map(t->owner->ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &map))) {
        size_t row = (size_t)w * (size_t)bpp;
        const uint8_t *src = (const uint8_t *)map.pData;
        for (uint32_t r = 0; r < h; r++) {
            memcpy(out + (size_t)r * row, src + (size_t)r * map.RowPitch, row);
        }
        ID3D11DeviceContext_Unmap(t->owner->ctx, (ID3D11Resource *)stage, 0);
        ok = 1;
    }
    LeaveCriticalSection(&t->owner->lock);
    ID3D11Texture2D_Release(stage);
    return ok;
}

uint32_t nk_d3d_is_lost(uint64_t handle) {
    if (!handle) return 0;
    NkD3dObj *o = (NkD3dObj *)(uintptr_t)handle;
    NkD3dDevice *d = NULL;
    switch (o->kind) {
        case NK_D3D_DEVICE: d = (NkD3dDevice *)o; break;
        case NK_D3D_QUEUE: d = ((NkD3dQueue *)o)->owner; break;
        case NK_D3D_LIBRARY: d = ((NkD3dLibrary *)o)->owner; break;
        case NK_D3D_PIPELINE: d = ((NkD3dPipeline *)o)->owner; break;
        case NK_D3D_BUFFER: d = ((NkD3dBuffer *)o)->owner; break;
        case NK_D3D_TEXTURE: d = ((NkD3dTexture *)o)->owner; break;
        case NK_D3D_COMMANDS: d = ((NkD3dCommands *)o)->owner; break;
        case NK_D3D_PASS: d = ((NkD3dPass *)o)->owner; break;
        default: return 0;
    }
    if (!d) return 0;
    if (d->lost) return 1;
    if (FAILED(ID3D11Device_GetDeviceRemovedReason(d->dev))) {
        d->lost = 1;
        return 1;
    }
    return 0;
}

void nk_d3d_lose(uint64_t dev_h) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE) return;
    d->lost = 1;
}

uint32_t nk_d3d_max_size(uint64_t dev_h) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE) return 0;
    return d->max_tex;
}

uint64_t nk_d3d_memory(uint64_t dev_h) {
    NkD3dDevice *d = (NkD3dDevice *)(uintptr_t)dev_h;
    if (!d || d->hdr.kind != NK_D3D_DEVICE) return 0;
    return d->mem_bytes;
}

uint64_t nk_d3d_new_commands(uint64_t queue_h) {
    NkD3dQueue *q = (NkD3dQueue *)(uintptr_t)queue_h;
    if (!q || q->hdr.kind != NK_D3D_QUEUE) return 0;
    NkD3dCommands *c = (NkD3dCommands *)calloc(1, sizeof(*c));
    if (!c) return 0;
    c->hdr.kind = NK_D3D_COMMANDS;
    c->owner = q->owner;
    dev_addref(c->owner);
    c->state = 0;
    c->start_ns = qpc_now_ns();
    return (uint64_t)(uintptr_t)c;
}

void nk_d3d_make_mips(uint64_t cmd_h, uint64_t tex_h) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    NkD3dTexture *t = (NkD3dTexture *)(uintptr_t)tex_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS || !t || t->hdr.kind != NK_D3D_TEXTURE) return;
    if (!t->mips || !t->srv) return;
    EnterCriticalSection(&c->owner->lock);
    ID3D11DeviceContext_GenerateMips(c->owner->ctx, t->srv);
    LeaveCriticalSection(&c->owner->lock);
}

uint32_t nk_d3d_copy_whole(uint64_t cmd_h, uint64_t from_h, uint64_t to_h) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    NkD3dTexture *a = (NkD3dTexture *)(uintptr_t)from_h;
    NkD3dTexture *b = (NkD3dTexture *)(uintptr_t)to_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS) return 0;
    if (!a || a->hdr.kind != NK_D3D_TEXTURE || !b || b->hdr.kind != NK_D3D_TEXTURE) return 0;
    if (a->w != b->w || a->h != b->h || a->format != b->format) return 0;
    EnterCriticalSection(&c->owner->lock);
    ID3D11DeviceContext_CopyResource(c->owner->ctx, (ID3D11Resource *)b->tex, (ID3D11Resource *)a->tex);
    LeaveCriticalSection(&c->owner->lock);
    return 1;
}

uint64_t nk_d3d_new_pass(
    uint64_t cmd_h, uint64_t target_h, uint32_t clear,
    double r, double g, double b, double a
) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    NkD3dTexture *t = (NkD3dTexture *)(uintptr_t)target_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS || !t || t->hdr.kind != NK_D3D_TEXTURE || !t->rtv) return 0;

    NkD3dPass *pass = (NkD3dPass *)calloc(1, sizeof(*pass));
    if (!pass) return 0;
    pass->hdr.kind = NK_D3D_PASS;
    pass->owner = c->owner;
    pass->target = t;
    pass->offsets_dirty = 1;

    EnterCriticalSection(&c->owner->lock);
    ID3D11DeviceContext *ctx = c->owner->ctx;

    /* Unbind SRVs before setting render target so a previously read texture can become an RTV cleanly. */
    ID3D11ShaderResourceView *null_srvs[5] = { NULL, NULL, NULL, NULL, NULL };
    ID3D11DeviceContext_VSSetShaderResources(ctx, 0, 5, null_srvs);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 5, null_srvs);

    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &t->rtv, NULL);
    if (clear) {
        FLOAT col[4] = { (FLOAT)r, (FLOAT)g, (FLOAT)b, (FLOAT)a };
        ID3D11DeviceContext_ClearRenderTargetView(ctx, t->rtv, col);
    }

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (FLOAT)t->w, (FLOAT)t->h, 0.0f, 1.0f };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(ctx, c->owner->raster);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, c->owner->no_depth, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 4, c->owner->samplers);

    ID3D11Buffer *cbs[3] = { c->owner->cb_frame, c->owner->cb_dots, c->owner->cb_draw };
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 3, cbs);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 3, cbs);
    return (uint64_t)(uintptr_t)pass;
}

void nk_d3d_pipeline(uint64_t pass_h, uint64_t pipe_h) {
    NkD3dPass *pass = (NkD3dPass *)(uintptr_t)pass_h;
    NkD3dPipeline *p = (NkD3dPipeline *)(uintptr_t)pipe_h;
    if (!pass || pass->hdr.kind != NK_D3D_PASS || !p || p->hdr.kind != NK_D3D_PIPELINE) return;
    ID3D11DeviceContext *ctx = pass->owner->ctx;
    ID3D11DeviceContext_VSSetShader(ctx, p->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, p->ps, NULL, 0);
    FLOAT bf[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_OMSetBlendState(ctx, pass->owner->blends[p->blend], bf, 0xFFFFFFFFu);
}

void nk_d3d_buffer(uint64_t pass_h, uint64_t buf_h, uint64_t at, uint32_t slot) {
    NkD3dPass *pass = (NkD3dPass *)(uintptr_t)pass_h;
    NkD3dBuffer *b = (NkD3dBuffer *)(uintptr_t)buf_h;
    if (!pass || pass->hdr.kind != NK_D3D_PASS || !b || b->hdr.kind != NK_D3D_BUFFER) return;
    if (slot < 1 || slot > 4) return;

    if (b->dirty) {
        D3D11_MAPPED_SUBRESOURCE map;
        if (SUCCEEDED(ID3D11DeviceContext_Map(pass->owner->ctx, (ID3D11Resource *)b->gpu_buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            memcpy(map.pData, b->cpu_data, b->size);
            ID3D11DeviceContext_Unmap(pass->owner->ctx, (ID3D11Resource *)b->gpu_buf, 0);
        }
        b->dirty = 0;
    }
    if (pass->heap_buf != b) {
        pass->heap_buf = b;
        ID3D11DeviceContext_VSSetShaderResources(pass->owner->ctx, 4, 1, &b->srv);
        ID3D11DeviceContext_PSSetShaderResources(pass->owner->ctx, 4, 1, &b->srv);
    }
    pass->buf_off[slot - 1] = (uint32_t)at;
    pass->offsets_dirty = 1;
}

void nk_d3d_small(uint64_t pass_h, const uint8_t *bytes, size_t len, uint32_t slot) {
    NkD3dPass *pass = (NkD3dPass *)(uintptr_t)pass_h;
    if (!pass || pass->hdr.kind != NK_D3D_PASS || !bytes || len == 0) return;
    if (slot == 0) {
        uint8_t tmp[16];
        memset(tmp, 0, sizeof(tmp));
        memcpy(tmp, bytes, len < 16 ? len : 16);
        write_cb(pass->owner->ctx, pass->owner->cb_frame, tmp, 16);
    } else if (slot == 5) {
        uint8_t tmp[64];
        memset(tmp, 0, sizeof(tmp));
        memcpy(tmp, bytes, len < 64 ? len : 64);
        write_cb(pass->owner->ctx, pass->owner->cb_dots, tmp, 64);
    }
}

void nk_d3d_texture(uint64_t pass_h, uint64_t tex_h, uint32_t slot) {
    NkD3dPass *pass = (NkD3dPass *)(uintptr_t)pass_h;
    if (!pass || pass->hdr.kind != NK_D3D_PASS || slot > 3) return;
    ID3D11ShaderResourceView *srv = NULL;
    NkD3dTexture *t = (NkD3dTexture *)(uintptr_t)tex_h;
    if (t && t->hdr.kind == NK_D3D_TEXTURE) srv = t->srv;
    ID3D11DeviceContext_PSSetShaderResources(pass->owner->ctx, slot, 1, &srv);
}

void nk_d3d_quads(uint64_t pass_h, uint32_t first, uint32_t count) {
    NkD3dPass *pass = (NkD3dPass *)(uintptr_t)pass_h;
    if (!pass || pass->hdr.kind != NK_D3D_PASS || count == 0) return;
    uint32_t draw_cb[8] = {
        pass->buf_off[0], pass->buf_off[1], pass->buf_off[2], pass->buf_off[3],
        first, 0, 0, 0
    };
    write_cb(pass->owner->ctx, pass->owner->cb_draw, draw_cb, sizeof(draw_cb));
    pass->offsets_dirty = 0;
    ID3D11DeviceContext_DrawInstanced(pass->owner->ctx, 4, count, 0, 0);
}

void nk_d3d_end_pass(uint64_t pass_h) {
    NkD3dPass *pass = (NkD3dPass *)(uintptr_t)pass_h;
    if (!pass || pass->hdr.kind != NK_D3D_PASS) return;
    ID3D11DeviceContext *ctx = pass->owner->ctx;
    ID3D11RenderTargetView *null_rtv = NULL;
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &null_rtv, NULL);
    ID3D11ShaderResourceView *null_srvs[5] = { NULL, NULL, NULL, NULL, NULL };
    ID3D11DeviceContext_VSSetShaderResources(ctx, 0, 5, null_srvs);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 5, null_srvs);
    LeaveCriticalSection(&pass->owner->lock);
    free(pass);
}

void nk_d3d_commit(uint64_t cmd_h) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS) return;
    EnterCriticalSection(&c->owner->lock);
    HRESULT removed = ID3D11Device_GetDeviceRemovedReason(c->owner->dev);
    if (FAILED(removed)) {
        c->state = 2;
        c->waited = 1;
        c->end_ns = qpc_now_ns();
    } else {
        if (!c->done_query) {
            D3D11_QUERY_DESC qd;
            qd.Query = D3D11_QUERY_EVENT;
            qd.MiscFlags = 0;
            ID3D11Device_CreateQuery(c->owner->dev, &qd, &c->done_query);
        }
        if (c->done_query) {
            ID3D11DeviceContext_End(c->owner->ctx, (ID3D11Asynchronous *)c->done_query);
        }
        ID3D11DeviceContext_Flush(c->owner->ctx);
        c->state = 1;
        c->end_ns = qpc_now_ns();
    }
    LeaveCriticalSection(&c->owner->lock);
}

void nk_d3d_wait(uint64_t cmd_h) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS) return;
    if (c->state == 0) nk_d3d_commit(cmd_h);
    if (c->waited || !c->done_query) return;
    for (;;) {
        BOOL done = FALSE;
        EnterCriticalSection(&c->owner->lock);
        HRESULT hr = ID3D11DeviceContext_GetData(c->owner->ctx, (ID3D11Asynchronous *)c->done_query, &done, sizeof(done), 0);
        LeaveCriticalSection(&c->owner->lock);
        if (hr == S_OK && done) break;
        if (hr != S_FALSE) {
            if (FAILED(ID3D11Device_GetDeviceRemovedReason(c->owner->dev))) c->state = 2;
            break;
        }
        SwitchToThread();
    }
    c->end_ns = qpc_now_ns();
    c->waited = 1;
}

uint32_t nk_d3d_state(uint64_t cmd_h) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS) return 2;
    return c->state;
}

uint64_t nk_d3d_time_ns(uint64_t cmd_h) {
    NkD3dCommands *c = (NkD3dCommands *)(uintptr_t)cmd_h;
    if (!c || c->hdr.kind != NK_D3D_COMMANDS || c->end_ns <= c->start_ns) return 0;
    return c->end_ns - c->start_ns;
}

void nk_d3d_free(uint64_t handle) {
    if (!handle) return;
    NkD3dObj *o = (NkD3dObj *)(uintptr_t)handle;
    switch (o->kind) {
        case NK_D3D_DEVICE:
            dev_release((NkD3dDevice *)o);
            break;
        case NK_D3D_QUEUE: {
            NkD3dQueue *q = (NkD3dQueue *)o;
            dev_release(q->owner);
            free(q);
            break;
        }
        case NK_D3D_LIBRARY: {
            NkD3dLibrary *lib = (NkD3dLibrary *)o;
            free(lib->source);
            dev_release(lib->owner);
            free(lib);
            break;
        }
        case NK_D3D_PIPELINE: {
            NkD3dPipeline *p = (NkD3dPipeline *)o;
            if (p->vs) ID3D11VertexShader_Release(p->vs);
            if (p->ps) ID3D11PixelShader_Release(p->ps);
            dev_release(p->owner);
            free(p);
            break;
        }
        case NK_D3D_BUFFER: {
            NkD3dBuffer *b = (NkD3dBuffer *)o;
            InterlockedExchangeAdd64((volatile LONG64 *)&b->owner->mem_bytes, -(LONG64)b->size);
            if (b->srv) ID3D11ShaderResourceView_Release(b->srv);
            if (b->gpu_buf) ID3D11Buffer_Release(b->gpu_buf);
            free(b->cpu_data);
            dev_release(b->owner);
            free(b);
            break;
        }
        case NK_D3D_TEXTURE: {
            NkD3dTexture *t = (NkD3dTexture *)o;
            if (t->owned_by_swapchain) break;
            InterlockedExchangeAdd64((volatile LONG64 *)&t->owner->mem_bytes, -(LONG64)t->bytes);
            if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
            if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
            if (t->tex) ID3D11Texture2D_Release(t->tex);
            dev_release(t->owner);
            free(t);
            break;
        }
        case NK_D3D_COMMANDS: {
            NkD3dCommands *c = (NkD3dCommands *)o;
            if (c->done_query) ID3D11Query_Release(c->done_query);
            dev_release(c->owner);
            free(c);
            break;
        }
        default:
            break;
    }
}

/* ---- Window DXGI swapchain integration ---- */

static void release_backbuffer(void) {
    if (g_backbuffer.rtv) {
        ID3D11RenderTargetView_Release(g_backbuffer.rtv);
        g_backbuffer.rtv = NULL;
    }
    if (g_backbuffer.tex) {
        ID3D11Texture2D_Release(g_backbuffer.tex);
        g_backbuffer.tex = NULL;
    }
}

static int acquire_backbuffer(uint32_t w, uint32_t h) {
    if (!g_swapchain || !g_win_dev) return 0;
    if (g_backbuffer.tex && g_backbuffer.rtv && g_swap_w == w && g_swap_h == h) return 1;

    EnterCriticalSection(&g_win_dev->lock);
    ID3D11RenderTargetView *null_rtv = NULL;
    ID3D11DeviceContext_OMSetRenderTargets(g_win_dev->ctx, 1, &null_rtv, NULL);
    release_backbuffer();

    if (g_swap_w != w || g_swap_h != h) {
        HRESULT hr = IDXGISwapChain1_ResizeBuffers(g_swapchain, 0, w, h, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr)) {
            LeaveCriticalSection(&g_win_dev->lock);
            return 0;
        }
        g_swap_w = w;
        g_swap_h = h;
    }

    ID3D11Texture2D *bb = NULL;
    HRESULT hr = IDXGISwapChain1_GetBuffer(g_swapchain, 0, &NK_IID_ID3D11Texture2D, (void **)&bb);
    if (FAILED(hr) || !bb) {
        LeaveCriticalSection(&g_win_dev->lock);
        return 0;
    }
    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(g_win_dev->dev, (ID3D11Resource *)bb, NULL, &rtv);
    LeaveCriticalSection(&g_win_dev->lock);
    if (FAILED(hr) || !rtv) {
        ID3D11Texture2D_Release(bb);
        return 0;
    }

    memset(&g_backbuffer, 0, sizeof(g_backbuffer));
    g_backbuffer.hdr.kind = NK_D3D_TEXTURE;
    g_backbuffer.owner = g_win_dev;
    g_backbuffer.tex = bb;
    g_backbuffer.rtv = rtv;
    g_backbuffer.format = NK_PX_COLOR;
    g_backbuffer.w = w;
    g_backbuffer.h = h;
    g_backbuffer.is_target = 1;
    g_backbuffer.owned_by_swapchain = 1;
    return 1;
}

static int ensure_window_d3d(void) {
    if (g_win_dev && g_win_queue && g_swapchain) return 1;
    if (!g_nk_win.hwnd) return 0;

    NkD3dDevice *d = create_d3d_device();
    if (!d) return 0;

    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    IDXGISwapChain1 *sc = NULL;

    HRESULT hr = ID3D11Device_QueryInterface(d->dev, &NK_IID_IDXGIDevice, (void **)&dxgi_dev);
    if (SUCCEEDED(hr) && dxgi_dev) hr = IDXGIDevice_GetAdapter(dxgi_dev, &adapter);
    if (SUCCEEDED(hr) && adapter) hr = IDXGIAdapter_GetParent(adapter, &NK_IID_IDXGIFactory2, (void **)&factory);
    if (SUCCEEDED(hr) && factory) {
        IDXGIFactory2_MakeWindowAssociation(factory, g_nk_win.hwnd, DXGI_MWA_NO_ALT_ENTER);
        uint32_t w = g_nk_win.width > 0 ? g_nk_win.width : 1;
        uint32_t h = g_nk_win.height > 0 ? g_nk_win.height : 1;
        DXGI_SWAP_CHAIN_DESC1 sd;
        memset(&sd, 0, sizeof(sd));
        sd.Width = w;
        sd.Height = h;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)d->dev, g_nk_win.hwnd, &sd, NULL, NULL, &sc);
        if (FAILED(hr)) {
            sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)d->dev, g_nk_win.hwnd, &sd, NULL, NULL, &sc);
        }
        if (SUCCEEDED(hr) && sc) {
            g_swap_w = w;
            g_swap_h = h;
        }
    }

    if (factory) IDXGIFactory2_Release(factory);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);

    if (FAILED(hr) || !sc) {
        dev_release(d);
        return 0;
    }

    NkD3dQueue *q = (NkD3dQueue *)calloc(1, sizeof(*q));
    if (!q) {
        IDXGISwapChain1_Release(sc);
        dev_release(d);
        return 0;
    }
    q->hdr.kind = NK_D3D_QUEUE;
    q->owner = d;
    dev_addref(d);

    g_win_dev = d;
    g_win_queue = q;
    g_swapchain = sc;
    return 1;
}

uint64_t nk_d3d_window_device(void) {
    if (!ensure_window_d3d()) return 0;
    return (uint64_t)(uintptr_t)g_win_dev;
}

uint64_t nk_d3d_window_queue(void) {
    if (!ensure_window_d3d()) return 0;
    return (uint64_t)(uintptr_t)g_win_queue;
}

uint64_t nk_d3d_next_backbuffer(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || !ensure_window_d3d()) return 0;
    if (!acquire_backbuffer(w, h)) return 0;
    return (uint64_t)(uintptr_t)&g_backbuffer;
}

uint64_t nk_d3d_next_frame(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = g_nk_win.width;
    uint32_t h = g_nk_win.height;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (w == 0 || h == 0) return 0;
    return nk_d3d_next_backbuffer(w, h);
}

void nk_d3d_present(void) {
    if (!g_swapchain || !g_win_dev) return;
    EnterCriticalSection(&g_win_dev->lock);
    IDXGISwapChain1_Present(g_swapchain, 1, 0);
    LeaveCriticalSection(&g_win_dev->lock);
    if (g_nk_win.hwnd) ValidateRect(g_nk_win.hwnd, NULL);
    nk_win_uncloak();
}

int32_t nk_d3d_swapchain_active(void) {
    return g_swapchain != NULL ? 1 : 0;
}

void nk_d3d_window_shutdown(void) {
    if (g_win_dev) {
        EnterCriticalSection(&g_win_dev->lock);
        ID3D11RenderTargetView *null_rtv = NULL;
        ID3D11DeviceContext_OMSetRenderTargets(g_win_dev->ctx, 1, &null_rtv, NULL);
        release_backbuffer();
        LeaveCriticalSection(&g_win_dev->lock);
    } else {
        release_backbuffer();
    }
    if (g_swapchain) {
        IDXGISwapChain1_Release(g_swapchain);
        g_swapchain = NULL;
    }
    if (g_win_queue) {
        dev_release(g_win_queue->owner);
        free(g_win_queue);
        g_win_queue = NULL;
    }
    if (g_win_dev) {
        dev_release(g_win_dev);
        g_win_dev = NULL;
    }
    g_swap_w = 0;
    g_swap_h = 0;
}
#endif
