#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <stdint.h>
#include <string.h>
#include "nv12_shader.h"

#ifndef D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS
#define D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS 0x8u
#endif

typedef struct {
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *nv12_tex;
    ID3D11RenderTargetView *rtv_y;
    ID3D11RenderTargetView *rtv_uv;
    ID3D11Texture2D *bgra_tex;
    ID3D11ShaderResourceView *bgra_srv;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps_y;
    ID3D11PixelShader *ps_uv;
    ID3D11SamplerState *samp_lin;
    ID3D11RasterizerState *rs;
    uint32_t src_width;
    uint32_t src_height;
    uint32_t width;
    uint32_t height;
    int32_t is_nvidia;
    int32_t dirty;
    int64_t last_present_100ns;
} DxgiState;

static DxgiState g_dxgi;
static volatile LONG g_target_short = 0;
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_qpf;
static LARGE_INTEGER g_t0;
static uint64_t g_t0_hns = 0;
static double g_hns_per_tick = 0.0;
static volatile LONG64 g_timer_fls = -1; // -1 = unallocated, >= 0 = valid FLS index

static void WINAPI fls_timer_dtor(PVOID p) {
    if (p) {
        CloseHandle((HANDLE)p);
    }
}

static DWORD get_or_alloc_timer_fls(void) {
    LONG64 idx = InterlockedCompareExchange64(&g_timer_fls, 0, 0);
    if (idx >= 0) return (DWORD)idx;
    DWORD fresh = FlsAlloc(fls_timer_dtor);
    if (fresh == FLS_OUT_OF_INDEXES) return FLS_OUT_OF_INDEXES;
    LONG64 prev = InterlockedCompareExchange64(&g_timer_fls, (LONG64)fresh, -1);
    if (prev >= 0) {
        FlsFree(fresh);
        return (DWORD)prev;
    }
    return fresh;
}

static BOOL CALLBACK init_qpc_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    if (!QueryPerformanceFrequency(&g_qpf) || g_qpf.QuadPart <= 0) {
        return FALSE;
    }
    if (!QueryPerformanceCounter(&g_t0)) {
        return FALSE;
    }
    g_hns_per_tick = 10000000.0 / (double)g_qpf.QuadPart;
    if (g_t0.QuadPart > 0) {
        uint64_t qpf = (uint64_t)g_qpf.QuadPart;
        uint64_t t0 = (uint64_t)g_t0.QuadPart;
        g_t0_hns = (t0 / qpf) * 10000000ULL + ((t0 % qpf) * 10000000ULL) / qpf;
    } else {
        g_t0_hns = 0;
    }
    return TRUE;
}

static int64_t qpc_ticks_to_session_100ns(LONGLONG qpc_ticks) {
    if (qpc_ticks <= 0) return 0;
    if (!InitOnceExecuteOnce(&g_qpc_once, init_qpc_cb, NULL, NULL)) {
        return 0;
    }
    return (int64_t)((double)(qpc_ticks - g_t0.QuadPart) * g_hns_per_tick);
}

int64_t win_now_100ns(void) {
    if (!InitOnceExecuteOnce(&g_qpc_once, init_qpc_cb, NULL, NULL)) {
        return 0;
    }
    LARGE_INTEGER now;
    if (!QueryPerformanceCounter(&now)) {
        return 0;
    }
    return (int64_t)((double)(now.QuadPart - g_t0.QuadPart) * g_hns_per_tick);
}

// Converts an absolute QPC-based 100-ns timestamp (e.g. IAudioCaptureClient pu64QPCPosition)
// into the same session origin as win_now_100ns(). Returns 0 if abs_hns == 0 or clock uninitialized.
int64_t win_abs_to_session_100ns(uint64_t abs_hns) {
    if (abs_hns == 0) return 0;
    if (!InitOnceExecuteOnce(&g_qpc_once, init_qpc_cb, NULL, NULL)) {
        return 0;
    }
    if (abs_hns >= g_t0_hns) {
        uint64_t d = abs_hns - g_t0_hns;
        return (d > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)d;
    }
    uint64_t d = g_t0_hns - abs_hns;
    return (d > (uint64_t)INT64_MAX) ? INT64_MIN : -(int64_t)d;
}

