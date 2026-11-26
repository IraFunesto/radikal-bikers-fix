/*
 * Native renderer (included by dsound_proxy.c). [Video] Renderer=native.
 *
 * The emulator draws the polygon list of the emulated DSP through Direct3D 8:
 * it copies 512 x 512 windows of the texture memory into a cache of 100
 * textures and lets the GPU interpolate the texture coordinates per vertex.
 * Here the list is drawn by our own Direct3D 11 device instead, into a child
 * window covering the game's: the whole texture memory (4096 x 8192 8-bit
 * texels) and the 128 palettes live on the GPU, and the pixel shader works
 * out, for every pixel, what the Gaelco hardware does (as MAME does):
 *   1/z = F3 y + F4 x + F8,  u = (F5 y + F6 x + F9) z + base.x,
 *   v = (F1 y + F2 x + F7) z + base.y,  depth = z0 z,
 * with x, y the pixel in DSP units. The emulator's per-frame window uploads
 * (the frame drops with enlarged textures) are gone.
 *
 * Polygon list entry (POLY_LIST, 32-bit words): 0 z0, 1..9 plane terms F1..F9,
 * 10 palette (bits 0-6; 127 = drawn at half opacity), 11 texture base (y << 12 | x),
 * 12 -, then vertex words (x in bits 31-16, y in bits 13-0, end flag in 15/14),
 * each followed by a word we do not need.
 * Polygons with z0 < 0 (sky backdrop first, HUD last) are drawn in list order
 * without depth test, as the emulator does.
 */
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

static int g_natOn;                         /* [Video] Renderer=native */
static const GUID g_natIidTex2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };
static HWND g_natWnd;
static ID3D11Device* g_natDev;
static ID3D11DeviceContext* g_natCtx;
static IDXGISwapChain* g_natSc;
static ID3D11RenderTargetView* g_natRtv;
static ID3D11Texture2D* g_natDepthTex; static ID3D11DepthStencilView* g_natDsv;
static ID3D11Texture2D* g_natAtlas; static ID3D11ShaderResourceView* g_natAtlasSrv;
static ID3D11Texture2D* g_natPal; static ID3D11ShaderResourceView* g_natPalSrv;
static ID3D11Buffer* g_natPolys; static ID3D11ShaderResourceView* g_natPolysSrv;
static ID3D11Buffer* g_natVb; static ID3D11Buffer* g_natCb;
static ID3D11VertexShader* g_natVs; static ID3D11PixelShader* g_natPs;
static ID3D11InputLayout* g_natLayout;
static ID3D11DepthStencilState* g_natDsTest, *g_natDsOff;
static ID3D11BlendState* g_natBlendOff, *g_natBlendHalf;
static ID3D11RasterizerState* g_natRs;
static int g_natW, g_natH, g_natAtlasUp;
static int g_natFailed;

#define NAT_MAXPOLY 32768
#define NAT_MAXVERT 262144
typedef struct { float a[4], b[4], c[4]; unsigned d[4]; } NatPoly;   /* F1-4 | F5-8 | F9 z0 - - | base pal flags - */
typedef struct { float x, y; unsigned poly; } NatVert;
typedef struct { float w, h, offx, offy, s, xmax, ymax, depthA, depthB, depthLo, pad0, pad1; } NatCb;

