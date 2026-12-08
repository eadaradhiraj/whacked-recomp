/*
 * Hardware D3D11 render back end for the Xbox NV2A pushbuffer executor.
 *
 * Implements Nv2aBackend (clear, draw, flip) plus optional present_sync
 * readback for screenshot dumps. Renders offscreen color/depth-stencil
 * surfaces keyed by guest surface addresses at native Xbox resolution, compiles
 * NV2A register combiner programs to D3D11 HLSL pixel shaders (cached by
 * combiner state), caches decoded/linear/cubemap textures in GPU memory, and
 * blits the finished frame onto a letterboxed DXGI swap chain in flip().
 */

#ifdef _WIN32

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_d3d11_backend.h"
#include "kernel/kernel.h"
#include "kernel/nv2a_backend.h"
#include "kernel/nv2a_combiner.h"
#include "d3d/d3d8_swizzle.h"

extern HWND xbox_FramebufferWindowHwnd(void);
extern void xbox_FramebufferWindowStart(void);
extern ptrdiff_t xbox_GetMemoryOffset(void);

/* ── Configuration ───────────────────────────────────────────── */

static int s_registered = 0;

int nv2a_d3d11_backend_enabled(void)
{
    static int en = -1;
    if (en < 0) {
        const char *e = getenv("RECOMP_GPU_BACKEND");
        if (e && (*e == '0' || _stricmp(e, "cpu") == 0 || _stricmp(e, "off") == 0))
            en = 0;
        else if (e && (_stricmp(e, "d3d11") == 0 || _stricmp(e, "gpu") == 0 || *e == '1'))
            en = 1;
        else
            en = 0;
    }
    return en;
}

int nv2a_d3d11_backend_active(void)
{
    return s_registered && nv2a_d3d11_backend_enabled();
}

/* ── D3D11 Core State ────────────────────────────────────────── */

static HWND                     s_hwnd;
static int                      s_init_tried;
static int                      s_init_ok;
static int                      s_vsync;
static uint32_t                 s_bw, s_bh;

static ID3D11Device            *s_dev;
static ID3D11DeviceContext     *s_ctx;
static IDXGISwapChain          *s_chain;
static ID3D11RenderTargetView  *s_sc_rtv;

/* Fullscreen blit + default VS/PS */
static ID3D11VertexShader      *s_blit_vs;
static ID3D11PixelShader       *s_blit_ps;
static ID3D11SamplerState      *s_blit_samp;

static ID3D11VertexShader      *s_draw_vs;
static ID3D11InputLayout       *s_draw_il;
static ID3D11Buffer            *s_vs_cb;
static ID3D11Buffer            *s_ps_cb;
static ID3D11PixelShader       *s_ffp_ps[2]; /* 0: untextured, 1: stage0 * d0 */

/* Dynamic vertex & index ring buffers (grow on demand) */
#define D3D11_VB_INIT_VERTS   131072u
#define D3D11_IB_INIT_INDICES (131072u * 3u)
static ID3D11Buffer            *s_vb;
static uint32_t                 s_vb_cap;
static uint32_t                 s_vb_cursor;
static ID3D11Buffer            *s_ib;
static uint32_t                 s_ib_cap;
static uint32_t                 s_ib_cursor;
static Nv2aVertex              *s_cull_scratch;
static uint32_t                 s_cull_cap;

/* Fallback 1x1 white texture for unbound combiner stages */
static ID3D11Texture2D         *s_white_tex;
static ID3D11ShaderResourceView *s_white_srv;
static ID3D11Texture2D         *s_white_cube_tex;
static ID3D11ShaderResourceView *s_white_cube_srv;

/* Rasterizer states: CULL_NONE plus HW cull variants for indexed batches */
static ID3D11RasterizerState   *s_rs_nocull;
static ID3D11RasterizerState   *s_rs_cull[4]; /* [0]=back_cw [1]=back_ccw [2]=front_cw [3]=front_ccw */

/* Tracking last drawn target for flip() */
static uint32_t                 s_last_va;
static uint32_t                 s_last_w = 640, s_last_h = 480;
static ID3D11Texture2D         *s_readback_tex;
static uint32_t                 s_readback_w, s_readback_h;

/* ── Caches: RT, DS, Blend, DepthStencil, Sampler, Texture, Combiner PS ── */

#define MAX_RT_SLOTS      16
#define MAX_DS_SLOTS      8
#define MAX_BLEND_SLOTS   64
#define MAX_DSS_SLOTS     64
#define MAX_SAMP_SLOTS    64
#define MAX_TEX_SLOTS     256
#define MAX_RC_PS_SLOTS   128

typedef struct {
    uint32_t va, w, h, stamp;
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
} RtSlot;
static RtSlot s_rts[MAX_RT_SLOTS];

typedef struct {
    uint32_t va, w, h, stamp;
    ID3D11Texture2D *tex;
    ID3D11DepthStencilView *dsv;
} DsSlot;
static DsSlot s_dss[MAX_DS_SLOTS];

typedef struct {
    uint32_t en, src, dst, eq, mask;
    ID3D11BlendState *bs;
} BlendSlot;
static BlendSlot s_blends[MAX_BLEND_SLOTS];
static int s_nblends;

typedef struct {
    uint32_t d_en, d_func, d_write;
    uint32_t s_en, s_func, s_wmask, s_fmask, s_fail, s_zfail, s_zpass;
    ID3D11DepthStencilState *dss;
} DepthStateSlot;
static DepthStateSlot s_dstates[MAX_DSS_SLOTS];
static int s_ndstates;

typedef struct {
    uint32_t addr_u, addr_v, linear, border;
    ID3D11SamplerState *samp;
} SampSlot;
static SampSlot s_samps[MAX_SAMP_SLOTS];
static int s_nsamps;

typedef struct {
    uint32_t offset, w, h, pitch, color, palette, cube;
    uint64_t sig;
    uint32_t last_stamp;
    DXGI_FORMAT dxgi_fmt;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
} TexSlot;
static TexSlot s_texs[MAX_TEX_SLOTS];
static uint32_t *s_decode_tmp;
static uint32_t s_decode_cap;

typedef struct {
    Nv2aCombiner rc;
    uint32_t cube_mask;
    uint64_t hash;
    ID3D11PixelShader *ps;
} RcPsSlot;
static RcPsSlot s_rc_ps[MAX_RC_PS_SLOTS];
static int s_nrc_ps;
static int s_last_rc_idx = -1;

static uint32_t s_frame_stamp = 1;
static uint16_t s_tex_hint[256];
static ID3D11SamplerState *s_null_samp;

/* ── HLSL Constant Buffers (16-byte aligned) ─────────────────── */

typedef struct {
    float vs_params[4];     /* 2/W, -2/H, 1/zmax, unused */
} VsCbData;

typedef struct {
    float c0[8][4];
    float c1[8][4];
    float final_c0[4];
    float final_c1[4];
    float fog_color[4];
    float tex_scale[4][4];
    uint32_t alpha[4];      /* enable, func, ref_byte, ffp_textured */
} PsCbData;

typedef struct {
    ID3D11RenderTargetView  *rtv;
    ID3D11DepthStencilView  *dsv;
    uint32_t                 vp_w, vp_h;
    ID3D11RasterizerState   *rs;
    ID3D11BlendState        *bs;
    float                    bf[4];
    ID3D11DepthStencilState *dss;
    uint32_t                 sref;
    ID3D11Buffer            *vb;
    ID3D11Buffer            *ib;
    ID3D11InputLayout       *il;
    UINT                     topo;
    ID3D11VertexShader      *vs;
    ID3D11Buffer            *vscb;
    ID3D11PixelShader       *ps;
    ID3D11Buffer            *pscb;
    ID3D11ShaderResourceView *srvs[8];
    ID3D11SamplerState      *samps[4];
} PipeShadow;

static PipeShadow s_pipe;
static uint32_t   s_vs_cb_w, s_vs_cb_h, s_vs_cb_z16;
static int        s_vs_cb_valid;
static PsCbData   s_ps_cb_shadow;
static int        s_ps_cb_valid;

typedef struct {
    ID3D11RenderTargetView   *rtv;
    ID3D11DepthStencilView   *dsv;
    uint32_t                  w, h, z16;
    ID3D11RasterizerState    *rs;
    ID3D11BlendState         *bs;
    float                     bf[4];
    ID3D11DepthStencilState  *dss;
    uint32_t                  sref;
    ID3D11PixelShader        *ps;
    int                       is_rc;
    ID3D11ShaderResourceView *srvs[8];
    ID3D11SamplerState       *samps[4];
    PsCbData                  ps_cb;
} PendingState;

static PendingState s_pend;
static Nv2aVertex  *s_pend_verts;
static uint32_t     s_pend_n;
static uint32_t     s_pend_cap;

static void flush_pending_draw(void);

/* ── Shaders Source ──────────────────────────────────────────── */

static const char k_blit_hlsl[] =
    "struct VOut { float4 p : SV_Position; float2 uv : TEXCOORD; };\n"
    "VOut vs(uint id : SV_VertexID) {\n"
    "    VOut o;\n"
    "    o.uv = float2((id << 1) & 2, id & 2);\n"
    "    o.p  = float4(o.uv.x * 2.0 - 1.0, 1.0 - o.uv.y * 2.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n"
    "Texture2D tex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "float4 ps(VOut i) : SV_Target { return float4(tex.Sample(smp, i.uv).rgb, 1.0); }\n";

static const char k_draw_vs_hlsl[] =
    "cbuffer VS_CB : register(b0) { float4 vs_params; };\n"
    "struct VSIn {\n"
    "    float3 pos      : POSITION;\n"
    "    float  rhw      : TEXCOORD0;\n"
    "    float4 diffuse  : COLOR0;\n"
    "    float2 uv0      : TEXCOORD1;\n"
    "    float4 specular : COLOR1;\n"
    "    float  fog      : TEXCOORD2;\n"
    "    float4 tc0      : TEXCOORD3;\n"
    "    float4 tc1      : TEXCOORD4;\n"
    "    float4 tc2      : TEXCOORD5;\n"
    "    float4 tc3      : TEXCOORD6;\n"
    "};\n"
    "struct PSIn {\n"
    "    float4 sv_pos   : SV_Position;\n"
    "    float4 d0       : COLOR0;\n"
    "    float4 d1       : COLOR1;\n"
    "    float  fog      : TEXCOORD4;\n"
    "    float4 tc0      : TEXCOORD0;\n"
    "    float4 tc1      : TEXCOORD1;\n"
    "    float4 tc2      : TEXCOORD2;\n"
    "    float4 tc3      : TEXCOORD3;\n"
    "};\n"
    "PSIn vs_main(VSIn i) {\n"
    "    PSIn o;\n"
    "    float w = (i.rhw > 1e-6) ? clamp(1.0 / i.rhw, 1e-4, 1e8) : 1.0;\n"
    "    float nx = i.pos.x * vs_params.x - 1.0;\n"
    "    float ny = 1.0 + i.pos.y * vs_params.y;\n"
    "    float nz = i.pos.z * vs_params.z;\n"
    "    o.sv_pos = float4(nx * w, ny * w, nz * w, w);\n"
    "    o.d0 = i.diffuse;\n"
    "    o.d1 = i.specular;\n"
    "    o.fog = i.fog;\n"
    "    o.tc0 = i.tc0;\n"
    "    o.tc1 = i.tc1;\n"
    "    o.tc2 = i.tc2;\n"
    "    o.tc3 = i.tc3;\n"
    "    return o;\n"
    "}\n";

