/*
 * External textures (included by dsound_proxy.c).
 *
 * The renderer keeps up to 100 Direct3D textures, each a window of the
 * game's texture memory (an atlas of 4096 x 8192 8-bit texels, 0x024EC000,
 * bit 15 = transparent) coloured with one of its palettes (0x06978200, 256
 * entries of A1R5G5B5). All of them are filled in one place (0x4030AC: lock,
 * fill, unlock). We take that step over:
 *
 *  - Dump: every 256 x 256 tile of the atlas a window uses is written once,
 *    with its palette, as a PNG named after a hash of its texels and palette
 *    (texture\estratte or textures\dump).
 *  - Replace: a PNG with the same name in texture\sostituzioni (or
 *    textures\replacements), of any size that is a multiple of 256 (e.g.
 *    1024 x 1024 for 4x), is drawn instead of that tile. While replacements
 *    exist every window is a texture MaxScale times bigger (pictures of
 *    another scale are averaged or repeated to it); the game's texture
 *    coordinates are relative to the window, so nothing else changes.
 *    Pictures are decoded by a worker thread: until one is ready its window
 *    shows the original texels for a moment (no stutter).
 *
 * radikalb_fix.ini, [Textures]: Dump=0/1, Replace=0/1, MaxScale=1..2.
 * Memory: the game is a 32-bit program (2 GB of address space, ~1 GB used);
 * at scale 2 the 100 windows plus the decoded pictures (160 MB) leave about
 * 600 MB free; scale 4 would not fit.
 */
#define COBJMACROS
#include <wincodec.h>

#define TEX_ATLAS   ((const unsigned short*)0x024EC000)
#define TEX_PALS    ((const unsigned short*)0x06978200)
#define TEX_DEVICE  (*(void***)0x0B5CB814)
#define TEX_HOOK    0x004030AC
#define TEX_TILE    256

static int g_texDump, g_texReplace, g_texMaxScale = 2;
static char g_texDumpDir[MAX_PATH], g_texRepDir[4][MAX_PATH]; static int g_texRepDirs;
static unsigned long long* g_texRep; static int g_texRepN;          /* hashes of the replacement files (sorted) */
static unsigned long long* g_texDumped; static unsigned g_texDumpedCap, g_texDumpedN;
static IWICImagingFactory* g_wic;
static unsigned g_texRepUsed, g_texDumpCount;                        /* test counters */

typedef struct { unsigned long long h; int k; unsigned short* px; unsigned used; } TexImg;   /* decoded replacement (A1R5G5B5, 256k x 256k) */
#define TEX_CACHE 256
#define TEX_CACHE_BYTES (160u << 20)                                 /* decoded replacements kept in memory */
static TexImg g_texCache[TEX_CACHE]; static unsigned g_texCacheBytes, g_texUse;

static int TexWic(void) {
    static DWORD tls = TLS_OUT_OF_INDEXES;
    if (tls == TLS_OUT_OF_INDEXES) tls = TlsAlloc();
    if (tls != TLS_OUT_OF_INDEXES && !TlsGetValue(tls)) { CoInitializeEx(NULL, COINIT_MULTITHREADED); TlsSetValue(tls, (void*)1); }
    if (!g_wic && FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void**)&g_wic)))
        g_wic = NULL;
    return g_wic != NULL;
}

static void TexName(char* out, const char* dir, unsigned long long h) {
    wsprintfA(out, "%s\\%08X%08X.png", dir, (unsigned)(h >> 32), (unsigned)h);
}

static int TexCmp(const void* a, const void* b) {
    unsigned long long x = *(const unsigned long long*)a, y = *(const unsigned long long*)b;
    return x < y ? -1 : x > y;
}

static int TexHasRep(unsigned long long h) {
    int lo = 0, hi = g_texRepN - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (g_texRep[m] == h) return 1; if (g_texRep[m] < h) lo = m + 1; else hi = m - 1; }
    return 0;
}

