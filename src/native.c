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
/* enlarged textures (textures.c pictures) on the GPU: one array slice per 256 x 256 tile */
static ID3D11Texture2D* g_natHd; static ID3D11ShaderResourceView* g_natHdSrv;
static ID3D11Texture2D* g_natPrim; static ID3D11ShaderResourceView* g_natPrimSrv;     /* palette each 16 x 16 block is painted in */
static ID3D11Texture2D* g_natSnap; static ID3D11ShaderResourceView* g_natSnapSrv;     /* the palettes at the extraction */
static ID3D11Buffer* g_natXf; static ID3D11ShaderResourceView* g_natXfSrv;              /* colour transform per (palette, painted palette) */
static ID3D11Buffer* g_natTiles; static ID3D11ShaderResourceView* g_natTilesSrv;        /* tile has a picture */
static ID3D11Texture2D* g_natIdx; static ID3D11ShaderResourceView* g_natIdxSrv;         /* enlarged pictures as mixes of two colour indices */
static ID3D11Buffer* g_natXfErr; static ID3D11ShaderResourceView* g_natXfErrSrv;        /* how well each transform works (0 = exactly) */
static ID3D11SamplerState* g_natLinear;
static int g_natHdOn, g_natHdK;
static unsigned long long g_natXfHash[128];             /* palette contents the transforms were made for */
static float g_natIdxW[128][256];                       /* how often each colour index is used with each painted palette */
static int g_natFailed;

/* HUD size ([Video] HudScale, percent). The HUD and the lettering are flat polygons drawn in
   front (negative z0; the sky layers are far further back). Touching ones make one element
   (the score panel, X-LEFT, the rev counter, the arrow, a line of text); each element is scaled
   toward the edge or corner of the 4:3 picture it sits at, so it stays in place. Full-screen
   pictures are left alone. */
static int g_hudScale = 100;
/* where the score panel (top left) and the rev counter (top right) go: 0 as the game (edge of
   the 4:3 picture), 1 top corner of the screen, 2 bottom corner of the screen, 3 bottom of the
   4:3 picture */
static int g_hudScorePos, g_hudRevPos;
static int g_hudResults;                        /* the results' boxes: the HUD's size; 0 at the sides, 1 meeting in the middle as the game has them */
static void HudDbg(const char* t, int a, int b, int c, int d) { static FILE* lf; static int init; if (!init) { char e[MAX_PATH]; init = 1; if (GetEnvironmentVariableA("RB_HUDLOG2", e, sizeof e)) lf = fopen(e, "w"); }
    if (lf) { fprintf(lf, "%lu %s %d %d %d %d", GetTickCount(), t, a, b, c, d); fputc(10, lf); fflush(lf); } }
static void HudScale(void) {
    if (g_hudScale <= 0) g_hudScale = 100;
    if (g_hudScale == 100 && !g_hudScorePos && !g_hudRevPos) return;
    /* the biker select (state $FE42DA 9): its name strip and 1UP stand by the characters, wherever the camera has them */
    if (((volatile unsigned char*)(0x06578200u + 0xFE42DAu))[1] == 9) return;
    enum { HMAX = 1024 };
    static unsigned at[HMAX]; static short bx0[HMAX], bx1[HMAX], by0[HMAX], by1[HMAX]; static int par[HMAX];
    unsigned n = *POLY_COUNT, i = 0, k = 0; unsigned* L = POLY_LIST; float* F = (float*)L;
    if (n > POLY_CAP) return;
    {   /* a screen whose background is a 4:3 picture (test screen, menus, attract pictures):
           its lettering belongs to the picture, left as it is. (In a race the background is
           the sky, much wider than the screen.) */
        int lx0 = 32767, lx1 = -32767; unsigned q = 0;
        while (q + 13 < n) {
            unsigned j = q + 13;
            for (;;) {
                if (j >= n) break;
                unsigned w = L[j]; j += 2;
                if (F[q] < -1.0e6f) { int x = (short)(w >> 16); if (x < lx0) lx0 = x; if (x > lx1) lx1 = x; }
                if (((w >> 1) ^ w) & 0x4000) break;
            }
            q = j;
        }
        if (lx0 >= -300 && lx1 <= 300 && lx1 - lx0 >= 560) { HudDbg("menu", lx0, lx1, 0, 0); return; }
    }
    int npan = 0, plist = 0, px0 = 32767, px1 = -32767, py0 = 32767, py1 = -32767;      /* the results' red boxes: a list in the middle, or two columns */
    while (i + 13 < n) {
        unsigned j = i + 13; int x0 = 32767, x1 = -32767, y0 = 32767, y1 = -32767;
        for (;;) {
            if (j >= n) return;
            unsigned w = L[j]; j += 2;
            int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
            if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
            if (((w >> 1) ^ w) & 0x4000) break;
        }
        if (F[i] < 0.0f && F[i] > -1.0e6f && k < HMAX && x1 - x0 < 2000 && y1 - y0 < 2000) {
            at[k] = i; bx0[k] = (short)x0; bx1[k] = (short)x1; by0[k] = (short)y0; by1[k] = (short)y1; par[k] = k;
            if ((L[i + 10] & 0x7f) == 0x7f && x1 - x0 >= 120 && x1 - x0 <= 190) { npan++; if (x1 - x0 > 160) plist = 1; if (x0 < px0) px0 = x0; if (x1 > px1) px1 = x1; if (y0 < py0) py0 = y0; if (y1 > py1) py1 = y1; }
            k++;
        }
        i = j;
    }
    /* what never belongs together: 1 the line at the bottom (CREDITS, INSERT COINS), 2 the quarters of a square
       picture that zooms in at the middle of the screen (scaled at any size, or it jumps on its way) */
    static unsigned char cls[HMAX];
    for (unsigned a = 0; a < k; a++) {
        int w = bx1[a] - bx0[a], hh = by1[a] - by0[a];
        cls[a] = by0[a] >= -216 && by1[a] <= -180 && hh <= 34 ? 1 : (bx0[a] == 0 || bx1[a] == 0) && (by0[a] == 0 || by1[a] == 0) && w >= 60 && w - hh <= 3 && hh - w <= 3 ? 2 : 0;
    }
    for (unsigned a = 0; a < k; a++) if (cls[a] == 2) {      /* (all four quarters) */
        int q = 0;
        for (unsigned b = 0; b < k; b++) if (cls[b] && cls[b] != 1 && abs((bx1[b] - bx0[b]) - (bx1[a] - bx0[a])) <= 4) q |= 1 << ((bx0[b] == 0 ? 1 : 0) + (by0[b] == 0 ? 2 : 0));
        if (q != 15) cls[a] = 3;
    }
    for (unsigned a = 0; a < k; a++) if (cls[a] == 3) cls[a] = 0;
    /* elements: polygons whose boxes touch */
    for (unsigned a = 0; a < k; a++) for (unsigned b = a + 1; b < k; b++) {
        if (bx0[a] > bx1[b] + 3 || bx0[b] > bx1[a] + 3 || by0[a] > by1[b] + 3 || by0[b] > by1[a] + 3) continue;
        if (cls[a] != cls[b]) continue;
        /* (only their corners meet: two things, not one) */
        int ox = (bx1[a] < bx1[b] ? bx1[a] : bx1[b]) - (bx0[a] > bx0[b] ? bx0[a] : bx0[b]), oy = (by1[a] < by1[b] ? by1[a] : by1[b]) - (by0[a] > by0[b] ? by0[a] : by0[b]);
        if (ox <= 6 && oy <= 6 && bx1[a] - bx0[a] > 40 && bx1[b] - bx0[b] > 40 && by1[a] - by0[a] > 40 && by1[b] - by0[b] > 40) continue;
        int ra = a, rb = b; while (par[ra] != ra) ra = par[ra]; while (par[rb] != rb) rb = par[rb];
        if (ra != rb) par[rb] = ra;
    }
    static short gx0[HMAX], gx1[HMAX], gy0[HMAX], gy1[HMAX];
    for (unsigned a = 0; a < k; a++) { gx0[a] = 32767; gx1[a] = -32767; gy0[a] = 32767; gy1[a] = -32767; }
    for (unsigned a = 0; a < k; a++) {
        int r = a; while (par[r] != r) r = par[r]; par[a] = r;
        if (bx0[a] < gx0[r]) gx0[r] = bx0[a]; if (bx1[a] > gx1[r]) gx1[r] = bx1[a];
        if (by0[a] < gy0[r]) gy0[r] = by0[a]; if (by1[a] > gy1[r]) gy1[r] = by1[a];
    }
    static unsigned char kind[HMAX]; memset(kind, 0, k);
    int raceHud = 0;
    for (unsigned a = 0; a < k; a++) {
        unsigned b = L[at[a] + 11];
        if ((L[at[a] + 10] & 0x7f) == 0x7f && bx1[a] - bx0[a] > 190) kind[par[a]] |= 1;
        if ((b & 0xfff) == 545 && (b >> 12 & 0x1fff) == 587) { kind[par[a]] |= 2; raceHud = 1; }
    }
    int res = npan >= 2;
    if (!res) {   /* Lettering that covers much of the picture is not the race HUD: the results after a
           delivery (panels made of many pieces), menus... left as the game draws them. The race
           HUD covers about a quarter of the 4:3 picture. Back to scaling only after half a second
           of little coverage (the panels slide in). */
        static int bigScreen, calm;
        long area = 0;
        for (unsigned a = 0; a < k; a++)
            if (par[a] == (int)a && gx1[a] - gx0[a] <= 345 && gy1[a] - gy0[a] <= 260) area += (long)(gx1[a] - gx0[a]) * (gy1[a] - gy0[a]);
        if (!raceHud && area > 576L * 432 * 35 / 100) { bigScreen = 1; calm = 0; }
        if (raceHud) bigScreen = 0;   /* (the race: its own big lettering, the countdown, comes and goes) */
        else if (bigScreen && area < 576L * 432 * 30 / 100 && ++calm > 30) bigScreen = 0;
        HudDbg(bigScreen ? "BIG" : "ok", (int)area, (int)k, calm, 0);
        if (bigScreen) for (unsigned a = 0; a < k; a++) if (par[a] == (int)a) HudDbg("el", gx0[a], gx1[a], gy0[a], gy1[a]);
        if (bigScreen) HudDbg("rev", raceHud, 0, 0, 0);
        if (bigScreen) return;
    }
    /* the score panel and the rev counter, by what they are drawn with (by their size alone other lettering in that
       corner was taken for them: it went down to their place and back) */
    for (unsigned a = 0; a < k; a++) if (by0[a] < 98 && by1[a] < 100) HudDbg("poly", bx0[a], bx1[a], by0[a], by1[a]);
    float s = g_hudScale / 100.0f, is = 1.0f / s;
    /* an element keeps the edge it was scaled toward while it moves only a little (lettering that
       swings across a limit must not jump) */
    typedef struct { float cx, cy, w, h, ax, ay; } HudEl;
    static HudEl was[2][256]; static int wasN[2], wasI; HudEl* old = was[wasI]; int oldN = wasN[wasI]; wasI ^= 1; HudEl* cur = was[wasI]; int curN = 0; wasN[wasI] = 0;
    for (unsigned a = 0; a < k; a++) {
        int r = par[a];
        /* (the bottom line keeps its place; with the list, the whole screen goes together: the wobbling logo next to it
           touches its box and leaves it) */
        int pan = res && cls[r] != 1 && plist && gx1[r] - gx0[r] <= 345 ? 1 : res && cls[r] != 1 && gx1[r] >= px0 - 8 && gx0[r] <= px1 + 8 && gy1[r] >= py0 - 8 && gy0[r] <= py1 + 45;
        if (!pan && cls[r] != 2 && (gx1[r] - gx0[r] > 345 || gy1[r] - gy0[r] > 260)) { if (r == (int)a) HudDbg("skip", gx0[r], gx1[r], gy0[r], gy1[r]); continue; }      /* a full-screen picture */
        float cx = (gx0[r] + gx1[r]) * 0.5f, cy = (gy0[r] + gy1[r]) * 0.5f;
        float ax = cx < -96 ? -288.0f : cx > 96 ? 288.0f : 0.0f, ay = cy > 72 ? 216.0f : cy < -72 ? -216.0f : 0.0f;
        if (!res) {
            float ew = (float)(gx1[r] - gx0[r]), eh = (float)(gy1[r] - gy0[r]), bd = 60;
            int best = -1;
            for (int q = 0; q < oldN; q++) {
                float dx = fabsf(old[q].cx - cx), dy = fabsf(old[q].cy - cy);
                if (dx > 40 || dy > 40 || fabsf(old[q].w - ew) > 0.35f * old[q].w + 20 || fabsf(old[q].h - eh) > 0.35f * old[q].h + 20) continue;
                if (dx + dy < bd) { bd = dx + dy; best = q; }
            }
            if (best >= 0) {
                float ox = old[best].ax, oy = old[best].ay;
                if (ox != ax && fabsf(fabsf(cx) - 96) < 40 && (ox == 0 || ox * cx > 0)) ax = ox;
                if (oy != ay && fabsf(fabsf(cy) - 72) < 40 && (oy == 0 || oy * cy > 0)) ay = oy;
            }
        }
        if ((int)a == r && curN < 256) { HudEl el = { cx, cy, (float)(gx1[r] - gx0[r]), (float)(gy1[r] - gy0[r]), ax, ay }; cur[curN++] = el; wasN[wasI] = curN; }
        if (pan) {                                     /* the results: together, a box and its lettering alike */
            int mid = plist || g_hudResults;
            ax = mid ? 0 : cx < 0 ? -288.0f : 288.0f; ay = mid ? 0 : 216.0f;
            if (s > 1) continue;
        }
        /* the score panel / the rev counter: an element of their size in a top corner */
        float mx = 0, my = 0;
        int w = gx1[r] - gx0[r], hh = gy1[r] - gy0[r];
        if (pan && !plist && !g_hudResults && (g_hudScorePos == 1 || g_hudScorePos == 2)) mx = ax < 0 ? -(*PLANE_XMAX - 288.0f) : *PLANE_XMAX - 288.0f;
        if (!pan && ay == 216.0f && ax != 0.0f && kind[r] == (ax < 0 ? 1 : 2) && w > 120 && hh > 50) {
            int pos = ax < 0 ? g_hudScorePos : g_hudRevPos;
            float hw = *PLANE_XMAX;
            if (pos == 1 || pos == 2) mx = ax < 0 ? -(hw - 288.0f) : hw - 288.0f;     /* to the screen's own edge */
            if (pos == 2 || pos == 3) {                                                /* to the bottom, same margin */
                float top = ay + (gy1[r] - ay) * s, bot = ay + (gy0[r] - ay) * s;
                my = -216.0f + (216.0f - top) - bot;
            }
        }
        { static FILE* lf; static int init; if (!init) { char e[MAX_PATH]; init = 1; if (GetEnvironmentVariableA("RB_HUDLOG", e, sizeof e)) lf = fopen(e, "w"); }
          if (lf && r == (int)a) { fprintf(lf, "%lu %d..%d %d..%d a %.0f %.0f m %.0f %.0f pan %d base %d,%d", GetTickCount(), gx0[r], gx1[r], gy0[r], gy1[r], ax, ay, mx, my, pan, L[at[a] + 11] & 0xfff, L[at[a] + 11] >> 12 & 0x1fff); fputc(10, lf); fflush(lf); } }
        float* h = F + at[a];
        if (mx != 0 || my != 0) {                                                      /* (moved: the planes follow too) */
            for (int p = 0; p < 3; p++) {
                static const int ja[3] = { 1, 3, 5 }, jb[3] = { 2, 4, 6 }, jc[3] = { 7, 8, 9 };
                h[jc[p]] -= (h[ja[p]] * my + h[jb[p]] * mx) * is;   /* (in the scaled planes' terms) */
            }
        }
        /* the texture planes follow: P(x, y) = A y + B x + C at the old position */
        for (int p = 0; p < 3; p++) {
            static const int ia[3] = { 1, 3, 5 }, ib[3] = { 2, 4, 6 }, ic[3] = { 7, 8, 9 };
            float A = h[ia[p]], B = h[ib[p]];
            h[ic[p]] += A * (ay - ay * is) + B * (ax - ax * is);
            h[ia[p]] = A * is; h[ib[p]] = B * is;
        }
        for (unsigned j = at[a] + 13; j < n; j += 2) {
            unsigned w = L[j];
            int x = (short)(w >> 16), y = (int)((w & 0x3fff) << 18) >> 18;
            int nx = (int)floorf(ax + (x - ax) * s + mx + 0.5f), ny = (int)floorf(ay + (y - ay) * s + my + 0.5f);
            if (ny < -8190) ny = -8190; if (ny > 8190) ny = 8190;
            L[j] = ((unsigned)nx << 16) | (w & 0xC000) | ((unsigned)ny & 0x3fff);
            if (((w >> 1) ^ w) & 0x4000) break;
        }
    }
}
static int g_natActive;                         /* this frame was drawn by us */
/* test keys (while playing): F9 polygon growth, F10 index-mix pictures, F11 edge-on strips, F8 exact corners; each press toggles */
static int g_natKeys = 1 | 8;                   /* (polygon growth and exact corners off by default) */
static int g_natTestKeys;                       /* [Debug] TestKeys=1 */
/* [Video] options (launcher): antialiasing samples, vsync, refresh rate (0 = the desktop's) */
static int g_natMsaa, g_natVsync = 1, g_natHz;
static void NatLog(const char* m);
static void NatKeys(void) {
    if (!g_natTestKeys) return;
    static SHORT prev[4]; static const int vk[4] = { VK_F9, VK_F10, VK_F11, VK_F8 };
    static int init; if (!init) { char e[16]; init = 1; if (GetEnvironmentVariableA("RB_KEYS", e, sizeof e)) g_natKeys = atoi(e); }
    for (int q = 0; q < 4; q++) {
        SHORT st = GetAsyncKeyState(vk[q]);
        if ((st & 0x8000) && !(prev[q] & 0x8000)) {
            g_natKeys ^= 1 << q;
            char m[120]; wsprintfA(m, "keys: growth %s, index mix %s, edge-on strips %s, exact corners %s", g_natKeys & 1 ? "OFF" : "on", g_natKeys & 2 ? "OFF" : "on", g_natKeys & 4 ? "SHOWN" : "removed", g_natKeys & 8 ? "OFF" : "on"); NatLog(m);
        }
        prev[q] = st;
    }
}