static const char k_ffp_ps_tmpl[] =
    "cbuffer PS_CB : register(b0) {\n"
    "    float4 cb_c0[8]; float4 cb_c1[8];\n"
    "    float4 cb_fc0; float4 cb_fc1; float4 cb_fog;\n"
    "    float4 cb_tscale[4]; uint4 cb_alpha;\n"
    "};\n"
    "Texture2D tex0 : register(t0);\n"
    "SamplerState samp0 : register(s0);\n"
    "struct PSIn {\n"
    "    float4 sv_pos : SV_Position;\n"
    "    float4 d0 : COLOR0; float4 d1 : COLOR1; float fog : TEXCOORD4;\n"
    "    float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n"
    "    float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3;\n"
    "};\n"
    "void do_alpha_test(float a) {\n"
    "    if (cb_alpha.x == 0) return;\n"
    "    int v = (int)floor(saturate(a) * 255.0 + 0.5);\n"
    "    int r = (int)cb_alpha.z;\n"
    "    uint f = cb_alpha.y;\n"
    "    if (f == 0x200) discard;\n"
    "    else if (f == 0x201) { if (!(v <  r)) discard; }\n"
    "    else if (f == 0x202) { if (!(v == r)) discard; }\n"
    "    else if (f == 0x203) { if (!(v <= r)) discard; }\n"
    "    else if (f == 0x204) { if (!(v >  r)) discard; }\n"
    "    else if (f == 0x205) { if (!(v != r)) discard; }\n"
    "    else if (f == 0x206) { if (!(v >= r)) discard; }\n"
    "}\n"
    "float4 ps_main(PSIn i) : SV_Target {\n"
    "    float4 col = i.d0;\n"
    "%s"
    "    do_alpha_test(col.a);\n"
    "    return col;\n"
    "}\n";

/* ── Helpers ─────────────────────────────────────────────────── */

static ID3D10Blob *compile_hlsl(const char *src, size_t len, const char *name,
                                const char *entry, const char *target)
{
    ID3D10Blob *code = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, len, name, NULL, NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "  [D3D11] compile %s failed (0x%08lX): %s\n", name,
                (unsigned long)hr,
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (err) ID3D10Blob_Release(err);
        if (code) ID3D10Blob_Release(code);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

static void unpack_argb_f(uint32_t c, float o[4])
{
    const float k = 1.0f / 255.0f;
    o[0] = (float)((c >> 16) & 0xFFu) * k;
    o[1] = (float)((c >>  8) & 0xFFu) * k;
    o[2] = (float)( c        & 0xFFu) * k;
    o[3] = (float)( c >> 24         ) * k;
}

static int make_sc_rtv(void)
{
    ID3D11Texture2D *back = NULL;
    HRESULT hr = IDXGISwapChain_GetBuffer(s_chain, 0, &IID_ID3D11Texture2D, (void **)&back);
    if (FAILED(hr) || !back)
        return 0;
    hr = ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)back, NULL, &s_sc_rtv);
    ID3D11Texture2D_Release(back);
    return SUCCEEDED(hr);
}

static void get_client_size(HWND hwnd, uint32_t *w, uint32_t *h)
{
    RECT r;
    if (GetClientRect(hwnd, &r) && r.right > r.left && r.bottom > r.top) {
        *w = (uint32_t)(r.right - r.left);
        *h = (uint32_t)(r.bottom - r.top);
    } else {
        *w = 640; *h = 480;
    }
}

static int d3d11_ensure_init(void)
{
    DXGI_SWAP_CHAIN_DESC sd;
    ID3D10Blob *vsb, *psb;
    int wait_ms;

    if (s_init_ok)
        return 1;
    if (s_init_tried)
        return 0;
    s_init_tried = 1;

    {
        const char *v = getenv("RECOMP_PRESENT_VSYNC");
        s_vsync = (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
    }
    xbox_FramebufferWindowStart();
    for (wait_ms = 0; wait_ms < 2000; wait_ms += 10) {
        s_hwnd = xbox_FramebufferWindowHwnd();
        if (s_hwnd)
            break;
        Sleep(10);
    }
    if (!s_hwnd) {
        fprintf(stderr, "  [D3D11] no framebuffer HWND; falling back to CPU rasteriser\n");
        return 0;
    }

    get_client_size(s_hwnd, &s_bw, &s_bh);
    ZeroMemory(&sd, sizeof sd);
    sd.BufferDesc.Width  = s_bw;
    sd.BufferDesc.Height = s_bh;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count  = 1;
    sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount       = 1;
    sd.OutputWindow      = s_hwnd;
    sd.Windowed          = TRUE;
    sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    if (FAILED(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                             NULL, 0, D3D11_SDK_VERSION, &sd,
                                             &s_chain, &s_dev, NULL, &s_ctx))) {
        fprintf(stderr, "  [D3D11] device creation failed\n");
        return 0;
    }
    {
        IDXGIFactory *fac = NULL;
        if (SUCCEEDED(IDXGISwapChain_GetParent(s_chain, &IID_IDXGIFactory, (void **)&fac))) {
            IDXGIFactory_MakeWindowAssociation(fac, s_hwnd, DXGI_MWA_NO_ALT_ENTER);
            IDXGIFactory_Release(fac);
        }
    }
    if (!make_sc_rtv())
        return 0;

    /* Blit pipeline */
    vsb = compile_hlsl(k_blit_hlsl, sizeof k_blit_hlsl - 1, "blit_vs", "vs", "vs_4_0");
    psb = compile_hlsl(k_blit_hlsl, sizeof k_blit_hlsl - 1, "blit_ps", "ps", "ps_4_0");
    if (!vsb || !psb
        || FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                                                  ID3D10Blob_GetBufferSize(vsb), NULL, &s_blit_vs))
        || FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psb),
                                                 ID3D10Blob_GetBufferSize(psb), NULL, &s_blit_ps))) {
        if (vsb) ID3D10Blob_Release(vsb);
        if (psb) ID3D10Blob_Release(psb);
        return 0;
    }
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);

    {
        D3D11_SAMPLER_DESC smp;
        const char *f = getenv("RECOMP_D3D_FILTER");
        ZeroMemory(&smp, sizeof smp);
        smp.Filter = (f && (f[0] == 'p' || f[0] == 'P')) ? D3D11_FILTER_MIN_MAG_MIP_POINT
                                                         : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(ID3D11Device_CreateSamplerState(s_dev, &smp, &s_blit_samp)))
            return 0;
    }

    /* Draw VS + InputLayout */
    vsb = compile_hlsl(k_draw_vs_hlsl, sizeof k_draw_vs_hlsl - 1, "draw_vs", "vs_main", "vs_4_0");
    if (!vsb || FAILED(ID3D11Device_CreateVertexShader(s_dev, ID3D10Blob_GetBufferPointer(vsb),
                                                       ID3D10Blob_GetBufferSize(vsb), NULL, &s_draw_vs))) {
        if (vsb) ID3D10Blob_Release(vsb);
        return 0;
    }
    {
        static const D3D11_INPUT_ELEMENT_DESC ied[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, offsetof(Nv2aVertex, x),        D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT,          0, offsetof(Nv2aVertex, rhw),      D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_B8G8R8A8_UNORM,     0, offsetof(Nv2aVertex, diffuse),  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,       0, offsetof(Nv2aVertex, u),        D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    1, DXGI_FORMAT_B8G8R8A8_UNORM,     0, offsetof(Nv2aVertex, specular), D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 2, DXGI_FORMAT_R32_FLOAT,          0, offsetof(Nv2aVertex, fog),      D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Nv2aVertex, tc),       D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 4, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Nv2aVertex, tc) + 16,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 5, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Nv2aVertex, tc) + 32,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 6, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Nv2aVertex, tc) + 48,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        HRESULT hr = ID3D11Device_CreateInputLayout(s_dev, ied, sizeof ied / sizeof ied[0],
                                                    ID3D10Blob_GetBufferPointer(vsb),
                                                    ID3D10Blob_GetBufferSize(vsb), &s_draw_il);
        ID3D10Blob_Release(vsb);
        if (FAILED(hr))
            return 0;
    }

    /* Default FFP pixel shaders (untextured and stage-0 textured) */
    {
        char buf[2048];
        int m;
        for (m = 0; m < 2; m++) {
            const char *tex_snippet = m ? "    float q = (i.tc0.w != 0.0) ? i.tc0.w : 1.0;\n"
                                          "    col *= tex0.Sample(samp0, (i.tc0.xy / q) * cb_tscale[0].xy);\n"
                                        : "";
            int n = snprintf(buf, sizeof buf, k_ffp_ps_tmpl, tex_snippet);
            psb = compile_hlsl(buf, (size_t)n, m ? "ffp_tex_ps" : "ffp_ps", "ps_main", "ps_4_0");
            if (!psb || FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psb),
                                                              ID3D10Blob_GetBufferSize(psb), NULL, &s_ffp_ps[m]))) {
                if (psb) ID3D10Blob_Release(psb);
                return 0;
            }
            ID3D10Blob_Release(psb);
        }
    }

    /* Constant buffers */
    {
        D3D11_BUFFER_DESC bd;
        ZeroMemory(&bd, sizeof bd);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bd.ByteWidth = (sizeof(VsCbData) + 15u) & ~15u;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_vs_cb))) return 0;
        bd.ByteWidth = (sizeof(PsCbData) + 15u) & ~15u;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_ps_cb))) return 0;
    }

    /* Rasterizer states: no cull + HW cull modes for indexed batches */
    {
        D3D11_RASTERIZER_DESC rd;
        int idx;
        ZeroMemory(&rd, sizeof rd);
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs_nocull)))
            return 0;
        for (idx = 0; idx < 4; idx++) {
            rd.CullMode = (idx & 2) ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
            rd.FrontCounterClockwise = (idx & 1) ? TRUE : FALSE;
            if (FAILED(ID3D11Device_CreateRasterizerState(s_dev, &rd, &s_rs_cull[idx])))
                return 0;
        }
    }

    /* 1x1 white dummy 2D + cubemap textures */
    {
        uint32_t white = 0xFFFFFFFFu;
        D3D11_TEXTURE2D_DESC td;
        D3D11_SUBRESOURCE_DATA sr[6];
        int i;
        ZeroMemory(&td, sizeof td);
        td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sr[0].pSysMem = &white; sr[0].SysMemPitch = 4; sr[0].SysMemSlicePitch = 4;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, &sr[0], &s_white_tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_white_tex, NULL, &s_white_srv)))
            return 0;

        td.ArraySize = 6; td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
        for (i = 0; i < 6; i++) sr[i] = sr[0];
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, sr, &s_white_cube_tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_white_cube_tex, NULL, &s_white_cube_srv)))
            return 0;
    }

    s_init_ok = 1;
    fprintf(stderr, "  [D3D11] hardware NV2A backend active (vsync %s)\n", s_vsync ? "on" : "off");
    return 1;
}

/* ── RT & DS Management ──────────────────────────────────────── */