static const char g_natHlsl[] =
"struct Poly { float4 a; float4 b; float4 c; uint4 d; };\n"
"StructuredBuffer<Poly> polys : register(t0);\n"
"Texture2D<uint> atlas : register(t1);\n"
"Texture2D<uint> pals : register(t2);\n"
"cbuffer C : register(b0) { float W, H, offx, offy, s, xmax, ymax, depthA, depthB, depthLo, p0, p1; };\n"
"struct VI { float2 pos : POSITION; uint poly : POLY; };\n"
"struct PI { float4 pos : SV_Position; nointerpolation uint poly : POLY; };\n"
"PI vs(VI i) { PI o; o.pos = float4(i.pos.x / W * 2 - 1, 1 - i.pos.y / H * 2, 0.5, 1); o.poly = i.poly; return o; }\n"
"float4 texel(uint t, uint pal, out float a) {\n"
"    uint c = pals.Load(int3(t & 255, pal, 0));\n"
"    a = ((t & 0x8000) == 0 || (c & 0x8000) != 0) ? 1 : 0;\n"
"    return float4(((c >> 10) & 31) / 31.0, ((c >> 5) & 31) / 31.0, (c & 31) / 31.0, 1);\n"
"}\n"
"float4 ps(PI i, out float depth : SV_Depth) : SV_Target {\n"
"    Poly p = polys[i.poly];\n"
"    float x = (i.pos.x - offx) / s - xmax, y = ymax - (i.pos.y - offy) / s;\n"
"    float ooz = p.a.z * y + p.a.w * x + p.b.w;\n"
"    if (ooz <= 0) discard;\n"
"    float z = 1 / ooz;\n"
"    float u = (p.b.x * y + p.b.y * x + p.c.x) * z + (p.d.x & 0xFFF);\n"
"    float v = (p.a.x * y + p.a.y * x + p.b.z) * z + ((p.d.x >> 12) & 0x1FFF);\n"
"    float uu = u - 0.5, vv = v - 0.5;\n"
"    int ix = (int)floor(uu), iy = (int)floor(vv); float fx = uu - ix, fy = vv - iy;\n"
"    uint pal = p.d.y;\n"
"    float a00, a10, a01, a11;\n"
"    float4 c00 = texel(atlas.Load(int3(ix & 4095, iy & 8191, 0)), pal, a00);\n"
"    float4 c10 = texel(atlas.Load(int3((ix + 1) & 4095, iy & 8191, 0)), pal, a10);\n"
"    float4 c01 = texel(atlas.Load(int3(ix & 4095, (iy + 1) & 8191, 0)), pal, a01);\n"
"    float4 c11 = texel(atlas.Load(int3((ix + 1) & 4095, (iy + 1) & 8191, 0)), pal, a11);\n"
"    float4 c = lerp(lerp(c00, c10, fx), lerp(c01, c11, fx), fy);\n"
"    float a = lerp(lerp(a00, a10, fx), lerp(a01, a11, fx), fy);\n"
"    if (a <= 0) discard;\n"
"    float sz = p.c.y * z * (1.0 / 65536.0);\n"
"    depth = p.c.y > 0 ? max(depthLo, depthA - depthB / max(sz, 1e-6)) : 0.5;\n"
"    return float4(c.rgb, (p.d.z & 1) ? 0.5 * a : 1);\n"
"}\n";

typedef HRESULT (WINAPI* NatCompileFn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

static void NatLog(const char* m) {
    static HANDLE f = (HANDLE)-2;
    if (f == (HANDLE)-2) { char p[MAX_PATH]; f = NULL; if (GetEnvironmentVariableA("RB_NATLOG", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (f == INVALID_HANDLE_VALUE) f = NULL; }
    if (f) { DWORD w; WriteFile(f, m, lstrlenA(m), &w, NULL); WriteFile(f, "\r\n", 2, &w, NULL); }
}

static LRESULT CALLBACK NatWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;           /* clicks go to the game's window */
    return DefWindowProcW(h, m, w, l);
}

static int NatTargets(void) {
    if (g_natRtv) { ID3D11RenderTargetView_Release(g_natRtv); g_natRtv = NULL; }
    if (g_natDsv) { ID3D11DepthStencilView_Release(g_natDsv); g_natDsv = NULL; }
    if (g_natDepthTex) { ID3D11Texture2D_Release(g_natDepthTex); g_natDepthTex = NULL; }
    if (FAILED(IDXGISwapChain_ResizeBuffers(g_natSc, 0, g_natW, g_natH, DXGI_FORMAT_UNKNOWN, 0))) return 0;
    ID3D11Texture2D* bb = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(g_natSc, 0, &g_natIidTex2D, (void**)&bb))) return 0;
    HRESULT hr = ID3D11Device_CreateRenderTargetView(g_natDev, (ID3D11Resource*)bb, NULL, &g_natRtv);
    ID3D11Texture2D_Release(bb);
    if (FAILED(hr)) return 0;
    D3D11_TEXTURE2D_DESC td = { (UINT)g_natW, (UINT)g_natH, 1, 1, DXGI_FORMAT_D32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0 };
    if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &g_natDepthTex))) return 0;
    return SUCCEEDED(ID3D11Device_CreateDepthStencilView(g_natDev, (ID3D11Resource*)g_natDepthTex, NULL, &g_natDsv));
}