#define NAT_MAXPOLY 8192
#define NAT_MAXVERT 98304
typedef struct { float a[4], b[4], c[4]; unsigned d[4]; float e[4]; } NatPoly;   /* F1-4 | F5-8 | F9 z0 - - | base pal flags - | texel bounds u0 u1 v0 v1 */
typedef struct { float x, y; unsigned poly; } NatVert;
typedef struct { float w, h, offx, offy, s, xmax, ymax, depthA, depthB, depthLo; unsigned hd, hdK; } NatCb;

/* how the frame's polygons are kept, and the pictures between two frames */
#include "tween.c"
static const unsigned short* g_natPals;         /* the palettes of the frame being drawn */
/* [Video] InternalScale (percent): drawn larger than the screen, then brought down to it.
   [Video] FrameRate: 60 the game's own; 120, 240: up to that many pictures a second; 0: as many as possible */
static int g_natScale = 100, g_natFps = 60;
static int g_natSharp;                          /* [Video] Sharpness (percent): 0 = the picture as drawn */
static int g_natTw;                             /* the pictures are drawn by a thread of their own, between the game's frames */
static CRITICAL_SECTION g_natCs; static volatile LONG g_natWant;
static void NatLock(void) { if (!g_natTw) return; InterlockedIncrement(&g_natWant); EnterCriticalSection(&g_natCs); InterlockedDecrement(&g_natWant); }
static void NatUnlock(void) { if (g_natTw) LeaveCriticalSection(&g_natCs); }

static const char g_natHlsl[] =
"struct Poly { float4 a; float4 b; float4 c; uint4 d; float4 e; };\n"
"StructuredBuffer<Poly> polys : register(t0);\n"
"Texture2D<uint> atlas : register(t1);\n"
"Texture2D<uint> pals : register(t2);\n"
"Texture2DArray<float4> hd : register(t3);\n"
"Texture2D<uint> prim : register(t4);\n"
"Texture2D<uint> snap : register(t5);\n"
"StructuredBuffer<float4> xf : register(t6);\n"
"StructuredBuffer<uint> tiles : register(t7);\n"
"Texture2DArray<uint4> idxmap : register(t8);\n"
"StructuredBuffer<float> xerr : register(t9);\n"
"SamplerState lin : register(s0);\n"
"cbuffer C : register(b0) { float W, H, offx, offy, s, xmax, ymax, depthA, depthB, depthLo; uint hdOn, hdK; };\n"
"struct VI { float2 pos : POSITION; uint poly : POLY; };\n"
"struct PI { float4 pos : SV_Position; nointerpolation uint poly : POLY; };\n"
"PI vs(VI i) { PI o; o.pos = float4(i.pos.x / W * 2 - 1, 1 - i.pos.y / H * 2, 0.5, 1); o.poly = i.poly; return o; }\n"
"float3 rgb(uint c) { return float3(((c >> 10) & 31) / 31.0, ((c >> 5) & 31) / 31.0, (c & 31) / 31.0); }\n"
"float3 imix(uint4 m, uint pal) { return lerp(rgb(pals.Load(int3(m.x, pal, 0))), rgb(pals.Load(int3(m.y, pal, 0))), m.z / 255.0); }\n"
"float4 texel(uint t, uint pal, out float a) {\n"
"    uint c = pals.Load(int3(t & 255, pal, 0));\n"
"    a = ((t & 0x8000) == 0 || (c & 0x8000) != 0) ? 1 : 0;\n"
"    return float4(rgb(c), 1);\n"
"}\n"
"float3 xfa(uint k, float3 c) { return float3(dot(xf[k].xyz, c) + xf[k].w, dot(xf[k + 1].xyz, c) + xf[k + 1].w, dot(xf[k + 2].xyz, c) + xf[k + 2].w); }\n"
/* what the colour transform misses on texel (x, y): the palette colour now minus the transformed one */
"float3 resid(int x, int y, uint pal) {\n"
"    x &= 4095; y &= 8191;\n"
"    uint i = atlas.Load(int3(x, y, 0)) & 255, sp = prim.Load(int3(x >> 4, y >> 4, 0));\n"
"    return rgb(pals.Load(int3(i, pal, 0))) - xfa((pal * 128 + sp) * 3, rgb(snap.Load(int3(i, sp, 0))));\n"
"}\n"
"float4 ps(PI i, out float depth : SV_Depth) : SV_Target {\n"
"    Poly p = polys[i.poly];\n"
"    float x = (i.pos.x - offx) / s - xmax, y = ymax - (i.pos.y - offy) / s;\n"
"    float ooz = p.a.z * y + p.a.w * x + p.b.w;\n"
"    if (ooz <= 0) discard;\n"
"    float z = 1 / ooz;\n"
/* kept half a texel inside the polygon's own texels: the filtering must not pick up the
   texture next to it in the texture memory (e.g. a line of hair colour across a face) */
"    float u = clamp((p.b.x * y + p.b.y * x + p.c.x) * z, p.e.x, p.e.y) + (p.d.x & 0xFFF);\n"
"    float v = clamp((p.a.x * y + p.a.y * x + p.b.z) * z, p.e.z, p.e.w) + ((p.d.x >> 12) & 0x1FFF);\n"
"    float uu = u - 0.5, vv = v - 0.5;\n"
"    int ix = (int)floor(uu), iy = (int)floor(vv); float fx = uu - ix, fy = vv - iy;\n"
"    uint pal = p.d.y; int yo = (p.d.z & 2) ? 8192 : 0;\n"
"    float4 c; float a;\n"
"    float wu = u - 4096 * floor(u / 4096), wv = v - 8192 * floor(v / 8192);\n"
"    uint tile = ((uint)wv >> 8) * 16 + ((uint)wu >> 8);\n"
"    float2 gx = ddx(float2(u, v)) * (32.0 / 34 / 256), gy = ddy(float2(u, v)) * (32.0 / 34 / 256);\n"
"    if (hdOn != 0 && yo == 0 && tiles[tile] != 0) {\n"
/* the enlarged picture of the tile (its texel centres line up with the original's) */
/* each slice has a border of 1/34 of its size taken from the neighbouring tiles: no seam at the tile edges */
/* (gradients from the continuous coordinates: the jump at the tile edge must not pick the smallest mipmap) */
/* (a strip seen edge-on: the same wide footprint both ways, so the average of what is squeezed in) */
"        if (p.d.w != 0) { float2 gm = dot(gx, gx) > dot(gy, gy) ? gx : gy; gx = gm; gy = gm.yx * float2(1, -1); }\n"
"        float4 h = hd.SampleGrad(lin, float3(1.0 / 34 + (wu - (tile & 15) * 256) / 256 * (32.0 / 34), 1.0 / 34 + (wv - (tile >> 4) * 256) / 256 * (32.0 / 34), tile), gx, gy);\n"
"        a = h.a;\n"
"        uint sp = prim.Load(int3((uint)wu >> 4, (uint)wv >> 4, 0));\n"
"        float3 r = lerp(lerp(resid(ix, iy, pal), resid(ix + 1, iy, pal), fx), lerp(resid(ix, iy + 1, pal), resid(ix + 1, iy + 1, pal), fx), fy);\n"
"        c = float4(saturate(xfa((pal * 128 + sp) * 3, h.rgb) + r), 1);\n"
/* When this palette does not follow from the one the picture was enlarged in (another
   font colour, another sprite sharing the texels), the transform cannot give it back and
   it would come out low-resolution: then the enlarged picture is read as mixes of two
   colour indices, coloured with this palette (sharp edges, exact colours). Only close
   up: far away the filtered picture above is better. */
"        float S = hdK * 272.0, foot = max(length(gx), length(gy)) * S;\n"
"        if ((hdOn & 2) == 0 && xerr[pal * 128 + sp] > 0.02 && foot < 1.5) {\n"
"            float2 hp = float2(hdK * 8 + (wu - (tile & 15) * 256) * hdK, hdK * 8 + (wv - (tile >> 4) * 256) * hdK) - 0.5;\n"
"            int2 b0 = (int2)floor(hp); float2 fr = hp - b0; int sm = (int)S - 1;\n"
"            int x0 = clamp(b0.x, 0, sm), x1 = clamp(b0.x + 1, 0, sm), y0 = clamp(b0.y, 0, sm), y1 = clamp(b0.y + 1, 0, sm);\n"
/* (only the pixels that are not see-through: the hidden colour of a hole must not tint its edge) */
"            uint4 q00 = idxmap.Load(int4(x0, y0, tile, 0)), q10 = idxmap.Load(int4(x1, y0, tile, 0)), q01 = idxmap.Load(int4(x0, y1, tile, 0)), q11 = idxmap.Load(int4(x1, y1, tile, 0));\n"
"            float4 wq = float4((1 - fr.x) * (1 - fr.y), fr.x * (1 - fr.y), (1 - fr.x) * fr.y, fr.x * fr.y) * float4(q00.w > 0, q10.w > 0, q01.w > 0, q11.w > 0);\n"
"            float sw = wq.x + wq.y + wq.z + wq.w;\n"
"            if (sw > 0) c.rgb = (imix(q00, pal) * wq.x + imix(q10, pal) * wq.y + imix(q01, pal) * wq.z + imix(q11, pal) * wq.w) / sw;\n"
"        }\n"
/* kept within the colours of the four original texels around (a little margin): the
   enlarging leaves halos at the borders between neighbouring textures, and a few
   coloured specks; the detail it adds stays */