static RtSlot *get_rt(uint32_t va, uint32_t w, uint32_t h)
{
    int i, empty = -1, oldest = 0;
    D3D11_TEXTURE2D_DESC td;
    if (!w || !h) { w = 640; h = 480; }
    for (i = 0; i < MAX_RT_SLOTS; i++) {
        if (s_rts[i].tex && s_rts[i].va == va && s_rts[i].w == w && s_rts[i].h == h) {
            s_rts[i].stamp = s_frame_stamp;
            return &s_rts[i];
        }
        if (!s_rts[i].tex && empty < 0) empty = i;
        if (s_rts[i].stamp < s_rts[oldest].stamp) oldest = i;
    }
    i = empty >= 0 ? empty : oldest;
    if (s_rts[i].srv) { ID3D11ShaderResourceView_Release(s_rts[i].srv); s_rts[i].srv = NULL; }
    if (s_rts[i].rtv) { ID3D11RenderTargetView_Release(s_rts[i].rtv); s_rts[i].rtv = NULL; }
    if (s_rts[i].tex) { ID3D11Texture2D_Release(s_rts[i].tex); s_rts[i].tex = NULL; }
    ZeroMemory(&td, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_rts[i].tex))
        || FAILED(ID3D11Device_CreateRenderTargetView(s_dev, (ID3D11Resource *)s_rts[i].tex, NULL, &s_rts[i].rtv))
        || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_rts[i].tex, NULL, &s_rts[i].srv))) {
        return NULL;
    }
    s_rts[i].va = va; s_rts[i].w = w; s_rts[i].h = h; s_rts[i].stamp = s_frame_stamp;
    return &s_rts[i];
}

static DsSlot *get_ds(uint32_t va, uint32_t w, uint32_t h)
{
    int i, empty = -1, oldest = 0;
    D3D11_TEXTURE2D_DESC td;
    if (!va || !w || !h)
        return NULL;
    for (i = 0; i < MAX_DS_SLOTS; i++) {
        if (s_dss[i].tex && s_dss[i].va == va && s_dss[i].w == w && s_dss[i].h == h) {
            s_dss[i].stamp = s_frame_stamp;
            return &s_dss[i];
        }
        if (!s_dss[i].tex && empty < 0) empty = i;
        if (s_dss[i].stamp < s_dss[oldest].stamp) oldest = i;
    }
    i = empty >= 0 ? empty : oldest;
    if (s_dss[i].dsv) { ID3D11DepthStencilView_Release(s_dss[i].dsv); s_dss[i].dsv = NULL; }
    if (s_dss[i].tex) { ID3D11Texture2D_Release(s_dss[i].tex); s_dss[i].tex = NULL; }
    ZeroMemory(&td, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_dss[i].tex))
        || FAILED(ID3D11Device_CreateDepthStencilView(s_dev, (ID3D11Resource *)s_dss[i].tex, NULL, &s_dss[i].dsv)))
        return NULL;
    s_dss[i].va = va; s_dss[i].w = w; s_dss[i].h = h; s_dss[i].stamp = s_frame_stamp;
    return &s_dss[i];
}

/* ── Blend / DepthStencil / Sampler States ───────────────────── */

static D3D11_BLEND map_blend_factor(uint32_t f, int is_alpha)
{
    switch (f) {
    case 0x0000: return D3D11_BLEND_ZERO;
    case 0x0001: return D3D11_BLEND_ONE;
    case 0x0300: return is_alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case 0x0301: return is_alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D11_BLEND_SRC_ALPHA;
    case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D11_BLEND_DEST_ALPHA;
    case 0x0305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x0306: return is_alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case 0x0307: return is_alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D11_BLEND_INV_BLEND_FACTOR;
    default:     return f ? D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
    }
}

static D3D11_BLEND_OP map_blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return D3D11_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D11_BLEND_OP_REV_SUBTRACT;
    case 0x8007: return D3D11_BLEND_OP_MIN;
    case 0x8008: return D3D11_BLEND_OP_MAX;
    default:     return D3D11_BLEND_OP_ADD;
    }
}

static ID3D11BlendState *get_blend_state(const Nv2aRenderState *rs)
{
    uint32_t en = rs->blend_enable && !(rs->blend_src == 1 && rs->blend_dst == 0);
    uint32_t src = en ? rs->blend_src : 1u;
    uint32_t dst = en ? rs->blend_dst : 0u;
    uint32_t eq  = en ? rs->blend_eq  : 0x8006u;
    uint32_t mask = rs->color_mask;
    int i;
    D3D11_BLEND_DESC bd;

    for (i = 0; i < s_nblends; i++) {
        BlendSlot *b = &s_blends[i];
        if (b->en == en && b->src == src && b->dst == dst && b->eq == eq && b->mask == mask)
            return b->bs;
    }
    ZeroMemory(&bd, sizeof bd);
    bd.RenderTarget[0].BlendEnable = en ? TRUE : FALSE;
    bd.RenderTarget[0].BlendOp = map_blend_op(eq);
    bd.RenderTarget[0].BlendOpAlpha = bd.RenderTarget[0].BlendOp;
    if (bd.RenderTarget[0].BlendOp == D3D11_BLEND_OP_MIN
        || bd.RenderTarget[0].BlendOp == D3D11_BLEND_OP_MAX) {
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    } else {
        bd.RenderTarget[0].SrcBlend = map_blend_factor(src, 0);
        bd.RenderTarget[0].DestBlend = map_blend_factor(dst, 0);
        bd.RenderTarget[0].SrcBlendAlpha = map_blend_factor(src, 1);
        bd.RenderTarget[0].DestBlendAlpha = map_blend_factor(dst, 1);
    }
    {
        UINT8 wm = 0;
        if (mask & 0x01000000u) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        if (mask & 0x00010000u) wm |= D3D11_COLOR_WRITE_ENABLE_RED;
        if (mask & 0x00000100u) wm |= D3D11_COLOR_WRITE_ENABLE_GREEN;
        if (mask & 0x00000001u) wm |= D3D11_COLOR_WRITE_ENABLE_BLUE;
        bd.RenderTarget[0].RenderTargetWriteMask = wm;
    }
    if (s_nblends < MAX_BLEND_SLOTS) {
        BlendSlot *b = &s_blends[s_nblends];
        if (SUCCEEDED(ID3D11Device_CreateBlendState(s_dev, &bd, &b->bs))) {
            b->en = en; b->src = src; b->dst = dst; b->eq = eq; b->mask = mask;
            s_nblends++;
            return b->bs;
        }
    }
    return NULL;
}

static D3D11_COMPARISON_FUNC map_cmp(uint32_t f)
{
    switch (f) {
    case 0x200: return D3D11_COMPARISON_NEVER;
    case 0x201: return D3D11_COMPARISON_LESS;
    case 0x202: return D3D11_COMPARISON_EQUAL;
    case 0x203: return D3D11_COMPARISON_LESS_EQUAL;
    case 0x204: return D3D11_COMPARISON_GREATER;
    case 0x205: return D3D11_COMPARISON_NOT_EQUAL;
    case 0x206: return D3D11_COMPARISON_GREATER_EQUAL;
    default:    return D3D11_COMPARISON_ALWAYS;
    }
}

static D3D11_STENCIL_OP map_stencil_op(uint32_t op)
{
    switch (op) {
    case 0:      return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;
    case 0x8508: return D3D11_STENCIL_OP_DECR;
    default:     return D3D11_STENCIL_OP_KEEP;
    }
}

static ID3D11DepthStencilState *get_depth_state(const Nv2aRenderState *rs)
{
    uint32_t d_en = rs->depth_test_enable ? 1u : 0u;
    uint32_t d_fn = d_en ? rs->depth_func : 0x207u;
    uint32_t d_wr = rs->depth_write ? 1u : 0u;
    uint32_t s_en = rs->stencil_enable ? 1u : 0u;
    int i;
    D3D11_DEPTH_STENCIL_DESC dsd;

    for (i = 0; i < s_ndstates; i++) {
        DepthStateSlot *s = &s_dstates[i];
        if (s->d_en == d_en && s->d_func == d_fn && s->d_write == d_wr
            && s->s_en == s_en
            && (!s_en || (s->s_func == rs->stencil_func
                       && s->s_wmask == rs->stencil_write_mask
                       && s->s_fmask == rs->stencil_func_mask
                       && s->s_fail == rs->stencil_fail
                       && s->s_zfail == rs->stencil_zfail
                       && s->s_zpass == rs->stencil_zpass)))
            return s->dss;
    }
    ZeroMemory(&dsd, sizeof dsd);
    dsd.DepthEnable = (d_en || d_wr) ? TRUE : FALSE;
    dsd.DepthWriteMask = d_wr ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.DepthFunc = map_cmp(d_fn);
    dsd.StencilEnable = s_en ? TRUE : FALSE;
    dsd.StencilReadMask = (UINT8)(rs->stencil_func_mask & 0xFFu);
    dsd.StencilWriteMask = (UINT8)(rs->stencil_write_mask & 0xFFu);
    dsd.FrontFace.StencilFunc = map_cmp(rs->stencil_func);
    dsd.FrontFace.StencilFailOp = map_stencil_op(rs->stencil_fail);
    dsd.FrontFace.StencilDepthFailOp = map_stencil_op(rs->stencil_zfail);
    dsd.FrontFace.StencilPassOp = map_stencil_op(rs->stencil_zpass);
    dsd.BackFace = dsd.FrontFace;
    if (s_ndstates < MAX_DSS_SLOTS) {
        DepthStateSlot *s = &s_dstates[s_ndstates];
        if (SUCCEEDED(ID3D11Device_CreateDepthStencilState(s_dev, &dsd, &s->dss))) {
            s->d_en = d_en; s->d_func = d_fn; s->d_write = d_wr; s->s_en = s_en;
            s->s_func = rs->stencil_func; s->s_wmask = rs->stencil_write_mask;
            s->s_fmask = rs->stencil_func_mask; s->s_fail = rs->stencil_fail;
            s->s_zfail = rs->stencil_zfail; s->s_zpass = rs->stencil_zpass;
            s_ndstates++;
            return s->dss;
        }
    }
    return NULL;
}

static D3D11_TEXTURE_ADDRESS_MODE map_addr(uint32_t m)
{
    switch (m) {
    case 1: return D3D11_TEXTURE_ADDRESS_WRAP;
    case 2: return D3D11_TEXTURE_ADDRESS_MIRROR;
    case 4: return D3D11_TEXTURE_ADDRESS_BORDER;
    default: return D3D11_TEXTURE_ADDRESS_CLAMP;
    }
}

static ID3D11SamplerState *get_sampler(const Nv2aTexture *t)
{
    uint32_t au, av, mag, min, linear, border;
    int i;
    D3D11_SAMPLER_DESC sd;

    if (!t) {
        if (s_null_samp)
            return s_null_samp;
    }
    au = t ? t->addr_u : 3u; av = t ? t->addr_v : 3u;
    mag = t ? ((t->filter >> 24) & 0xFu) : 0u;
    min = t ? ((t->filter >> 16) & 0xFFu) : 0u;
    linear = (mag == 2 || min == 2 || min == 4 || min == 6) ? 1u : 0u;
    border = (t && t->border_color) ? t->border : 0u;

    for (i = 0; i < s_nsamps; i++) {
        SampSlot *s = &s_samps[i];
        if (s->addr_u == au && s->addr_v == av && s->linear == linear && s->border == border) {
            if (!t) s_null_samp = s->samp;
            return s->samp;
        }
    }
    ZeroMemory(&sd, sizeof sd);
    sd.Filter = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = map_addr(au);
    sd.AddressV = map_addr(av);
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    unpack_argb_f(border, sd.BorderColor);
    if (s_nsamps < MAX_SAMP_SLOTS) {
        SampSlot *s = &s_samps[s_nsamps];
        if (SUCCEEDED(ID3D11Device_CreateSamplerState(s_dev, &sd, &s->samp))) {
            s->addr_u = au; s->addr_v = av; s->linear = linear; s->border = border;
            s_nsamps++;
            if (!t) s_null_samp = s->samp;
            return s->samp;
        }
    }
    return s_blit_samp;
}