static int TexParseHex(const char* s, unsigned long long* h) {
    unsigned long long v = 0;
    for (int i = 0; i < 16; i++) {
        char c = s[i]; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return 0;
        v = v << 4 | d;
    }
    if (lstrcmpiA(s + 16, ".png")) return 0;
    *h = v; return 1;
}

static void TexScanReplacements(void) {
    int cap = 0;
    for (int d = 0; d < g_texRepDirs; d++) {
        char pat[MAX_PATH + 8]; WIN32_FIND_DATAA fd; HANDLE f;
        wsprintfA(pat, "%s\\*.png", g_texRepDir[d]);
        if ((f = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) continue;
        do {
            unsigned long long h;
            if (!TexParseHex(fd.cFileName, &h)) continue;
            if (g_texRepN == cap) { cap = cap ? cap * 2 : 1024; g_texRep = (unsigned long long*)realloc(g_texRep, cap * sizeof *g_texRep); }
            g_texRep[g_texRepN++] = h;
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    if (g_texRepN) qsort(g_texRep, g_texRepN, sizeof *g_texRep, TexCmp);
}

/* the tile's texels (index + transparency) and its palette */
static unsigned long long TexHash(int tx, int ty, int pal) {
    unsigned long long h = 1469598103934665603ULL;
    const unsigned short* P = TEX_PALS + pal * 256;
    for (int y = 0; y < TEX_TILE; y++) {
        const unsigned long long* row = (const unsigned long long*)(TEX_ATLAS + ((ty * TEX_TILE + y) << 12) + tx * TEX_TILE);
        for (int x = 0; x < TEX_TILE / 4; x++) {
            h = (h ^ (row[x] & 0x80FF80FF80FF80FFULL)) * 1099511628211ULL;
            h ^= h >> 29;
        }
    }
    for (int i = 0; i < 256; i++) h = (h ^ P[i]) * 1099511628211ULL;
    return h;
}

static unsigned Tex16To32(unsigned c) {
    unsigned r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31;
    return (c & 0x8000 ? 0xFF000000u : 0) | (r * 255 / 31) << 16 | (g * 255 / 31) << 8 | (b * 255 / 31);
}

static int TexDumpedAdd(unsigned long long h) {     /* 1 = new */
    if (g_texDumpedN * 2 >= g_texDumpedCap) {
        unsigned nc = g_texDumpedCap ? g_texDumpedCap * 2 : 8192;
        unsigned long long* n = (unsigned long long*)calloc(nc, sizeof *n), *o = g_texDumped;
        if (!n) return 0;
        for (unsigned i = 0; i < g_texDumpedCap; i++) if (o[i]) { unsigned j = (unsigned)(o[i] ^ o[i] >> 32) & (nc - 1); while (n[j]) j = (j + 1) & (nc - 1); n[j] = o[i]; }
        free(o); g_texDumped = n; g_texDumpedCap = nc;
    }
    if (!h) h = 1;
    unsigned j = (unsigned)(h ^ h >> 32) & (g_texDumpedCap - 1);
    while (g_texDumped[j]) { if (g_texDumped[j] == h) return 0; j = (j + 1) & (g_texDumpedCap - 1); }
    g_texDumped[j] = h; g_texDumpedN++;
    return 1;
}

static void TexWritePng(const char* path, const unsigned* px, int w, int h) {
    IWICStream* s = NULL; IWICBitmapEncoder* e = NULL; IWICBitmapFrameEncode* fr = NULL;
    WCHAR wp[MAX_PATH]; WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    MultiByteToWideChar(CP_ACP, 0, path, -1, wp, MAX_PATH);
    if (!TexWic()) return;
    if (SUCCEEDED(IWICImagingFactory_CreateStream(g_wic, &s)) && SUCCEEDED(IWICStream_InitializeFromFilename(s, wp, GENERIC_WRITE))
        && SUCCEEDED(IWICImagingFactory_CreateEncoder(g_wic, &GUID_ContainerFormatPng, NULL, &e))
        && SUCCEEDED(IWICBitmapEncoder_Initialize(e, (IStream*)s, WICBitmapEncoderNoCache))
        && SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(e, &fr, NULL)) && SUCCEEDED(IWICBitmapFrameEncode_Initialize(fr, NULL))
        && SUCCEEDED(IWICBitmapFrameEncode_SetSize(fr, w, h)) && SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(fr, &fmt))
        && SUCCEEDED(IWICBitmapFrameEncode_WritePixels(fr, h, w * 4, w * h * 4, (BYTE*)px)))
    { IWICBitmapFrameEncode_Commit(fr); IWICBitmapEncoder_Commit(e); }
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (e) IWICBitmapEncoder_Release(e);
    if (s) IWICStream_Release(s);
}

static void TexDump(int tx, int ty, int pal, unsigned long long h) {
    static unsigned buf[TEX_TILE * TEX_TILE];
    char path[MAX_PATH + 32];
    if (!TexDumpedAdd(h)) return;
    TexName(path, g_texDumpDir, h);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    const unsigned short* P = TEX_PALS + pal * 256;
    for (int y = 0; y < TEX_TILE; y++) {
        const unsigned short* row = TEX_ATLAS + ((ty * TEX_TILE + y) << 12) + tx * TEX_TILE;
        for (int x = 0; x < TEX_TILE; x++) buf[y * TEX_TILE + x] = Tex16To32((~row[x] & 0x8000) | P[row[x] & 0xFF]);
    }
    TexWritePng(path, buf, TEX_TILE, TEX_TILE);
    g_texDumpCount++;
}

typedef struct { unsigned Format, Type, Usage, Pool, Size, MultiSampleType, Width, Height; } TexDesc;   /* D3DSURFACE_DESC (d3d8) */
typedef struct { int Pitch; void* pBits; } TexLocked;

/* ---- replacements are decoded by a worker thread: a window whose tile is
   not ready yet is drawn with the original texels and filled again (by
   TexPending, every frame) as soon as the tile is ---- */
static CRITICAL_SECTION g_texLock;
static HANDLE g_texWake;
static unsigned long long g_texQ[256]; static volatile int g_texQn;  /* tiles to decode */
static unsigned g_texDecoded; static volatile LONG g_texReady;                                     /* a tile was decoded */
typedef struct { unsigned char* entry; int x0, x1, y0, y1, pal; } TexWin;
static TexWin g_texLast[128]; static int g_texLastN;                 /* what each cache entry holds now */
static TexWin g_texPend[128]; static int g_texPendN;                 /* entries waiting for a tile */

/* decoded tile for hash h, or NULL (caller holds g_texLock) */
static TexImg* TexFind(unsigned long long h) {
    for (int i = 0; i < TEX_CACHE; i++)
        if (g_texCache[i].px && g_texCache[i].h == h) { g_texCache[i].used = ++g_texUse; return &g_texCache[i]; }
    return NULL;
}

static unsigned long long g_texBad[64]; static int g_texBadN;      /* pictures that could not be read */
static void TexRequest(unsigned long long h) {          /* caller holds g_texLock */
    for (int i = 0; i < g_texBadN; i++) if (g_texBad[i] == h) return;
    for (int i = 0; i < g_texQn; i++) if (g_texQ[i] == h) return;
    if (g_texQn < 256) { g_texQ[g_texQn++] = h; SetEvent(g_texWake); }
}

static unsigned short* TexDecode(unsigned long long h, int* k) {
    if (!TexWic()) return NULL;
    for (int d = 0; d < g_texRepDirs; d++) {
        char path[MAX_PATH + 32]; WCHAR wp[MAX_PATH];
        IWICBitmapDecoder* dec = NULL; IWICBitmapFrameDecode* fr = NULL; IWICBitmapSource* cv = NULL;
        UINT w = 0, hh = 0; unsigned* px = NULL;
        TexName(path, g_texRepDir[d], h);
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        MultiByteToWideChar(CP_ACP, 0, path, -1, wp, MAX_PATH);
        if (SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(g_wic, wp, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))
            && SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &fr))
            && SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppBGRA, (IWICBitmapSource*)fr, &cv))
            && SUCCEEDED(IWICBitmapSource_GetSize(cv, &w, &hh)) && w == hh && w % TEX_TILE == 0 && w / TEX_TILE >= 1 && w / TEX_TILE <= 8
            && (px = (unsigned*)malloc(w * w * 4)) && FAILED(IWICBitmapSource_CopyPixels(cv, NULL, w * 4, w * w * 4, (BYTE*)px))) {
            free(px); px = NULL;
        }
        if (cv) IWICBitmapSource_Release(cv);
        if (fr) IWICBitmapFrameDecode_Release(fr);
        if (dec) IWICBitmapDecoder_Release(dec);
        if (!px) continue;
        if ((int)(w / TEX_TILE) > g_texMaxScale && (w / TEX_TILE) % g_texMaxScale == 0) {
            /* bigger than the scale used: average f x f pixels (in place, rows only move up) */
            unsigned f = w / TEX_TILE / g_texMaxScale, nw = w / f;
            for (unsigned y = 0; y < nw; y++)
                for (unsigned x = 0; x < nw; x++) {
                    unsigned s[4] = { 0, 0, 0, 0 };
                    for (unsigned j = 0; j < f; j++)
                        for (unsigned i = 0; i < f; i++) {
                            unsigned c = px[(y * f + j) * w + x * f + i];
                            for (int b = 0; b < 4; b++) s[b] += (c >> (b * 8)) & 255;
                        }
                    unsigned c = 0;
                    for (int b = 0; b < 4; b++) c |= (s[b] / (f * f)) << (b * 8);
                    px[y * nw + x] = c;
                }
            w = nw;
        }
        unsigned n = w * w;
        unsigned short* q = (unsigned short*)px;            /* to A1R5G5B5 in place (alpha >= 128 = drawn) */
        for (unsigned i = 0; i < n; i++) {
            unsigned c = px[i];
            q[i] = (unsigned short)((c >= 0x80000000u ? 0x8000 : 0) | ((c >> 19) & 31) << 10 | ((c >> 11) & 31) << 5 | ((c >> 3) & 31));
        }
        /* a new block of the right size: shrinking a big one in place keeps its
           whole address range reserved (the game has only 2 GB) */
        unsigned short* r = (unsigned short*)malloc(n * 2);
        if (r) { memcpy(r, q, n * 2); free(px); } else r = q;
        *k = w / TEX_TILE;
        return r;
    }
    return NULL;
}