"        float o00, o10, o01, o11;\n"
"        float3 t00 = texel(atlas.Load(int3(ix & 4095, iy & 8191, 0)), pal, o00).rgb;\n"
"        float3 t10 = texel(atlas.Load(int3((ix + 1) & 4095, iy & 8191, 0)), pal, o10).rgb;\n"
"        float3 t01 = texel(atlas.Load(int3(ix & 4095, (iy + 1) & 8191, 0)), pal, o01).rgb;\n"
"        float3 t11 = texel(atlas.Load(int3((ix + 1) & 4095, (iy + 1) & 8191, 0)), pal, o11).rgb;\n"
"        float3 big = float3(9, 9, 9);\n"
"        float3 mn = min(min(o00 > 0 ? t00 : big, o10 > 0 ? t10 : big), min(o01 > 0 ? t01 : big, o11 > 0 ? t11 : big)) - 0.015;\n"
"        float3 mx = max(max(o00 > 0 ? t00 : -big, o10 > 0 ? t10 : -big), max(o01 > 0 ? t01 : -big, o11 > 0 ? t11 : -big)) + 0.015;\n"
/* (only close up: where many texels fall on one pixel, e.g. a strip of face seen edge-on,
   the filtered average is right and pulling it back to single texels shows a hard line) */
"        if (foot < 1.0) c.rgb = clamp(c.rgb, mn, mx);\n"
/* see-through as in THIS palette (the picture's own palette may hide other texels): the
   enlarged picture only shapes the edges between see-through and solid */
"        float on = o00 + o10 + o01 + o11;\n"
"        a = on <= 0 ? 0 : on >= 4 ? 1 : a;\n"
"    } else {\n"
"        float a00, a10, a01, a11;\n"
"        float4 c00 = texel(atlas.Load(int3(ix & 4095, (iy & 8191) + yo, 0)), pal, a00);\n"
"        float4 c10 = texel(atlas.Load(int3((ix + 1) & 4095, (iy & 8191) + yo, 0)), pal, a10);\n"
"        float4 c01 = texel(atlas.Load(int3(ix & 4095, ((iy + 1) & 8191) + yo, 0)), pal, a01);\n"
"        float4 c11 = texel(atlas.Load(int3((ix + 1) & 4095, ((iy + 1) & 8191) + yo, 0)), pal, a11);\n"
"        c = lerp(lerp(c00, c10, fx), lerp(c01, c11, fx), fy);\n"
"        a = lerp(lerp(a00, a10, fx), lerp(a01, a11, fx), fy);\n"
"    }\n"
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

static ID3D11Texture2D* g_natMsTex; static ID3D11RenderTargetView* g_natMsRtv; static ID3D11Texture2D* g_natBack;
static int g_natSamples = 1;
static int g_natIW, g_natIH; static float g_natK = 1;          /* size drawn at, and how much larger than the screen */
static ID3D11Texture2D* g_natInt; static ID3D11RenderTargetView* g_natIntRtv; static ID3D11ShaderResourceView* g_natIntSrv;
static int NatTargets(void) {
    if (g_natIntSrv) { ID3D11ShaderResourceView_Release(g_natIntSrv); g_natIntSrv = NULL; }
    if (g_natIntRtv) { ID3D11RenderTargetView_Release(g_natIntRtv); g_natIntRtv = NULL; }
    if (g_natInt) { ID3D11Texture2D_Release(g_natInt); g_natInt = NULL; }
    if (g_natMsRtv) { ID3D11RenderTargetView_Release(g_natMsRtv); g_natMsRtv = NULL; }
    if (g_natMsTex) { ID3D11Texture2D_Release(g_natMsTex); g_natMsTex = NULL; }
    if (g_natBack) { ID3D11Texture2D_Release(g_natBack); g_natBack = NULL; }
    if (g_natRtv) { ID3D11RenderTargetView_Release(g_natRtv); g_natRtv = NULL; }
    if (g_natDsv) { ID3D11DepthStencilView_Release(g_natDsv); g_natDsv = NULL; }
    if (g_natDepthTex) { ID3D11Texture2D_Release(g_natDepthTex); g_natDepthTex = NULL; }
    if (FAILED(IDXGISwapChain_ResizeBuffers(g_natSc, 0, g_natW, g_natH, DXGI_FORMAT_UNKNOWN, 0))) return 0;
    ID3D11Texture2D* bb = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(g_natSc, 0, &g_natIidTex2D, (void**)&bb))) return 0;
    HRESULT hr = ID3D11Device_CreateRenderTargetView(g_natDev, (ID3D11Resource*)bb, NULL, &g_natRtv);
    g_natBack = bb;                                     /* (kept: the antialiased picture is resolved into it) */
    if (FAILED(hr)) return 0;
    g_natK = g_natScale > 400 ? 4.0f : g_natScale > 100 ? g_natScale / 100.0f : 1.0f;
    for (int bad = 0;; bad = g_natK <= 1) {
        g_natIW = (int)(g_natW * g_natK + 0.5f); g_natIH = (int)(g_natH * g_natK + 0.5f);
        if (g_natK <= 1 && (g_natSharp <= 0 || bad)) break;
        D3D11_TEXTURE2D_DESC nd = { (UINT)g_natIW, (UINT)g_natIH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
        if (g_natIW <= 16384 && g_natIH <= 16384 && SUCCEEDED(ID3D11Device_CreateTexture2D(g_natDev, &nd, NULL, &g_natInt)) &&
            SUCCEEDED(ID3D11Device_CreateRenderTargetView(g_natDev, (ID3D11Resource*)g_natInt, NULL, &g_natIntRtv)) &&
            SUCCEEDED(ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natInt, NULL, &g_natIntSrv))) break;
        if (g_natIntRtv) { ID3D11RenderTargetView_Release(g_natIntRtv); g_natIntRtv = NULL; }
        if (g_natInt) { ID3D11Texture2D_Release(g_natInt); g_natInt = NULL; }
        NatLog("internal size too large: smaller"); g_natK = g_natK > 2 ? 2.0f : 1.0f;
    }
    /* antialiasing: draw into a multisampled picture, resolved into the back buffer */
    g_natSamples = 1;
    for (int n = g_natMsaa; n >= 2; n >>= 1) {
        UINT q = 0;
        if (SUCCEEDED(ID3D11Device_CheckMultisampleQualityLevels(g_natDev, DXGI_FORMAT_R8G8B8A8_UNORM, n, &q)) && q > 0) { g_natSamples = n; break; }
    }
    if (g_natSamples > 1) {
        D3D11_TEXTURE2D_DESC md = { (UINT)g_natIW, (UINT)g_natIH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { (UINT)g_natSamples, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
        if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &md, NULL, &g_natMsTex)) ||
            FAILED(ID3D11Device_CreateRenderTargetView(g_natDev, (ID3D11Resource*)g_natMsTex, NULL, &g_natMsRtv))) {
            if (g_natMsTex) { ID3D11Texture2D_Release(g_natMsTex); g_natMsTex = NULL; }
            if (g_natMsaa > 2) { g_natMsaa >>= 1; NatLog("antialiasing: no memory, half of it"); return NatTargets(); }
            g_natSamples = 1;
        }
    }
    D3D11_TEXTURE2D_DESC td = { (UINT)g_natIW, (UINT)g_natIH, 1, 1, DXGI_FORMAT_D32_FLOAT, { (UINT)g_natSamples, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0 };
    if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &g_natDepthTex))) {
        if (g_natMsaa > 1) { g_natMsaa >>= 1; return NatTargets(); }
        if (g_natScale > 100) { g_natScale = 100; return NatTargets(); }
        return 0;
    }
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
    {   /* at most one frame queued: no holds when the queue fills, and less input delay */
        static const GUID iidDxgiDevice1 = { 0x77db970f, 0x6276, 0x48ba, { 0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c } };
        IDXGIDevice1* d1 = NULL;
        if (SUCCEEDED(ID3D11Device_QueryInterface(g_natDev, &iidDxgiDevice1, (void**)&d1)) && d1) { IDXGIDevice1_SetMaximumFrameLatency(d1, 1); IDXGIDevice1_Release(d1); }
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
    D3D11_TEXTURE2D_DESC td = { 4096, 8192 + 1536 /* PM_EXT */ + 164 /* PM_LH */, 1, 1, DXGI_FORMAT_R16_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &g_natAtlas))) { NatLog("no atlas"); return 0; }
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natAtlas, NULL, &g_natAtlasSrv);
    D3D11_TEXTURE2D_DESC pd = { 256, 128 + 32 /* PM_MPALS */, 1, 1, DXGI_FORMAT_R16_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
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

/* colour transform from painted palette sp (as at the extraction) to palette pal (now),
   fitted on the colours sp's texels use: rows r, g, b of (m0 m1 m2 | m3), 0..1 units */
static float NatFit(int pal, int sp, float out[12]) {
    const unsigned short* Ps = g_texSnap + sp * 256, *Pd = g_natPals + pal * 256;
    if (sp == pal && !memcmp(Ps, Pd, 512)) { float id[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 }; memcpy(out, id, sizeof id); return 0; }
    double A[4][4] = { { 0 } }, B[4][3] = { { 0 } }, n = 0;
    for (int i = 0; i < 256; i++) {
        double w = g_natIdxW[sp][i]; if (w <= 0) continue;
        unsigned s5 = Ps[i], d5 = Pd[i];
        double v[4] = { ((s5 >> 10) & 31) / 31.0, ((s5 >> 5) & 31) / 31.0, (s5 & 31) / 31.0, 1 }, t[3] = { ((d5 >> 10) & 31) / 31.0, ((d5 >> 5) & 31) / 31.0, (d5 & 31) / 31.0 };
        for (int r = 0; r < 4; r++) { for (int c = 0; c < 4; c++) A[r][c] += w * v[r] * v[c]; for (int c = 0; c < 3; c++) B[r][c] += w * v[r] * t[c]; }
        n += w;
    }
    double l = 1e-3 * (n + 1), M[4][7];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) M[r][c] = A[r][c] + (r == c && r < 3 ? l : 0) + (r == 3 && c == 3 ? 1e-9 : 0);
        for (int c = 0; c < 3; c++) M[r][4 + c] = B[r][c] + (r == c ? l : 0);
    }
    for (int c = 0; c < 4; c++) {
        int pv = c; for (int r = c + 1; r < 4; r++) if (fabs(M[r][c]) > fabs(M[pv][c])) pv = r;
        if (pv != c) for (int q = 0; q < 7; q++) { double t = M[c][q]; M[c][q] = M[pv][q]; M[pv][q] = t; }
        double d = M[c][c]; if (fabs(d) < 1e-12) d = 1e-12;
        for (int q = 0; q < 7; q++) M[c][q] /= d;
        for (int r = 0; r < 4; r++) if (r != c) { double f = M[r][c]; for (int q = 0; q < 7; q++) M[r][q] -= f * M[c][q]; }
    }
    for (int o = 0; o < 3; o++) for (int in = 0; in < 4; in++) out[o * 4 + in] = (float)M[in][4 + o];
    /* what it leaves over, for the spread of the colours */
    double err = 0, tot = 0, mean[3] = { 0, 0, 0 };
    if (n <= 0) return 0;
    for (int i = 0; i < 256; i++) {
        double w = g_natIdxW[sp][i]; if (w <= 0) continue;
        unsigned d5 = Pd[i];
        mean[0] += w * ((d5 >> 10) & 31) / 31.0; mean[1] += w * ((d5 >> 5) & 31) / 31.0; mean[2] += w * (d5 & 31) / 31.0;
    }
    for (int o = 0; o < 3; o++) mean[o] /= n;
    for (int i = 0; i < 256; i++) {
        double w = g_natIdxW[sp][i]; if (w <= 0) continue;
        unsigned s5 = Ps[i], d5 = Pd[i];
        double v[4] = { ((s5 >> 10) & 31) / 31.0, ((s5 >> 5) & 31) / 31.0, (s5 & 31) / 31.0, 1 }, t[3] = { ((d5 >> 10) & 31) / 31.0, ((d5 >> 5) & 31) / 31.0, (d5 & 31) / 31.0 };
        for (int o = 0; o < 3; o++) {
            double pr = out[o * 4] * v[0] + out[o * 4 + 1] * v[1] + out[o * 4 + 2] * v[2] + out[o * 4 + 3];
            err += w * (t[o] - pr) * (t[o] - pr); tot += w * (t[o] - mean[o]) * (t[o] - mean[o]);
        }
    }
    return (float)(err / (tot + 1e-3 * n));
}

/* the transforms of palette pal, made again when its colours change (flashing, fades) */
static void NatPalXf(int pal) {
    unsigned long long h = TexPalHash(g_natPals + pal * 256) + 1;
    if (g_natXfHash[pal] == h) return;
    g_natXfHash[pal] = h;
    static float rows[128 * 12], errs[128];
    for (int sp = 0; sp < 128; sp++) errs[sp] = NatFit(pal, sp, rows + sp * 12);
    D3D11_BOX box = { (UINT)(pal * 128 * 3 * 16), 0, 0, (UINT)((pal + 1) * 128 * 3 * 16), 1, 1 };
    ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natXf, 0, &box, rows, 0, 0);
    D3D11_BOX eb = { (UINT)(pal * 128 * 4), 0, 0, (UINT)((pal + 1) * 128 * 4), 1, 1 };
    ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natXfErr, 0, &eb, errs, 0, 0);
}

/* The enlarged picture of a slice as mixes of two colour indices: for each pixel, the two
   of the four original texels around it (and how much of each) whose colours, in the
   palettes the picture was painted in, come closest to the enlarged colour. */