/* ── Texture Upload & Cache ──────────────────────────────────── */

static uint64_t texture_signature(const Nv2aTexture *t, const uint8_t *mem)
{
    uint32_t bytes, p0 = 0, p1 = 0, p2 = 0, p3 = 0;
    const uint8_t *base = mem + t->offset;
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color);

    if (bb)
        bytes = ((t->width + 3u) >> 2) * ((t->height + 3u) >> 2) * bb;
    else if (t->pitch)
        bytes = t->pitch * t->height;
    else
        bytes = t->width * t->height * 2u;
    if (bytes >= 16u) {
        memcpy(&p0, base, 4);
        memcpy(&p1, base + (bytes / 3u) * 1u, 4);
        memcpy(&p2, base + (bytes / 3u) * 2u, 4);
        memcpy(&p3, base + bytes - 4u, 4);
    }
    return ((uint64_t)(p0 ^ p2) << 32) | (uint64_t)(p1 ^ p3);
}

static ID3D11ShaderResourceView *get_texture_srv(const Nv2aTexture *t, int *out_is_cube)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int i, empty = -1, oldest = 0, is_cube, direct_lin;
    uint64_t sig;
    DXGI_FORMAT fmt;

    *out_is_cube = 0;
    if (!t || !t->offset || !t->width || !t->height || t->width > 4096 || t->height > 4096)
        return s_white_srv;

    /* Hardware render-to-texture: if this address matches an active RT surface,
     * bind its live GPU SRV directly. */
    for (i = 0; i < MAX_RT_SLOTS; i++) {
        if (s_rts[i].tex && s_rts[i].va == t->offset && s_rts[i].srv)
            return s_rts[i].srv;
    }

    is_cube = t->cube ? 1 : 0;
    *out_is_cube = is_cube;
    sig = texture_signature(t, mem);

    {
        uint32_t hk = ((t->offset >> 6) ^ (t->offset >> 14)) & 255u;
        int hi = (int)s_tex_hint[hk] - 1;
        if (hi >= 0 && hi < MAX_TEX_SLOTS) {
            TexSlot *s = &s_texs[hi];
            if (s->tex && s->offset == t->offset && s->w == t->width && s->h == t->height
                && s->pitch == t->pitch && s->color == t->color && s->palette == t->palette
                && s->cube == (uint32_t)is_cube) {
                s->last_stamp = s_frame_stamp;
                if (s->sig == sig)
                    return s->srv;
                empty = hi;
                goto tex_upload;
            }
        }
    }

    for (i = 0; i < MAX_TEX_SLOTS; i++) {
        TexSlot *s = &s_texs[i];
        if (s->tex && s->offset == t->offset && s->w == t->width && s->h == t->height
            && s->pitch == t->pitch && s->color == t->color && s->palette == t->palette
            && s->cube == (uint32_t)is_cube) {
            s->last_stamp = s_frame_stamp;
            s_tex_hint[((t->offset >> 6) ^ (t->offset >> 14)) & 255u] = (uint16_t)(i + 1);
            if (s->sig == sig)
                return s->srv;
            /* Same texture address, modified contents (Bink frame update): re-upload */
            empty = i;
            break;
        }
        if (!s->tex && empty < 0) empty = i;
        if (s->last_stamp < s_texs[oldest].last_stamp) oldest = i;
    }

tex_upload:
    if (s_pend_n)
        flush_pending_draw();
    direct_lin = !is_cube && (t->color == 0x12u || t->color == 0x1Eu)
                 && t->pitch >= t->width * 4u;
    fmt = (!is_cube && t->color == 0x1Eu && direct_lin) ? DXGI_FORMAT_B8G8R8X8_UNORM
                                                        : DXGI_FORMAT_B8G8R8A8_UNORM;

    i = (empty >= 0) ? empty : oldest;
    if (s_texs[i].tex && (s_texs[i].w != t->width || s_texs[i].h != t->height
        || s_texs[i].cube != (uint32_t)is_cube || s_texs[i].dxgi_fmt != fmt)) {
        ID3D11ShaderResourceView_Release(s_texs[i].srv); s_texs[i].srv = NULL;
        ID3D11Texture2D_Release(s_texs[i].tex); s_texs[i].tex = NULL;
    }

    if (!s_texs[i].tex) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof td);
        td.Width = t->width; td.Height = t->height; td.MipLevels = 1;
        td.ArraySize = is_cube ? 6u : 1u;
        td.Format = fmt; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (is_cube) td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_texs[i].tex))
            || FAILED(ID3D11Device_CreateShaderResourceView(s_dev, (ID3D11Resource *)s_texs[i].tex, NULL, &s_texs[i].srv))) {
            if (s_texs[i].tex) { ID3D11Texture2D_Release(s_texs[i].tex); s_texs[i].tex = NULL; }
            return is_cube ? s_white_cube_srv : s_white_srv;
        }
    }

    if (direct_lin) {
        ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_texs[i].tex, 0, NULL,
                                              mem + t->offset, t->pitch, 0);
    } else {
        uint32_t needed = t->width * t->height;
        uint32_t face, faces = is_cube ? 6u : 1u;
        if (needed > s_decode_cap) {
            uint32_t *nb = (uint32_t *)realloc(s_decode_tmp, (size_t)needed * 4u);
            if (!nb) return is_cube ? s_white_cube_srv : s_white_srv;
            s_decode_tmp = nb;
            s_decode_cap = needed;
        }
        for (face = 0; face < faces; face++) {
            if (!nv2a_backend_decode_texture_face(t, face, s_decode_tmp))
                return is_cube ? s_white_cube_srv : s_white_srv;
            ID3D11DeviceContext_UpdateSubresource(s_ctx, (ID3D11Resource *)s_texs[i].tex,
                                                  face, NULL, s_decode_tmp, t->width * 4u, 0);
        }
    }

    s_texs[i].offset = t->offset; s_texs[i].w = t->width; s_texs[i].h = t->height;
    s_texs[i].pitch = t->pitch; s_texs[i].color = t->color; s_texs[i].palette = t->palette;
    s_texs[i].cube = (uint32_t)is_cube; s_texs[i].sig = sig;
    s_texs[i].last_stamp = s_frame_stamp; s_texs[i].dxgi_fmt = fmt;
    s_tex_hint[((t->offset >> 6) ^ (t->offset >> 14)) & 255u] = (uint16_t)(i + 1);
    return s_texs[i].srv;
}

/* ── NV2A Register Combiner HLSL Codegen & Cache ─────────────── */

static const char *rc_reg_name(uint32_t reg)
{
    switch (reg & 0xFu) {
    case 0:  return "r_zero";
    case 1:  return "r_c0";
    case 2:  return "r_c1";
    case 3:  return "r_fog";
    case 4:  return "r_v0";
    case 5:  return "r_v1";
    case 8:  return "r_t0";
    case 9:  return "r_t1";
    case 10: return "r_t2";
    case 11: return "r_t3";
    case 12: return "r_r0";
    case 13: return "r_r1";
    case 14: return "r_sum";
    case 15: return "r_ef";
    default: return "r_zero";
    }
}

static int appendf(char **p, size_t *rem, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(*p, *rem, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= *rem)
        return 0;
    *p += n;
    *rem -= (size_t)n;
    return 1;
}