// Call after worker threads using win_sleep_100ns() have exited.
// FlsFree invokes fls_timer_dtor() for every thread that allocated a timer handle.
void win_time_shutdown(void) {
    LONG64 idx = InterlockedExchange64(&g_timer_fls, -1);
    if (idx >= 0) {
        FlsFree((DWORD)idx);
    }
}

void win_sleep_100ns(int64_t hns) {
    if (hns <= 0) return;
    HANDLE timer = NULL;
    DWORD fls = get_or_alloc_timer_fls();
    if (fls != FLS_OUT_OF_INDEXES) {
        timer = (HANDLE)FlsGetValue(fls);
        if (!timer) {
            timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
            if (timer && !FlsSetValue(fls, (PVOID)timer)) {
                CloseHandle(timer);
                timer = NULL;
            }
        }
    }

    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -hns;
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    DWORD ms = (DWORD)(hns / 10000);
    Sleep(ms > 0 ? ms : 1);
}

static int init_nv12_pipeline(uint32_t w, uint32_t h) {
    D3D11_TEXTURE2D_DESC td;
    ZeroMemory(&td, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;

    if (FAILED(ID3D11Device_CreateTexture2D(g_dxgi.device, &td, NULL, &g_dxgi.nv12_tex)) || !g_dxgi.nv12_tex) {
        return 0;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvd;
    ZeroMemory(&rtvd, sizeof(rtvd));
    rtvd.Format = DXGI_FORMAT_R8_UNORM;
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvd.Texture2D.MipSlice = 0;
    if (FAILED(ID3D11Device_CreateRenderTargetView(g_dxgi.device, (ID3D11Resource *)g_dxgi.nv12_tex, &rtvd, &g_dxgi.rtv_y)) || !g_dxgi.rtv_y) {
        return 0;
    }

    rtvd.Format = DXGI_FORMAT_R8G8_UNORM;
    if (FAILED(ID3D11Device_CreateRenderTargetView(g_dxgi.device, (ID3D11Resource *)g_dxgi.nv12_tex, &rtvd, &g_dxgi.rtv_uv)) || !g_dxgi.rtv_uv) {
        return 0;
    }

    const float black_y[4] = { 16.0f / 255.0f, 0.0f, 0.0f, 1.0f };
    const float black_uv[4] = { 128.0f / 255.0f, 128.0f / 255.0f, 0.0f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(g_dxgi.ctx, g_dxgi.rtv_y, black_y);
    ID3D11DeviceContext_ClearRenderTargetView(g_dxgi.ctx, g_dxgi.rtv_uv, black_uv);

    if (FAILED(ID3D11Device_CreateVertexShader(g_dxgi.device, k_nv12_vs, sizeof(k_nv12_vs), NULL, &g_dxgi.vs)) || !g_dxgi.vs) {
        return 0;
    }
    if (FAILED(ID3D11Device_CreatePixelShader(g_dxgi.device, k_nv12_ps_y, sizeof(k_nv12_ps_y), NULL, &g_dxgi.ps_y)) || !g_dxgi.ps_y) {
        return 0;
    }
    if (FAILED(ID3D11Device_CreatePixelShader(g_dxgi.device, k_nv12_ps_uv, sizeof(k_nv12_ps_uv), NULL, &g_dxgi.ps_uv)) || !g_dxgi.ps_uv) {
        return 0;
    }

    D3D11_SAMPLER_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dxgi.device, &sd, &g_dxgi.samp_lin)) || !g_dxgi.samp_lin) {
        return 0;
    }

    D3D11_RASTERIZER_DESC rd;
    ZeroMemory(&rd, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(ID3D11Device_CreateRasterizerState(g_dxgi.device, &rd, &g_dxgi.rs)) || !g_dxgi.rs) {
        return 0;
    }

    return 1;
}