typedef struct { const unsigned* sl; unsigned* out; int t, k, G, S; } NatIdxJob;
static unsigned char g_natPrimAll[512][256];
static DWORD WINAPI NatIdxThread(LPVOID pv) {
    NatIdxJob* j = (NatIdxJob*)pv;
    int k = j->k, G = j->G, S = j->S, tx = (j->t & 15) * 256, ty = (j->t >> 4) * 256;
    for (int y = 0; y < S; y++) {
        float gv = ty + (y - G + 0.5f) / k - 0.5f; int iy = (int)floorf(gv); float fy = gv - iy;
        for (int x = 0; x < S; x++) {
            float gu = tx + (x - G + 0.5f) / k - 0.5f; int ix = (int)floorf(gu); float fx = gu - ix;
            unsigned p = j->sl[y * S + x];
            float h[3] = { ((p >> 16) & 255) * (31.0f / 255), ((p >> 8) & 255) * (31.0f / 255), (p & 255) * (31.0f / 255) };
            int id[4], n = 0, op = 0; float col[4][3], w[4], wt[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
            int opq[4];
            for (int q = 0; q < 4; q++) {
                int u = (ix + (q & 1)) & 4095, v = (iy + (q >> 1)) & 8191;
                unsigned short t16 = TEX_ATLAS[(v << 12) + u]; int i = t16 & 255;
                unsigned short c = g_texSnap[g_natPrimAll[v >> 4][u >> 4] * 256 + i];
                int o = !(t16 & 0x8000) || (c & 0x8000);
                int e = 0; while (e < n && id[e] != i) e++;
                if (e == n) { id[n] = i; col[n][0] = (c >> 10) & 31; col[n][1] = (c >> 5) & 31; col[n][2] = c & 31; w[n] = 0; opq[n] = o; n++; }
                w[e] += wt[q]; op |= o;
            }
            int ba = 0, bb = 0; float bf = 0, be = 1e30f;
            for (int a = 0; a < n; a++) {
                if (op && !opq[a]) continue;
                float d0 = h[0] - col[a][0], d1 = h[1] - col[a][1], d2 = h[2] - col[a][2];
                float e = d0 * d0 + d1 * d1 + d2 * d2 + 0.5f * (1 - w[a]);
                if (e < be) { be = e; ba = bb = a; bf = 0; }
                for (int b = a + 1; b < n; b++) {
                    if (op && !opq[b]) continue;
                    float dd[3] = { col[b][0] - col[a][0], col[b][1] - col[a][1], col[b][2] - col[a][2] };
                    float l2 = dd[0] * dd[0] + dd[1] * dd[1] + dd[2] * dd[2];
                    if (l2 < 1.0f) continue;                       /* same colour here: cannot tell them apart */
                    float f = (d0 * dd[0] + d1 * dd[1] + d2 * dd[2]) / l2; f = f < 0 ? 0 : f > 1 ? 1 : f;
                    float r0 = d0 - f * dd[0], r1 = d1 - f * dd[1], r2 = d2 - f * dd[2];
                    float e2 = r0 * r0 + r1 * r1 + r2 * r2 + 0.25f * (2 - w[a] - w[b]);
                    if (e2 < be) { be = e2; ba = a; bb = b; bf = f; }
                }
            }
            j->out[y * S + x] = (unsigned)id[ba] | (unsigned)id[bb] << 8 | (unsigned)(bf * 255 + 0.5f) << 16 | (op ? 0xFF000000u : 0);
        }
    }
    return 0;
}

/* the enlarged pictures loaded at the start (textures.c) go to the GPU */
static void NatHdInit(void) {
    DWORD t0 = GetTickCount();
    { char m[96]; wsprintfA(m, "replacements %d, boot %d", g_texRepN, (int)g_texCompBootDone); NatLog(m); }
    if (!g_texRepN) return;
    for (int t = 0; t < 512; t++) TexTileHash(t);
    if (!g_texCompStarted) {                             /* no tiles.txt: by the hashes of the texture memory */
        for (int t = 0; t < 512; t++) g_texFileHash[t] = g_texTileHash[t];
        g_texCompStarted = 1; CreateThread(NULL, 0, TexCompBoot, NULL, 0, NULL);
    }
    while (!g_texCompBootDone && GetTickCount() - t0 < 30000) Sleep(5);
    if (!g_texHaveSnap) { NatLog("no palettes.bin: enlarged textures off"); return; }
    for (int t = 0; t < 512; t++) TexTileHash(t);
    int k = 0;
    for (int t = 0; t < 512; t++) if (g_texComp[t].px && g_texComp[t].h == TexKey(g_texTileHash[t], TEX_COMPOSITE)) { k = g_texComp[t].k; break; }
    { char m[96]; int nc = 0; for (int t = 0; t < 512; t++) nc += g_texComp[t].px != NULL; wsprintfA(m, "pictures %d, scale %d, started %d total %d done %d boot %d", nc, k, (int)g_texCompStarted, (int)g_texCompTotal, (int)g_texCompDone, (int)g_texCompBootDone); NatLog(m); }
    if (!k) return;
    /* with smaller versions for the distance (mipmaps): no shimmering far away */
    const int W = 256 * k, G = 8 * k, S = W + 2 * G;     /* slice = tile + border of the neighbours */
    UINT mips = 1; while ((UINT)S >> mips) mips++;
    D3D11_TEXTURE2D_DESC td = { (UINT)S, (UINT)S, mips, 512, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS };
    if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &g_natHd))) { NatLog("no memory for the enlarged textures"); return; }
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natHd, NULL, &g_natHdSrv);
    static unsigned has[512];
    for (int t = 0; t < 512; t++) has[t] = g_texComp[t].px && g_texComp[t].k == k && g_texComp[t].h == TexKey(g_texTileHash[t], TEX_COMPOSITE);
    for (int t = 0; t < 512; t++) for (int b = 0; b < 256; b++) g_natPrimAll[(t >> 4) * 16 + (b >> 4)][(t & 15) * 16 + (b & 15)] = g_texPrim[t][b];
    D3D11_TEXTURE2D_DESC id = { (UINT)S, (UINT)S, 1, 512, DXGI_FORMAT_R8G8B8A8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(g_natDev, &id, NULL, &g_natIdx)))
        ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natIdx, NULL, &g_natIdxSrv);
    enum { NB = 8 };
    unsigned* sls[NB], *outs[NB]; NatIdxJob jobs[NB]; HANDLE th[NB]; int nb = 0;
    for (int q = 0; q < NB; q++) { sls[q] = (unsigned*)malloc((size_t)S * S * 4); outs[q] = (unsigned*)malloc((size_t)S * S * 4); }
    for (int t = 0; t <= 512; t++) {
        if (t == 512 || nb == NB) {                      /* a batch: index maps on all cores, then up */
            for (int q = 0; q < nb; q++) th[q] = g_natIdx ? CreateThread(NULL, 0, NatIdxThread, &jobs[q], 0, NULL) : NULL;
            for (int q = 0; q < nb; q++) if (th[q]) { WaitForSingleObject(th[q], INFINITE); CloseHandle(th[q]); }
            for (int q = 0; q < nb; q++) {
                ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natHd, (UINT)jobs[q].t * mips, NULL, sls[q], S * 4, 0);
                if (g_natIdx) ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natIdx, (UINT)jobs[q].t, NULL, outs[q], S * 4, 0);
            }
            nb = 0;
            if (t == 512) break;
        }
        unsigned* sl = sls[nb];
        if (!has[t] || !sl || !outs[nb]) continue;
        int tx = t & 15, ty = t >> 4;
        for (int y = 0; y < S; y++) {
            int ly = y - G, dy = ly < 0 ? -1 : ly >= W ? 1 : 0;
            for (int x = 0; x < S; x++) {
                int lx = x - G, dx = lx < 0 ? -1 : lx >= W ? 1 : 0;
                int nx = tx + dx, ny = ty + dy, n = nx >= 0 && nx < 16 && ny >= 0 && ny < 32 ? ny * 16 + nx : -1;
                const unsigned* px;
                if (n >= 0 && has[n]) px = g_texComp[n].px + (ly - dy * W) * W + (lx - dx * W);
                else {                                       /* no neighbour: its own edge */
                    int cx = lx < 0 ? 0 : lx >= W ? W - 1 : lx, cy = ly < 0 ? 0 : ly >= W ? W - 1 : ly;
                    px = g_texComp[t].px + cy * W + cx;
                }
                sl[y * S + x] = *px;
            }
        }
        jobs[nb].sl = sl; jobs[nb].out = outs[nb]; jobs[nb].t = t; jobs[nb].k = k; jobs[nb].G = G; jobs[nb].S = S; nb++;
    }
    for (int q = 0; q < NB; q++) { free(sls[q]); free(outs[q]); }
    for (int t = 0; t < 512; t++) { free(g_texComp[t].px); g_texComp[t].px = NULL; }   /* on the GPU now */
    ID3D11DeviceContext_GenerateMips(g_natCtx, g_natHdSrv);
    D3D11_BUFFER_DESC bd = { 512 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
    D3D11_SUBRESOURCE_DATA sd0 = { has, 0, 0 };
    ID3D11Device_CreateBuffer(g_natDev, &bd, &sd0, &g_natTiles);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv, 0, sizeof sv);
    sv.Format = DXGI_FORMAT_UNKNOWN; sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sv.Buffer.NumElements = 512;
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natTiles, &sv, &g_natTilesSrv);
    /* block palettes: 256 x 512 blocks over the atlas */
    static unsigned char prim[512][256];
    for (int t = 0; t < 512; t++) for (int b = 0; b < 256; b++) prim[(t >> 4) * 16 + (b >> 4)][(t & 15) * 16 + (b & 15)] = g_texPrim[t][b];
    D3D11_TEXTURE2D_DESC pd = { 256, 512, 1, 1, DXGI_FORMAT_R8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    D3D11_SUBRESOURCE_DATA sp = { prim, 256, 0 };
    ID3D11Device_CreateTexture2D(g_natDev, &pd, &sp, &g_natPrim);
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natPrim, NULL, &g_natPrimSrv);
    D3D11_TEXTURE2D_DESC nd = { 256, 128, 1, 1, DXGI_FORMAT_R16_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    D3D11_SUBRESOURCE_DATA sn = { g_texSnap, 512, 0 };
    ID3D11Device_CreateTexture2D(g_natDev, &nd, &sn, &g_natSnap);
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natSnap, NULL, &g_natSnapSrv);
    /* transforms: 128 x 128 x 3 rows */
    D3D11_BUFFER_DESC xd = { 128 * 128 * 3 * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16 };
    ID3D11Device_CreateBuffer(g_natDev, &xd, NULL, &g_natXf);
    sv.Buffer.NumElements = 128 * 128 * 3;
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natXf, &sv, &g_natXfSrv);
    D3D11_BUFFER_DESC ed = { 128 * 128 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4 };
    ID3D11Device_CreateBuffer(g_natDev, &ed, NULL, &g_natXfErr);
    sv.Buffer.NumElements = 128 * 128;
    ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_natXfErr, &sv, &g_natXfErrSrv);
    /* which colours each painted palette uses (weights of the fits) */
    for (int y = 0; y < 8192; y++) {
        const unsigned short* row = TEX_ATLAS + (y << 12);
        for (int x = 0; x < 4096; x++) g_natIdxW[prim[y >> 4][x >> 4]][row[x] & 0xFF] += 1;
    }
    D3D11_SAMPLER_DESC smp; memset(&smp, 0, sizeof smp);
    smp.Filter = D3D11_FILTER_ANISOTROPIC; smp.MaxAnisotropy = 8; smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; smp.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11Device_CreateSamplerState(g_natDev, &smp, &g_natLinear);
    g_natHdOn = 1; g_natHdK = k;
    char m[96]; wsprintfA(m, "enlarged textures on the GPU: %dx, %d ms", k, (int)(GetTickCount() - t0)); NatLog(m);
}

/* Exact corners (like PGXP on the PlayStation). The game rounds the corners of its polygons to
   whole units of its 576 x 432 screen, so near walls and models shake by up to half a unit as the
   camera moves; but each polygon's texture planes are exact. A corner of a texture lands on a
   whole texel: where the planes give that texel is where the corner really is. Only taken when
   the texture is not squeezed there (else the whole texel is ambiguous) and every polygon using
   that corner finds the same spot (a shared corner stays shared: no cracks). */
#define NAT_CH 16384
static struct { int key; unsigned gen; float sx, sy, x0, x1, y0, y1; int n, bad; } g_natCorner[NAT_CH];
static unsigned g_natGen;
static int NatCornerSlot(int key) {
    unsigned hsh = (unsigned)key * 2654435761u >> 18;
    for (int a = 0; a < 64; a++) {
        int q = (hsh + a) & (NAT_CH - 1);
        if (g_natCorner[q].gen != g_natGen) { g_natCorner[q].gen = g_natGen; g_natCorner[q].key = key; g_natCorner[q].n = 0; g_natCorner[q].bad = 0; g_natCorner[q].sx = g_natCorner[q].sy = 0; g_natCorner[q].x0 = g_natCorner[q].y0 = 1e9f; g_natCorner[q].x1 = g_natCorner[q].y1 = -1e9f; return q; }
        if (g_natCorner[q].key == key) return q;
    }
    return -1;
}
/* the exact spot of corner (x, y) of the polygon with planes F, or 0 */
static int NatExactCorner(const float* F, float x, float y, float* ox, float* oy) {
    float o = F[3] * y + F[4] * x + F[8], o2 = F[3] * y + F[4] * (x + 1) + F[8], o3 = F[3] * (y + 1) + F[4] * x + F[8];
    if (o <= 0 || o2 <= 0 || o3 <= 0) return 0;
    float u = (F[5] * y + F[6] * x + F[9]) / o, v = (F[1] * y + F[2] * x + F[7]) / o;
    float du = fabsf((F[5] * y + F[6] * (x + 1) + F[9]) / o2 - u) + fabsf((F[5] * (y + 1) + F[6] * x + F[9]) / o3 - u);
    float dv = fabsf((F[1] * y + F[2] * (x + 1) + F[7]) / o2 - v) + fabsf((F[1] * (y + 1) + F[2] * x + F[7]) / o3 - v);
    float d = du > dv ? du : dv;
    if (d >= 0.7f) return 0;
    float us = floorf(u + 0.5f), vs = floorf(v + 0.5f);
    if (fabsf(u - us) > d * 0.75f + 0.02f || fabsf(v - vs) > d * 0.75f + 0.02f) return 0;
    double a11 = F[6] - us * F[4], a12 = F[5] - us * F[3], b1 = us * F[8] - F[9];
    double a21 = F[2] - vs * F[4], a22 = F[1] - vs * F[3], b2 = vs * F[8] - F[7];
    double det = a11 * a22 - a12 * a21;
    if (fabs(det) < 1e-12) return 0;
    double px = (b1 * a22 - a12 * b2) / det, py = (a11 * b2 - a21 * b1) / det;
    if (fabs(px - x) > 0.8 || fabs(py - y) > 0.8) return 0;
    *ox = (float)px; *oy = (float)py; return 1;
}
/* Corners followed over the frames (far away the texel of a corner cannot be told from one frame).
   The game truncates corners toward zero, so the true corner is within one unit of it, away from
   zero: each frame that gives a range of texture coordinates the corner's fixed texture point must
   be in. Intersecting those ranges while the camera moves pins the point down; the planes then
   place it exactly on the screen every frame. */