static ID3D11PixelShader *get_combiner_ps(const Nv2aCombiner *rc, uint32_t cube_mask)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ cube_mask;
    uint32_t n = rc->control & 0xFFu, flags = rc->control >> 8, s;
    const uint32_t *w = (const uint32_t *)rc;
    size_t i;

    /* Hash structural combiner fields (skip dynamic c0/c1/fc0/fc1 values) */
    for (s = 0; s < 8; s++) {
        h ^= (uint64_t)rc->color_icw[s] * 0xBF58476D1CE4E5B9ull;
        h ^= (uint64_t)rc->alpha_icw[s] * 0x94D049BB133111EBull;
        h ^= (uint64_t)rc->color_ocw[s] * 0xD6E8FEB86659FD93ull;
        h ^= (uint64_t)rc->alpha_ocw[s] * 0xA24BAED4963EE407ull;
        h = (h << 13) | (h >> 51);
    }
    h ^= ((uint64_t)rc->final0 << 32) | rc->final1;
    h ^= ((uint64_t)rc->control << 32) | rc->stage_program;
    (void)w;

    if (s_last_rc_idx >= 0 && s_last_rc_idx < s_nrc_ps) {
        const Nv2aCombiner *c = &s_rc_ps[s_last_rc_idx].rc;
        if (s_rc_ps[s_last_rc_idx].hash == h && s_rc_ps[s_last_rc_idx].cube_mask == cube_mask
            && c->control == rc->control && c->stage_program == rc->stage_program
            && c->final0 == rc->final0 && c->final1 == rc->final1
            && memcmp(c->color_icw, rc->color_icw, sizeof c->color_icw) == 0
            && memcmp(c->alpha_icw, rc->alpha_icw, sizeof c->alpha_icw) == 0
            && memcmp(c->color_ocw, rc->color_ocw, sizeof c->color_ocw) == 0
            && memcmp(c->alpha_ocw, rc->alpha_ocw, sizeof c->alpha_ocw) == 0)
            return s_rc_ps[s_last_rc_idx].ps;
    }
    for (i = 0; i < (size_t)s_nrc_ps; i++) {
        const Nv2aCombiner *c = &s_rc_ps[i].rc;
        if (s_rc_ps[i].hash == h && s_rc_ps[i].cube_mask == cube_mask
            && c->control == rc->control && c->stage_program == rc->stage_program
            && c->final0 == rc->final0 && c->final1 == rc->final1
            && memcmp(c->color_icw, rc->color_icw, sizeof c->color_icw) == 0
            && memcmp(c->alpha_icw, rc->alpha_icw, sizeof c->alpha_icw) == 0
            && memcmp(c->color_ocw, rc->color_ocw, sizeof c->color_ocw) == 0
            && memcmp(c->alpha_ocw, rc->alpha_ocw, sizeof c->alpha_ocw) == 0) {
            s_last_rc_idx = (int)i;
            return s_rc_ps[i].ps;
        }
    }

    char src[32768];
    char *p = src;
    size_t rem = sizeof src;

    if (!appendf(&p, &rem,
        "cbuffer PS_CB : register(b0) {\n"
        "    float4 cb_c0[8]; float4 cb_c1[8];\n"
        "    float4 cb_fc0; float4 cb_fc1; float4 cb_fog;\n"
        "    float4 cb_tscale[4]; uint4 cb_alpha;\n"
        "};\n"
        "Texture2D tex0 : register(t0); Texture2D tex1 : register(t1);\n"
        "Texture2D tex2 : register(t2); Texture2D tex3 : register(t3);\n"
        "TextureCube cube0 : register(t4); TextureCube cube1 : register(t5);\n"
        "TextureCube cube2 : register(t6); TextureCube cube3 : register(t7);\n"
        "SamplerState samp0 : register(s0); SamplerState samp1 : register(s1);\n"
        "SamplerState samp2 : register(s2); SamplerState samp3 : register(s3);\n"
        "struct PSIn {\n"
        "    float4 sv_pos : SV_Position;\n"
        "    float4 d0 : COLOR0; float4 d1 : COLOR1; float fog : TEXCOORD4;\n"
        "    float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n"
        "    float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3;\n"
        "};\n"
        "float rc_map1(float x, uint m) {\n"
        "    float p = max(x, 0.0);\n"
        "    if (m == 0) return p;\n"
        "    if (m == 1) return 1.0 - saturate(x);\n"
        "    if (m == 2) return 2.0 * p - 1.0;\n"
        "    if (m == 3) return -2.0 * p + 1.0;\n"
        "    if (m == 4) return p - 0.5;\n"
        "    if (m == 5) return -p + 0.5;\n"
        "    if (m == 6) return x;\n"
        "    return -x;\n"
        "}\n"
        "float3 rc_map3(float3 x, uint m) {\n"
        "    float3 p = max(x, 0.0);\n"
        "    if (m == 0) return p;\n"
        "    if (m == 1) return 1.0 - saturate(x);\n"
        "    if (m == 2) return 2.0 * p - 1.0;\n"
        "    if (m == 3) return -2.0 * p + 1.0;\n"
        "    if (m == 4) return p - 0.5;\n"
        "    if (m == 5) return -p + 0.5;\n"
        "    if (m == 6) return x;\n"
        "    return -x;\n"
        "}\n"
        "float rc_out1(float x, uint m) {\n"
        "    if (m == 0x08) return x - 0.5;\n"
        "    if (m == 0x10) return x * 2.0;\n"
        "    if (m == 0x18) return (x - 0.5) * 2.0;\n"
        "    if (m == 0x20) return x * 4.0;\n"
        "    if (m == 0x30) return x * 0.5;\n"
        "    return x;\n"
        "}\n"
        "float3 rc_out3(float3 x, uint m) {\n"
        "    if (m == 0x08) return x - 0.5;\n"
        "    if (m == 0x10) return x * 2.0;\n"
        "    if (m == 0x18) return (x - 0.5) * 2.0;\n"
        "    if (m == 0x20) return x * 4.0;\n"
        "    if (m == 0x30) return x * 0.5;\n"
        "    return x;\n"
        "}\n"
        "float4 ps_main(PSIn i) : SV_Target {\n"
        "    float4 r_zero = float4(0,0,0,0), r_c0 = float4(0,0,0,0), r_c1 = float4(0,0,0,0);\n"
        "    float4 r_fog = float4(cb_fog.rgb, i.fog);\n"
        "    float4 r_v0 = i.d0, r_v1 = i.d1;\n"
        "    float4 r_t0 = float4(0,0,0,1), r_t1 = float4(0,0,0,1);\n"
        "    float4 r_t2 = float4(0,0,0,1), r_t3 = float4(0,0,0,1);\n"
        "    float4 r_r0 = float4(0,0,0,1), r_r1 = float4(0,0,0,0);\n"
        "    float4 r_sum = float4(0,0,0,0), r_ef = float4(0,0,0,0);\n"))
        return s_ffp_ps[0];

    for (s = 0; s < 4; s++) {
        uint32_t mode = (rc->stage_program >> (s * 5)) & 0x1Fu;
        if (mode == 1 || mode == 2) {
            appendf(&p, &rem,
                "    { float4 tc = i.tc%u; float q = (tc.w != 0.0) ? tc.w : 1.0;\n"
                "      r_t%u = tex%u.Sample(samp%u, (tc.xy / q) * cb_tscale[%u].xy); }\n",
                s, s, s, s, s);
        } else if (mode == 3) {
            if (cube_mask & (1u << s)) {
                appendf(&p, &rem,
                    "    r_t%u = cube%u.Sample(samp%u, i.tc%u.xyz);\n", s, s, s, s);
            } else {
                appendf(&p, &rem,
                    "    r_t%u = tex%u.Sample(samp%u, i.tc%u.xy * cb_tscale[%u].xy);\n",
                    s, s, s, s, s);
            }
        } else if (mode == 4) {
            appendf(&p, &rem, "    r_t%u = saturate(i.tc%u);\n", s, s);
        }
    }
    if (rc->stage_program & 0x1Fu)
        appendf(&p, &rem, "    r_r0.a = r_t0.a;\n");

    if (n > 8) n = 8;
    for (s = 0; s < n; s++) {
        uint32_t icw = rc->color_icw[s], ocw = rc->color_ocw[s];
        uint32_t aicw = rc->alpha_icw[s], aocw = rc->alpha_ocw[s];
        uint32_t fl = ocw >> 12, afl = aocw >> 12;
        int need_rgb = (ocw & 0x0FFFu) != 0;
        int need_alp = (aocw & 0x0FFFu) != 0;
        if (!need_rgb && !need_alp)
            continue;

        appendf(&p, &rem, "    r_c0 = cb_c0[%u]; r_c1 = cb_c1[%u];\n",
                (flags & 0x010u) ? s : 0u, (flags & 0x100u) ? s : 0u);
        appendf(&p, &rem, "    {\n");
        if (flags & 1u)
            appendf(&p, &rem, "        bool mux_cd = (r_r0.a >= 0.5);\n");
        else
            appendf(&p, &rem, "        bool mux_cd = ((((int)(r_r0.a * 255.0)) & 1) != 0);\n");

        if (need_rgb) {
            uint32_t bA = icw >> 24, bB = icw >> 16, bC = icw >> 8, bD = icw;
            uint32_t d_ab = (ocw >> 4) & 0xFu, d_cd = ocw & 0xFu, d_ms = (ocw >> 8) & 0xFu;
            appendf(&p, &rem,
                "        float3 A = rc_map3(%s.%s, %u), B = rc_map3(%s.%s, %u);\n"
                "        float3 C = rc_map3(%s.%s, %u), D = rc_map3(%s.%s, %u);\n",
                rc_reg_name(bA), (bA & 0x10u) ? "aaa" : "rgb", (bA >> 5) & 7u,
                rc_reg_name(bB), (bB & 0x10u) ? "aaa" : "rgb", (bB >> 5) & 7u,
                rc_reg_name(bC), (bC & 0x10u) ? "aaa" : "rgb", (bC >> 5) & 7u,
                rc_reg_name(bD), (bD & 0x10u) ? "aaa" : "rgb", (bD >> 5) & 7u);
            if (fl & 2u)
                appendf(&p, &rem, "        float3 pab = dot(A, B).xxx;\n");
            else
                appendf(&p, &rem, "        float3 pab = A * B;\n");
            if (fl & 1u)
                appendf(&p, &rem, "        float3 pcd = dot(C, D).xxx;\n");
            else
                appendf(&p, &rem, "        float3 pcd = C * D;\n");
            if (d_ab)
                appendf(&p, &rem, "        float3 w_ab = clamp(rc_out3(pab, 0x%X), -1.0, 1.0);\n", fl & 0x38u);
            if (d_cd)
                appendf(&p, &rem, "        float3 w_cd = clamp(rc_out3(pcd, 0x%X), -1.0, 1.0);\n", fl & 0x38u);
            if (d_ms) {
                if (fl & 4u)
                    appendf(&p, &rem, "        float3 w_ms = clamp(rc_out3(mux_cd ? pcd : pab, 0x%X), -1.0, 1.0);\n", fl & 0x38u);
                else
                    appendf(&p, &rem, "        float3 w_ms = clamp(rc_out3(pab + pcd, 0x%X), -1.0, 1.0);\n", fl & 0x38u);
            }
            if (need_alp) {
                /* Wait until alpha reads inputs before writing r_rgb destinations */
            }
        }
        if (need_alp) {
            uint32_t aA = aicw >> 24, aB = aicw >> 16, aC = aicw >> 8, aD = aicw;
            uint32_t ad_ab = (aocw >> 4) & 0xFu, ad_cd = aocw & 0xFu, ad_ms = (aocw >> 8) & 0xFu;
            appendf(&p, &rem,
                "        float aA = rc_map1(%s.%c, %u), aB = rc_map1(%s.%c, %u);\n"
                "        float aC = rc_map1(%s.%c, %u), aD = rc_map1(%s.%c, %u);\n"
                "        float apab = aA * aB, apcd = aC * aD;\n",
                rc_reg_name(aA), (aA & 0x10u) ? 'a' : 'b', (aA >> 5) & 7u,
                rc_reg_name(aB), (aB & 0x10u) ? 'a' : 'b', (aB >> 5) & 7u,
                rc_reg_name(aC), (aC & 0x10u) ? 'a' : 'b', (aC >> 5) & 7u,
                rc_reg_name(aD), (aD & 0x10u) ? 'a' : 'b', (aD >> 5) & 7u);
            if (ad_ab)
                appendf(&p, &rem, "        float aw_ab = clamp(rc_out1(apab, 0x%X), -1.0, 1.0);\n", afl & 0x38u);
            if (ad_cd)
                appendf(&p, &rem, "        float aw_cd = clamp(rc_out1(apcd, 0x%X), -1.0, 1.0);\n", afl & 0x38u);
            if (ad_ms) {
                if (afl & 4u)
                    appendf(&p, &rem, "        float aw_ms = clamp(rc_out1(mux_cd ? apcd : apab, 0x%X), -1.0, 1.0);\n", afl & 0x38u);
                else
                    appendf(&p, &rem, "        float aw_ms = clamp(rc_out1(apab + apcd, 0x%X), -1.0, 1.0);\n", afl & 0x38u);
            }
        }
        /* Assign both RGB and Alpha outputs cleanly after all reads */
        if (need_rgb) {
            uint32_t d_ab = (ocw >> 4) & 0xFu, d_cd = ocw & 0xFu, d_ms = (ocw >> 8) & 0xFu;
            if (d_ab) {
                appendf(&p, &rem, "        %s.rgb = w_ab;\n", rc_reg_name(d_ab));
                if (fl & 0x80u) appendf(&p, &rem, "        %s.a = w_ab.b;\n", rc_reg_name(d_ab));
            }
            if (d_cd) {
                appendf(&p, &rem, "        %s.rgb = w_cd;\n", rc_reg_name(d_cd));
                if (fl & 0x40u) appendf(&p, &rem, "        %s.a = w_cd.b;\n", rc_reg_name(d_cd));
            }
            if (d_ms)
                appendf(&p, &rem, "        %s.rgb = w_ms;\n", rc_reg_name(d_ms));
        }
        if (need_alp) {
            uint32_t ad_ab = (aocw >> 4) & 0xFu, ad_cd = aocw & 0xFu, ad_ms = (aocw >> 8) & 0xFu;
            if (ad_ab) appendf(&p, &rem, "        %s.a = aw_ab;\n", rc_reg_name(ad_ab));
            if (ad_cd) appendf(&p, &rem, "        %s.a = aw_cd;\n", rc_reg_name(ad_cd));
            if (ad_ms) appendf(&p, &rem, "        %s.a = aw_ms;\n", rc_reg_name(ad_ms));
        }
        appendf(&p, &rem, "    }\n");
    }

    if (rc->final0 || rc->final1) {
        uint32_t f0 = rc->final0, f1 = rc->final1, ff = f1 & 0xFFu;
        uint32_t bA = f0 >> 24, bB = f0 >> 16, bC = f0 >> 8, bD = f0;
        uint32_t bE = f1 >> 24, bF = f1 >> 16, bG = f1 >> 8;
        appendf(&p, &rem,
            "    r_c0 = cb_fc0; r_c1 = cb_fc1;\n"
            "    {\n"
            "        float3 sa = %s; float3 sb = %s;\n"
            "        r_sum.rgb = %s;\n"
            "        float3 fE = rc_map3(%s.%s, %u), fF = rc_map3(%s.%s, %u);\n"
            "        r_ef.rgb = fE * fF;\n"
            "        float3 fA = rc_map3(%s.%s, %u), fB = rc_map3(%s.%s, %u);\n"
            "        float3 fC = rc_map3(%s.%s, %u), fD = rc_map3(%s.%s, %u);\n"
            "        float4 out_col;\n"
            "        out_col.rgb = fD + fC * (1.0 - fA) + fB * fA;\n"
            "        out_col.a   = rc_map1(%s.%c, %u);\n"
            "        out_col = saturate(out_col);\n",
            (ff & 0x40u) ? "(1.0 - r_v1.rgb)" : "r_v1.rgb",
            (ff & 0x20u) ? "(1.0 - r_r0.rgb)" : "r_r0.rgb",
            (ff & 0x80u) ? "saturate(sa + sb)" : "(sa + sb)",
            rc_reg_name(bE), (bE & 0x10u) ? "aaa" : "rgb", (bE >> 5) & 7u,
            rc_reg_name(bF), (bF & 0x10u) ? "aaa" : "rgb", (bF >> 5) & 7u,
            rc_reg_name(bA), (bA & 0x10u) ? "aaa" : "rgb", (bA >> 5) & 7u,
            rc_reg_name(bB), (bB & 0x10u) ? "aaa" : "rgb", (bB >> 5) & 7u,
            rc_reg_name(bC), (bC & 0x10u) ? "aaa" : "rgb", (bC >> 5) & 7u,
            rc_reg_name(bD), (bD & 0x10u) ? "aaa" : "rgb", (bD >> 5) & 7u,
            rc_reg_name(bG), (bG & 0x10u) ? 'a' : 'b', (bG >> 5) & 7u);
    } else {
        appendf(&p, &rem, "    { float4 out_col = saturate(r_r0);\n");
    }

    appendf(&p, &rem,
        "    if (cb_alpha.x != 0) {\n"
        "        int av = (int)floor(out_col.a * 255.0 + 0.5);\n"
        "        int ar = (int)cb_alpha.z;\n"
        "        uint f = cb_alpha.y;\n"
        "        if (f == 0x200) discard;\n"
        "        else if (f == 0x201) { if (!(av <  ar)) discard; }\n"
        "        else if (f == 0x202) { if (!(av == ar)) discard; }\n"
        "        else if (f == 0x203) { if (!(av <= ar)) discard; }\n"
        "        else if (f == 0x204) { if (!(av >  ar)) discard; }\n"
        "        else if (f == 0x205) { if (!(av != ar)) discard; }\n"
        "        else if (f == 0x206) { if (!(av >= ar)) discard; }\n"
        "    }\n"
        "    return out_col; }\n"
        "}\n");

    {
        ID3D10Blob *psb = compile_hlsl(src, strlen(src), "rc_ps", "ps_main", "ps_4_0");
        ID3D11PixelShader *ps = NULL;
        if (psb) {
            if (FAILED(ID3D11Device_CreatePixelShader(s_dev, ID3D10Blob_GetBufferPointer(psb),
                                                       ID3D10Blob_GetBufferSize(psb), NULL, &ps)))
                ps = NULL;
            ID3D10Blob_Release(psb);
        }
        if (ps && s_nrc_ps < MAX_RC_PS_SLOTS) {
            s_rc_ps[s_nrc_ps].rc = *rc;
            s_rc_ps[s_nrc_ps].cube_mask = cube_mask;
            s_rc_ps[s_nrc_ps].hash = h;
            s_rc_ps[s_nrc_ps].ps = ps;
            s_nrc_ps++;
        }
        return ps ? ps : s_ffp_ps[0];
    }
}