static int NatInit(HWND parent, int w, int h) {
    WNDCLASSW wc; memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = NatWndProc; wc.hInstance = GetModuleHandleW(NULL); wc.lpszClassName = L"RBNative";
    RegisterClassW(&wc);
    RECT r; GetClientRect(parent, &r);
    g_natWnd = CreateWindowExW(0, L"RBNative", L"", WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, r.right, r.bottom, parent, NULL, wc.hInstance, NULL);
    if (!g_natWnd) return 0;
    g_natW = w; g_natH = h;
    DXGI_SWAP_CHAIN_DESC sd; memset(&sd, 0, sizeof sd);
    sd.BufferDesc.Width = w; sd.BufferDesc.Height = h; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2;
    sd.OutputWindow = g_natWnd; sd.Windowed = TRUE; sd.SwapEffect = 4 /* DXGI_SWAP_EFFECT_FLIP_DISCARD */;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &sd, &g_natSc, &g_natDev, NULL, &g_natCtx))) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        if (FAILED(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &sd, &g_natSc, &g_natDev, NULL, &g_natCtx))) { NatLog("no device"); return 0; }
    }
    if (!NatTargets()) { NatLog("no targets"); return 0; }

    /* shaders */
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    NatCompileFn compile = dc ? (NatCompileFn)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { NatLog("no d3dcompiler_47"); return 0; }
    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    if (FAILED(compile(g_natHlsl, sizeof g_natHlsl - 1, "native", NULL, NULL, "vs", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &err))
        || FAILED(compile(g_natHlsl, sizeof g_natHlsl - 1, "native", NULL, NULL, "ps", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err))) {
        if (err) NatLog((const char*)ID3D10Blob_GetBufferPointer(err));
        return 0;
    }
    ID3D11Device_CreateVertexShader(g_natDev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &g_natVs);
    ID3D11Device_CreatePixelShader(g_natDev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &g_natPs);
    D3D11_INPUT_ELEMENT_DESC el[2] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "POLY", 0, DXGI_FORMAT_R32_UINT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    ID3D11Device_CreateInputLayout(g_natDev, el, 2, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), &g_natLayout);
    ID3D10Blob_Release(vsb); ID3D10Blob_Release(psb);

    /* texture memory and palettes */
    D3D11_TEXTURE2D_DESC td = { 4096, 8192, 1, 1, DXGI_FORMAT_R16_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &g_natAtlas))) { NatLog("no atlas"); return 0; }
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natAtlas, NULL, &g_natAtlasSrv);
    D3D11_TEXTURE2D_DESC pd = { 256, 128, 1, 1, DXGI_FORMAT_R16_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    ID3D11Device_CreateTexture2D(g_natDev, &pd, NULL, &g_natPal);
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natPal, NULL, &g_natPalSrv);

    /* polygons and vertices */
    D3D11_BUFFER_DESC bd = { NAT_MAXPOLY * sizeof(NatPoly), D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(NatPoly) };
    ID3D11Device_CreateBuffer(g_natDev, &bd, NULL, &g_natPolys);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv, 0, sizeof sv);
    sv.Format = DXGI_FORMAT_UNKNOWN; sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sv.Buffer.FirstElement = 0; sv.Buffer.NumElements = NAT_MAXPOLY;
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natPolys, &sv, &g_natPolysSrv);
    D3D11_BUFFER_DESC vd = { NAT_MAXVERT * sizeof(NatVert), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ID3D11Device_CreateBuffer(g_natDev, &vd, NULL, &g_natVb);
    D3D11_BUFFER_DESC cd = { sizeof(NatCb), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
    ID3D11Device_CreateBuffer(g_natDev, &cd, NULL, &g_natCb);

    /* states: depth test (less) or none; no blending or half opacity; no culling, scissor */
    D3D11_DEPTH_STENCIL_DESC dd; memset(&dd, 0, sizeof dd);
    dd.DepthEnable = TRUE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; dd.DepthFunc = D3D11_COMPARISON_LESS;
    ID3D11Device_CreateDepthStencilState(g_natDev, &dd, &g_natDsTest);
    dd.DepthEnable = FALSE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    ID3D11Device_CreateDepthStencilState(g_natDev, &dd, &g_natDsOff);
    D3D11_BLEND_DESC bl; memset(&bl, 0, sizeof bl);
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11Device_CreateBlendState(g_natDev, &bl, &g_natBlendOff);
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    ID3D11Device_CreateBlendState(g_natDev, &bl, &g_natBlendHalf);
    D3D11_RASTERIZER_DESC rd; memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.ScissorEnable = TRUE; rd.DepthClipEnable = FALSE;
    ID3D11Device_CreateRasterizerState(g_natDev, &rd, &g_natRs);
    NatLog("ready");
    return 1;
}

/* the frame: instead of the emulator's renderer (RENDER_FUNC) */
static int NatFrame(void) {
    if (g_natFailed) return 0;
    HWND parent = g_gameWnd;
    int w = *GAME_WIDTH, h = *GAME_HEIGHT;
    if (!parent || w < 160 || h < 120) return 0;
    if (!g_natDev && !NatInit(parent, w, h)) { g_natFailed = 1; NatLog("init failed: the emulator's renderer stays"); return 0; }
    {   /* follow the game window's size */
        RECT r; GetClientRect(parent, &r);
        static RECT last;
        if (memcmp(&r, &last, sizeof r)) { MoveWindow(g_natWnd, 0, 0, r.right, r.bottom, FALSE); last = r; }
        if (w != g_natW || h != g_natH) { g_natW = w; g_natH = h; if (!NatTargets()) { g_natFailed = 1; return 0; } }
    }
    if (!g_natAtlasUp) {                      /* the texture memory: the texture ROM, there from the start */
        ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natAtlas, 0, NULL, TEX_ATLAS, 4096 * 2, 0);
        g_natAtlasUp = 1;
    }
    ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natPal, 0, NULL, TEX_PALS, 256 * 2, 0);

    /* the list -> polygons and triangle fans as triangles */
    unsigned n = *POLY_COUNT, i = 0; const unsigned* L = POLY_LIST; const float* F = (const float*)L;
    D3D11_MAPPED_SUBRESOURCE mp, mv;
    if (FAILED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_natPolys, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return 0;
    if (FAILED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_natVb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mv))) { ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natPolys, 0); return 0; }
    NatPoly* P = (NatPoly*)mp.pData; NatVert* V = (NatVert*)mv.pData;
    static struct { unsigned first, count; int mode; } runs[NAT_MAXPOLY];   /* mode: 0 depth, 1 no depth, 2 half opacity */
    unsigned np = 0, nv = 0, nr = 0;
    float s = *SCALE_X, xmax = *PLANE_XMAX, ymax = *PLANE_YMAX;
    if (n > POLY_CAP) n = 0;
    while (i + 13 < n && np < NAT_MAXPOLY) {
        unsigned j = i + 13, k = 0; float vx[64], vy[64];
        for (;;) {
            if (j >= n) { i = n; break; }
            unsigned wv = L[j]; j += 2;
            if (k < 64) { vx[k] = (float)(short)(wv >> 16); vy[k] = (float)((int)((wv & 0x3fff) << 18) >> 18); k++; }
            if (((wv >> 1) ^ wv) & 0x4000) break;
        }
        if (i >= n) break;
        if (k >= 3 && nv + (k - 2) * 3 <= NAT_MAXVERT) {
            NatPoly* q = &P[np];
            q->a[0] = F[i + 1]; q->a[1] = F[i + 2]; q->a[2] = F[i + 3]; q->a[3] = F[i + 4];
            q->b[0] = F[i + 5]; q->b[1] = F[i + 6]; q->b[2] = F[i + 7]; q->b[3] = F[i + 8];
            q->c[0] = F[i + 9]; q->c[1] = F[i]; q->c[2] = q->c[3] = 0;
            unsigned pal = L[i + 10] & 0x7f;
            q->d[0] = L[i + 11] & 0x1ffffff; q->d[1] = pal; q->d[2] = pal == 0x7f; q->d[3] = 0;
            int mode = F[i] < 0 ? 1 : pal == 0x7f ? 2 : 0;
            for (unsigned t = 1; t + 1 < k; t++) {
                unsigned idx[3] = { 0, t, t + 1 };
                for (int e = 0; e < 3; e++) {
                    V[nv].x = (vx[idx[e]] + xmax) * s + g_offX;
                    V[nv].y = (ymax - vy[idx[e]]) * s + g_offY;
                    V[nv].poly = np; nv++;
                }
            }
            if (nr && runs[nr - 1].mode == mode && runs[nr - 1].first + runs[nr - 1].count == nv - (k - 2) * 3) runs[nr - 1].count += (k - 2) * 3;
            else { runs[nr].first = nv - (k - 2) * 3; runs[nr].count = (k - 2) * 3; runs[nr].mode = mode; nr++; }
            np++;
        }
        i = j;
    }
    ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natVb, 0);
    ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natPolys, 0);

    NatCb cb = { (float)w, (float)h, g_offX, g_offY, s, xmax, ymax, g_depthA, g_depthB, g_depthLo, 0, 0 };
    D3D11_MAPPED_SUBRESOURCE mc;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_natCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc))) { memcpy(mc.pData, &cb, sizeof cb); ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natCb, 0); }

    float black[4] = { 0, 0, 0, 1 };
    ID3D11DeviceContext_ClearRenderTargetView(g_natCtx, g_natRtv, black);
    ID3D11DeviceContext_ClearDepthStencilView(g_natCtx, g_natDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    ID3D11DeviceContext_OMSetRenderTargets(g_natCtx, 1, &g_natRtv, g_natDsv);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ID3D11DeviceContext_RSSetViewports(g_natCtx, 1, &vp);
    D3D11_RECT sc = { (LONG)g_offX, (LONG)g_offY, (LONG)(w - g_offX), (LONG)(h - g_offY) };   /* the picture area (bands stay black) */
    ID3D11DeviceContext_RSSetScissorRects(g_natCtx, 1, &sc);
    ID3D11DeviceContext_RSSetState(g_natCtx, g_natRs);
    UINT stride = sizeof(NatVert), off = 0;
    ID3D11DeviceContext_IASetVertexBuffers(g_natCtx, 0, 1, &g_natVb, &stride, &off);
    ID3D11DeviceContext_IASetInputLayout(g_natCtx, g_natLayout);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_natCtx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_natCtx, g_natVs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_natCtx, g_natPs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g_natCtx, 0, 1, &g_natCb);
    ID3D11DeviceContext_PSSetConstantBuffers(g_natCtx, 0, 1, &g_natCb);
    ID3D11ShaderResourceView* srv[3] = { g_natPolysSrv, g_natAtlasSrv, g_natPalSrv };
    ID3D11DeviceContext_PSSetShaderResources(g_natCtx, 0, 3, srv);
    float bf[4] = { 0, 0, 0, 0 };
    for (unsigned r = 0; r < nr; r++) {
        ID3D11DeviceContext_OMSetDepthStencilState(g_natCtx, runs[r].mode == 1 ? g_natDsOff : g_natDsTest, 0);
        ID3D11DeviceContext_OMSetBlendState(g_natCtx, runs[r].mode == 2 ? g_natBlendHalf : g_natBlendOff, bf, 0xffffffff);
        ID3D11DeviceContext_Draw(g_natCtx, runs[r].count, runs[r].first);
    }
    IDXGISwapChain_Present(g_natSc, 1, 0);
    *POLY_COUNT = 0;                          /* as the emulator's renderer does: the DSP starts a new list */
    return 1;
}

/* the emulator's own Present (IDirect3DDevice8, vtable slot 15) is skipped while we present */
static long (__stdcall* g_natRealPresent)(void*, const RECT*, const RECT*, HWND, const void*);
static long __stdcall NatPresent(void* dev, const RECT* a, const RECT* b, HWND c, const void* d) {
    if (g_natOn && g_natDev && !g_natFailed) return 0;
    return g_natRealPresent(dev, a, b, c, d);
}
static void NatHookPresent(void) {
    void** dev = *(void***)0x0B5CB814u;
    if (!dev || g_natRealPresent) return;
    void** vt = *(void***)dev; DWORD old;
    VirtualProtect(&vt[15], 4, PAGE_EXECUTE_READWRITE, &old);
    g_natRealPresent = (long (__stdcall*)(void*, const RECT*, const RECT*, HWND, const void*))vt[15];
    vt[15] = (void*)NatPresent;
    VirtualProtect(&vt[15], 4, old, &old);
}