#define NAT_TC 65536
typedef struct { unsigned base; unsigned char pal, age; unsigned short seen; float ulo, uhi, vlo, vhi, lx, ly; } NatTrack;
static NatTrack g_natTrack[NAT_TC];
static unsigned short g_natFrameNo;
static float NatU(const float* F, float x, float y, float* v) { float o = F[3] * y + F[4] * x + F[8]; *v = (F[1] * y + F[2] * x + F[7]) / o; return (F[5] * y + F[6] * x + F[9]) / o; }
static int NatPlace(const float* F, double us, double vs, float* ox, float* oy) {
    double a11 = F[6] - us * F[4], a12 = F[5] - us * F[3], b1 = us * F[8] - F[9];
    double a21 = F[2] - vs * F[4], a22 = F[1] - vs * F[3], b2 = vs * F[8] - F[7];
    double det = a11 * a22 - a12 * a21;
    if (fabs(det) < 1e-12) return 0;
    *ox = (float)((b1 * a22 - a12 * b2) / det); *oy = (float)((a11 * b2 - a21 * b1) / det); return 1;
}
static int NatTrackCorner(const float* F, unsigned base, unsigned pal, float x, float y, float* ox, float* oy) {
    float xs[2] = { x, x + (x >= 0 ? 1.0f : -1.0f) }, ys[2] = { y, y + (y >= 0 ? 1.0f : -1.0f) };
    float ulo = 1e30f, uhi = -1e30f, vlo = 1e30f, vhi = -1e30f;
    for (int a = 0; a < 2; a++) for (int b = 0; b < 2; b++) {
        if (F[3] * ys[b] + F[4] * xs[a] + F[8] <= 0) return -1;
        float v, u = NatU(F, xs[a], ys[b], &v);
        if (u < ulo) ulo = u; if (u > uhi) uhi = u; if (v < vlo) vlo = v; if (v > vhi) vhi = v;
    }
    if (uhi - ulo > 16 || vhi - vlo > 16) return -1;                /* texture squeezed: this polygon cannot tell (abstains) */
    float v, u = NatU(F, x, y, &v);
    int bu = (int)floorf(u * 0.25f), bv = (int)floorf(v * 0.25f);
    NatTrack* hit = NULL, *freeSlot = NULL;
    for (int du = -1; du <= 1 && !hit; du++) for (int dv = -1; dv <= 1 && !hit; dv++) {
        unsigned hsh = (base * 2654435761u) ^ ((unsigned)(bu + du) * 40503u) ^ ((unsigned)(bv + dv) * 2246822519u) ^ (pal * 97u);
        for (int pr = 0; pr < 8; pr++) {
            NatTrack* e = &g_natTrack[(hsh + pr) & (NAT_TC - 1)];
            unsigned short ago = (unsigned short)(g_natFrameNo - e->seen);
            if (e->base == 0 || ago > 30) { if (!freeSlot && du == 0 && dv == 0) freeSlot = e; continue; }
            if (e->base == base + 1 && e->pal == pal && fabsf(e->lx - x) < 8 && fabsf(e->ly - y) < 8
                && e->ulo - 0.5f <= uhi && ulo <= e->uhi + 0.5f && e->vlo - 0.5f <= vhi && vlo <= e->vhi + 0.5f) { hit = e; break; }
        }
    }
    if (!hit) {
        if (!freeSlot) return 0;
        hit = freeSlot; hit->base = base + 1; hit->pal = (unsigned char)pal; hit->age = 0;
        hit->ulo = ulo; hit->uhi = uhi; hit->vlo = vlo; hit->vhi = vhi;
    } else if (hit->seen != g_natFrameNo) {                         /* (once a frame: a corner shared by two polygons) */
        float nlo = hit->ulo > ulo ? hit->ulo : ulo, nhi = hit->uhi < uhi ? hit->uhi : uhi;
        float mlo = hit->vlo > vlo ? hit->vlo : vlo, mhi = hit->vhi < vhi ? hit->vhi : vhi;
        if (nlo <= nhi && mlo <= mhi) { hit->ulo = nlo; hit->uhi = nhi; hit->vlo = mlo; hit->vhi = mhi; if (hit->age < 255) hit->age++; }
        else { hit->ulo = ulo; hit->uhi = uhi; hit->vlo = vlo; hit->vhi = vhi; hit->age = 0; }
    }
    hit->seen = g_natFrameNo; hit->lx = x; hit->ly = y;
    if (hit->age < 3) return 0;
    float px, py;
    if (!NatPlace(F, 0.5 * (hit->ulo + hit->uhi), 0.5 * (hit->vlo + hit->vhi), &px, &py)) return 0;
    /* (the true corner is up to a unit away from zero) */
    float dx = x >= 0 ? px - x : x - px, dy = y >= 0 ? py - y : y - py;
    if (dx < -0.25f || dx > 1.25f || dy < -0.25f || dy > 1.25f) return 0;
    *ox = px; *oy = py; return 1;
}

static void NatCornersCollect(const unsigned* L, unsigned n) {
    const float* F = (const float*)L; unsigned i = 0;
    g_natGen++; g_natFrameNo++;
    while (i + 13 < n) {
        unsigned j = i + 13;
        int solid = F[i] > 0 && (L[i + 10] & 0x7f) != 0x7f;
        for (;;) {
            if (j >= n) return;
            unsigned wv = L[j]; j += 2;
            if (solid) {
                int x = (short)(wv >> 16), y = (int)((wv & 0x3fff) << 18) >> 18;
                int q = NatCornerSlot((x & 0xFFFF) << 16 | (y & 0xFFFF));
                if (q >= 0) {
                    float px, py;
                    int r = NatTrackCorner(F + i, L[i + 11] & 0x1ffffff, L[i + 10] & 0x7f, (float)x, (float)y, &px, &py);
                    if (r < 0) ;                                  /* (seen edge-on: follows the others) */
                    else if (r) {
                        g_natCorner[q].sx += px; g_natCorner[q].sy += py; g_natCorner[q].n++;
                        if (px < g_natCorner[q].x0) g_natCorner[q].x0 = px; if (px > g_natCorner[q].x1) g_natCorner[q].x1 = px;
                        if (py < g_natCorner[q].y0) g_natCorner[q].y0 = py; if (py > g_natCorner[q].y1) g_natCorner[q].y1 = py;
                    } else g_natCorner[q].bad = 1;
                }
            }
            if (((wv >> 1) ^ wv) & 0x4000) break;
        }
        i = j;
    }
}
static void NatCornerAdjust(float* x, float* y) {
    int key = ((int)*x & 0xFFFF) << 16 | ((int)*y & 0xFFFF);
    unsigned hsh = (unsigned)key * 2654435761u >> 18;
    for (int a = 0; a < 64; a++) {
        int q = (hsh + a) & (NAT_CH - 1);
        if (g_natCorner[q].gen != g_natGen) return;
        if (g_natCorner[q].key == key) {
            if (!g_natCorner[q].bad && g_natCorner[q].n > 0 && g_natCorner[q].x1 - g_natCorner[q].x0 < 0.25f && g_natCorner[q].y1 - g_natCorner[q].y0 < 0.25f) {
                *x = g_natCorner[q].sx / g_natCorner[q].n; *y = g_natCorner[q].sy / g_natCorner[q].n;
            }
            return;
        }
    }
}

/* Showing the frame. The game runs at 60 frames a second by its own timer; with vsync the
   screen's refresh paces it instead when it is 60 Hz or a multiple (each frame shown 1, 2 or 4
   times): one clock, no judder, no tearing. Other refresh rates: the game's timer, vsync per
   refresh. Without vsync: the game's timer, shown at once. */
#define EMU_NO_FRAME_LIMIT ((volatile int*)0x0B5CA570)
/* Our own 60 frames a second. The emulator's limiter counts whole milliseconds and makes up
   for it with a skipped frame every 250 ms (a small regular hitch, with either renderer):
   it stays off, and this waits to the microsecond instead. */