static uint32_t normalize_target_short(uint32_t target_short) {
    if (target_short == 720u || target_short == 1080u || target_short == 1440u) {
        return target_short;
    }
    return 0u;
}

// Pure aspect-preserving downscale math (even width/height >= 2, never upscales).
static void win_dxgi_calc_scaled_dims(uint32_t src_w, uint32_t src_h, uint32_t target_short,
                               uint32_t *out_w, uint32_t *out_h) {
    if (!out_w || !out_h) return;
    uint32_t w = src_w & ~1u;
    uint32_t h = src_h & ~1u;
    if (w < 2u) w = 2u;
    if (h < 2u) h = 2u;
    uint32_t t32 = normalize_target_short(target_short);
    if (t32 != 0u) {
        uint32_t short_side = (w < h) ? w : h;
        if (short_side > t32) {
            uint64_t t = (uint64_t)t32;
            if (w <= h) {
                uint64_t nh = ((uint64_t)h * t + (uint64_t)(w / 2u)) / (uint64_t)w;
                w = (uint32_t)t;
                h = (uint32_t)((nh + 1ULL) & ~1ULL);
            } else {
                uint64_t nw = ((uint64_t)w * t + (uint64_t)(h / 2u)) / (uint64_t)h;
                h = (uint32_t)t;
                w = (uint32_t)((nw + 1ULL) & ~1ULL);
            }
            if (w < 2u) w = 2u;
            if (h < 2u) h = 2u;
        }
    }
    *out_w = w;
    *out_h = h;
}

// Configures desired short-side output cap (0, 720, 1080, 1440) applied on next win_dxgi_open().
void win_dxgi_set_target_short(uint32_t target_short) {
    InterlockedExchange(&g_target_short, (LONG)normalize_target_short(target_short));
}

static int ensure_fallback_bgra(void) {
    if (g_dxgi.bgra_tex && g_dxgi.bgra_srv) {
        return 1;
    }
    if (g_dxgi.bgra_srv) { ID3D11ShaderResourceView_Release(g_dxgi.bgra_srv); g_dxgi.bgra_srv = NULL; }
    if (g_dxgi.bgra_tex) { ID3D11Texture2D_Release(g_dxgi.bgra_tex); g_dxgi.bgra_tex = NULL; }

    D3D11_TEXTURE2D_DESC d;
    ZeroMemory(&d, sizeof(d));
    d.Width = g_dxgi.src_width;
    d.Height = g_dxgi.src_height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(ID3D11Device_CreateTexture2D(g_dxgi.device, &d, NULL, &g_dxgi.bgra_tex)) || !g_dxgi.bgra_tex) {
        return 0;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd;
    ZeroMemory(&srvd, sizeof(srvd));
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MostDetailedMip = 0;
    srvd.Texture2D.MipLevels = 1;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dxgi.device, (ID3D11Resource *)g_dxgi.bgra_tex, &srvd, &g_dxgi.bgra_srv)) || !g_dxgi.bgra_srv) {
        ID3D11Texture2D_Release(g_dxgi.bgra_tex);
        g_dxgi.bgra_tex = NULL;
        return 0;
    }
    return 1;
}

static void bind_static_nv12_state(void) {
    ID3D11DeviceContext *ctx = g_dxgi.ctx;
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, g_dxgi.vs, NULL, 0);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &g_dxgi.samp_lin);
    ID3D11DeviceContext_RSSetState(ctx, g_dxgi.rs);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);
}