static void TexInsert(unsigned long long h, unsigned short* q, int k) {   /* caller holds g_texLock */
    unsigned bytes = k * k * TEX_TILE * TEX_TILE * 2;
    int slot;
    for (;;) {                                           /* room: evict the least recently used */
        int lru = -1, free_ = -1;
        for (int i = 0; i < TEX_CACHE; i++) {
            if (!g_texCache[i].px) { if (free_ < 0) free_ = i; continue; }
            if (lru < 0 || g_texCache[i].used < g_texCache[lru].used) lru = i;
        }
        if (free_ >= 0 && (g_texCacheBytes + bytes <= TEX_CACHE_BYTES || lru < 0)) { slot = free_; break; }
        if (lru < 0) { free(q); return; }
        g_texCacheBytes -= g_texCache[lru].k * g_texCache[lru].k * TEX_TILE * TEX_TILE * 2;
        free(g_texCache[lru].px); g_texCache[lru].px = NULL;
    }
    g_texCache[slot].h = h; g_texCache[slot].k = k; g_texCache[slot].px = q; g_texCache[slot].used = ++g_texUse;
    g_texCacheBytes += bytes;
}

static DWORD WINAPI TexWorker(LPVOID unused) {
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    for (;;) {
        WaitForSingleObject(g_texWake, INFINITE);
        for (;;) {
            unsigned long long h; int k = 0;
            EnterCriticalSection(&g_texLock);
            if (!g_texQn) { LeaveCriticalSection(&g_texLock); break; }
            h = g_texQ[0];
            LeaveCriticalSection(&g_texLock);
            unsigned short* q = TexDecode(h, &k);
            EnterCriticalSection(&g_texLock);
            if (q && !TexFind(h)) { TexInsert(h, q, k); g_texDecoded++; } else free(q);
            if (!q) g_texBad[g_texBadN++ & 63] = h;          /* missing, not a PNG, or not 256 x n square: no retries */
            for (int i = 0; i < g_texQn; i++) if (g_texQ[i] == h) { memmove(g_texQ + i, g_texQ + i + 1, (--g_texQn - i) * sizeof h); break; }
            LeaveCriticalSection(&g_texLock);
            InterlockedExchange(&g_texReady, 1);
        }
    }
    return 0;
}