static LONGLONG g_paceT;                       /* when the last frame was let go */
static void FramePace(int hzCap) {
    static LARGE_INTEGER fq, next;
    if (!fq.QuadPart) { QueryPerformanceFrequency(&fq); timeBeginPeriod(1); }
    LONGLONG period = fq.QuadPart / hzCap;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!next.QuadPart || now.QuadPart - next.QuadPart > period * 3) next.QuadPart = now.QuadPart;
    else while (now.QuadPart < next.QuadPart) {
        LONGLONG left = (next.QuadPart - now.QuadPart) * 1000 / fq.QuadPart;
        if (left >= 2) Sleep(1); else Sleep(0);
        QueryPerformanceCounter(&now);
    }
    next.QuadPart += period;
    g_paceT = next.QuadPart - period;                 /* (by the clock, not by when this thread woke up) */
}
static LARGE_INTEGER g_tPace0, g_tPace1, g_tPres1;          /* (frame log: where the time went) */
static int NatScreenHz(void) {
    static DWORD lastCheck; static int hz;
    DWORD now = GetTickCount();
    if (!hz || now - lastCheck > 2000) {               /* the refresh of the monitor the game is on */
        lastCheck = now;
        MONITORINFOEXW mi; mi.cbSize = sizeof mi; DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        if (GetMonitorInfoW(MonitorFromWindow(g_natWnd, MONITOR_DEFAULTTONEAREST), (MONITORINFO*)&mi) &&
            EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) hz = (int)dm.dmDisplayFrequency;
        else hz = 60;
    }
    return hz;
}
static void NatPresentPaced(void) {
    int hz = NatScreenHz();
    int interval = 0, paced = 0;
    if (g_natVsync) {
        int n = (hz + 30) / 60; if (n < 1) n = 1; if (n > 4) n = 4;
        float per = (float)hz / n;
        if (per > 58.5f && per < 61.5f) { interval = n; paced = 1; }
        /* (other refresh rates: our clock, handed over without waiting; Windows shows it at the
           next refresh, no tearing. Waiting too made the two clocks add up: 20-60 ms holds) */
    }
    static int oldPace = -1; if (oldPace < 0) { char e[8]; oldPace = GetEnvironmentVariableA("RB_OLDPACE", e, sizeof e) > 0; }
    if (oldPace) { *EMU_NO_FRAME_LIMIT = 0; QueryPerformanceCounter(&g_tPace0); g_tPace1 = g_tPace0; IDXGISwapChain_Present(g_natSc, 1, 0); QueryPerformanceCounter(&g_tPres1); return; }
    *EMU_NO_FRAME_LIMIT = 1;
    QueryPerformanceCounter(&g_tPace0);
    if (!(g_sxFast & 2)) FramePace(paced ? 62 : 60);  /* our clock; with the screen pacing it, only a safety limit */
    QueryPerformanceCounter(&g_tPace1);
    IDXGISwapChain_Present(g_natSc, interval, 0);
    QueryPerformanceCounter(&g_tPres1);
    {   /* test (RB_HITCHLOG=<file>): frames that came late */
        static HANDLE f = (HANDLE)-2; static LARGE_INTEGER fq, last;
        if (f == (HANDLE)-2) { char p[MAX_PATH]; f = NULL; if (GetEnvironmentVariableA("RB_HITCHLOG", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (f == INVALID_HANDLE_VALUE) f = NULL; QueryPerformanceFrequency(&fq); }
        if (f) {
            LARGE_INTEGER t; QueryPerformanceCounter(&t);
            if (last.QuadPart) {
                int us = (int)((t.QuadPart - last.QuadPart) * 1000000 / fq.QuadPart);
                if (us > 20000) { char m[64]; DWORD w; int l = wsprintfA(m, "%u late %d us hz %d paced %d\r\n", GetTickCount(), us, hz, paced); WriteFile(f, m, l, &w, NULL); }
            }
            last = t;
        }
    }
}

/* Overlay (the save-state menu, short messages): a BGRA picture with premultiplied alpha,
   drawn over the finished frame, centred; height = ovFrac of the screen. */
static const unsigned* g_ovPix; static int g_ovW, g_ovH, g_ovDirty; static float g_ovFrac, g_ovY;
static ID3D11Texture2D* g_ovTex; static ID3D11ShaderResourceView* g_ovSrv; static int g_ovTw, g_ovTh;
static ID3D11VertexShader* g_ovVs; static ID3D11PixelShader* g_ovPs; static ID3D11BlendState* g_ovBlend;
static ID3D11Buffer* g_ovCb; static ID3D11RasterizerState* g_ovRs; static int g_ovFailed;
static const char g_ovHlsl[] =
"cbuffer R : register(b0) { float4 rect; };\n"
"Texture2D t : register(t0); SamplerState s : register(s0);\n"
"struct V { float4 p : SV_Position; float2 uv : TEXCOORD; };\n"
"V vs(uint id : SV_VertexID) { float2 q = float2(id & 1, id >> 1); V o; o.p = float4(rect.x + q.x * rect.z, rect.y - q.y * rect.w, 0, 1); o.uv = q; return o; }\n"
"float4 ps(V i) : SV_Target { return t.Sample(s, i.uv); }\n";
static void NatDrawOverlay(int w, int h) {
    if (!g_ovPix || g_ovFailed) return;
    if (!g_ovVs) {
        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
        NatCompileFn compile = dc ? (NatCompileFn)GetProcAddress(dc, "D3DCompile") : NULL;
        ID3DBlob *vb = NULL, *pb = NULL;
        if (!compile || FAILED(compile(g_ovHlsl, sizeof g_ovHlsl - 1, "ov", NULL, NULL, "vs", "vs_4_0", 0, 0, &vb, NULL)) ||
            FAILED(compile(g_ovHlsl, sizeof g_ovHlsl - 1, "ov", NULL, NULL, "ps", "ps_4_0", 0, 0, &pb, NULL))) { g_ovFailed = 1; return; }
        ID3D11Device_CreateVertexShader(g_natDev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &g_ovVs);
        ID3D11Device_CreatePixelShader(g_natDev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &g_ovPs);
        D3D11_BLEND_DESC bd; memset(&bd, 0, sizeof bd);
        bd.RenderTarget[0].BlendEnable = TRUE; bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD; bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD; bd.RenderTarget[0].RenderTargetWriteMask = 15;
        ID3D11Device_CreateBlendState(g_natDev, &bd, &g_ovBlend);
        D3D11_BUFFER_DESC cd = { 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
        ID3D11Device_CreateBuffer(g_natDev, &cd, NULL, &g_ovCb);
        D3D11_RASTERIZER_DESC rd; memset(&rd, 0, sizeof rd); rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
        ID3D11Device_CreateRasterizerState(g_natDev, &rd, &g_ovRs);
    }
    if (!g_ovTex || g_ovTw != g_ovW || g_ovTh != g_ovH) {
        if (g_ovSrv) { ID3D11ShaderResourceView_Release(g_ovSrv); g_ovSrv = NULL; }
        if (g_ovTex) { ID3D11Texture2D_Release(g_ovTex); g_ovTex = NULL; }
        D3D11_TEXTURE2D_DESC td = { (UINT)g_ovW, (UINT)g_ovH, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
        if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &g_ovTex))) return;
        ID3D11Device_CreateShaderResourceView(g_natDev, (ID3D11Resource*)g_ovTex, NULL, &g_ovSrv);
        g_ovTw = g_ovW; g_ovTh = g_ovH; g_ovDirty = 1;
    }
    if (g_ovDirty) { ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_ovTex, 0, NULL, g_ovPix, g_ovW * 4, 0); g_ovDirty = 0; }
    float ph = g_ovFrac * 2.0f, pw = ph * g_ovW / g_ovH * h / w;               /* (NDC) */
    float rect[4] = { -pw / 2, g_ovY + ph / 2, pw, ph };
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_ovCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, rect, 16); ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_ovCb, 0); }
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ID3D11DeviceContext_OMSetRenderTargets(g_natCtx, 1, &g_natRtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_natCtx, 1, &vp);
    ID3D11DeviceContext_RSSetState(g_natCtx, g_ovRs);
    ID3D11DeviceContext_IASetInputLayout(g_natCtx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_natCtx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(g_natCtx, g_ovVs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_natCtx, g_ovPs, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g_natCtx, 0, 1, &g_ovCb);
    ID3D11DeviceContext_PSSetShaderResources(g_natCtx, 0, 1, &g_ovSrv);
    ID3D11DeviceContext_PSSetSamplers(g_natCtx, 0, 1, &g_natLinear);
    float bf[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_OMSetBlendState(g_natCtx, g_ovBlend, bf, 0xffffffff);
    ID3D11DeviceContext_Draw(g_natCtx, 4, 0);
}

/* the picture drawn larger, brought down to the screen: the mean of the pixels each one covers */
static const char g_dsHlsl[] =
"cbuffer D : register(b0) { float4 d; float4 e; };\n"       /* 1/size of the large picture, its scale, taps a side; the sharpness */
"Texture2D t : register(t0); SamplerState s : register(s0);\n"
"float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }\n"
"float3 px(float2 p) {\n"
"    int n = (int)d.w; float2 c = p * d.z; float3 a = 0;\n"
"    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) a += t.SampleLevel(s, (c + ((float2(x, y) + 0.5) / n - 0.5) * d.z) * d.xy, 0).rgb;\n"
"    return a / (n * n);\n"
"}\n"
"float4 ps(float4 p : SV_Position) : SV_Target {\n"
"    float3 c = px(p.xy);\n"
"    if (e.x > 0) {\n"                                        /* adaptive: less where the contrast is already high, no halos */
"        float3 u = px(p.xy + float2(0, -1)), b = px(p.xy + float2(0, 1)), l = px(p.xy + float2(-1, 0)), r = px(p.xy + float2(1, 0));\n"
"        float3 lo = min(c, min(min(u, b), min(l, r))), hi = max(c, max(max(u, b), max(l, r)));\n"
"        float w = -0.2 * e.x * dot(sqrt(saturate(min(lo, 1 - hi) / max(hi, 0.001))), 1.0 / 3);\n"
"        c = saturate((c + w * (u + b + l + r)) / (1 + 4 * w));\n"
"    }\n"
"    return float4(c, 1);\n"
"}\n";
static void NatDownscale(void) {
    static ID3D11VertexShader* vs; static ID3D11PixelShader* ps; static ID3D11Buffer* cb; static ID3D11SamplerState* smp; static ID3D11RasterizerState* rs; static int failed;
    if (failed) return;
    if (!vs) {
        HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
        NatCompileFn compile = dc ? (NatCompileFn)GetProcAddress(dc, "D3DCompile") : NULL;
        ID3DBlob *vb = NULL, *pb = NULL;
        if (!compile || FAILED(compile(g_dsHlsl, sizeof g_dsHlsl - 1, "ds", NULL, NULL, "vs", "vs_4_0", 0, 0, &vb, NULL)) ||
            FAILED(compile(g_dsHlsl, sizeof g_dsHlsl - 1, "ds", NULL, NULL, "ps", "ps_4_0", 0, 0, &pb, NULL))) { failed = 1; NatLog("downscale shader failed"); return; }
        ID3D11Device_CreateVertexShader(g_natDev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &vs);
        ID3D11Device_CreatePixelShader(g_natDev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &ps);
        D3D11_BUFFER_DESC bd = { 32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
        ID3D11Device_CreateBuffer(g_natDev, &bd, NULL, &cb);
        D3D11_SAMPLER_DESC sd; memset(&sd, 0, sizeof sd); sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        ID3D11Device_CreateSamplerState(g_natDev, &sd, &smp);
        D3D11_RASTERIZER_DESC rd; memset(&rd, 0, sizeof rd); rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
        ID3D11Device_CreateRasterizerState(g_natDev, &rd, &rs);
    }
    float d[8] = { 1.0f / g_natIW, 1.0f / g_natIH, (float)g_natIW / g_natW, ceilf(g_natK / 2), g_natSharp / 100.0f, 0, 0, 0 };
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, d, sizeof d); ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)cb, 0); }
    D3D11_VIEWPORT vp = { 0, 0, (float)g_natW, (float)g_natH, 0, 1 };
    float bf[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_OMSetRenderTargets(g_natCtx, 1, &g_natRtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_natCtx, 1, &vp);
    ID3D11DeviceContext_RSSetState(g_natCtx, rs);
    ID3D11DeviceContext_IASetInputLayout(g_natCtx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_natCtx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_natCtx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_natCtx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_natCtx, 0, 1, &cb);
    ID3D11DeviceContext_PSSetShaderResources(g_natCtx, 0, 1, &g_natIntSrv);
    ID3D11DeviceContext_PSSetSamplers(g_natCtx, 0, 1, &smp);
    ID3D11DeviceContext_OMSetBlendState(g_natCtx, g_natBlendOff, bf, 0xffffffff);
    ID3D11DeviceContext_OMSetDepthStencilState(g_natCtx, g_natDsOff, 0);
    ID3D11DeviceContext_Draw(g_natCtx, 3, 0);
    ID3D11ShaderResourceView* none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(g_natCtx, 0, 1, &none);      /* (drawn into again next time) */
}