static void convert_srv_to_nv12(ID3D11ShaderResourceView *srv) {
    ID3D11DeviceContext *ctx = g_dxgi.ctx;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &srv);

    D3D11_VIEWPORT vp;
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)g_dxgi.width;
    vp.Height = (float)g_dxgi.height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &g_dxgi.rtv_y, NULL);
    ID3D11DeviceContext_PSSetShader(ctx, g_dxgi.ps_y, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, 3, 0);

    vp.Width = (float)(g_dxgi.width >> 1);
    vp.Height = (float)(g_dxgi.height >> 1);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &g_dxgi.rtv_uv, NULL);
    ID3D11DeviceContext_PSSetShader(ctx, g_dxgi.ps_uv, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, 3, 0);

    ID3D11ShaderResourceView *null_srv = NULL;
    ID3D11RenderTargetView *null_rtv = NULL;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &null_srv);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &null_rtv, NULL);
}

static int convert_bgra_tex_to_nv12(ID3D11Texture2D *src, const D3D11_TEXTURE2D_DESC *sd) {
    if (!src || !sd || !g_dxgi.ctx || !g_dxgi.nv12_tex) return 0;

    if ((sd->BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
        sd->Width == g_dxgi.src_width && sd->Height == g_dxgi.src_height &&
        sd->SampleDesc.Count == 1 && sd->ArraySize == 1) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvd;
        ZeroMemory(&srvd, sizeof(srvd));
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MostDetailedMip = 0;
        srvd.Texture2D.MipLevels = 1;
        ID3D11ShaderResourceView *srv = NULL;
        // Bind and release SRV within AcquireNextFrame..ReleaseFrame so no acquired DXGI texture is retained.
        if (SUCCEEDED(ID3D11Device_CreateShaderResourceView(g_dxgi.device, (ID3D11Resource *)src, &srvd, &srv)) && srv) {
            convert_srv_to_nv12(srv);
            ID3D11ShaderResourceView_Release(srv);
            return 1;
        }
    }

    if (!ensure_fallback_bgra()) {
        return 0;
    }
    if (sd->Width == g_dxgi.src_width && sd->Height == g_dxgi.src_height) {
        ID3D11DeviceContext_CopyResource(g_dxgi.ctx, (ID3D11Resource *)g_dxgi.bgra_tex, (ID3D11Resource *)src);
    } else {
        D3D11_BOX box = { 0, 0, 0, g_dxgi.src_width, g_dxgi.src_height, 1 };
        ID3D11DeviceContext_CopySubresourceRegion(
            g_dxgi.ctx, (ID3D11Resource *)g_dxgi.bgra_tex, 0, 0, 0, 0, (ID3D11Resource *)src, 0, &box);
    }
    convert_srv_to_nv12(g_dxgi.bgra_srv);
    return 1;
}

void win_dxgi_close(void) {
    if (g_dxgi.bgra_srv) { ID3D11ShaderResourceView_Release(g_dxgi.bgra_srv); g_dxgi.bgra_srv = NULL; }
    if (g_dxgi.bgra_tex) { ID3D11Texture2D_Release(g_dxgi.bgra_tex); g_dxgi.bgra_tex = NULL; }
    if (g_dxgi.rtv_uv)   { ID3D11RenderTargetView_Release(g_dxgi.rtv_uv); g_dxgi.rtv_uv = NULL; }
    if (g_dxgi.rtv_y)    { ID3D11RenderTargetView_Release(g_dxgi.rtv_y); g_dxgi.rtv_y = NULL; }
    if (g_dxgi.nv12_tex) { ID3D11Texture2D_Release(g_dxgi.nv12_tex); g_dxgi.nv12_tex = NULL; }
    if (g_dxgi.samp_lin) { ID3D11SamplerState_Release(g_dxgi.samp_lin); g_dxgi.samp_lin = NULL; }
    if (g_dxgi.rs)       { ID3D11RasterizerState_Release(g_dxgi.rs); g_dxgi.rs = NULL; }
    if (g_dxgi.ps_uv)    { ID3D11PixelShader_Release(g_dxgi.ps_uv); g_dxgi.ps_uv = NULL; }
    if (g_dxgi.ps_y)     { ID3D11PixelShader_Release(g_dxgi.ps_y); g_dxgi.ps_y = NULL; }
    if (g_dxgi.vs)       { ID3D11VertexShader_Release(g_dxgi.vs); g_dxgi.vs = NULL; }
    if (g_dxgi.dup)      { IDXGIOutputDuplication_Release(g_dxgi.dup); g_dxgi.dup = NULL; }
    if (g_dxgi.ctx)      { ID3D11DeviceContext_Release(g_dxgi.ctx); g_dxgi.ctx = NULL; }
    if (g_dxgi.device)   { ID3D11Device_Release(g_dxgi.device); g_dxgi.device = NULL; }
    g_dxgi.src_width = 0;
    g_dxgi.src_height = 0;
    g_dxgi.width = 0;
    g_dxgi.height = 0;
    g_dxgi.is_nvidia = 0;
    g_dxgi.dirty = 0;
}