/* ── Nv2aBackend Callbacks ───────────────────────────────────── */

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    RtSlot *rt;
    DsSlot *ds;

    if (!d3d11_ensure_init())
        return;
    if (s_pend_n)
        flush_pending_draw();
    rt = get_rt(s->color_va, s->width, s->height);
    if (!rt)
        return;
    s_last_va = s->color_va;
    s_last_w = s->width ? s->width : 640;
    s_last_h = s->height ? s->height : 480;

    if (flags & 0xF0u) {
        float col[4];
        unpack_argb_f(argb, col);
        ID3D11DeviceContext_ClearRenderTargetView(s_ctx, rt->rtv, col);
    }
    if ((flags & 0x03u) && rs->zeta_va) {
        ds = get_ds(rs->zeta_va, s->width, s->height);
        if (ds) {
            UINT cf = 0;
            float depth;
            if (flags & 0x01u) cf |= D3D11_CLEAR_DEPTH;
            if (flags & 0x02u) cf |= D3D11_CLEAR_STENCIL;
            depth = s->zeta_is_16 ? (float)(zstencil & 0xFFFFu) / 65535.0f
                                  : (float)(zstencil >> 8) / 16777215.0f;
            if (depth > 1.0f) depth = 1.0f;
            ID3D11DeviceContext_ClearDepthStencilView(s_ctx, ds->dsv, cf, depth,
                                                      (UINT8)(zstencil & 0xFFu));
        }
    }
}

static uint32_t cull_triangles(const Nv2aRenderState *rs, const Nv2aVertex *src,
                               uint32_t count)
{
    int front_pos = (rs->front_face != 0x901u);
    uint32_t out_n = 0, i;

    if (count > s_cull_cap) {
        Nv2aVertex *nb = (Nv2aVertex *)realloc(s_cull_scratch, (size_t)count * sizeof *nb);
        if (!nb)
            return 0;
        s_cull_scratch = nb;
        s_cull_cap = count;
    }
    for (i = 0; i + 2 < count; i += 3) {
        const Nv2aVertex *a = &src[i], *b = &src[i + 1], *c = &src[i + 2];
        float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
        int is_front;
        if (area == 0.0f || area != area)
            continue;
        is_front = front_pos ? (area > 0.0f) : (area < 0.0f);
        if (rs->cull_face == 0x408u
            || (rs->cull_face == 0x404u && is_front)
            || (rs->cull_face != 0x404u && !is_front))
            continue;
        s_cull_scratch[out_n++] = *a;
        s_cull_scratch[out_n++] = *b;
        s_cull_scratch[out_n++] = *c;
    }
    return out_n;
}

static ID3D11RasterizerState *get_raster_state(const Nv2aRenderState *rs)
{
    int is_front, is_ccw;
    if (!(rs->cull_enable & 1u))
        return s_rs_nocull;
    is_front = (rs->cull_face == 0x404u) ? 1 : 0;
    is_ccw   = (rs->front_face == 0x901u) ? 1 : 0;
    return s_rs_cull[(is_front << 1) | is_ccw];
}