/* the list -> polygons and their corners (DSP units) */
static void NatBuild(TwSlot* T) {
    unsigned n = *POLY_COUNT, i = 0; const unsigned* L = POLY_LIST; const float* F = (const float*)L;
    unsigned np = 0, nv = 0;
    float xmax = *PLANE_XMAX;
    if (n > POLY_CAP) n = 0;
    int exact = !(g_natKeys & 8);
    if (exact) NatCornersCollect(L, n);
    while (i + 13 < n && np < TW_MAXP - 1) {
        unsigned j = i + 13, k = 0; float vx[64], vy[64];
        for (;;) {
            if (j >= n) { i = n; break; }
            unsigned wv = L[j]; j += 2;
            if (k < 64) { vx[k] = (float)(short)(wv >> 16); vy[k] = (float)((int)((wv & 0x3fff) << 18) >> 18); k++; }
            if (((wv >> 1) ^ wv) & 0x4000) break;
        }
        if (i >= n) break;
        if (exact && F[i] > 0 && (L[i + 10] & 0x7f) != 0x7f) for (unsigned c = 0; c < k; c++) NatCornerAdjust(&vx[c], &vy[c]);
        if (k >= 3 && nv + k <= TW_MAXV) {
            NatPoly* q = &T->q[np];
            q->a[0] = F[i + 1]; q->a[1] = F[i + 2]; q->a[2] = F[i + 3]; q->a[3] = F[i + 4];
            q->b[0] = F[i + 5]; q->b[1] = F[i + 6]; q->b[2] = F[i + 7]; q->b[3] = F[i + 8];
            q->c[0] = F[i + 9]; q->c[1] = F[i]; q->c[2] = q->c[3] = 0;
            unsigned pal = L[i + 10] & 0x7f;
            q->d[0] = L[i + 11] & 0x1ffffff; q->d[1] = pal; q->d[2] = pal == 0x7f; q->d[3] = 0;
            int modFace = 0;
            int mode = F[i] < 0 ? (pal == 0x7f ? 3 : 1) : pal == 0x7f ? 2 : 0;
            {   /* the polygon's texels: between its corners' */
                float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f; int ok = 1;
                for (unsigned c = 0; c < k; c++) {
                    float ooz = F[i + 3] * vy[c] + F[i + 4] * vx[c] + F[i + 8];
                    if (ooz <= 0.0f) { ok = 0; break; }
                    float u = (F[i + 5] * vy[c] + F[i + 6] * vx[c] + F[i + 9]) / ooz, v = (F[i + 1] * vy[c] + F[i + 2] * vx[c] + F[i + 7]) / ooz;
                    if (u < u0) u0 = u; if (u > u1) u1 = u; if (v < v0) v0 = v; if (v > v1) v1 = v;
                }
                if (!ok) { u0 = v0 = -1e9f; u1 = v1 = 1e9f; }
                else {   /* corners sit on texel edges or centres: whole texels, half a texel in */
                    u0 = floorf(u0 + 0.25f) + 0.5f; u1 = ceilf(u1 - 0.25f) - 0.5f; if (u1 < u0) u0 = u1 = (u0 + u1) * 0.5f;
                    v0 = floorf(v0 + 0.25f) + 0.5f; v1 = ceilf(v1 - 0.25f) - 0.5f; if (v1 < v0) v0 = v1 = (v0 + v1) * 0.5f;
                }
                /* a mod model's face: never out of its own patch of texture (its small triangles, with corners
                   rounded to the 576 x 432 screen, reach past it: lines of the next patch's colours) */
                unsigned real, own; const short* pr = PmPatchRect(q->d[0], &real, &own);
                if (pr) {
                    modFace = 1;
                    q->d[0] = real; q->d[2] |= 2;
                    if (own) q->d[1] = own;
                    float a0 = pr[2] + 0.5f, a1 = pr[2] + pr[0] - 0.5f, b0 = pr[3] + 0.5f, b1 = pr[3] + pr[1] - 0.5f;
                    if (!(u0 > a0)) u0 = a0; else if (u0 > a1) u0 = a1;
                    if (!(u1 < a1)) u1 = a1; else if (u1 < a0) u1 = a0;
                    if (!(v0 > b0)) v0 = b0; else if (v0 > b1) v0 = b1;
                    if (!(v1 < b1)) v1 = b1; else if (v1 < b0) v1 = b0;
                }
                q->e[0] = u0; q->e[1] = u1; q->e[2] = v0; q->e[3] = v1;
                PmLabel(g_natCtx, g_natAtlas, F + i, L + i, vx, vy, k, xmax, q->a, q->b, q->c, q->d, q->e);   /* the name strips */
            }
            static int exp0 = -1;
            if (exp0 < 0) { char e[16]; exp0 = GetEnvironmentVariableA("RB_EXP", e, sizeof e) ? atoi(e) : 0; }
            int exp_ = exp0 ^ (g_natKeys & 1) ^ ((g_natKeys >> 1) & 2);   /* bit 0: no growth, bit 1: keep edge-on strips */
            int squeezed = 0;
            if (mode == 0 && k <= 64) {
                /* A strip of a model seen exactly edge-on (e.g. the fold between the upper and
                   lower half of a face): a few units thin, with a big piece of texture squeezed
                   across it. At the arcade's resolution it is a pixel; enlarged it shows as a
                   line of whatever colours are squeezed in (Nina's purple line under the nose).
                   Its neighbours meet over it, so it is left out. Only small ones whose plane passes right by the eye (z0 under 3000: the folds of a model up close; road and walls, even far away and seen at a grazing angle, have tens of thousands) - the ground in the distance must stay. (A thin pole or wire has its
                   texture laid along it, not squeezed across: it stays.) */
                float area = 0, maxl = 0, ldx = 0, ldy = 0, cx = 0, cy = 0;
                for (unsigned c = 0; c < k; c++) {
                    unsigned d2 = (c + 1) % k; area += vx[c] * vy[d2] - vx[d2] * vy[c];
                    float dx = vx[d2] - vx[c], dy = vy[d2] - vy[c], l = sqrtf(dx * dx + dy * dy);
                    if (l > maxl) { maxl = l; ldx = dx / l; ldy = dy / l; }
                    cx += vx[c]; cy += vy[c];
                }
                float thick = maxl > 0 ? fabsf(area) * 0.5f / maxl * 2 : 0;
                cx /= k; cy /= k;
                if (thick < 12 && maxl > 0) {
                    #define NAT_UV(X, Y, U, V) { float o_ = F[i + 3] * (Y) + F[i + 4] * (X) + F[i + 8]; U = (F[i + 5] * (Y) + F[i + 6] * (X) + F[i + 9]) / o_; V = (F[i + 1] * (Y) + F[i + 2] * (X) + F[i + 7]) / o_; }
                    float u0, v0, ua, va, ub, vb;
                    NAT_UV(cx, cy, u0, v0); NAT_UV(cx + ldx, cy + ldy, ua, va); NAT_UV(cx - ldy, cy + ldx, ub, vb);
                    float along = sqrtf((ua - u0) * (ua - u0) + (va - v0) * (va - v0)), across = sqrtf((ub - u0) * (ub - u0) + (vb - v0) * (vb - v0));
                    if (across > 6 * (along > 0.3f ? along : 0.3f)) {
                        squeezed = 1;                    /* never grown (that would make a hairline fold a visible line) */
                        /* (left out only if its neighbours do close over it: a few units wide with little texture
                           squeezed, e.g. the side of a nose seen from the front, it would be a hole. A mod
                           model's face never shows colours that are not its own) */
                        int hole = modFace ? thick > 1.0f : thick > 1.5f && across < 8;
                        if (!(exp_ & 2) && !hole && F[i] < 3000 && maxl < 200) { i = j; continue; }
                    }
                }
            }
            if (!(exp_ & 1) && !squeezed && mode == 0 && k <= 64) {
                /* The game rounds corners to whole units of its 576 x 432 screen, so two
                   pieces that should meet (the two halves of a face) can leave a crack of up
                   to a unit; enlarged that shows as a line of what is behind. Each solid 3D
                   polygon is grown by half a unit outwards (its texture mapping comes from
                   its planes, so it just continues): the cracks close. */
                float area = 0, ex[64], ey[64];
                for (unsigned c = 0; c < k; c++) { unsigned d2 = (c + 1) % k; area += vx[c] * vy[d2] - vx[d2] * vy[c]; }
                float sg = area > 0 ? 1.0f : -1.0f, grow = 0.5f;
                if (area != 0) {
                    for (unsigned c = 0; c < k; c++) {           /* outward normal of edge c -> c+1 */
                        unsigned d2 = (c + 1) % k; float dx = vx[d2] - vx[c], dy = vy[d2] - vy[c], l = sqrtf(dx * dx + dy * dy);
                        if (l > 0) { ex[c] = sg * dy / l; ey[c] = -sg * dx / l; } else ex[c] = ey[c] = 0;
                    }
                    float nx2[64], ny2[64];
                    for (unsigned c = 0; c < k; c++) {
                        unsigned pc = (c + k - 1) % k; float sx = ex[pc] + ex[c], sy = ey[pc] + ey[c];
                        float dot = 1 + ex[pc] * ex[c] + ey[pc] * ey[c];
                        float f = dot > 0.5f ? grow / dot : grow * 2;     /* sharp corners: no long spikes */
                        nx2[c] = vx[c] + sx * f; ny2[c] = vy[c] + sy * f;
                    }
                    for (unsigned c = 0; c < k; c++) { vx[c] = nx2[c]; vy[c] = ny2[c]; }
                }
            }
            T->first[np] = nv; T->mode[np] = (unsigned char)mode;
            T->id[np] = 0; T->ob[np] = 0;
            if (i < POLY_CAP && F[i] > 0) {       /* (its texture in the ROM must be the polygon's: the list may have been changed since) */
                unsigned id = g_faceAt[i], m = id ? *(volatile unsigned*)(0x75ca560u + (id - 1) * 4u) & 7 : 0;
                if (id >= 0x400000 && id < 0x800000 && m >= 3 && (*(volatile unsigned*)(0x75ca560u + (id + m) * 4u) & 0x1ffffff) == (L[i + 11] & 0x1ffffff)) {
                    T->id[np] = id; T->ob[np] = g_faceObj[i];
                }
            }
            for (unsigned c = 0; c < k; c++) { T->vx[nv] = vx[c]; T->vy[nv] = vy[c]; nv++; }
            np++;
        }
        i = j;
    }
    T->n = (int)np; T->ng = 0; T->first[np] = nv; T->no = (int)g_twObjN + 1;
    memcpy(T->obj, g_twObj, sizeof(TwObj) * (unsigned)T->no); memset(g_faceAt, 0, (n < POLY_CAP ? n : POLY_CAP) * 4); g_twObjN = 0;
    memcpy(T->pals, TEX_PALS, sizeof T->pals);
    T->w = (float)*GAME_WIDTH; T->h = (float)*GAME_HEIGHT; T->offx = g_offX; T->offy = g_offY; T->s = *SCALE_X; T->xmax = xmax; T->ymax = *PLANE_YMAX;
    static unsigned seq; T->seq = ++seq;
}