static void TexRemember(TexWin* list, int* n, const TexWin* w) {
    for (int i = 0; i < *n; i++) if (list[i].entry == w->entry) { list[i] = *w; return; }
    if (*n < 128) list[(*n)++] = *w;
}

static void TexFill2(unsigned char* entry, int x0, int x1, int y0, int y1, int pal);

/* every frame (render thread): windows whose tiles have arrived are filled again */
static void TexPending(void) {
    if (!g_texPendN || !InterlockedExchange(&g_texReady, 0)) return;
    TexWin p[128]; int n = g_texPendN;
    memcpy(p, g_texPend, n * sizeof *p); g_texPendN = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < g_texLastN; j++)
            if (g_texLast[j].entry == p[i].entry && !memcmp(&g_texLast[j], &p[i], sizeof *p)) {   /* still showing that window */
                TexFill2(p[i].entry, p[i].x0, p[i].x1, p[i].y0, p[i].y1, p[i].pal);
                break;
            }
}

void __cdecl TexFill(unsigned char* entry, int x0, int x1, int y0, int y1, int pal) {
    static HANDLE lf = (HANDLE)-2; static LARGE_INTEGER fq; static double tot;
    if (lf == (HANDLE)-2) {                   /* test: RB_TEXLOG=<file> times every window fill */
        char p[MAX_PATH]; lf = NULL; QueryPerformanceFrequency(&fq);
        if (GetEnvironmentVariableA("RB_TEXLOG", p, sizeof p)) lf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (lf == INVALID_HANDLE_VALUE) lf = NULL;
    }
    if (!lf) { TexFill2(entry, x0, x1, y0, y1, pal); return; }
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    TexFill2(entry, x0, x1, y0, y1, pal);
    QueryPerformanceCounter(&b);
    double ms = (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart; tot += ms;
    MEMORYSTATUSEX ms2; ms2.dwLength = sizeof ms2; GlobalMemoryStatusEx(&ms2);
    char line[160]; DWORD w; int n = wsprintfA(line, "%u ms %d.%02d at %d,%d %dx%d pal %d total %d dec %u q %d pend %d freeva %u\r\n", GetTickCount(), (int)ms, (int)(ms * 100) % 100, x0, y0, x1 - x0, y1 - y0, pal, (int)tot, g_texDecoded, g_texQn, g_texPendN, (unsigned)(ms2.ullAvailVirtual >> 20));
    WriteFile(lf, line, n, &w, NULL);
}

static void TexFill2(unsigned char* entry, int x0, int x1, int y0, int y1, int pal) {
    void** tex = *(void***)(entry + 0x24);
    int w = x1 - x0, h = y1 - y0;
    if (!tex || w <= 0 || h <= 0 || w > 4096 || h > 8192) return;
    /* tiles of the window (the atlas wraps) */
    int tx0 = x0 >> 8, tx1 = (x1 - 1) >> 8, ty0 = y0 >> 8, ty1 = (y1 - 1) >> 8;
    int ntx = tx1 - tx0 + 1, nty = ty1 - ty0 + 1;
    TexImg* img[9 * 9]; int S = 1, any = 0, waiting = 0;
    TexWin me = { entry, x0, x1, y0, y1, pal };
    if (ntx > 9 || nty > 9) ntx = nty = 0;
    memset(img, 0, sizeof img);
    TexRemember(g_texLast, &g_texLastN, &me);
    EnterCriticalSection(&g_texLock);                        /* the worker cannot evict tiles while we copy them */
    for (int j = 0; j < nty; j++)
        for (int i = 0; i < ntx; i++) {
            int tx = (tx0 + i) & 15, ty = (ty0 + j) & 31;
            if (!g_texDump && !g_texRepN) continue;
            unsigned long long hs = TexHash(tx, ty, pal);
            if (g_texDump) TexDump(tx, ty, pal, hs);
            if (g_texRepN && TexHasRep(hs)) {
                if ((img[j * 9 + i] = TexFind(hs))) { any = 1; if (img[j * 9 + i]->k > S) S = img[j * 9 + i]->k; }
                else { TexRequest(hs); waiting = 1; }
            }
        }
    if (waiting) TexRemember(g_texPend, &g_texPendN, &me);
    if (S > g_texMaxScale) S = g_texMaxScale;
    /* one size for every window while replacements exist: creating and releasing
       textures of changing sizes used up the game's 2 GB of address space */
    S = g_texRepN ? g_texMaxScale : 1;
    /* the texture of this cache entry: the size the window needs now */
    TexDesc d; memset(&d, 0, sizeof d);
    ((long (__stdcall*)(void*, unsigned, TexDesc*))(*(void***)tex)[14])(tex, 0, &d);
    if (d.Width != (unsigned)(w * S) || d.Height != (unsigned)(h * S)) {
        void** nt = NULL; void** dev = TEX_DEVICE;
        if (((long (__stdcall*)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void***))(*(void***)dev)[20])
                (dev, w * S, h * S, 1, 0, 0x19 /* A1R5G5B5 */, 1 /* managed */, &nt) == 0 && nt) {
            ((unsigned long (__stdcall*)(void*))(*(void***)tex)[2])(tex);
            tex = nt; *(void***)(entry + 0x24) = nt;
        } else S = d.Width / (unsigned)w ? d.Width / (unsigned)w : 1;   /* out of memory: keep what we have */
    }
    TexLocked lr;
    if (((long (__stdcall*)(void*, unsigned, TexLocked*, void*, unsigned))(*(void***)tex)[16])(tex, 0, &lr, NULL, 0x2000)) { LeaveCriticalSection(&g_texLock); return; }
    const unsigned short* P = TEX_PALS + pal * 256;
    for (int y = 0; y < h * S; y++) {
        unsigned short* o = (unsigned short*)((unsigned char*)lr.pBits + y * lr.Pitch);
        int vy = y0 + y / S, sub = y % S, ay = vy & 0x1FFF;
        const unsigned short* row = TEX_ATLAS + (ay << 12);
        for (int ax = x0; ax < x1; ) {                     /* one tile at a time */
            int end = ((ax >> 8) + 1) << 8; if (end > x1) end = x1;
            TexImg* im = any && ntx ? img[((vy >> 8) - ty0) * 9 + ((ax >> 8) - tx0)] : NULL;
            unsigned short* d = o + (ax - x0) * S;
            if (im && im->k == S) {                         /* the usual case: a straight copy */
                memcpy(d, im->px + ((ay & 255) * S + sub) * (TEX_TILE * S) + (ax & 255) * S, (end - ax) * S * 2);
            } else if (im) {                                /* other scale: nearest texel */
                int k = im->k; const unsigned short* sr = im->px + (((ay & 255) * S + sub) * k / S) * (TEX_TILE * k);
                for (int x = 0; x < (end - ax) * S; x++) d[x] = sr[((ax & 255) * S + x) * k / S];
            } else if (S == 1) {
                for (int x = ax; x < end; x++) { unsigned t = row[x & 0xFFF]; *d++ = (unsigned short)((~t & 0x8000) | P[t & 0xFF]); }
            } else {
                for (int x = ax; x < end; x++) {
                    unsigned t = row[x & 0xFFF]; unsigned short v = (unsigned short)((~t & 0x8000) | P[t & 0xFF]);
                    for (int r = 0; r < S; r++) *d++ = v;
                }
            }
            ax = end;
        }
    }
    LeaveCriticalSection(&g_texLock);
    if (any) g_texRepUsed++;
    ((long (__stdcall*)(void*, unsigned))(*(void***)tex)[17])(tex, 0);
}