int32_t win_dxgi_open(uint32_t *out_w, uint32_t *out_h, int32_t *out_is_nvidia) {
    if (!out_w || !out_h || !out_is_nvidia) return -1;
    win_dxgi_close();
    (void)InitOnceExecuteOnce(&g_qpc_once, init_qpc_cb, NULL, NULL);
    *out_w = 0;
    *out_h = 0;
    *out_is_nvidia = 0;

    IDXGIFactory1 *factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)) || !factory) {
        return -1;
    }

    IDXGIAdapter1 *chosen_adapter = NULL;
    IDXGIOutput1 *chosen_out1 = NULL;
    DXGI_OUTPUT_DESC chosen_desc;
    ZeroMemory(&chosen_desc, sizeof(chosen_desc));
    DXGI_ADAPTER_DESC1 chosen_adesc;
    ZeroMemory(&chosen_adesc, sizeof(chosen_adesc));

    POINT pt = { 0, 0 };
    HMONITOR primary = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);

    for (UINT ai = 0; ; ai++) {
        IDXGIAdapter1 *ad = NULL;
        if (FAILED(IDXGIFactory1_EnumAdapters1(factory, ai, &ad)) || !ad) break;
        for (UINT oi = 0; ; oi++) {
            IDXGIOutput *out = NULL;
            if (FAILED(IDXGIAdapter1_EnumOutputs(ad, oi, &out)) || !out) break;
            DXGI_OUTPUT_DESC od;
            ZeroMemory(&od, sizeof(od));
            if (SUCCEEDED(IDXGIOutput_GetDesc(out, &od)) && od.AttachedToDesktop) {
                int match = (od.Monitor == primary) || (chosen_out1 == NULL);
                if (match) {
                    IDXGIOutput1 *o1 = NULL;
                    DXGI_ADAPTER_DESC1 tmp_adesc;
                    ZeroMemory(&tmp_adesc, sizeof(tmp_adesc));
                    if (SUCCEEDED(IDXGIOutput_QueryInterface(out, &IID_IDXGIOutput1, (void **)&o1)) && o1) {
                        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &tmp_adesc))) {
                            if (chosen_out1) IDXGIOutput1_Release(chosen_out1);
                            if (chosen_adapter) IDXGIAdapter1_Release(chosen_adapter);
                            chosen_out1 = o1;
                            chosen_adapter = ad;
                            IDXGIAdapter1_AddRef(ad);
                            chosen_desc = od;
                            chosen_adesc = tmp_adesc;
                        } else {
                            IDXGIOutput1_Release(o1);
                        }
                    }
                }
            }
            IDXGIOutput_Release(out);
            if (chosen_out1 && chosen_desc.Monitor == primary) break;
        }
        IDXGIAdapter1_Release(ad);
        if (chosen_out1 && chosen_desc.Monitor == primary) break;
    }
    IDXGIFactory1_Release(factory);

    if (!chosen_adapter || !chosen_out1) {
        if (chosen_out1) IDXGIOutput1_Release(chosen_out1);
        if (chosen_adapter) IDXGIAdapter1_Release(chosen_adapter);
        return -2;
    }

    if (chosen_desc.DesktopCoordinates.right <= chosen_desc.DesktopCoordinates.left ||
        chosen_desc.DesktopCoordinates.bottom <= chosen_desc.DesktopCoordinates.top) {
        IDXGIOutput1_Release(chosen_out1);
        IDXGIAdapter1_Release(chosen_adapter);
        return -2;
    }

    // Keep internal D3D11 thread guards enabled when sharing the device with nvEncodeAPI64.dll / MF;
    // PREVENT_INTERNAL_THREADING_OPTIMIZATIONS reduces NVIDIA D3D11 private commit (~1.4 MB).
    UINT dev_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                     D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    D3D_FEATURE_LEVEL fls[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(
        (IDXGIAdapter *)chosen_adapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        NULL,
        dev_flags,
        fls, 2,
        D3D11_SDK_VERSION,
        &g_dxgi.device, NULL, &g_dxgi.ctx);
    if (FAILED(hr)) {
        D3D_FEATURE_LEVEL fl11 = D3D_FEATURE_LEVEL_11_0;
        hr = D3D11CreateDevice(
            (IDXGIAdapter *)chosen_adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            NULL,
            dev_flags,
            &fl11, 1,
            D3D11_SDK_VERSION,
            &g_dxgi.device, NULL, &g_dxgi.ctx);
    }
    IDXGIAdapter1_Release(chosen_adapter);
    if (FAILED(hr) || !g_dxgi.device || !g_dxgi.ctx) {
        IDXGIOutput1_Release(chosen_out1);
        win_dxgi_close();
        return -3;
    }

    IDXGIDevice1 *d1 = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(g_dxgi.device, &IID_IDXGIDevice1, (void **)&d1)) && d1) {
        (void)IDXGIDevice1_SetMaximumFrameLatency(d1, 1);
        IDXGIDevice1_Release(d1);
    }

    hr = IDXGIOutput1_DuplicateOutput(chosen_out1, (IUnknown *)g_dxgi.device, &g_dxgi.dup);
    IDXGIOutput1_Release(chosen_out1);
    if (FAILED(hr) || !g_dxgi.dup) {
        win_dxgi_close();
        return -4;
    }

    DXGI_OUTDUPL_DESC ddesc;
    ZeroMemory(&ddesc, sizeof(ddesc));
    IDXGIOutputDuplication_GetDesc(g_dxgi.dup, &ddesc);
    uint32_t src_w = ddesc.ModeDesc.Width & ~1u;
    uint32_t src_h = ddesc.ModeDesc.Height & ~1u;
    if (ddesc.Rotation == DXGI_MODE_ROTATION_ROTATE90 || ddesc.Rotation == DXGI_MODE_ROTATION_ROTATE270) {
        uint32_t tmp = src_w; src_w = src_h; src_h = tmp;
    }
    if (src_w < 2u || src_h < 2u) {
        src_w = (uint32_t)(chosen_desc.DesktopCoordinates.right - chosen_desc.DesktopCoordinates.left) & ~1u;
        src_h = (uint32_t)(chosen_desc.DesktopCoordinates.bottom - chosen_desc.DesktopCoordinates.top) & ~1u;
    }
    if (src_w < 2u || src_h < 2u) {
        win_dxgi_close();
        return -2;
    }

    uint32_t w = src_w;
    uint32_t h = src_h;
    uint32_t target = (uint32_t)InterlockedCompareExchange(&g_target_short, 0, 0);
    win_dxgi_calc_scaled_dims(src_w, src_h, target, &w, &h);

    if (!init_nv12_pipeline(w, h)) {
        win_dxgi_close();
        return -5;
    }
    bind_static_nv12_state();

    g_dxgi.src_width = src_w;
    g_dxgi.src_height = src_h;
    g_dxgi.width = w;
    g_dxgi.height = h;
    g_dxgi.is_nvidia = (chosen_adesc.VendorId == 0x10DEu) ? 1 : 0;
    g_dxgi.dirty = 0;
    g_dxgi.last_present_100ns = 0;
    *out_w = w;
    *out_h = h;
    *out_is_nvidia = g_dxgi.is_nvidia;
    return 0;
}