/* a frame on the back buffer; t: how far between the frame before (0) and this one (1) */
static int NatDraw(const TwSlot* T, double t) {
    static unsigned upSeq;
    g_natPals = T->pals;
    if (upSeq != T->seq) {
        D3D11_BOX palBox = { 0, 0, 0, 256, 128, 1 };
        ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natPal, 0, &palBox, T->pals, 256 * 2, 0);
        PmPalUpload(g_natCtx, g_natPal);        /* and the models mod's own palettes */
        if (g_natHdOn) { unsigned char done[128]; memset(done, 0, sizeof done); for (int p = 0; p < T->n; p++) { unsigned pl = T->q[p].d[1]; if (pl < 128 && !done[pl]) { done[pl] = 1; NatPalXf((int)pl); } } }
        upSeq = T->seq;
    }
    D3D11_MAPPED_SUBRESOURCE mp, mv;
    if (FAILED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_natPolys, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return 0;
    if (FAILED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_natVb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mv))) { ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natPolys, 0); return 0; }
    NatPoly* P = (NatPoly*)mp.pData; NatVert* V = (NatVert*)mv.pData;
    static struct { unsigned first, count; int mode; } runs[TW_MAXP];   /* mode: 0 depth, 1 no depth, 2 half opacity, 3 both (the HUD's red boxes) */
    unsigned nv = 0, nr = 0; float K = g_natK, s = T->s * K, offx = T->offx * K, offy = T->offy * K, xmax = T->xmax, ymax = T->ymax;
    int order = 0, ng = t < 1 ? T->ng : 0, firstSolid = 0;
    while (firstSolid < T->n && T->q[firstSolid].c[1] < 0) firstSolid++;
    for (order = 0; order < T->n + ng; order++) {            /* (the gone ones before the first solid one: after the sky, under the HUD) */
        int p = order < firstSolid ? order : order < firstSolid + ng ? T->n + order - firstSolid : order - ng;
        NatPoly q; float vx[64], vy[64]; unsigned k; int mode = T->mode[p];
        k = (unsigned)TwAt(T, p, t, &q, vx, vy);
        P[p] = q;
        if (k < 3) continue;
        unsigned tris = (k - 2) * 3;
        if (nv + tris > NAT_MAXVERT) break;
        for (unsigned c = 1; c + 1 < k; c++) {
            unsigned idx[3] = { 0, c, c + 1 };
            for (int e = 0; e < 3; e++) { V[nv].x = (vx[idx[e]] + xmax) * s + offx; V[nv].y = (ymax - vy[idx[e]]) * s + offy; V[nv].poly = (unsigned)p; nv++; }
        }
        if (nr && runs[nr - 1].mode == mode) runs[nr - 1].count += tris;
        else { runs[nr].first = nv - tris; runs[nr].count = tris; runs[nr].mode = mode; nr++; }
    }
    ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natVb, 0);
    ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natPolys, 0);

    NatCb cb = { T->w * K, T->h * K, offx, offy, s, xmax, ymax, g_depthA, g_depthB, g_depthLo, (unsigned)g_natHdOn | (unsigned)(g_natKeys & 2), (unsigned)g_natHdK };
    D3D11_MAPPED_SUBRESOURCE mc;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)g_natCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc))) { memcpy(mc.pData, &cb, sizeof cb); ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)g_natCb, 0); }

    float black[4] = { 0, 0, 0, 1 };
    ID3D11RenderTargetView* rt = g_natMsRtv ? g_natMsRtv : g_natIntRtv ? g_natIntRtv : g_natRtv;
    ID3D11DeviceContext_ClearRenderTargetView(g_natCtx, rt, black);
    ID3D11DeviceContext_ClearDepthStencilView(g_natCtx, g_natDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    ID3D11DeviceContext_OMSetRenderTargets(g_natCtx, 1, &rt, g_natDsv);
    D3D11_VIEWPORT vp = { 0, 0, T->w * K, T->h * K, 0, 1 };
    ID3D11DeviceContext_RSSetViewports(g_natCtx, 1, &vp);
    D3D11_RECT sc = { (LONG)offx, (LONG)offy, (LONG)(T->w * K - offx), (LONG)(T->h * K - offy) };   /* the picture area (bands stay black) */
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
    ID3D11ShaderResourceView* srv[10] = { g_natPolysSrv, g_natAtlasSrv, g_natPalSrv, g_natHdSrv, g_natPrimSrv, g_natSnapSrv, g_natXfSrv, g_natTilesSrv, g_natIdxSrv, g_natXfErrSrv };
    ID3D11DeviceContext_PSSetShaderResources(g_natCtx, 0, 10, srv);
    ID3D11DeviceContext_PSSetSamplers(g_natCtx, 0, 1, &g_natLinear);
    float bf[4] = { 0, 0, 0, 0 };
    for (unsigned r = 0; r < nr; r++) {
        ID3D11DeviceContext_OMSetDepthStencilState(g_natCtx, (runs[r].mode & 1) ? g_natDsOff : g_natDsTest, 0);
        ID3D11DeviceContext_OMSetBlendState(g_natCtx, runs[r].mode >= 2 ? g_natBlendHalf : g_natBlendOff, bf, 0xffffffff);
        ID3D11DeviceContext_Draw(g_natCtx, runs[r].count, runs[r].first);
    }
    if (g_natMsTex) ID3D11DeviceContext_ResolveSubresource(g_natCtx, (ID3D11Resource*)(g_natInt ? g_natInt : g_natBack), 0, (ID3D11Resource*)g_natMsTex, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    if (g_natInt) NatDownscale();
    NatDrawOverlay(g_natW, g_natH);
    return 1;
}

/* The pictures between the game's frames: a thread draws, as often as the screen (or the limit
   asked for) takes them; the game's own thread makes 60 frames a second and hands them over. */
static TwSlot* g_twSlot[5]; static int g_twCur = -1, g_twPrev = -1, g_twUse = -1; static CRITICAL_SECTION g_twCs;
static volatile LONG g_twShown; static int g_twMargin = 4000;        /* microseconds */
static DWORD WINAPI NatTwThread(LPVOID pv) {
    (void)pv;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    LARGE_INTEGER fq, now; QueryPerformanceFrequency(&fq); timeBeginPeriod(1);
    LONGLONG next = 0, half = fq.QuadPart / 2, cnt0 = 0; int cnt = 0, same = 0; unsigned lastSeq = 0; double lastT = -1, errMax = 0, stMax = 0; LONGLONG lg = 0, lq = 0; int errN = 0;
    HANDLE lf = NULL; { char p[MAX_PATH]; if (GetEnvironmentVariableA("RB_TWLOG", p, sizeof p)) lf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (lf == INVALID_HANDLE_VALUE) lf = NULL; }
    (void)half;
    for (;;) {
        int hz = NatScreenHz(), lim = g_natFps > 0 ? g_natFps : 500, interval = 0;
        if (g_natVsync) {
            int n = (int)((float)hz / lim + 0.5f); if (n < 1) n = 1; if (n > 4) n = 4;
            interval = n; if (hz / n > lim * 21 / 20) interval = 1;      /* (a screen that is no multiple of it: our clock below) */
        }
        if (!g_natVsync || hz / interval > lim * 21 / 20) {
            QueryPerformanceCounter(&now);
            LONGLONG per = fq.QuadPart / lim;
            if (!next || now.QuadPart - next > per * 3) next = now.QuadPart;
            while (now.QuadPart < next) { if ((next - now.QuadPart) * 1000 / fq.QuadPart >= 2) Sleep(1); else Sleep(0); QueryPerformanceCounter(&now); }
            next += per;
        }
        QueryPerformanceCounter(&now);
        LONGLONG gt = now.QuadPart - fq.QuadPart * g_twMargin / 1000000;   /* a little behind: a frame that comes late does not stop the picture */
        EnterCriticalSection(&g_twCs); int c = g_twCur; if (c >= 0 && g_twPrev >= 0 && gt < g_twSlot[c]->due) c = g_twPrev; g_twUse = c; LeaveCriticalSection(&g_twCs);
        if (c < 0) { Sleep(1); continue; }
        const TwSlot* T = g_twSlot[c];
        double t = (double)(gt - T->due) / T->period; if (t < 0) t = 0; if (t > 1 || (g_sxFast & 2)) t = 1;
        if (T->seq == lastSeq && lastT >= 1 && t >= 1) { Sleep(1); continue; }     /* nothing new to show */
        while (g_natWant) Sleep(0);
        EnterCriticalSection(&g_natCs);
        if ((int)T->w == g_natW && (int)T->h == g_natH && !g_natFailed && NatDraw(T, t)) {
            HRESULT hr = IDXGISwapChain_Present(g_natSc, interval, 0);
            LeaveCriticalSection(&g_natCs);
            if (hr != S_OK) Sleep(4);                         /* (hidden: not waiting for the screen) */
        } else { LeaveCriticalSection(&g_natCs); Sleep(1); }
        if (T->seq == lastSeq && t == lastT) same++;
        {   /* how evenly the pictures follow the clock: the game time between two against the real time */
            LONGLONG gp = T->due + (LONGLONG)(t * T->period); LARGE_INTEGER q; QueryPerformanceCounter(&q);
            if (lg) { double e = (double)((gp - lg) - (q.QuadPart - lq)) * 1e6 / fq.QuadPart; if (e < 0) e = -e; if (e > errMax) errMax = e; if (e > 1500) errN++; double st = (double)(q.QuadPart - lq) * 1e6 / fq.QuadPart; if (st > stMax) stMax = st; }
            lg = gp; lq = q.QuadPart;
        }
        lastSeq = T->seq; lastT = t; cnt++;
        QueryPerformanceCounter(&now); if (!cnt0) { cnt0 = now.QuadPart; cnt = 0; }
        if (lf && now.QuadPart - cnt0 >= fq.QuadPart) { char m[320]; DWORD w; int l = wsprintfA(m, "%u pictures %d the same %d hz %d interval %d solid %d paired %d cut %d gone %d | off the clock: max %d us, %d over 1.5 ms, longest gap %d us\r\n", GetTickCount(), (int)(cnt * fq.QuadPart / (now.QuadPart - cnt0)), same, hz, interval, T->nsolid, T->nmatched, T->cut, T->ng, (int)errMax, errN, (int)stMax); errMax = stMax = 0; errN = 0; WriteFile(lf, m, l, &w, NULL); cnt0 = now.QuadPart; cnt = same = 0; }
        InterlockedIncrement(&g_twShown);
    }
}
/* test (RB_TWSHOT=<dir>,<first frame>,<last>,<step>): the frame before, this one at 0, half way and 1 */
static void NatTwShot(const TwSlot* a, const TwSlot* b) {
    static int on = -1, fr, f0, f1, st; static char dir[MAX_PATH];
    if (on < 0) { on = 0; if (GetEnvironmentVariableA("RB_TWSHOT", dir, sizeof dir)) { char* c = strchr(dir, ','); if (c) { *c = 0; f0 = atoi(c + 1); c = strchr(c + 1, ','); f1 = c ? atoi(c + 1) : f0; c = c ? strchr(c + 1, ',') : NULL; st = c ? atoi(c + 1) : 1; on = 1; } } }
    {   /* test (RB_MIDLOG=<file>): polygons that are big only half way */
        static int lo = -1; static HANDLE lf; if (lo < 0) { char p[MAX_PATH]; lo = 0; if (GetEnvironmentVariableA("RB_MIDLOG", p, sizeof p)) { lf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); lo = 1; } }
        if (lo && fr >= 400 && fr < 640) for (int p = 0; p < b->n + b->ng; p++) {
            double ar[3]; float x[64], y[64]; NatPoly q;
            if (b->q[p].c[1] < 0) continue;
            for (int e = 0; e < 3; e++) {
                int k = TwAt(b, p, e == 0 ? 0.001 : e == 1 ? 0.5 : 0.999, &q, x, y); double s = 0;
                #define MC(v, m) ((v) < -m ? -m : (v) > m ? m : (v))
                for (int c = 0; c < k; c++) { int d = (c + 1) % k; s += MC(x[c], 768) * MC(y[d], 216) - MC(x[d], 768) * MC(y[c], 216); }
                ar[e] = fabs(s) / 2;
            }
            if (ar[1] > 5000 && ar[1] > 1.5 * ar[0]) { char l[600]; DWORD w; int k0 = b->first[p], k = b->first[p + 1] - k0;
                int o = sprintf(l, "f%d p %d of %d id %x ob %d match %d turn %d cl %d z0 %.0f area %.0f %.0f %.0f tex %x pal %d", fr + 1, p, b->n, b->id[p], b->ob[p], b->match[p], b->turn[p], b->cl[p], b->q[p].c[1], ar[0], ar[1], ar[2], b->q[p].d[0], b->q[p].d[1]);
                for (int c = 0; c < k && c < 5; c++) o += sprintf(l + o, " (%.0f,%.0f za %.0f zb %.0f)", b->vx[k0 + c], b->vy[k0 + c], b->az[k0 + c], b->bz[k0 + c]);
                o += sprintf(l + o, "%c%c", 13, 10); WriteFile(lf, l, o, &w, NULL); }
        }
    }
    fr++; if (!on || fr < f0 || fr > f1 || (fr - f0) % st) return;
    NatLock();
    for (int q = 0; q < 4; q++) {
        NatDraw(q ? b : a, q == 1 ? 0 : q == 2 ? 0.5 : 1);
        D3D11_TEXTURE2D_DESC td = { (UINT)g_natW, (UINT)g_natH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
        ID3D11Texture2D* t = NULL; D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ID3D11Device_CreateTexture2D(g_natDev, &td, NULL, &t))) break;
        ID3D11DeviceContext_CopyResource(g_natCtx, (ID3D11Resource*)t, (ID3D11Resource*)g_natBack);
        if (SUCCEEDED(ID3D11DeviceContext_Map(g_natCtx, (ID3D11Resource*)t, 0, D3D11_MAP_READ, 0, &m))) {
            char p[MAX_PATH + 32]; wsprintfA(p, "%s/t_%05d_%d_%dx%d.rgba", dir, fr, q, g_natW, g_natH); DWORD w;
            HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            for (int y = 0; y < g_natH; y++) WriteFile(f, (char*)m.pData + y * m.RowPitch, g_natW * 4, &w, NULL);
            CloseHandle(f); ID3D11DeviceContext_Unmap(g_natCtx, (ID3D11Resource*)t, 0);
        }
        ID3D11Texture2D_Release(t);
    }
    NatUnlock();
}
static int NatTwStart(void) {
    for (int i = 0; i < 5; i++) if (!(g_twSlot[i] = (TwSlot*)VirtualAlloc(NULL, sizeof(TwSlot), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return 0;
    InitializeCriticalSection(&g_twCs); InitializeCriticalSection(&g_natCs);
    g_natTw = 1;
    HANDLE h = CreateThread(NULL, 0, NatTwThread, NULL, 0, NULL);
    if (!h) { g_natTw = 0; return 0; }
    CloseHandle(h); NatLog("pictures between the frames: on");
    return 1;
}

/* the frame: instead of the emulator's renderer (RENDER_FUNC) */
static int NatFrame(void) {
    if (g_natFailed) return 0;
    HWND parent = g_gameWnd;
    int w = *GAME_WIDTH, h = *GAME_HEIGHT;
    if (!parent || w < 160 || h < 120) return 0;
    NatKeys();
    {   /* test (RB_REPLAY=<file>): draw a frame saved from another run (livedump.py / RB_POLYDUMP) */
        static int on = -1; static unsigned* rl; static unsigned rn; static unsigned short rp[128 * 256];
        if (on < 0) {
            char p[MAX_PATH]; on = 0;
            if (GetEnvironmentVariableA("RB_REPLAY", p, sizeof p)) {
                HANDLE f = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); DWORD rd;
                if (f != INVALID_HANDLE_VALUE) {
                    ReadFile(f, &rn, 4, &rd, NULL);
                    if (rn <= POLY_CAP && (rl = (unsigned*)malloc(rn * 4))) { ReadFile(f, rl, rn * 4, &rd, NULL); ReadFile(f, rp, sizeof rp, &rd, NULL); on = 1; }
                    CloseHandle(f);
                }
            }
        }
        if (on) { memcpy(POLY_LIST, rl, rn * 4); *POLY_COUNT = rn; memcpy((void*)TEX_PALS, rp, sizeof rp); HudScale(); }
    }
    {   /* test (RB_POLYAT=<dir>,<first frame>,<last>): the frames' polygons */
        static int on = -1, fr, f0, f1; static char dir[MAX_PATH];
        if (on < 0) { on = 0; if (GetEnvironmentVariableA("RB_POLYAT", dir, sizeof dir)) { char* c = strchr(dir, ','); if (c) { *c = 0; f0 = atoi(c + 1); c = strchr(c + 1, ','); f1 = c ? atoi(c + 1) : f0; on = 1; } } }
        fr++;
        if (on && fr >= f0 && fr <= f1 && *POLY_COUNT <= POLY_CAP) {
            char p[MAX_PATH + 32]; DWORD wr; wsprintfA(p, "%s/f_%05d.bin", dir, fr);
            HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            if (f != INVALID_HANDLE_VALUE) { unsigned n = *POLY_COUNT; WriteFile(f, &n, 4, &wr, NULL); WriteFile(f, (const void*)POLY_LIST, n * 4, &wr, NULL); WriteFile(f, TEX_PALS, 128 * 256 * 2, &wr, NULL); CloseHandle(f); }
        }
    }
    {   /* test (RB_POLYDUMP=<dir>): the frame's polygons and palettes every 2.5 s */
        static int on = -1; static char dir[MAX_PATH]; static DWORD last;
        if (on < 0) on = GetEnvironmentVariableA("RB_POLYDUMP", dir, sizeof dir) > 0;
        DWORD now = GetTickCount();
        if (on && now - last >= 2500 && *POLY_COUNT <= POLY_CAP) {
            char p[MAX_PATH + 32]; DWORD wr; last = now;
            wsprintfA(p, "%s\\pl_%u.bin", dir, now);
            HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            if (f != INVALID_HANDLE_VALUE) { unsigned n = *POLY_COUNT; WriteFile(f, &n, 4, &wr, NULL); WriteFile(f, (const void*)POLY_LIST, n * 4, &wr, NULL); WriteFile(f, TEX_PALS, 128 * 256 * 2, &wr, NULL); CloseHandle(f); }
        }
    }
    if (!g_natDev && !NatInit(parent, w, h)) { g_natFailed = 1; NatLog("init failed: the emulator's renderer stays"); return 0; }
    {   /* follow the game window's size */
        RECT r; GetClientRect(parent, &r);
        static RECT last;
        if (memcmp(&r, &last, sizeof r)) { MoveWindow(g_natWnd, 0, 0, r.right, r.bottom, FALSE); last = r; }
        if (w != g_natW || h != g_natH) { NatLock(); g_natW = w; g_natH = h; int ok = NatTargets(); NatUnlock(); if (!ok) { g_natFailed = 1; return 0; } }
    }
    if (!g_natAtlasUp) {                      /* the texture memory: the texture ROM, there from the start */
        D3D11_BOX all = { 0, 0, 0, 4096, 8192, 1 };
        ID3D11DeviceContext_UpdateSubresource(g_natCtx, (ID3D11Resource*)g_natAtlas, 0, &all, TEX_ATLAS, 4096 * 2, 0);
        PmApplyAtlas(g_natCtx, g_natAtlas);   /* the models mod: its textures, in the rows below */
        g_natAtlasUp = 1;
        NatHdInit();
    }
    if (g_natFps != 60 && !g_natTw) {        /* more pictures than the game's: not if the screen cannot show them */
        static int tried; if (!tried) { tried = 1; if (!g_natVsync || NatScreenHz() > 65) NatTwStart(); }
    }
    if (g_natTw) {
        int b = 0;
        EnterCriticalSection(&g_twCs); while (b == g_twCur || b == g_twPrev || b == g_twUse) b++; LeaveCriticalSection(&g_twCs);
        TwSlot* T = g_twSlot[b];
        NatBuild(T);
        if (g_twCur >= 0) { TwPair(g_twSlot[g_twCur], T); TwGone(g_twSlot[g_twCur], T); NatTwShot(g_twSlot[g_twCur], T); } else { TwPrep(T); memset(T->tw, 0, sizeof T->tw); memcpy(T->G, kTwId, sizeof T->G); T->cut = 1; T->ng = 0; }
        *EMU_NO_FRAME_LIMIT = 1;
        QueryPerformanceCounter(&g_tPace0);
        if (!(g_sxFast & 2)) FramePace(60); else { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_paceT = q.QuadPart; }
        QueryPerformanceCounter(&g_tPace1); g_tPres1 = g_tPace1;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        T->due = g_paceT; T->period = fq.QuadPart / 60;
        EnterCriticalSection(&g_twCs); g_twPrev = g_twCur; g_twCur = b; LeaveCriticalSection(&g_twCs);
    } else {
        static TwSlot T;
        NatBuild(&T);
        if (!NatDraw(&T, 1)) return 0;
        NatPresentPaced();
    }
    *POLY_COUNT = 0;                          /* as the emulator's renderer does: the DSP starts a new list */
    return 1;
}

/* the emulator's own Present (IDirect3DDevice8, vtable slot 15) is skipped while we present */
static long (__stdcall* g_natRealPresent)(void*, const RECT*, const RECT*, HWND, const void*);
static long __stdcall NatPresent(void* dev, const RECT* a, const RECT* b, HWND c, const void* d) {
    /* (still presented: our window covers it. Skipping it let the old device pile up frames
       until the driver stopped everything for ~150 ms every few seconds) */
    static int skip = -1; if (skip < 0) skip = GetEnvironmentVariableA("RB_D8SKIP", NULL, 0) > 0;
    if (skip && g_natOn && g_natDev && !g_natFailed) return 0;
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