unsigned g_texRet = 0x0040319F;
void TexStub(void);
__asm__(
    ".globl _TexStub\n"
    "_TexStub:\n"
    "    pushal\n"
    "    movl 0x6c(%esp), %eax\n"      /* palette (stack argument 6) */
    "    pushl %eax\n"
    "    pushl %ebx\n"                 /* y1 */
    "    pushl %ebp\n"                 /* y0 */
    "    pushl %edi\n"                 /* x1 */
    "    movl 0x48(%esp), %eax\n"      /* x0 (local at 0x18) */
    "    pushl %eax\n"
    "    pushl %esi\n"                 /* cache entry */
    "    call _TexFill\n"
    "    addl $24, %esp\n"
    "    popal\n"
    "    jmp *_g_texRet\n"
);

static void InstallTextures(const char* ini) {
    static const unsigned char e[5] = { 0x8b,0x46,0x24, 0x8b,0x08 };
    unsigned char* p = (unsigned char*)TEX_HOOK;
    char base[MAX_PATH], *q;
    g_texDump = GetPrivateProfileIntA("Textures", "Dump", 0, ini);
    g_texReplace = GetPrivateProfileIntA("Textures", "Replace", 1, ini);
    g_texMaxScale = GetPrivateProfileIntA("Textures", "MaxScale", 2, ini);
    if (g_texMaxScale < 1) g_texMaxScale = 1;
    if (g_texMaxScale > 2) g_texMaxScale = 2;
    { char v[16]; if (GetEnvironmentVariableA("RB_TEXDUMP", v, sizeof v)) g_texDump = 1; }
    GetModuleFileNameA(NULL, base, MAX_PATH);
    q = strrchr(base, '\\'); if (q) q[1] = 0; else base[0] = 0;
    static const char* const kRep[4] = { "texture\\sostituzioni", "textures\\replacements", "texture\\replacements", "textures\\sostituzioni" };
    for (int i = 0; i < 4; i++) wsprintfA(g_texRepDir[i], "%s%s", base, kRep[i]);
    g_texRepDirs = 4;
    if (g_texReplace) TexScanReplacements();
    if (g_texDump) {
        char top[MAX_PATH], sub[MAX_PATH + 16], lang[16];
        GetPrivateProfileStringA("Launcher", "Language", "auto", lang, sizeof lang, ini);
        int en = !lstrcmpiA(lang, "it") ? 0 : !lstrcmpiA(lang, "en") ? 1 : PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_ITALIAN;
        wsprintfA(top, "%s%s", base, en ? "textures" : "texture"); CreateDirectoryA(top, NULL);
        wsprintfA(g_texDumpDir, "%s\\%s", top, en ? "dump" : "estratte"); CreateDirectoryA(g_texDumpDir, NULL);
        wsprintfA(sub, "%s\\%s", top, en ? "replacements" : "sostituzioni"); CreateDirectoryA(sub, NULL);
    }
    if (!g_texDump && !g_texRepN) return;                  /* nothing to do: the game's own code stays */
    InitializeCriticalSection(&g_texLock);
    g_texWake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (g_texRepN) CreateThread(NULL, 0, TexWorker, NULL, 0, NULL);
    if (memcmp(p, e, 5)) return;                           /* different exe: leave it alone */
    DWORD old;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9; *(int*)(p + 1) = (int)((unsigned char*)TexStub - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}