static void submit_d3d11_draw(const PendingState *st_in, const Nv2aVertex *verts, uint32_t count,
                              const uint32_t *indices, uint32_t idx_count)
{
    D3D11_MAPPED_SUBRESOURCE map;
    D3D11_MAP vb_map_type;
    uint32_t vb_start, ib_start = 0;
    int st;

    if (!count || !s_init_ok)
        return;

    if (count > s_vb_cap || !s_vb) {
        uint32_t cap = s_vb_cap ? s_vb_cap : D3D11_VB_INIT_VERTS;
        D3D11_BUFFER_DESC bd;
        while (cap < count) cap *= 2u;
        if (s_vb) { ID3D11Buffer_Release(s_vb); s_vb = NULL; }
        ZeroMemory(&bd, sizeof bd);
        bd.ByteWidth = cap * sizeof(Nv2aVertex);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_vb)))
            return;
        s_vb_cap = cap;
        s_vb_cursor = 0;
        s_pipe.vb = NULL;
    }
    if (s_vb_cursor + count > s_vb_cap) {
        vb_map_type = D3D11_MAP_WRITE_DISCARD;
        s_vb_cursor = 0;
    } else {
        vb_map_type = D3D11_MAP_WRITE_NO_OVERWRITE;
    }
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vb, 0,
                                          vb_map_type, 0, &map))) {
        memcpy((Nv2aVertex *)map.pData + s_vb_cursor, verts,
               (size_t)count * sizeof(Nv2aVertex));
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vb, 0);
    }
    vb_start = s_vb_cursor;
    s_vb_cursor += count;

    if (indices && idx_count) {
        D3D11_MAP ib_map_type;
        if (idx_count > s_ib_cap || !s_ib) {
            uint32_t cap = s_ib_cap ? s_ib_cap : D3D11_IB_INIT_INDICES;
            D3D11_BUFFER_DESC bd;
            while (cap < idx_count) cap *= 2u;
            if (s_ib) { ID3D11Buffer_Release(s_ib); s_ib = NULL; }
            ZeroMemory(&bd, sizeof bd);
            bd.ByteWidth = cap * sizeof(uint32_t);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(ID3D11Device_CreateBuffer(s_dev, &bd, NULL, &s_ib)))
                return;
            s_ib_cap = cap;
            s_ib_cursor = 0;
            s_pipe.ib = NULL;
        }
        if (s_ib_cursor + idx_count > s_ib_cap) {
            ib_map_type = D3D11_MAP_WRITE_DISCARD;
            s_ib_cursor = 0;
        } else {
            ib_map_type = D3D11_MAP_WRITE_NO_OVERWRITE;
        }
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_ib, 0,
                                              ib_map_type, 0, &map))) {
            memcpy((uint32_t *)map.pData + s_ib_cursor, indices,
                   (size_t)idx_count * sizeof(uint32_t));
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ib, 0);
        }
        ib_start = s_ib_cursor;
        s_ib_cursor += idx_count;
    }

    if (!s_vs_cb_valid || s_vs_cb_w != st_in->w || s_vs_cb_h != st_in->h
        || s_vs_cb_z16 != st_in->z16) {
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_vs_cb, 0,
                                              D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            VsCbData *vc = (VsCbData *)map.pData;
            float zmax = st_in->z16 ? 65535.0f : 16777215.0f;
            vc->vs_params[0] = 2.0f / (float)st_in->w;
            vc->vs_params[1] = -2.0f / (float)st_in->h;
            vc->vs_params[2] = 1.0f / zmax;
            vc->vs_params[3] = 0.0f;
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_vs_cb, 0);
            s_vs_cb_w = st_in->w;
            s_vs_cb_h = st_in->h;
            s_vs_cb_z16 = st_in->z16;
            s_vs_cb_valid = 1;
        }
    }

    if (!s_ps_cb_valid || memcmp(&s_ps_cb_shadow, &st_in->ps_cb, sizeof st_in->ps_cb) != 0) {
        if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_ps_cb, 0,
                                              D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            memcpy(map.pData, &st_in->ps_cb, sizeof st_in->ps_cb);
            ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_ps_cb, 0);
            s_ps_cb_shadow = st_in->ps_cb;
            s_ps_cb_valid = 1;
        }
    }

    if (s_pipe.rtv != st_in->rtv || s_pipe.dsv != st_in->dsv) {
        for (st = 0; st < 8; st++) {
            if (s_pipe.srvs[st]) {
                int k;
                for (k = 0; k < MAX_RT_SLOTS; k++) {
                    if (s_rts[k].rtv == st_in->rtv && s_pipe.srvs[st] == s_rts[k].srv) {
                        ID3D11ShaderResourceView *null_srv = NULL;
                        ID3D11DeviceContext_PSSetShaderResources(s_ctx, (UINT)st, 1, &null_srv);
                        s_pipe.srvs[st] = NULL;
                    }
                }
            }
        }
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &st_in->rtv, st_in->dsv);
        s_pipe.rtv = st_in->rtv;
        s_pipe.dsv = st_in->dsv;
    }
    if (s_pipe.vp_w != st_in->w || s_pipe.vp_h != st_in->h) {
        D3D11_VIEWPORT vp;
        vp.TopLeftX = 0; vp.TopLeftY = 0;
        vp.Width = (float)st_in->w; vp.Height = (float)st_in->h;
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
        s_pipe.vp_w = st_in->w;
        s_pipe.vp_h = st_in->h;
    }
    if (s_pipe.rs != st_in->rs) {
        ID3D11DeviceContext_RSSetState(s_ctx, st_in->rs);
        s_pipe.rs = st_in->rs;
    }
    if (s_pipe.bs != st_in->bs || memcmp(s_pipe.bf, st_in->bf, sizeof st_in->bf) != 0) {
        ID3D11DeviceContext_OMSetBlendState(s_ctx, st_in->bs, st_in->bf, 0xFFFFFFFFu);
        s_pipe.bs = st_in->bs;
        memcpy(s_pipe.bf, st_in->bf, sizeof st_in->bf);
    }
    if (s_pipe.dss != st_in->dss || s_pipe.sref != st_in->sref) {
        ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, st_in->dss, st_in->sref);
        s_pipe.dss = st_in->dss;
        s_pipe.sref = st_in->sref;
    }
    if (s_pipe.vb != s_vb) {
        UINT stride = sizeof(Nv2aVertex), offset = 0;
        ID3D11DeviceContext_IASetVertexBuffers(s_ctx, 0, 1, &s_vb, &stride, &offset);
        s_pipe.vb = s_vb;
    }
    if (s_pipe.il != s_draw_il) {
        ID3D11DeviceContext_IASetInputLayout(s_ctx, s_draw_il);
        s_pipe.il = s_draw_il;
    }
    if (s_pipe.topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        s_pipe.topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    if (s_pipe.vs != s_draw_vs) {
        ID3D11DeviceContext_VSSetShader(s_ctx, s_draw_vs, NULL, 0);
        s_pipe.vs = s_draw_vs;
    }
    if (s_pipe.vscb != s_vs_cb) {
        ID3D11DeviceContext_VSSetConstantBuffers(s_ctx, 0, 1, &s_vs_cb);
        s_pipe.vscb = s_vs_cb;
    }
    if (s_pipe.ps != st_in->ps) {
        ID3D11DeviceContext_PSSetShader(s_ctx, st_in->ps, NULL, 0);
        s_pipe.ps = st_in->ps;
    }
    if (st_in->is_rc) {
        if (memcmp(s_pipe.srvs, st_in->srvs, sizeof st_in->srvs) != 0) {
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 8, st_in->srvs);
            memcpy(s_pipe.srvs, st_in->srvs, sizeof st_in->srvs);
        }
        if (memcmp(s_pipe.samps, st_in->samps, sizeof st_in->samps) != 0) {
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 4, st_in->samps);
            memcpy(s_pipe.samps, st_in->samps, sizeof st_in->samps);
        }
    } else {
        if (s_pipe.srvs[0] != st_in->srvs[0]) {
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &st_in->srvs[0]);
            s_pipe.srvs[0] = st_in->srvs[0];
        }
        if (s_pipe.samps[0] != st_in->samps[0]) {
            ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &st_in->samps[0]);
            s_pipe.samps[0] = st_in->samps[0];
        }
    }
    if (s_pipe.pscb != s_ps_cb) {
        ID3D11DeviceContext_PSSetConstantBuffers(s_ctx, 0, 1, &s_ps_cb);
        s_pipe.pscb = s_ps_cb;
    }
    if (indices && idx_count) {
        if (s_pipe.ib != s_ib) {
            ID3D11DeviceContext_IASetIndexBuffer(s_ctx, s_ib, DXGI_FORMAT_R32_UINT, 0);
            s_pipe.ib = s_ib;
        }
        ID3D11DeviceContext_DrawIndexed(s_ctx, idx_count, ib_start, (INT)vb_start);
    } else {
        ID3D11DeviceContext_Draw(s_ctx, count, vb_start);
    }
}

static void flush_pending_draw(void)
{
    if (s_pend_n) {
        submit_d3d11_draw(&s_pend, s_pend_verts, s_pend_n, NULL, 0);
        s_pend_n = 0;
    }
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *batch)
{
    const Nv2aRenderState *rs = batch->state;
    const Nv2aCombiner *rc = (const Nv2aCombiner *)batch->combiner;
    const Nv2aVertex *verts = batch->vertices;
    uint32_t count = batch->count;
    RtSlot *rt;
    DsSlot *ds = NULL;
    PendingState next;
    uint32_t cube_mask = 0;
    uint32_t stg_prog = rc ? rc->stage_program : 1u;
    ID3D11SamplerState *def_samp;
    int indexed = (batch->indices != NULL && batch->idx_count > 0u);
    int st, n_stages;

    if (!count || !d3d11_ensure_init())
        return;

    if (indexed && (rs->cull_enable & 1u) && rs->cull_face == 0x408u)
        return;

    /* Pretransformed draws skip raster_xf_triangle(), so cull them here;
     * 3D transformed draws were already culled before vertex expansion. */
    if (!indexed && batch->pretransformed && (rs->cull_enable & 1u)) {
        count = cull_triangles(rs, verts, count);
        if (!count)
            return;
        verts = s_cull_scratch;
    }

    rt = get_rt(s->color_va, s->width, s->height);
    if (!rt)
        return;
    s_last_va = s->color_va;
    s_last_w = s->width ? s->width : 640;
    s_last_h = s->height ? s->height : 480;
    if ((rs->depth_test_enable || rs->depth_write || rs->stencil_enable) && rs->zeta_va)
        ds = get_ds(rs->zeta_va, s->width, s->height);

    ZeroMemory(&next, sizeof next);
    next.rtv = rt->rtv;
    next.dsv = ds ? ds->dsv : NULL;
    next.w   = s_last_w;
    next.h   = s_last_h;
    next.z16 = s->zeta_is_16;
    next.rs  = indexed ? get_raster_state(rs) : s_rs_nocull;

    def_samp = s_null_samp ? s_null_samp : get_sampler(NULL);
    n_stages = rc ? 4 : 1;
    for (st = 0; st < 4; st++) {
        uint32_t mode = (st < n_stages) ? ((stg_prog >> (st * 5)) & 0x1Fu) : 0u;
        if (mode >= 1u && mode <= 3u) {
            const Nv2aTexture *tx = batch->textures[st] ? batch->textures[st]
                                                        : (st == 0 ? batch->texture : NULL);
            int is_cube = 0;
            ID3D11ShaderResourceView *srv = get_texture_srv(tx, &is_cube);
            if (is_cube) {
                cube_mask |= (1u << st);
                next.srvs[st] = s_white_srv;
                next.srvs[4 + st] = srv;
            } else {
                next.srvs[st] = srv;
                next.srvs[4 + st] = s_white_cube_srv;
            }
            next.samps[st] = get_sampler(tx);
        } else {
            next.srvs[st] = s_white_srv;
            next.srvs[4 + st] = s_white_cube_srv;
            next.samps[st] = def_samp;
        }
    }

    if (rc) {
        uint32_t nstg = rc->control & 0xFFu;
        if (nstg > 8u) nstg = 8u;
        for (st = 0; st < (int)nstg; st++) {
            unpack_argb_f(rc->factor0[st], next.ps_cb.c0[st]);
            unpack_argb_f(rc->factor1[st], next.ps_cb.c1[st]);
        }
        unpack_argb_f(rc->final_c0, next.ps_cb.final_c0);
        unpack_argb_f(rc->final_c1, next.ps_cb.final_c1);
        next.is_rc = 1;
        next.ps = get_combiner_ps(rc, cube_mask);
    } else {
        int has_tex0 = batch->texture != NULL || batch->textures[0] != NULL;
        next.is_rc = 0;
        next.ps = s_ffp_ps[has_tex0 ? 1 : 0];
    }

    unpack_argb_f(batch->fog_color, next.ps_cb.fog_color);
    { float tmp = next.ps_cb.fog_color[0]; next.ps_cb.fog_color[0] = next.ps_cb.fog_color[2]; next.ps_cb.fog_color[2] = tmp; }

    for (st = 0; st < 4; st++) {
        uint32_t mode = (st < n_stages) ? ((stg_prog >> (st * 5)) & 0x1Fu) : 0u;
        const Nv2aTexture *tx = (mode >= 1u && mode <= 3u)
            ? (batch->textures[st] ? batch->textures[st] : (st == 0 ? batch->texture : NULL))
            : NULL;
        if (tx && tx->width && tx->height
            && (batch->pretransformed
                || (!d3d8_format_is_swizzled(tx->color) && !d3d8_format_dxt_block_bytes(tx->color)))) {
            next.ps_cb.tex_scale[st][0] = 1.0f / (float)tx->width;
            next.ps_cb.tex_scale[st][1] = 1.0f / (float)tx->height;
        } else {
            next.ps_cb.tex_scale[st][0] = 1.0f;
            next.ps_cb.tex_scale[st][1] = 1.0f;
        }
        next.ps_cb.tex_scale[st][2] = next.ps_cb.tex_scale[st][3] = 0.0f;
    }
    next.ps_cb.alpha[0] = rs->alpha_test_enable ? 1u : 0u;
    next.ps_cb.alpha[1] = rs->alpha_func;
    next.ps_cb.alpha[2] = rs->alpha_ref & 0xFFu;
    next.ps_cb.alpha[3] = 0u;

    next.bs = get_blend_state(rs);
    unpack_argb_f(rs->blend_color, next.bf);
    if (rs->blend_src == 0x8003u || rs->blend_src == 0x8004u
        || rs->blend_dst == 0x8003u || rs->blend_dst == 0x8004u)
        next.bf[0] = next.bf[1] = next.bf[2] = next.bf[3];
    next.dss = get_depth_state(rs);
    next.sref = rs->stencil_ref;

    /* Upload indexed meshes and large batches directly; coalesce small quads */
    if (indexed || count > 64u) {
        if (s_pend_n)
            flush_pending_draw();
        submit_d3d11_draw(&next, verts, count, batch->indices, batch->idx_count);
        return;
    }
    if (s_pend_n) {
        if (s_pend_n + count > s_pend_cap
            || memcmp(&s_pend, &next, sizeof s_pend) != 0)
            flush_pending_draw();
    }
    if (!s_pend_n) {
        s_pend = next;
        if (!s_pend_verts) {
            s_pend_cap = 32768u;
            s_pend_verts = (Nv2aVertex *)malloc((size_t)s_pend_cap * sizeof *s_pend_verts);
            if (!s_pend_verts) {
                s_pend_cap = 0;
                submit_d3d11_draw(&next, verts, count, NULL, 0);
                return;
            }
        }
    }
    memcpy(s_pend_verts + s_pend_n, verts, (size_t)count * sizeof(Nv2aVertex));
    s_pend_n += count;
}