// Returns 1 if a new image frame was converted to NV12, 0 if unchanged/timeout/pointer-only,
// <0 on error (-2 AcquireNextFrame failed, -3 format/size mismatch, -4 ReleaseFrame failed,
// -5 NV12 conversion failed, -6 unsupported HDR/non-BGRA desktop format).
int32_t win_dxgi_poll_ex(uint32_t timeout_ms) {
    if (!g_dxgi.dup || !g_dxgi.nv12_tex) return -1;
    if (timeout_ms > 5u) timeout_ms = 5u;
    DXGI_OUTDUPL_FRAME_INFO info;
    ZeroMemory(&info, sizeof(info));
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(g_dxgi.dup, timeout_ms, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
    if (FAILED(hr)) return -2;

    int32_t this_frame_dirty = 0;
    int32_t format_err = 0;
    int has_image_update = (info.LastPresentTime.QuadPart != 0 || info.TotalMetadataBufferSize > 0);
    if (res && has_image_update) {
        ID3D11Texture2D *src = NULL;
        if (SUCCEEDED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&src)) && src) {
            D3D11_TEXTURE2D_DESC sd;
            ID3D11Texture2D_GetDesc(src, &sd);
            if (sd.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
                format_err = 2; // Unsupported desktop format (e.g. HDR FP16/10-bit)
            } else if ((sd.Width & ~1u) != g_dxgi.src_width || (sd.Height & ~1u) != g_dxgi.src_height) {
                format_err = 1; // Mode/resolution change (retryable)
            } else if (convert_bgra_tex_to_nv12(src, &sd)) {
                g_dxgi.dirty = 1;
                this_frame_dirty = 1;
                if (info.LastPresentTime.QuadPart > 0) {
                    int64_t pt = qpc_ticks_to_session_100ns(info.LastPresentTime.QuadPart);
                    if (pt > 0) {
                        g_dxgi.last_present_100ns = pt;
                    }
                }
            } else {
                format_err = 3;
            }
            ID3D11Texture2D_Release(src);
        }
    }
    if (res) IDXGIResource_Release(res);
    HRESULT rel_hr = IDXGIOutputDuplication_ReleaseFrame(g_dxgi.dup);
    if (format_err == 2) return -6;
    if (format_err == 1) return -3;
    if (format_err == 3) return -5;
    if (FAILED(rel_hr)) return -4;
    return this_frame_dirty;
}

int32_t win_dxgi_take_dirty(void) {
    int32_t d = g_dxgi.dirty;
    g_dxgi.dirty = 0;
    return d;
}

int64_t win_dxgi_last_present_100ns(void) {
    return (g_dxgi.last_present_100ns > 0) ? g_dxgi.last_present_100ns : win_now_100ns();
}

uint64_t win_dxgi_device_ptr(void) {
    return (uint64_t)(uintptr_t)g_dxgi.device;
}

uint64_t win_dxgi_tex_ptr(void) {
    return (uint64_t)(uintptr_t)g_dxgi.nv12_tex;
}

void win_dxgi_trim(void) {
    if (!g_dxgi.device) return;
    IDXGIDevice3 *d3 = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(g_dxgi.device, &IID_IDXGIDevice3, (void **)&d3)) && d3) {
        IDXGIDevice3_Trim(d3);
        IDXGIDevice3_Release(d3);
    }
}