static void be_flip(void)
{
    static const float black[4] = {0, 0, 0, 1};
    RtSlot *rt = NULL;
    D3D11_VIEWPORT vp;
    uint32_t cw, ch;
    float sx, sy;
    int i;

    if (!s_init_ok || !s_sc_rtv)
        return;

    if (s_pend_n)
        flush_pending_draw();
    s_frame_stamp++;
    for (i = 0; i < MAX_RT_SLOTS; i++) {
        if (s_rts[i].tex && s_rts[i].va == s_last_va) {
            rt = &s_rts[i];
            break;
        }
    }
    get_client_size(s_hwnd, &cw, &ch);
    if (cw != s_bw || ch != s_bh) {
        ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 0, NULL, NULL);
        ID3D11RenderTargetView_Release(s_sc_rtv);
        s_sc_rtv = NULL;
        if (FAILED(IDXGISwapChain_ResizeBuffers(s_chain, 0, cw, ch, DXGI_FORMAT_UNKNOWN, 0))
            || !make_sc_rtv())
            return;
        s_bw = cw; s_bh = ch;
    }

    ID3D11DeviceContext_OMSetRenderTargets(s_ctx, 1, &s_sc_rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(s_ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(s_ctx, NULL, 0);
    ID3D11DeviceContext_RSSetState(s_ctx, s_rs_nocull);
    ID3D11DeviceContext_ClearRenderTargetView(s_ctx, s_sc_rtv, black);

    if (rt && rt->srv) {
        sx = (float)s_bw / (float)s_last_w;
        sy = (float)s_bh / (float)s_last_h;
        vp.Width  = (float)s_last_w * (sx < sy ? sx : sy);
        vp.Height = (float)s_last_h * (sx < sy ? sx : sy);
        vp.TopLeftX = ((float)s_bw - vp.Width) * 0.5f;
        vp.TopLeftY = ((float)s_bh - vp.Height) * 0.5f;
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        ID3D11DeviceContext_RSSetViewports(s_ctx, 1, &vp);
        ID3D11DeviceContext_IASetPrimitiveTopology(s_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetInputLayout(s_ctx, NULL);
        ID3D11DeviceContext_VSSetShader(s_ctx, s_blit_vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(s_ctx, s_blit_ps, NULL, 0);
        ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &rt->srv);
        ID3D11DeviceContext_PSSetSamplers(s_ctx, 0, 1, &s_blit_samp);
        ID3D11DeviceContext_Draw(s_ctx, 3, 0);
        {
            ID3D11ShaderResourceView *null_srv = NULL;
            ID3D11DeviceContext_PSSetShaderResources(s_ctx, 0, 1, &null_srv);
        }
    }
    IDXGISwapChain_Present(s_chain, (UINT)s_vsync, 0);
    ZeroMemory(&s_pipe, sizeof s_pipe);
}

static void be_present_sync(void)
{
    /* Only pay GPU->CPU readback cost when screenshot dumping is requested. */
    static int dump_check = -1;
    RtSlot *rt = NULL;
    D3D11_MAPPED_SUBRESOURCE map;
    uint8_t *dst;
    uint32_t y;
    int i;

    if (dump_check < 0)
        dump_check = (getenv("RECOMP_FB_DUMP") || getenv("RECOMP_FB_DUMP_FLIPS")) ? 1 : 0;
    if (!dump_check || !s_init_ok || !s_last_va)
        return;

    if (s_pend_n)
        flush_pending_draw();

    for (i = 0; i < MAX_RT_SLOTS; i++) {
        if (s_rts[i].tex && s_rts[i].va == s_last_va) {
            rt = &s_rts[i];
            break;
        }
    }
    if (!rt)
        return;

    if (!s_readback_tex || s_readback_w != rt->w || s_readback_h != rt->h) {
        D3D11_TEXTURE2D_DESC td;
        if (s_readback_tex) { ID3D11Texture2D_Release(s_readback_tex); s_readback_tex = NULL; }
        ZeroMemory(&td, sizeof td);
        td.Width = rt->w; td.Height = rt->h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(s_dev, &td, NULL, &s_readback_tex)))
            return;
        s_readback_w = rt->w; s_readback_h = rt->h;
    }
    ID3D11DeviceContext_CopyResource(s_ctx, (ID3D11Resource *)s_readback_tex,
                                     (ID3D11Resource *)rt->tex);
    if (SUCCEEDED(ID3D11DeviceContext_Map(s_ctx, (ID3D11Resource *)s_readback_tex, 0,
                                          D3D11_MAP_READ, 0, &map))) {
        dst = (uint8_t *)xbox_GetMemoryOffset() + rt->va;
        for (y = 0; y < rt->h; y++)
            memcpy(dst + (size_t)y * rt->w * 4u,
                   (const uint8_t *)map.pData + (size_t)y * map.RowPitch,
                   (size_t)rt->w * 4u);
        ID3D11DeviceContext_Unmap(s_ctx, (ID3D11Resource *)s_readback_tex, 0);
    }
}

static const Nv2aBackend s_backend = {
    be_clear,
    be_draw,
    be_flip,
};

void nv2a_d3d11_backend_init(void)
{
    if (!nv2a_d3d11_backend_enabled())
        return;
    nv2a_backend_register_with_present_sync(&s_backend, be_present_sync);
    s_registered = 1;
    fprintf(stderr, "  [D3D11] registered NV2A hardware backend (RECOMP_GPU_BACKEND=d3d11)\n");
}

void nv2a_d3d11_backend_shutdown(void)
{
    int i;
    if (s_registered) {
        nv2a_backend_register(NULL);
        s_registered = 0;
    }
    for (i = 0; i < MAX_RT_SLOTS; i++) {
        if (s_rts[i].srv) ID3D11ShaderResourceView_Release(s_rts[i].srv);
        if (s_rts[i].rtv) ID3D11RenderTargetView_Release(s_rts[i].rtv);
        if (s_rts[i].tex) ID3D11Texture2D_Release(s_rts[i].tex);
    }
    ZeroMemory(s_rts, sizeof s_rts);
    for (i = 0; i < MAX_DS_SLOTS; i++) {
        if (s_dss[i].dsv) ID3D11DepthStencilView_Release(s_dss[i].dsv);
        if (s_dss[i].tex) ID3D11Texture2D_Release(s_dss[i].tex);
    }
    ZeroMemory(s_dss, sizeof s_dss);
    for (i = 0; i < s_nblends; i++) if (s_blends[i].bs) ID3D11BlendState_Release(s_blends[i].bs);
    for (i = 0; i < s_ndstates; i++) if (s_dstates[i].dss) ID3D11DepthStencilState_Release(s_dstates[i].dss);
    for (i = 0; i < s_nsamps; i++) if (s_samps[i].samp) ID3D11SamplerState_Release(s_samps[i].samp);
    for (i = 0; i < MAX_TEX_SLOTS; i++) {
        if (s_texs[i].srv) ID3D11ShaderResourceView_Release(s_texs[i].srv);
        if (s_texs[i].tex) ID3D11Texture2D_Release(s_texs[i].tex);
    }
    for (i = 0; i < s_nrc_ps; i++) if (s_rc_ps[i].ps) ID3D11PixelShader_Release(s_rc_ps[i].ps);
    s_nblends = s_ndstates = s_nsamps = s_nrc_ps = 0;
    if (s_readback_tex) { ID3D11Texture2D_Release(s_readback_tex); s_readback_tex = NULL; }
    if (s_white_cube_srv) { ID3D11ShaderResourceView_Release(s_white_cube_srv); s_white_cube_srv = NULL; }
    if (s_white_cube_tex) { ID3D11Texture2D_Release(s_white_cube_tex); s_white_cube_tex = NULL; }
    if (s_white_srv) { ID3D11ShaderResourceView_Release(s_white_srv); s_white_srv = NULL; }
    if (s_white_tex) { ID3D11Texture2D_Release(s_white_tex); s_white_tex = NULL; }
    if (s_rs_nocull) { ID3D11RasterizerState_Release(s_rs_nocull); s_rs_nocull = NULL; }
    for (i = 0; i < 4; i++) {
        if (s_rs_cull[i]) { ID3D11RasterizerState_Release(s_rs_cull[i]); s_rs_cull[i] = NULL; }
    }
    if (s_ib) { ID3D11Buffer_Release(s_ib); s_ib = NULL; }
    if (s_vb) { ID3D11Buffer_Release(s_vb); s_vb = NULL; }
    if (s_ps_cb) { ID3D11Buffer_Release(s_ps_cb); s_ps_cb = NULL; }
    if (s_vs_cb) { ID3D11Buffer_Release(s_vs_cb); s_vs_cb = NULL; }
    if (s_ffp_ps[0]) { ID3D11PixelShader_Release(s_ffp_ps[0]); s_ffp_ps[0] = NULL; }
    if (s_ffp_ps[1]) { ID3D11PixelShader_Release(s_ffp_ps[1]); s_ffp_ps[1] = NULL; }
    if (s_draw_il) { ID3D11InputLayout_Release(s_draw_il); s_draw_il = NULL; }
    if (s_draw_vs) { ID3D11VertexShader_Release(s_draw_vs); s_draw_vs = NULL; }
    if (s_blit_samp) { ID3D11SamplerState_Release(s_blit_samp); s_blit_samp = NULL; }
    if (s_blit_ps) { ID3D11PixelShader_Release(s_blit_ps); s_blit_ps = NULL; }
    if (s_blit_vs) { ID3D11VertexShader_Release(s_blit_vs); s_blit_vs = NULL; }
    if (s_sc_rtv) { ID3D11RenderTargetView_Release(s_sc_rtv); s_sc_rtv = NULL; }
    if (s_chain) { IDXGISwapChain_Release(s_chain); s_chain = NULL; }
    if (s_ctx) { ID3D11DeviceContext_Release(s_ctx); s_ctx = NULL; }
    if (s_dev) { ID3D11Device_Release(s_dev); s_dev = NULL; }
    free(s_cull_scratch); s_cull_scratch = NULL; s_cull_cap = 0;
    free(s_decode_tmp); s_decode_tmp = NULL; s_decode_cap = 0;
    free(s_pend_verts); s_pend_verts = NULL; s_pend_cap = s_pend_n = 0;
    s_vb_cap = s_vb_cursor = 0;
    s_ib_cap = s_ib_cursor = 0;
    s_null_samp = NULL;
    s_last_rc_idx = -1;
    s_vs_cb_valid = s_ps_cb_valid = 0;
    ZeroMemory(&s_pipe, sizeof s_pipe);
    ZeroMemory(s_tex_hint, sizeof s_tex_hint);
    s_init_ok = s_init_tried = 0;
}

#else

#include "nv2a_d3d11_backend.h"
int  nv2a_d3d11_backend_enabled(void) { return 0; }
int  nv2a_d3d11_backend_active(void) { return 0; }
void nv2a_d3d11_backend_init(void) {}
void nv2a_d3d11_backend_shutdown(void) {}

#endif
