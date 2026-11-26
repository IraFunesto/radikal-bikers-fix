/*
 * External textures (included by dsound_proxy.c).
 *
 * The renderer keeps up to 100 Direct3D textures, each a window of the
 * game's texture memory (an atlas of 4096 x 8192 8-bit texels, 0x024EC000,
 * bit 15 = transparent, the whole texture ROM) coloured with one of its 128
 * palettes (0x06978200, 256 entries of A1R5G5B5, loaded at boot and then
 * fixed, apart from a few that cycle for lights). All of them are filled in
 * one place (0x4030AC: lock, fill, unlock), which we take over.
 *
 * Which palette goes with which texture only shows while the game draws, so
 * a map of it comes with the DLL (texmap.h): for every 16 x 16 block of the
 * atlas, the palettes it is drawn with. It was collected by playing with
 * [Textures] MapLog=1, which records the texel rectangle and palette of every
 * polygon (0x402DE0) into texture_map.bin; a texture_map.bin next to the game
 * is added to the built-in map.
 *
 *  - "Extract the textures" (launcher) writes, for each 256 x 256 tile of the
 *    atlas, one picture with every block in its own palette (HASH.png; HASH
 *    is a hash of the tile's texels). Many textures are also drawn with other
 *    palettes (the same picture lit differently): when playing, those
 *    variants are made from the replacement by moving each pixel by the
 *    difference between the two palettes at the texel under it
 *    (TexRecolor). A HASH_pNNN.png replaces the variant for palette NNN.
 *  - Replace: a PNG with the same name in texture\sostituzioni (or
 *    textures\replacements), square and a multiple of 256 (512 for 2x), is
 *    drawn instead. While replacements exist every window is a texture
 *    MaxScale times bigger (pictures of another scale are averaged or
 *    repeated to it); the game's texture coordinates are relative to the
 *    window, so nothing else changes. Pictures are decoded by a worker
 *    thread: until one is ready its window shows the original for a moment.
 *
 * radikalb_fix.ini, [Textures]: Replace=0/1, MaxScale=1..2, MapLog=0/1.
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
#define TEX_COMPOSITE 128                       /* layer of the picture with every block in its own palette */

static int g_texReplace, g_texMaxScale = 2, g_texDynamic;
static char g_texDumpDir[MAX_PATH], g_texRepDir[4][MAX_PATH]; static int g_texRepDirs;
typedef struct { unsigned long long key, h; int layer, dir; } TexRep;
static TexRep* g_texRep; static int g_texRepN;                       /* replacement files (sorted by key) */
static IWICImagingFactory* g_wic;
static unsigned g_texRepUsed; static int g_texLastImg, g_texLastComp, g_texLastNone;   /* test counters */

typedef struct { unsigned long long h, fam; int k; unsigned* px; unsigned used; } TexImg;   /* decoded replacement (A8R8G8B8, 256k x 256k) */
/* palette contents: some palettes change (fades, lights) and the variants follow them */
static unsigned long long TexPalHash(const unsigned short* P) {
    unsigned long long h = 1469598103934665603ULL;
    const unsigned* q = (const unsigned*)P;
    for (int i = 0; i < 128; i++) h = (h ^ q[i]) * 1099511628211ULL;
    return h;
}
static unsigned short g_texSnap[128 * 256]; static int g_texHaveSnap;   /* the palettes when the pictures were extracted */
#define TEX_CACHE 256
#define TEX_CACHE_BYTES (160u << 20)                                  /* colour variants kept in memory (the composites are all loaded) */
static TexImg g_texCache[TEX_CACHE]; static unsigned g_texCacheBytes, g_texUse;

/* ---- the map ---- */
#include "texmap.h"                               /* kTexRuns[]: pal << 24 | first block << 7 | (count - 1) */
#define TEX_BLOCKS (256 * 512)                    /* 16 x 16 texel blocks: 256 across, 512 down */
static unsigned char* g_texMap;                   /* [128][TEX_BLOCKS / 8]: palette p draws block b */
static unsigned char g_texPrim[512][256];         /* tile, block in tile -> palette of the composite picture (0xFF: none) */
static unsigned char g_texHasPrim[512][16];       /* tile -> palettes that colour some block of its composite */
static unsigned char g_texHasExtra[512][16];      /* tile -> palettes also used where another one is the composite's */
static unsigned char g_texUni[512];               /* tile -> its only palette, 0xFF if several */
static unsigned char g_texUsedTile[512];          /* the map knows the tile */
static volatile int g_texMapDirty;
static char g_texMapFile[MAX_PATH];

#define BIT(a, i)   ((a)[(i) >> 3] & (1 << ((i) & 7)))
#define SETBIT(a, i) ((a)[(i) >> 3] |= (unsigned char)(1 << ((i) & 7)))
static int TexBlock(int tile, int b) { return ((tile >> 4) * 16 + (b >> 4)) * 256 + (tile & 15) * 16 + (b & 15); }

static int TexMapAlloc(void) {
    if (!g_texMap && !(g_texMap = (unsigned char*)calloc(128, TEX_BLOCKS / 8))) return 0;
    for (unsigned i = 0; i < sizeof kTexRuns / sizeof kTexRuns[0]; i++) {
        unsigned r = kTexRuns[i], pal = r >> 24, b = (r >> 7) & 0x1FFFF, n = (r & 127) + 1;
        for (unsigned k = 0; k < n && b + k < TEX_BLOCKS; k++) SETBIT(g_texMap + pal * (TEX_BLOCKS / 8), b + k);
    }
    return 1;
}

static void TexMapLoadFile(const char* path) {           /* OR a texture_map.bin into the map */
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    unsigned char* buf = (unsigned char*)malloc(128 * TEX_BLOCKS / 8); DWORD r = 0;
    if (buf && ReadFile(f, buf, 128 * TEX_BLOCKS / 8, &r, NULL) && r == 128 * TEX_BLOCKS / 8)
        for (unsigned i = 0; i < r; i++) g_texMap[i] |= buf[i];
    free(buf); CloseHandle(f);
}

/* composite palette of every block; which palettes need an extra picture */
static void TexComputeUni(void) {
    for (int t = 0; t < 512; t++) {
        int uni = -1;
        for (int b = 0; b < 256; b++) uni = uni < 0 || uni == g_texPrim[t][b] ? g_texPrim[t][b] : 0xFF;
        g_texUni[t] = (unsigned char)uni;
    }
}

/* extraction: for every block, of the palettes it is drawn with, the one that gives the
   smoothest picture with the blocks already chosen to its left and above. Taking the
   most frequent one in the tile gave some blocks a palette that makes them noise, and
   the enlarged pictures then had coloured specks. (Needs the palettes: g_texSnap.) */
/* how badly palette Q's colours of the given indices follow from palette S's by an affine
   colour transform: what is left over, for the spread of Q's colours (0 = exactly) */
static double TexFitErr(const unsigned short* S, const unsigned short* Q, const int* idx, const double* w, int ni) {
    double A[4][4], W = 0, err = 0, tot = 0;
    memset(A, 0, sizeof A);
    for (int k = 0; k < ni; k++) {
        int s = S[idx[k]]; double x[4] = { (s >> 10) & 31, (s >> 5) & 31, s & 31, 1 };
        for (int a = 0; a < 4; a++) for (int b2 = 0; b2 < 4; b2++) A[a][b2] += w[idx[k]] * x[a] * x[b2];
        W += w[idx[k]];
    }
    for (int a = 0; a < 3; a++) A[a][a] += 1e-3 * W;
    for (int ch = 0; ch < 3; ch++) {
        double M[4][5], m = 0;
        for (int a = 0; a < 4; a++) { for (int b2 = 0; b2 < 4; b2++) M[a][b2] = A[a][b2]; M[a][4] = 0; }
        for (int k = 0; k < ni; k++) {
            int s = S[idx[k]], q = Q[idx[k]]; double x[4] = { (s >> 10) & 31, (s >> 5) & 31, s & 31, 1 };
            double y = (q >> (10 - 5 * ch)) & 31;
            for (int a = 0; a < 4; a++) M[a][4] += w[idx[k]] * x[a] * y;
            m += w[idx[k]] * y;
        }
        for (int a = 0; a < 4; a++) {
            int pv = a; for (int r = a + 1; r < 4; r++) if (fabs(M[r][a]) > fabs(M[pv][a])) pv = r;
            if (fabs(M[pv][a]) < 1e-12) continue;
            if (pv != a) for (int cc = 0; cc < 5; cc++) { double tmp = M[a][cc]; M[a][cc] = M[pv][cc]; M[pv][cc] = tmp; }
            for (int r = 0; r < 4; r++) if (r != a) { double f = M[r][a] / M[a][a]; for (int cc = a; cc < 5; cc++) M[r][cc] -= f * M[a][cc]; }
        }
        double B[4]; for (int a = 0; a < 4; a++) B[a] = fabs(M[a][a]) < 1e-12 ? 0 : M[a][4] / M[a][a];
        m /= W > 0 ? W : 1;
        for (int k = 0; k < ni; k++) {
            int s = S[idx[k]], q = Q[idx[k]]; double x[4] = { (s >> 10) & 31, (s >> 5) & 31, s & 31, 1 };
            double y = (q >> (10 - 5 * ch)) & 31, p = B[0] * x[0] + B[1] * x[1] + B[2] * x[2] + B[3];
            err += w[idx[k]] * (y - p) * (y - p); tot += w[idx[k]] * (y - m) * (y - m);
        }
    }
    return err / (tot + 0.25 * W);
}

static void TexChoosePrim(void) {
    static unsigned char col[256 * 256][3];                 /* the tile in the chosen palettes so far */
    for (int t = 0; t < 512; t++) {
        if (!g_texUsedTile[t]) continue;
        int tx = (t & 15) * TEX_TILE, ty = (t >> 4) * TEX_TILE;
        unsigned char cand[128]; int nc0 = 0;               /* all palettes of the tile, for unknown blocks */
        for (int p = 0; p < 128; p++) if (BIT(g_texHasPrim[t], p) || BIT(g_texHasExtra[t], p)) cand[nc0++] = (unsigned char)p;
        for (int b = 0; b < 256; b++) {
            int bx = (b & 15) * 16, by = (b >> 4) * 16, B = TexBlock(t, b);
            unsigned char c[128]; int nc = 0;
            for (int p = 0; p < 128; p++) if (BIT(g_texMap + p * (TEX_BLOCKS / 8), B)) c[nc++] = (unsigned char)p;
            if (!nc) {
                /* never seen drawn: the palette that makes it look most like a picture
                   (least change between neighbours for its contrast), among all of them */
                unsigned short pa[480]; int np = 0;                   /* neighbouring index pairs */
                for (int y = 0; y < 16; y++) {
                    const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                    for (int x = 0; x < 16; x++) {
                        if (x < 15) pa[np++] = (unsigned short)((row[x] & 0xFF) << 8 | (row[x + 1] & 0xFF));
                        if (y < 15) pa[np++] = (unsigned short)((row[x] & 0xFF) << 8 | (row[x + 4096] & 0xFF));
                    }
                }
                double bestScore = 1e30, score_[128]; int bp = nc0 ? cand[0] : 0;
                for (int p = 0; p < 128; p++) {
                    score_[p] = 1e30;
                    const unsigned short* P = g_texSnap + p * 256;
                    double tv = 0, s[3] = { 0, 0, 0 }, s2[3] = { 0, 0, 0 };
                    for (int i = 0; i < np; i++) {
                        int a = P[pa[i] >> 8], e = P[pa[i] & 255];
                        tv += abs(((a >> 10) & 31) - ((e >> 10) & 31)) + abs(((a >> 5) & 31) - ((e >> 5) & 31)) + abs((a & 31) - (e & 31));
                    }
                    for (int y = 0; y < 16; y++) {
                        const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                        for (int x = 0; x < 16; x++) {
                            int v = P[row[x] & 0xFF], ch[3] = { (v >> 10) & 31, (v >> 5) & 31, v & 31 };
                            for (int q = 0; q < 3; q++) { s[q] += ch[q]; s2[q] += ch[q] * ch[q]; }
                        }
                    }
                    double sd = 0;
                    for (int q = 0; q < 3; q++) { double m = s[q] / 256, var = s2[q] / 256 - m * m; sd += var > 0 ? sqrt(var) : 0; }
                    if (sd < 1.5) continue;                           /* flat: tells nothing */
                    double score = tv / (sd * np);
                    score_[p] = score;
                    if (score < bestScore) { bestScore = score; bp = p; }
                }
                /* the same palette as the block to the left or above when nearly as good:
                   one texture, one palette */
                int nb[2] = { bx > 0 ? g_texPrim[t][b - 1] : -1, by > 0 ? g_texPrim[t][b - 16] : -1 };
                for (int q = 0; q < 2; q++) if (nb[q] >= 0 && score_[nb[q]] <= bestScore * 1.3) { bp = nb[q]; break; }
                c[nc++] = (unsigned char)bp;
            }
            int best = g_texPrim[t][b]; long bestCost = -1, cost_[128]; double sd_[128], maxSd = 0;
            for (int ci = 0; ci < nc && nc > 1; ci++) {
                const unsigned short* P = g_texSnap + c[ci] * 256;
                long cost = 0;
                for (int y = 0; y < 16; y++) {
                    const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                    for (int x = 0; x < 16; x++) {
                        int v = P[row[x] & 0xFF], r = (v >> 10) & 31, g = (v >> 5) & 31, bl = v & 31;
                        if (x < 15) { int w = P[row[x + 1] & 0xFF]; cost += abs(r - ((w >> 10) & 31)) + abs(g - ((w >> 5) & 31)) + abs(bl - (w & 31)); }
                        if (y < 15) { int w = P[row[x + 4096] & 0xFF]; cost += abs(r - ((w >> 10) & 31)) + abs(g - ((w >> 5) & 31)) + abs(bl - (w & 31)); }
                        if (x == 0 && bx > 0) { const unsigned char* q = col[(by + y) * 256 + bx - 1]; cost += 2 * (abs(r - q[0]) + abs(g - q[1]) + abs(bl - q[2])); }
                        if (y == 0 && by > 0) { const unsigned char* q = col[(by - 1) * 256 + bx + x]; cost += 2 * (abs(r - q[0]) + abs(g - q[1]) + abs(bl - q[2])); }
                    }
                }
                {   /* a palette that turns different colour indices into the same colour (e.g. all
                       white) looks perfectly smooth but has lost the picture: never that one */
                    unsigned char seenI[256]; int nI = 0; unsigned short seenC[256]; int nC = 0;
                    memset(seenI, 0, sizeof seenI);
                    for (int y = 0; y < 16; y++) {
                        const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                        for (int x = 0; x < 16; x++) {
                            int i = row[x] & 0xFF; if (seenI[i]) continue;
                            seenI[i] = 1; nI++;
                            unsigned short v = P[i] & 0x7FFF; int k2 = 0;
                            while (k2 < nC && seenC[k2] != v) k2++;
                            if (k2 == nC) seenC[nC++] = v;
                        }
                    }
                    /* changes between neighbours for the contrast of the block: a dim palette
                       (dark lines on green) is not smoother than the bright one (white on black) */
                    double s[3] = { 0, 0, 0 }, s2[3] = { 0, 0, 0 }, sd = 0;
                    for (int y = 0; y < 16; y++) {
                        const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                        for (int x = 0; x < 16; x++) {
                            int v = P[row[x] & 0xFF], ch[3] = { (v >> 10) & 31, (v >> 5) & 31, v & 31 };
                            for (int q = 0; q < 3; q++) { s[q] += ch[q]; s2[q] += ch[q] * ch[q]; }
                        }
                    }
                    for (int q = 0; q < 3; q++) { double m = s[q] / 256, var = s2[q] / 256 - m * m; sd += var > 0 ? sqrt(var) : 0; }
                    cost = (long)((double)cost * 256 / (sd * 16 + 16));
                    if (nI >= 2 && (nC == 1 || nC * 3 < nI)) { cost = 0x0FFFFFFF; sd = 0; }
                    sd_[ci] = sd; if (sd > maxSd) maxSd = sd;
                }
                cost_[ci] = cost;
            }
            /* a much dimmer version of the same picture (e.g. dark lines on green instead of
               white on black) gives the enlarging almost nothing to work with: not that one */
            for (int ci = 0; ci < nc && nc > 1; ci++) {
                if (sd_[ci] < maxSd * 0.12) cost_[ci] = 0x0FFFFFFF;
                if (bestCost < 0 || cost_[ci] < bestCost) { bestCost = cost_[ci]; best = c[ci]; }
            }
            if (nc > 1) {
                /* keep to the tile's usual palette, else the neighbours' one, unless
                   that one clearly makes noise (one texture, one palette) */
                int pref[3] = { g_texPrim[t][b], bx > 0 ? g_texPrim[t][b - 1] : -1, by > 0 ? g_texPrim[t][b - 16] : -1 };
                for (int q = 0; q < 3; q++) {
                    int ci = -1;
                    for (int i = 0; i < nc; i++) if (c[i] == pref[q]) ci = i;
                    if (ci >= 0 && (long long)cost_[ci] * 8 <= (long long)bestCost * 10) { best = c[ci]; break; }
                }
            }
            if (nc > 1) {
                /* Palettes unrelated to each other (several fonts, sprites sharing the texels):
                   the renderer gives each its exact colours from the colour indices, so the
                   enlarging just needs the picture with the most contrast (a dim version, e.g.
                   dark green text on black, comes out with ragged edges). Only when the pick
                   above is much dimmer than another palette that looks just as smooth for its
                   contrast (not a garish one, which turns a texture into noise), and the others
                   do not follow from it by a colour transform (tints: night, shade). */
                long costOld = 0; double sdBest = 0; int cb = -1;
                for (int ci = 0; ci < nc; ci++) if (c[ci] == best) { costOld = cost_[ci]; sdBest = sd_[ci]; cb = ci; }
                unsigned char like[128]; double sdLike = 0; int bl = -1;
                for (int ci = 0; ci < nc; ci++) {
                    like[ci] = cb >= 0 && cost_[ci] < 0x0FFFFFFF && (long long)cost_[ci] * 4 <= (long long)costOld * 5 + 256;
                    if (like[ci] && c[ci] == 0 && sd_[ci] > sdLike) { sdLike = sd_[ci]; bl = ci; }   /* palette 0: the lettering's (INSERT COINS, CREDITS, test screen) */
                }
                if (cb >= 0 && bl >= 0 && sdBest < sdLike * 0.35) {
                    double hist[256]; int idx[256], ni = 0, unrelated = 0;
                    memset(hist, 0, sizeof hist);
                    for (int y = 0; y < 16; y++) {
                        const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                        for (int x = 0; x < 16; x++) hist[row[x] & 0xFF] += 1;
                    }
                    for (int i = 0; i < 256; i++) if (hist[i] > 0) idx[ni++] = i;
                    if (ni >= 3 && ni <= 24 && TexFitErr(g_texSnap + best * 256, g_texSnap + c[bl] * 256, idx, hist, ni) > 0.15) unrelated = 1;   /* (lettering and sprites: few colours) */
                    if (unrelated) {
                        best = c[bl];
                        int pref[3] = { g_texPrim[t][b], bx > 0 ? g_texPrim[t][b - 1] : -1, by > 0 ? g_texPrim[t][b - 16] : -1 };
                        for (int q = 0; q < 3; q++) {
                            int ci = -1;
                            for (int i = 0; i < nc; i++) if (c[i] == pref[q]) ci = i;
                            if (ci >= 0 && like[ci] && sd_[ci] >= sdLike * 0.85) { best = c[ci]; break; }
                        }
                    }
                }
            }
            if (nc == 1) best = c[0];
            g_texPrim[t][b] = (unsigned char)best;
            const unsigned short* P = g_texSnap + best * 256;
            for (int y = 0; y < 16; y++) {
                const unsigned short* row = TEX_ATLAS + ((ty + by + y) << 12) + tx + bx;
                for (int x = 0; x < 16; x++) {
                    int v = P[row[x] & 0xFF]; unsigned char* q = col[(by + y) * 256 + bx + x];
                    q[0] = (v >> 10) & 31; q[1] = (v >> 5) & 31; q[2] = v & 31;
                }
            }
        }
    }
    TexComputeUni();
}

static void TexMapDerive(void) {
    memset(g_texPrim, 0xFF, sizeof g_texPrim); memset(g_texHasPrim, 0, sizeof g_texHasPrim); memset(g_texHasExtra, 0, sizeof g_texHasExtra);
    memset(g_texUsedTile, 0, sizeof g_texUsedTile);
    for (int t = 0; t < 512; t++) {
        int cnt[128] = { 0 };
        for (int b = 0; b < 256; b++) { int B = TexBlock(t, b); for (int p = 0; p < 128; p++) if (BIT(g_texMap + p * (TEX_BLOCKS / 8), B)) cnt[p]++; }
        for (int b = 0; b < 256; b++) {
            int B = TexBlock(t, b), best = -1;
            for (int p = 0; p < 128; p++) if (BIT(g_texMap + p * (TEX_BLOCKS / 8), B) && (best < 0 || cnt[p] > cnt[best])) best = p;
            if (best < 0) continue;
            g_texPrim[t][b] = (unsigned char)best; SETBIT(g_texHasPrim[t], best); g_texUsedTile[t] = 1;
            for (int p = 0; p < 128; p++) if (p != best && BIT(g_texMap + p * (TEX_BLOCKS / 8), B)) SETBIT(g_texHasExtra[t], p);
        }
        /* every tile is extracted, also those the map knows nothing about (some 2D
           screens, e.g. the power-ups, were never recorded): the extraction picks
           their palettes by look, and the colours are made right when playing */
        g_texUsedTile[t] = 1;
        /* blocks the map knows nothing about: in the tile's most used palette */
        int fall = -1;
        for (int p = 0; p < 128; p++) if (cnt[p] && (fall < 0 || cnt[p] > cnt[fall])) fall = p;
        if (fall < 0) fall = 0;
        int uni = -1;
        for (int b = 0; b < 256; b++) {
            if (g_texPrim[t][b] == 0xFF) g_texPrim[t][b] = (unsigned char)fall;
            uni = uni < 0 || uni == g_texPrim[t][b] ? g_texPrim[t][b] : 0xFF;
        }
        g_texUni[t] = (unsigned char)uni;
    }
}

/* Colour variants. The game draws many textures with other palettes: mostly the
   same picture lit differently (night, tunnels) or tinted. For a tile and a palette
   pal, each palette sp its blocks are painted in gets one colour transform
   (out = M * (r, g, b, 1), fitted on the texels painted in sp, from sp as it was at
   the extraction to pal now), applied to the enlarged picture, plus what the transform
   misses on the texel under the pixel (so the texel colours come out exact). Moving
   every pixel by its texel's whole difference instead made blotches on dithered
   textures; the transform alone left visible edges between blocks. */
typedef struct { int m[12]; } TexXf;                   /* 16.16 fixed point, rows r, g, b */
static inline unsigned Tex5to8(unsigned c) {           /* palette colour -> 0x00RRGGBB */
    unsigned r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31;
    return (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
}
static inline unsigned TexXfApply(const TexXf* t, unsigned c) {
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, o[3];
    for (int q = 0; q < 3; q++) {
        int v = (t->m[q * 4] * r + t->m[q * 4 + 1] * g + t->m[q * 4 + 2] * b + t->m[q * 4 + 3] + 32768) >> 16;
        o[q] = v < 0 ? 0 : v > 255 ? 255 : v;
    }
    return (c & 0xFF000000u) | (unsigned)o[0] << 16 | (unsigned)o[1] << 8 | (unsigned)o[2];
}

/* per tile, how many texels of each (palette sp, colour index): the fits only need these */
typedef struct { int n; unsigned* e; } TexHist;           /* e: sp << 24 | index << 16 | count */
static TexHist g_texHist[512];
static CRITICAL_SECTION g_texHistLock; static int g_texHistInit;
static const TexHist* TexTileHist(int tile) {
    TexHist* hs = &g_texHist[tile];
    if (hs->e) return hs;
    if (!g_texHistInit) { InitializeCriticalSection(&g_texHistLock); g_texHistInit = 1; }
    EnterCriticalSection(&g_texHistLock);
    if (!hs->e) {
        static unsigned short c[128][256];
        int tx = (tile & 15) * TEX_TILE, ty = (tile >> 4) * TEX_TILE, n = 0;
        unsigned char used[128]; memset(used, 0, sizeof used);
        for (int b = 0; b < 256; b++) used[g_texPrim[tile][b]] = 1;
        for (int p = 0; p < 128; p++) if (used[p]) memset(c[p], 0, sizeof c[p]);
        for (int y = 0; y < TEX_TILE; y++) {
            const unsigned short* row = TEX_ATLAS + ((ty + y) << 12) + tx;
            const unsigned char* prim = g_texPrim[tile] + (y >> 4) * 16;
            for (int x = 0; x < TEX_TILE; x++) { unsigned short* q = &c[prim[x >> 4]][row[x] & 0xFF]; if (*q < 65535) (*q)++; }
        }
        for (int p = 0; p < 128; p++) if (used[p]) for (int i = 0; i < 256; i++) if (c[p][i]) n++;
        unsigned* e = (unsigned*)malloc((n ? n : 1) * sizeof *e); int k = 0;
        for (int p = 0; p < 128; p++) if (used[p]) for (int i = 0; i < 256; i++) if (c[p][i]) e[k++] = (unsigned)p << 24 | (unsigned)i << 16 | c[p][i];
        hs->n = k; MemoryBarrier(); hs->e = e;
    }
    LeaveCriticalSection(&g_texHistLock);
    return hs;
}

static void TexFit(int tile, int pal, const unsigned short* Pd, TexXf* xf, unsigned char* has) {
    double A[128][4][4], Bv[128][4][3];                  /* (on the stack: the worker fits too) */
    int cnt[128];
    const unsigned short* SN = g_texHaveSnap ? g_texSnap : TEX_PALS;
    int same = !g_texHaveSnap || !memcmp(Pd, g_texSnap + pal * 256, 512);
    memset(has, 0, 128); memset(cnt, 0, sizeof cnt);
    for (int b = 0; b < 256; b++) has[g_texPrim[tile][b]] = 1;
    for (int p = 0; p < 128; p++) if (has[p]) { memset(A[p], 0, sizeof A[p]); memset(Bv[p], 0, sizeof Bv[p]); }
    const TexHist* hs = TexTileHist(tile);
    for (int q = 0; q < hs->n; q++) {
        unsigned en = hs->e[q]; int sp = en >> 24, i = (en >> 16) & 255, w8 = en & 0xFFFF;
        unsigned s = Tex5to8(SN[sp * 256 + i]), d = Tex5to8(Pd[i]);
        double v[4] = { (s >> 16) & 255, (s >> 8) & 255, s & 255, 1 }, w[3] = { (d >> 16) & 255, (d >> 8) & 255, d & 255 };
        for (int r = 0; r < 4; r++) { for (int c = 0; c < 4; c++) A[sp][r][c] += w8 * v[r] * v[c]; for (int c = 0; c < 3; c++) Bv[sp][r][c] += w8 * v[r] * w[c]; }
        cnt[sp] += w8;
    }
    for (int p = 0; p < 128; p++) {
        if (!has[p]) continue;
        if (p == pal && same) { memset(xf[p].m, 0, sizeof xf[p].m); xf[p].m[0] = xf[p].m[5] = xf[p].m[10] = 65536; continue; }
        /* (A + l I) X = B + l [I; 0]: a little pull towards "no change" where the texels say little */
        double M[4][7], l = (0.5 + cnt[p] * 0.0005) * 64;   /* (8-bit units: 64 x the 5-bit ones) */
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) M[r][c] = A[p][r][c] + (r == c && r < 3 ? l : 0) + (r == 3 && c == 3 ? 1e-6 : 0);
            for (int c = 0; c < 3; c++) M[r][4 + c] = Bv[p][r][c] + (r == c ? l : 0);
        }
        for (int c = 0; c < 4; c++) {                         /* Gauss-Jordan */
            int pv = c; for (int r = c + 1; r < 4; r++) if (fabs(M[r][c]) > fabs(M[pv][c])) pv = r;
            if (pv != c) for (int q = 0; q < 7; q++) { double t = M[c][q]; M[c][q] = M[pv][q]; M[pv][q] = t; }
            double d = M[c][c]; if (fabs(d) < 1e-9) d = 1e-9;
            for (int q = 0; q < 7; q++) M[c][q] /= d;
            for (int r = 0; r < 4; r++) if (r != c) { double f = M[r][c]; for (int q = 0; q < 7; q++) M[r][q] -= f * M[c][q]; }
        }
        for (int out = 0; out < 3; out++)                     /* out = sum_in X[in][out] * v[in] */
            for (int in = 0; in < 4; in++) xf[p].m[out * 4 + in] = (int)(M[in][4 + out] * 65536.0);
    }
}

/* c moved by the difference between two palette colours */
static inline unsigned TexDelta(unsigned c, unsigned s, unsigned d) {   /* all 0x..RRGGBB */
    int r = (int)((c >> 16) & 255) + (int)((d >> 16) & 255) - (int)((s >> 16) & 255);
    int g = (int)((c >> 8) & 255) + (int)((d >> 8) & 255) - (int)((s >> 8) & 255);
    int b = (int)(c & 255) + (int)(d & 255) - (int)(s & 255);
    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (c & 0xFF000000u) | (unsigned)r << 16 | (unsigned)g << 8 | (unsigned)b;
}

static void TexRecolor(unsigned* px, int k, int tile, int pal, const unsigned short* Pd) {
    static TexXf xf[128]; static unsigned char has[128];
    TexFit(tile, pal, Pd, xf, has);
    int W = TEX_TILE * k, tx = (tile & 15) * TEX_TILE, ty = (tile >> 4) * TEX_TILE;
    const unsigned short* SN = g_texHaveSnap ? g_texSnap : TEX_PALS;
    for (int y = 0; y < W; y++) {
        const unsigned char* prim = g_texPrim[tile] + ((y / k) >> 4) * 16;
        const unsigned short* row = TEX_ATLAS + ((ty + y / k) << 12) + tx;
        unsigned* o = px + y * W;
        for (int x = 0; x < W; x++) {
            int sp = prim[(x / k) >> 4];
            int i = row[x / k] & 0xFF;
            o[x] = TexDelta(TexXfApply(&xf[sp], o[x]), TexXfApply(&xf[sp], Tex5to8(SN[sp * 256 + i])), Tex5to8(Pd[i]));   /* exact on the texel colours */
        }
    }
}

/* ---- names and files ---- */
static int TexWic(void) {
    static DWORD tls = TLS_OUT_OF_INDEXES;
    if (tls == TLS_OUT_OF_INDEXES) tls = TlsAlloc();
    if (tls != TLS_OUT_OF_INDEXES && !TlsGetValue(tls)) { CoInitializeEx(NULL, COINIT_MULTITHREADED); TlsSetValue(tls, (void*)1); }
    if (!g_wic && FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void**)&g_wic)))
        g_wic = NULL;
    return g_wic != NULL;
}

static unsigned long long TexKey(unsigned long long h, int layer) { return h ^ (unsigned long long)(layer + 1) * 0x9E3779B97F4A7C15ULL; }

static void TexName(char* out, const char* dir, unsigned long long h, int layer) {
    if (layer == TEX_COMPOSITE) wsprintfA(out, "%s\\%08X%08X.png", dir, (unsigned)(h >> 32), (unsigned)h);
    else wsprintfA(out, "%s\\%08X%08X_p%03d.png", dir, (unsigned)(h >> 32), (unsigned)h, layer);
}

static int TexCmp(const void* a, const void* b) {
    unsigned long long x = ((const TexRep*)a)->key, y = ((const TexRep*)b)->key;
    return x < y ? -1 : x > y;
}

static const TexRep* TexFindRep(unsigned long long key) {
    int lo = 0, hi = g_texRepN - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (g_texRep[m].key == key) return &g_texRep[m]; if (g_texRep[m].key < key) lo = m + 1; else hi = m - 1; }
    return NULL;
}

static int TexParseName(const char* s, unsigned long long* h, int* layer) {
    unsigned long long v = 0;
    for (int i = 0; i < 16; i++) {
        char c = s[i]; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) return 0;
        v = v << 4 | d;
    }
    *h = v; *layer = TEX_COMPOSITE;
    if (!lstrcmpiA(s + 16, ".png")) return 1;
    if ((s[16] == '_') && (s[17] == 'p' || s[17] == 'P') && s[18] >= '0' && s[18] <= '9' && s[19] >= '0' && s[19] <= '9'
        && s[20] >= '0' && s[20] <= '9' && !lstrcmpiA(s + 21, ".png")) {
        *layer = (s[18] - '0') * 100 + (s[19] - '0') * 10 + (s[20] - '0');
        return *layer < 128;
    }
    return 0;
}

static void TexScanReplacements(void) {
    int cap = 0;
    for (int d = 0; d < g_texRepDirs; d++) {
        char pat[MAX_PATH + 8]; WIN32_FIND_DATAA fd; HANDLE f;
        wsprintfA(pat, "%s\\*.png", g_texRepDir[d]);
        if ((f = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) continue;
        do {
            unsigned long long h; int layer;
            if (!TexParseName(fd.cFileName, &h, &layer)) continue;
            if (g_texRepN == cap) { cap = cap ? cap * 2 : 1024; g_texRep = (TexRep*)realloc(g_texRep, cap * sizeof *g_texRep); }
            g_texRep[g_texRepN].key = TexKey(h, layer); g_texRep[g_texRepN].h = h; g_texRep[g_texRepN].layer = layer; g_texRep[g_texRepN].dir = d;
            g_texRepN++;
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    if (g_texRepN) qsort(g_texRep, g_texRepN, sizeof *g_texRep, TexCmp);
}

/* the tile's texels (index + transparency); the atlas is the texture ROM, so
   this only guards against a different game version */
static unsigned long long TexHash(int tile) {
    int tx = tile & 15, ty = tile >> 4;
    unsigned long long h = 1469598103934665603ULL ^ (unsigned)(tile + 1) * 0x9E3779B1u;   /* the place too: some tiles have the same texels */
    for (int y = 0; y < TEX_TILE; y++) {
        const unsigned long long* row = (const unsigned long long*)(TEX_ATLAS + ((ty * TEX_TILE + y) << 12) + tx * TEX_TILE);
        for (int x = 0; x < TEX_TILE / 4; x++) {
            h = (h ^ (row[x] & 0x80FF80FF80FF80FFULL)) * 1099511628211ULL;
            h ^= h >> 29;
        }
    }
    return h * 1099511628211ULL;
}
static unsigned long long g_texTileHash[512]; static unsigned char g_texTileHashed[512];
static unsigned long long TexTileHash(int tile) {
    if (!g_texTileHashed[tile]) { g_texTileHash[tile] = TexHash(tile); g_texTileHashed[tile] = 1; }
    return g_texTileHash[tile];
}

static unsigned Tex16To32(unsigned c) {
    unsigned r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31;
    return (c & 0x8000 ? 0xFF000000u : 0) | (r * 255 / 31) << 16 | (g * 255 / 31) << 8 | (b * 255 / 31);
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

typedef struct { unsigned Format, Type, Usage, Pool, Size, MultiSampleType, Width, Height; } TexDesc;   /* D3DSURFACE_DESC (d3d8) */
typedef struct { int Pitch; void* pBits; } TexLocked;

/* ---- replacements are decoded by a worker thread: a window whose tile is
   not ready yet is drawn with the original texels and filled again (by
   TexPending, every frame) as soon as the tile is ---- */
static CRITICAL_SECTION g_texLock;
static HANDLE g_texWake;
typedef struct { unsigned long long key, fam; int tile, pal; unsigned short pd[256]; } TexReq;   /* pd: the palette when asked */
static TexReq g_texQ[256]; static volatile int g_texQn;             /* pictures to decode or recolour */
static unsigned g_texDecoded; static volatile LONG g_texReady;      /* a picture was decoded */
typedef struct { unsigned char* entry; int x0, x1, y0, y1, pal; } TexWin;
static TexWin g_texLast[128]; static int g_texLastN;                 /* what each cache entry holds now */
static TexWin g_texPend[128]; static int g_texPendN;                 /* entries waiting for a picture */
static unsigned long long g_texPendKeys[128][18]; static int g_texPendNk[128];   /* ... and which pictures */

/* decoded picture for key, or NULL (caller holds g_texLock) */
static TexImg* TexFind(unsigned long long key) {
    for (int i = 0; i < TEX_CACHE; i++)
        if (g_texCache[i].px && g_texCache[i].h == key) { g_texCache[i].used = ++g_texUse; return &g_texCache[i]; }
    return NULL;
}

/* the newest picture of a family (the same tile and palette, any palette version) */
static TexImg* TexFindFam(unsigned long long fam) {
    TexImg* best = NULL;
    for (int i = 0; i < TEX_CACHE; i++)
        if (g_texCache[i].px && g_texCache[i].fam == fam && (!best || g_texCache[i].used > best->used)) best = &g_texCache[i];
    return best;
}

static unsigned long long g_texBad[64]; static int g_texBadN;      /* pictures that could not be read */
static void TexRequest(unsigned long long key, unsigned long long fam, int tile, int pal) {   /* caller holds g_texLock */
    for (int i = 0; i < 64 && i < g_texBadN; i++) if (g_texBad[i] == key) return;
    for (int i = 0; i < g_texQn; i++) if (g_texQ[i].key == key) return;
    if (g_texQn >= 256) { memmove(g_texQ, g_texQ + 1, 255 * sizeof g_texQ[0]); g_texQn = 255; }   /* full: the oldest goes */
    {
        g_texQ[g_texQn].key = key; g_texQ[g_texQn].fam = fam; g_texQ[g_texQn].tile = tile; g_texQ[g_texQn].pal = pal;
        memcpy(g_texQ[g_texQn].pd, TEX_PALS + pal * 256, 512);
        g_texQn++; SetEvent(g_texWake);
    }
}

static unsigned* TexDecode(unsigned long long key, int* k) {
    const TexRep* r = TexFindRep(key);
    if (!r || !TexWic()) return NULL;
    char path[MAX_PATH + 32]; WCHAR wp[MAX_PATH];
    IWICBitmapDecoder* dec = NULL; IWICBitmapFrameDecode* fr = NULL; IWICBitmapSource* cv = NULL;
    UINT w = 0, hh = 0; unsigned* px = NULL;
    TexName(path, g_texRepDir[r->dir], r->h, r->layer);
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
    if (!px) return NULL;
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
    for (unsigned i = 0; i < n; i++) px[i] = (px[i] & 0x00FFFFFFu) | (px[i] >= 0x80000000u ? 0xFF000000u : 0);   /* alpha >= 128 = drawn */
    /* a new block of the right size: shrinking a big one in place keeps its
       whole address range reserved */
    unsigned* res = (unsigned*)malloc(n * 4);
    if (res) { memcpy(res, px, n * 4); free(px); } else res = px;
    *k = w / TEX_TILE;
    return res;
}

/* ---- every composite picture is loaded once, at the start (in parallel): loading them
   when needed, with a cache too small for all of them, showed the original textures
   for a while and over and over ---- */
static TexImg g_texComp[512];                            /* by tile; px set once loaded */
static volatile LONG g_texCompNext, g_texCompDone, g_texCompTotal;
static unsigned long long g_texFileHash[512];            /* from tiles.txt: which picture is which tile */
static DWORD WINAPI TexCompLoader(LPVOID unused) {
    (void)unused;
    for (;;) {
        LONG t = InterlockedIncrement(&g_texCompNext) - 1;
        if (t >= 512) break;
        if (!g_texFileHash[t]) continue;
        unsigned long long key = TexKey(g_texFileHash[t], TEX_COMPOSITE);
        if (!TexFindRep(key)) continue;
        int k = 0; unsigned* px = TexDecode(key, &k);
        if (px) { g_texComp[t].k = k; g_texComp[t].h = key; MemoryBarrier(); g_texComp[t].px = px; InterlockedExchange(&g_texReady, 1); }
        InterlockedIncrement(&g_texCompDone);
    }
    return 0;
}

/* at the start of the game (from InstallTextures): tiles.txt, next to the pictures,
   says which tile each one is, so they load while the game boots, before its
   texture memory is even there */
static volatile LONG g_texCompStarted, g_texCompBootDone;
static DWORD WINAPI TexCompBoot(LPVOID unused) {
    (void)unused;
    TexWic();                                            /* made once here, the loaders share it */
    int n = 0;
    for (int t = 0; t < 512; t++) if (g_texFileHash[t] && TexFindRep(TexKey(g_texFileHash[t], TEX_COMPOSITE))) n++;
    g_texCompTotal = n;
    SYSTEM_INFO si; GetSystemInfo(&si);
    int th = si.dwNumberOfProcessors > 2 ? (int)si.dwNumberOfProcessors / 2 : 1;
    if (th > 8) th = 8;
    HANDLE h[8]; int nh = 0;
    for (int i = 0; i < th; i++) if ((h[nh] = CreateThread(NULL, 0, TexCompLoader, NULL, 0, NULL))) nh++;
    WaitForMultipleObjects(nh, h, TRUE, INFINITE);
    for (int i = 0; i < nh; i++) CloseHandle(h[i]);
    g_texCompBootDone = 1;
    return 0;
}
static int TexCompEarly(void) {
    for (int d = 0; d < g_texRepDirs; d++) {
        char path[MAX_PATH + 16]; wsprintfA(path, "%s\\tiles.txt", g_texRepDir[d]);
        HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) continue;
        static char buf[64 * 1024]; DWORD r = 0;
        ReadFile(f, buf, sizeof buf - 1, &r, NULL); CloseHandle(f); buf[r] = 0;
        int got = 0;
        for (char* l = buf; *l; ) {                      /* "0123456789ABCDEF.png 37" per line */
            unsigned long long h; int layer;
            char* e = l; while (*e && *e != '\n') e++;
            char* sp = l; while (sp < e && *sp != ' ') sp++;
            if (sp < e) {
                char name[40]; int ln = (int)(sp - l); if (ln > 39) ln = 39;
                memcpy(name, l, ln); name[ln] = 0;
                int t = atoi(sp + 1);
                if (TexParseName(name, &h, &layer) && layer == TEX_COMPOSITE && t >= 0 && t < 512) { g_texFileHash[t] = h; got++; }
            }
            l = *e ? e + 1 : e;
        }
        if (got) { g_texCompStarted = 1; CreateThread(NULL, 0, TexCompBoot, NULL, 0, NULL); return 1; }
    }
    return 0;
}

static void TexCompStart(void) {                         /* first window fill: the texture memory is there */
    static int started;
    if (started) return;
    started = 1;
    for (int t = 0; t < 512; t++) TexTileHash(t);
    if (!g_texCompStarted) {                             /* no tiles.txt: load now, by the hashes */
        for (int t = 0; t < 512; t++) g_texFileHash[t] = g_texTileHash[t];
        g_texCompStarted = 1; CreateThread(NULL, 0, TexCompBoot, NULL, 0, NULL);
    }
    /* the game waits here (on its first screen) until every picture is in memory: no
       loading, and no frame drops, later */
    DWORD t0 = GetTickCount();
    while (!g_texCompBootDone && GetTickCount() - t0 < 30000) Sleep(5);
    for (int t = 0; t < 512; t++) if (g_texComp[t].px) TexTileHist(t);   /* (cheap later fits) */
    /* a picture for another game version (tile texels differ): not used */
    for (int t = 0; t < 512; t++)
        if (g_texComp[t].px && g_texComp[t].h != TexKey(g_texTileHash[t], TEX_COMPOSITE)) { free(g_texComp[t].px); g_texComp[t].px = NULL; }
}

static void TexInsert(unsigned long long key, unsigned long long fam, unsigned* q, int k) {   /* caller holds g_texLock */
    unsigned bytes = k * k * TEX_TILE * TEX_TILE * 4;
    int slot;
    for (;;) {                                           /* room: evict the least recently used */
        int lru = -1, free_ = -1;
        for (int i = 0; i < TEX_CACHE; i++) {
            if (!g_texCache[i].px) { if (free_ < 0) free_ = i; continue; }
            if (lru < 0 || g_texCache[i].used < g_texCache[lru].used) lru = i;
        }
        if (free_ >= 0 && (g_texCacheBytes + bytes <= TEX_CACHE_BYTES || lru < 0)) { slot = free_; break; }
        if (lru < 0) { free(q); return; }
        g_texCacheBytes -= g_texCache[lru].k * g_texCache[lru].k * TEX_TILE * TEX_TILE * 4;
        free(g_texCache[lru].px); g_texCache[lru].px = NULL;
    }
    g_texCache[slot].h = key; g_texCache[slot].fam = fam; g_texCache[slot].k = k; g_texCache[slot].px = q; g_texCache[slot].used = ++g_texUse;
    g_texCacheBytes += bytes;
}

static DWORD WINAPI TexWorker(LPVOID unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(g_texWake, INFINITE);
        for (;;) {
            TexReq rq; int k = 0;
            EnterCriticalSection(&g_texLock);
            if (!g_texQn) { LeaveCriticalSection(&g_texLock); break; }
            rq = g_texQ[g_texQn - 1];                     /* the newest first: what is on screen now */
            LeaveCriticalSection(&g_texLock);
            unsigned* q = NULL;
            if (TexFindRep(rq.key)) q = TexDecode(rq.key, &k);          /* a picture of its own (composite or _pNNN) */
            else {                                                      /* a colour variant of the composite (loaded at start) */
                TexImg* c = &g_texComp[rq.tile];
                if (c->px && (q = (unsigned*)malloc(c->k * c->k * TEX_TILE * TEX_TILE * 4))) { k = c->k; memcpy(q, c->px, k * k * TEX_TILE * TEX_TILE * 4); }
                if (q) TexRecolor(q, k, rq.tile, rq.pal, rq.pd);
            }
            EnterCriticalSection(&g_texLock);
            if (q && !TexFind(rq.key)) { TexInsert(rq.key, rq.fam, q, k); g_texDecoded++; } else free(q);
            if (!q) g_texBad[g_texBadN++ & 63] = rq.key;     /* not a PNG, or not 256 x n square: no retries */
            for (int i = 0; i < g_texQn; i++) if (g_texQ[i].key == rq.key) { memmove(g_texQ + i, g_texQ + i + 1, (--g_texQn - i) * sizeof rq); break; }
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

/* every frame (render thread): windows whose pictures have arrived are filled again */
/* colour transforms already fitted (render thread): fitting is the costly part */
typedef struct { int tile, pal; unsigned long long ph; TexXf xf[128]; unsigned char has[128]; } TexFitEnt;
static TexFitEnt g_texFits[256];
static const TexFitEnt* TexFitCached(int tile, int pal, const unsigned short* Pd, unsigned long long ph) {
    TexFitEnt* e = &g_texFits[(tile * 131 + pal * 7) & 255];
    if (e->tile != tile + 1 || e->pal != pal || e->ph != ph) {
        TexFit(tile, pal, Pd, e->xf, e->has);
        e->tile = tile + 1; e->pal = pal; e->ph = ph;
    }
    return e;
}

/* time spent this frame on recolouring while copying: past the budget, the windows
   show the original for a moment and the worker makes their variants (no frame drop) */
static LARGE_INTEGER g_texQpf; static LONGLONG g_texFrameT; static int g_texFrameSync;   /* ... and tiles recoloured */
#define TEX_FRAME_BUDGET_MS 3

static void TexPending(void) {
    g_texFrameT = 0; g_texFrameSync = 0;                   /* a new frame */
    /* only the windows whose own pictures have arrived, a few per frame: filling all
       waiting windows each time any picture was ready made the game crawl */
    if (!g_texPendN || !InterlockedExchange(&g_texReady, 0)) return;
    TexWin p[128]; unsigned long long k[128][18]; int nk[128], n = g_texPendN, done = 0, ready[128];
    memcpy(p, g_texPend, n * sizeof *p); memcpy(k, g_texPendKeys, n * sizeof k[0]); memcpy(nk, g_texPendNk, n * sizeof nk[0]);
    EnterCriticalSection(&g_texLock);
    for (int i = 0; i < n; i++) {
        ready[i] = 0;
        for (int q = 0; q < nk[i] && !ready[i]; q++) {
            for (int c = 0; c < TEX_CACHE; c++) if (g_texCache[c].px && g_texCache[c].h == k[i][q]) { ready[i] = 1; break; }
            for (int c = 0; c < 512 && !ready[i]; c++) if (g_texComp[c].px && g_texComp[c].h == k[i][q]) ready[i] = 1;
        }
    }
    LeaveCriticalSection(&g_texLock);
    g_texPendN = 0;
    for (int i = 0; i < n; i++) {
        int showing = 0;
        for (int j = 0; j < g_texLastN; j++)
            if (g_texLast[j].entry == p[i].entry && !memcmp(&g_texLast[j], &p[i], sizeof *p)) { showing = 1; break; }
        if (!showing) continue;                              /* the entry holds another window now */
        if (ready[i] && done < 4) { TexFill2(p[i].entry, p[i].x0, p[i].x1, p[i].y0, p[i].y1, p[i].pal); done++; continue; }
        if (g_texPendN < 128) {                              /* keep waiting */
            g_texPend[g_texPendN] = p[i]; memcpy(g_texPendKeys[g_texPendN], k[i], sizeof k[0]); g_texPendNk[g_texPendN] = nk[i]; g_texPendN++;
        }
        if (ready[i]) InterlockedExchange(&g_texReady, 1);  /* the rest next frame */
    }
}

void __cdecl TexFill(unsigned char* entry, int x0, int x1, int y0, int y1, int pal) {
    static HANDLE lf = (HANDLE)-2; static LARGE_INTEGER fq; static double tot;
    if (lf == (HANDLE)-2) {                   /* test: RB_TEXLOG=<file> times every window fill */
        char p[MAX_PATH]; lf = NULL; QueryPerformanceFrequency(&fq);
        if (GetEnvironmentVariableA("RB_TEXLOG", p, sizeof p)) lf = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (lf == INVALID_HANDLE_VALUE) lf = NULL;
    }
    if (!lf) {
        LARGE_INTEGER a0, b0; QueryPerformanceCounter(&a0);
        TexFill2(entry, x0, x1, y0, y1, pal);
        QueryPerformanceCounter(&b0); g_texFrameT += b0.QuadPart - a0.QuadPart;
        return;
    }
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    TexFill2(entry, x0, x1, y0, y1, pal);
    QueryPerformanceCounter(&b); g_texFrameT += b.QuadPart - a.QuadPart;
    double ms = (b.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart; tot += ms;
    MEMORYSTATUSEX ms2; ms2.dwLength = sizeof ms2; GlobalMemoryStatusEx(&ms2);
    char line[160]; DWORD w; int n = wsprintfA(line, "%u ms %d.%02d at %d,%d %dx%d pal %d total %d dec %u q %d pend %d freeva %u used %u img %d comp %d wait %d\r\n", GetTickCount(), (int)ms, (int)(ms * 100) % 100, x0, y0, x1 - x0, y1 - y0, pal, (int)tot, g_texDecoded, g_texQn, g_texPendN, (unsigned)(ms2.ullAvailVirtual >> 20), g_texRepUsed, g_texLastImg, g_texLastComp, g_texLastNone);
    WriteFile(lf, line, n, &w, NULL);
}

static void TexFill2(unsigned char* entry, int x0, int x1, int y0, int y1, int pal) {
    void** tex = *(void***)(entry + 0x24);
    int w = x1 - x0, h = y1 - y0;
    if (!tex || w <= 0 || h <= 0 || w > 4096 || h > 8192) return;
    /* tiles of the window (the atlas wraps) */
    int tx0 = x0 >> 8, tx1 = (x1 - 1) >> 8, ty0 = y0 >> 8, ty1 = (y1 - 1) >> 8;
    int ntx = tx1 - tx0 + 1, nty = ty1 - ty0 + 1;
    TexCompStart();
    TexImg* img[9 * 9], *comp[9 * 9]; int any = 0, waiting = 0, nwk = 0;
    unsigned long long wk[18];                               /* pictures this window waits for */
    TexWin me = { entry, x0, x1, y0, y1, pal };
    if (ntx > 9 || nty > 9 || pal < 0 || pal > 127) ntx = nty = 0;
    memset(img, 0, sizeof img); memset(comp, 0, sizeof comp);
    TexRemember(g_texLast, &g_texLastN, &me);
    unsigned long long palHash = ntx ? TexPalHash(TEX_PALS + pal * 256) * 0xC2B2AE3D27D4EB4FULL : 0;
    EnterCriticalSection(&g_texLock);                        /* the worker cannot evict pictures while we copy them */
    for (int j = 0; j < nty; j++)
        for (int i = 0; i < ntx; i++) {
            int tile = ((ty0 + j) & 31) * 16 + ((tx0 + i) & 15);
            /* the picture for this palette: one of its own (HASH_pNNN.png), else the
               composite (HASH.png, loaded at the start), as it is when the whole tile is
               in this palette, otherwise recoloured: while copying at once, and by the
               worker more smoothly for the next fills */
            unsigned long long h = TexTileHash(tile), key = TexKey(h, pal), fam = key;
            if (TexFindRep(key)) {
                if ((img[j * 9 + i] = TexFind(key))) any = 1;
                else { TexRequest(key, fam, tile, pal); waiting = 1; if (nwk < 18) wk[nwk++] = key; }
                continue;
            }
            TexImg* C = g_texComp[tile].px ? &g_texComp[tile] : NULL;
            if (!C) {                                        /* still loading (the first seconds) */
                if (TexFindRep(TexKey(h, TEX_COMPOSITE))) { waiting = 1; if (nwk < 18) wk[nwk++] = TexKey(h, TEX_COMPOSITE); }
                continue;
            }
            if (g_texUni[tile] == pal && (!g_texHaveSnap || !memcmp(TEX_PALS + pal * 256, g_texSnap + pal * 256, 512))) { img[j * 9 + i] = C; any = 1; continue; }
            key ^= palHash;                                  /* a variant: made again when the palette changes */
            if ((img[j * 9 + i] = TexFind(key))) { any = 1; continue; }
            if (!g_texQpf.QuadPart) QueryPerformanceFrequency(&g_texQpf);
            /* meanwhile: the latest variant of this texture for this palette if there is one
               (a palette that flashes or fades: colours a moment late, but never the
               original), else recoloured on the way within the frame's budget */
            if ((img[j * 9 + i] = TexFindFam(fam))) any = 1;
            else if (g_texFrameSync < 1 && g_texFrameT * 1000 < (LONGLONG)TEX_FRAME_BUDGET_MS * g_texQpf.QuadPart) { comp[j * 9 + i] = C; any = 1; g_texFrameSync++; }
            {   /* a palette that keeps changing (flashing, fading): a new variant at most every
                   300 ms, the latest one is shown meanwhile; requesting one per frame flooded
                   the worker and other textures never got theirs */
                static struct { unsigned long long fam; DWORD t; } last[512];
                unsigned slotf = (unsigned)(fam ^ fam >> 32) & 511; DWORD now = GetTickCount();
                if (!(img[j * 9 + i] && last[slotf].fam == fam && now - last[slotf].t < 300)) {
                    last[slotf].fam = fam; last[slotf].t = now;
                    TexRequest(key, fam, tile, pal); waiting = 1; if (nwk < 18) wk[nwk++] = key;
                }
            }
        }
    g_texLastImg = g_texLastComp = 0;
    for (int q = 0; q < 81; q++) { if (img[q]) g_texLastImg++; else if (comp[q]) g_texLastComp++; }
    g_texLastNone = nwk;
    if (waiting) {
        int at = -1;
        for (int i = 0; i < g_texPendN; i++) if (g_texPend[i].entry == entry) { at = i; break; }
        if (at < 0 && g_texPendN < 128) at = g_texPendN++;
        if (at >= 0) { g_texPend[at] = me; memcpy(g_texPendKeys[at], wk, sizeof wk); g_texPendNk[at] = nwk; }
    }
    /* one size for every window while replacements exist: creating and releasing
       textures of changing sizes used up the game's 2 GB of address space */
    int S = g_texMaxScale;
    TexDesc d; memset(&d, 0, sizeof d);
    ((long (__stdcall*)(void*, unsigned, TexDesc*))(*(void***)tex)[14])(tex, 0, &d);
    if (d.Width != (unsigned)(w * S) || d.Height != (unsigned)(h * S) || d.Format != 0x15) {
        void** nt = NULL; void** dev = TEX_DEVICE;
        if (((long (__stdcall*)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void***))(*(void***)dev)[20])
                (dev, w * S, h * S, 1, g_texDynamic ? 0x200 : 0 /* dynamic */, 0x15 /* A8R8G8B8 */, g_texDynamic ? 0 : 1 /* default / managed */, &nt) == 0 && nt) {
            ((unsigned long (__stdcall*)(void*))(*(void***)tex)[2])(tex);
            tex = nt; *(void***)(entry + 0x24) = nt;
        } else S = d.Width / (unsigned)w ? d.Width / (unsigned)w : 1;   /* out of memory: keep what we have */
    }
    TexLocked lr;
    if (((long (__stdcall*)(void*, unsigned, TexLocked*, void*, unsigned))(*(void***)tex)[16])(tex, 0, &lr, NULL, 0x2000)) { LeaveCriticalSection(&g_texLock); return; }
    const unsigned short* P = TEX_PALS + (pal & 127) * 256;
    /* the palette as 32-bit colours: [0] for drawn texels, [1] for transparent ones */
    unsigned lut[2][256];
    for (int i = 0; i < 256; i++) { unsigned c = Tex5to8(P[i]); lut[0][i] = 0xFF000000u | c; lut[1][i] = (P[i] & 0x8000 ? 0xFF000000u : 0) | c; }
    static TexXf xfs[81][128]; static unsigned char xfHas[81][128]; unsigned char xfDone[81];   /* recolouring of each tile, made once per fill */
    memset(xfDone, 0, sizeof xfDone);
    const unsigned short* SN = g_texHaveSnap ? g_texSnap : TEX_PALS;
    for (int y = 0; y < h * S; y++) {
        unsigned* o = (unsigned*)((unsigned char*)lr.pBits + y * lr.Pitch);
        int vy = y0 + y / S, sub = y % S, ay = vy & 0x1FFF;
        const unsigned short* row = TEX_ATLAS + (ay << 12);
        for (int ax = x0; ax < x1; ) {                     /* one tile at a time */
            int end = ((ax >> 8) + 1) << 8; if (end > x1) end = x1;
            int slot = ((vy >> 8) - ty0) * 9 + ((ax >> 8) - tx0);
            TexImg* im = any && ntx ? img[slot] : NULL, *cm = any && ntx ? comp[slot] : NULL;
            unsigned* dd = o + (ax - x0) * S;
            if (cm) {                                       /* composite recoloured on the way */
                int k = cm->k, tile = (ay >> 8) * 16 + ((ax >> 8) & 15);
                if (!xfDone[slot]) { const TexFitEnt* fe = TexFitCached(tile, pal, P, palHash); memcpy(xfs[slot], fe->xf, sizeof fe->xf); memcpy(xfHas[slot], fe->has, 128); xfDone[slot] = 1; }
                const unsigned* sr = cm->px + (((ay & 255) * S + sub) * k / S) * (TEX_TILE * k);
                const unsigned char* prim = g_texPrim[tile] + ((ay & 255) >> 4) * 16;
                for (int x = 0; x < (end - ax) * S; x++) {
                    int tx = (ax & 255) + x / S, sp = prim[tx >> 4];
                    unsigned c = sr[((ax & 255) * S + x) * k / S];
                    int i = row[((ax & ~255) + tx) & 0xFFF] & 0xFF;
                    dd[x] = TexDelta(TexXfApply(&xfs[slot][sp], c), TexXfApply(&xfs[slot][sp], Tex5to8(SN[sp * 256 + i])), Tex5to8(P[i]));
                }
            } else if (im && im->k == S) {                  /* the usual case: a straight copy */
                memcpy(dd, im->px + ((ay & 255) * S + sub) * (TEX_TILE * S) + (ax & 255) * S, (end - ax) * S * 4);
            } else if (im) {                                /* other scale: nearest texel */
                int k = im->k; const unsigned* sr = im->px + (((ay & 255) * S + sub) * k / S) * (TEX_TILE * k);
                for (int x = 0; x < (end - ax) * S; x++) dd[x] = sr[((ax & 255) * S + x) * k / S];
            } else if (S == 1) {
                for (int x = ax; x < end; x++) { unsigned t = row[x & 0xFFF]; *dd++ = lut[t >> 15][t & 0xFF]; }
            } else {
                for (int x = ax; x < end; x++) {
                    unsigned t = row[x & 0xFFF], v = lut[t >> 15][t & 0xFF];
                    for (int r = 0; r < S; r++) *dd++ = v;
                }
            }
            ax = end;
        }
    }
    LeaveCriticalSection(&g_texLock);
    if (any) g_texRepUsed++;
    {   /* test: RB_TEXCHECK=<file>: with unmodified (nearest-enlarged) replacements every
           pixel must equal the original texel (RB_TEXNEAREST is no longer needed: exact) */
        static HANDLE cf = (HANDLE)-2; static unsigned checked, bad;
        if (cf == (HANDLE)-2) { char v[MAX_PATH]; cf = NULL; if (GetEnvironmentVariableA("RB_TEXCHECK", v, sizeof v)) cf = CreateFileA(v, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (cf == INVALID_HANDLE_VALUE) cf = NULL; }
        if (cf && any) {
            unsigned b0 = 0;
            for (int y = 0; y < h; y++) {
                const unsigned* o = (const unsigned*)((unsigned char*)lr.pBits + y * S * lr.Pitch);
                const unsigned short* row = TEX_ATLAS + (((y0 + y) & 0x1FFF) << 12);
                for (int x = 0; x < w; x++) {
                    unsigned t = row[(x0 + x) & 0xFFF], v = lut[t >> 15][t & 0xFF];
                    if ((o[x * S] & 0xF8F8F8) != (v & 0xF8F8F8) && (v >> 24)) b0++;
                }
            }
            checked++; bad += b0 != 0;
            char line[160]; DWORD wr; int n = wsprintfA(line, "fill %u pal %d wrong pixels %u (fills with errors %u) at %d,%d\r\n", checked, pal, b0, bad, x0, y0);
            WriteFile(cf, line, n, &wr, NULL);
        }
    }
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

/* ---- MapLog: the texel rectangle and palette of every polygon (0x402DE0) ---- */
void __cdecl TexLookupSeen(const unsigned* a) {
    const float* f = (const float*)a;
    int pal = (int)a[5];
    if (pal < 0 || pal > 127 || !(f[1] <= f[2]) || !(f[3] <= f[4]) || f[2] - f[1] > 512 || f[4] - f[3] > 512) return;
    /* polygons partly behind the camera come with rectangles far from their
       texture (its base, a[0]): those would mark half the atlas */
    float bx = (float)(a[0] & 0xFFF), by = (float)((a[0] >> 12) & 0x1FFF);
    if (fabsf(f[1] - bx) > 512 || fabsf(f[2] - bx) > 512 || fabsf(f[3] - by) > 512 || fabsf(f[4] - by) > 512) return;
    int u0 = (int)floorf(f[1]) >> 4, u1 = (int)floorf(f[2]) >> 4, v0 = (int)floorf(f[3]) >> 4, v1 = (int)floorf(f[4]) >> 4;
    unsigned char* m = g_texMap + pal * (TEX_BLOCKS / 8);
    for (int v = v0; v <= v1; v++)
        for (int u = u0; u <= u1; u++) {
            int b = (v & 511) * 256 + (u & 255);
            if (!BIT(m, b)) { SETBIT(m, b); g_texMapDirty = 1; }
        }
}

unsigned g_texLookRet = 0x00402DE7;
void TexLookStub(void);
__asm__(
    ".globl _TexLookStub\n"
    "_TexLookStub:\n"
    "    pushal\n"
    "    leal 36(%esp), %eax\n"        /* the arguments (after pushal and the return address) */
    "    pushl %eax\n"
    "    call _TexLookupSeen\n"
    "    addl $4, %esp\n"
    "    popal\n"
    "    subl $0x24, %esp\n"           /* the instructions we replaced */
    "    movl 0x3c(%esp), %eax\n"
    "    jmp *_g_texLookRet\n"
);

/* every frame: the map file is brought up to date every few seconds */
static void TexMapTick(void) {
    {   /* test: RB_FPSLOG=<file>: frames per second */
        static HANDLE ff = (HANDLE)-2; static DWORD t0; static unsigned n;
        if (ff == (HANDLE)-2) { char v[MAX_PATH]; ff = NULL; if (GetEnvironmentVariableA("RB_FPSLOG", v, sizeof v)) ff = CreateFileA(v, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL); if (ff == INVALID_HANDLE_VALUE) ff = NULL; t0 = GetTickCount(); }
        if (ff) { n++; if (GetTickCount() - t0 >= 1000) { char l[64]; DWORD w; int k = wsprintfA(l, "%u fps %u q %d\r\n", GetTickCount(), n, g_texQn); WriteFile(ff, l, k, &w, NULL); n = 0; t0 = GetTickCount(); } }
    }
    static DWORD last;
    if (!g_texMapFile[0] || !g_texMapDirty || GetTickCount() - last < 5000) return;
    last = GetTickCount(); g_texMapDirty = 0;
    HANDLE f = CreateFileA(g_texMapFile, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w; WriteFile(f, g_texMap, 128 * TEX_BLOCKS / 8, &w, NULL); CloseHandle(f);
}

static void InstallTexMapLog(void) {
    static const unsigned char e[7] = { 0x83,0xec,0x24, 0x8b,0x44,0x24,0x3c };
    unsigned char* p = (unsigned char*)0x00402DE0; DWORD old;
    if (memcmp(p, e, 7)) { g_texMapFile[0] = 0; return; }
    VirtualProtect(p, 7, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9; *(int*)(p + 1) = (int)((unsigned char*)TexLookStub - (p + 5)); p[5] = p[6] = 0x90;
    VirtualProtect(p, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 7);
}

/* ---- "Extract the textures" (launcher): the pictures of the map are written
   out as soon as the game has loaded its palettes, then it closes ---- */
static int g_texExtract;                       /* 1 = waiting, 2 = writing, 3 = done */
static volatile int g_texExtractDone; static int g_texExtractTotal;

static void TexPaint(unsigned* buf, int tile, int layer) {
    int tx = tile & 15, ty = tile >> 4, fallback = 0xFF;
    /* blocks the map knows nothing about: in the tile's most used palette */
    { int cnt[128] = { 0 }, best = -1;
      for (int b = 0; b < 256; b++) if (g_texPrim[tile][b] != 0xFF) cnt[g_texPrim[tile][b]]++;
      for (int p = 0; p < 128; p++) if (cnt[p] && (best < 0 || cnt[p] > cnt[best])) best = p;
      fallback = best < 0 ? 0 : best; }
    for (int b = 0; b < 256; b++) {
        int pal = g_texPrim[tile][b] == 0xFF ? fallback : g_texPrim[tile][b];
        if (layer != TEX_COMPOSITE && BIT(g_texMap + layer * (TEX_BLOCKS / 8), TexBlock(tile, b))) pal = layer;
        const unsigned short* P = g_texSnap + pal * 256;
        int bx = (b & 15) * 16, by = (b >> 4) * 16;
        for (int y = 0; y < 16; y++) {
            const unsigned short* row = TEX_ATLAS + ((ty * TEX_TILE + by + y) << 12) + tx * TEX_TILE + bx;
            unsigned* o = buf + (by + y) * TEX_TILE + bx;
            for (int x = 0; x < 16; x++) o[x] = Tex16To32((~row[x] & 0x8000) | P[row[x] & 0xFF]);
        }
    }
}

static DWORD WINAPI TexExtractThread(LPVOID unused) {
    (void)unused;
    static unsigned buf[TEX_TILE * TEX_TILE];
    {   /* the palettes as they are now: the colour variants are made against these */
        char path[MAX_PATH + 32]; DWORD w;
        memcpy(g_texSnap, TEX_PALS, sizeof g_texSnap); g_texHaveSnap = 1;
        wsprintfA(path, "%s\\palettes.bin", g_texDumpDir);
        HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) { WriteFile(f, g_texSnap, sizeof g_texSnap, &w, NULL); CloseHandle(f); }
        /* blocks.bin: the palette each block of the pictures is painted in */
        {   /* test: RB_ATLASDUMP=<file> saves the raw atlas (4096 x 8192 x 16 bit) */
            char v[MAX_PATH]; DWORD w2;
            if (GetEnvironmentVariableA("RB_ATLASDUMP", v, sizeof v)) {
                HANDLE af = CreateFileA(v, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
                if (af != INVALID_HANDLE_VALUE) { WriteFile(af, TEX_ATLAS, 4096 * 8192 * 2, &w2, NULL); CloseHandle(af); }
            }
        }
        TexChoosePrim();
        wsprintfA(path, "%s\\blocks.bin", g_texDumpDir);
        f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) { WriteFile(f, g_texPrim, sizeof g_texPrim, &w, NULL); CloseHandle(f); }
    }
    /* tiles.txt: where each picture sits in the atlas (16 tiles across, 32 down), for upscaling
       tools that want the neighbouring pictures as context at the edges */
    char lp[MAX_PATH + 16]; wsprintfA(lp, "%s\\tiles.txt", g_texDumpDir);
    HANDLE lf = CreateFileA(lp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    for (int t = 0; t < 512; t++) {                  /* the colour variants are made from these when playing */
        if (!g_texUsedTile[t]) continue;
        char path[MAX_PATH + 32];
        TexName(path, g_texDumpDir, TexTileHash(t), TEX_COMPOSITE);
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) { TexPaint(buf, t, TEX_COMPOSITE); TexWritePng(path, buf, TEX_TILE, TEX_TILE); }
        if (lf != INVALID_HANDLE_VALUE) {
            char line[64]; DWORD w; const char* n = strrchr(path, '\\');
            int len = wsprintfA(line, "%s %d\r\n", n ? n + 1 : path, t); WriteFile(lf, line, len, &w, NULL);
        }
        g_texExtractDone++;
    }
    if (lf != INVALID_HANDLE_VALUE) CloseHandle(lf);
    g_texExtract = 3;
    return 0;
}

/* every frame */
static void TexExtractTick(void) {
    static unsigned frames; static DWORD lastTitle;
    if (!g_texExtract) return;
    if (g_texExtract == 1 && ++frames == 240) {        /* 4 s: the palettes are loaded (they are from the second second on) */
        g_texExtract = 2;
        CreateThread(NULL, 0, TexExtractThread, NULL, 0, NULL);
    }
    if (g_gameWnd && GetTickCount() - lastTitle > 250) {
        wchar_t t[128];
        wsprintfW(t, TR(L"Radikal Bikers – Estrazione texture: %d / %d", L"Radikal Bikers – Extracting textures: %d / %d"),
                  g_texExtractDone, g_texExtractTotal);
        SetWindowTextW(g_gameWnd, t);
        lastTitle = GetTickCount();
    }
    if (g_texExtract == 3) {
        g_texExtract = 4;
        wchar_t m[900], dir[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, g_texDumpDir, -1, dir, MAX_PATH);
        wsprintfW(m, TR(L"Estrazione completata: %d immagini in\n%s\n\n"
                        L"Ingrandiscile o ritoccale senza cambiare il nome (PNG quadrati: 512 x 512 per 2x, 1024 x 1024 per 4x) "
                        L"e mettile nella cartella \"sostituzioni\" accanto: il gioco le usera' al posto delle originali.",
                        L"Extraction complete: %d pictures in\n%s\n\n"
                        L"Enlarge or retouch them without renaming them (square PNGs: 512 x 512 for 2x, 1024 x 1024 for 4x) "
                        L"and put them in the \"replacements\" folder next to it: the game will use them instead of the originals."),
                  g_texExtractDone, dir);
        MessageBoxW(g_gameWnd, m, L"Radikal Bikers", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
        TerminateProcess(GetCurrentProcess(), 0);
    }
}

/* launcher: extract the textures in this run (the folders are made here) */
static int TexStartExtract(void) {
    char base[MAX_PATH], top[MAX_PATH], sub[MAX_PATH + 16], *q;
    if (!g_texMap) return 0;
    GetModuleFileNameA(NULL, base, MAX_PATH);
    q = strrchr(base, '\\'); if (q) q[1] = 0; else base[0] = 0;
    wsprintfA(top, "%s%s", base, g_lang ? "textures" : "texture"); CreateDirectoryA(top, NULL);
    wsprintfA(g_texDumpDir, "%s\\%s", top, g_lang ? "dump" : "estratte"); CreateDirectoryA(g_texDumpDir, NULL);
    wsprintfA(sub, "%s\\%s", top, g_lang ? "replacements" : "sostituzioni"); CreateDirectoryA(sub, NULL);
    if (GetFileAttributesA(g_texDumpDir) == INVALID_FILE_ATTRIBUTES) return 0;
    g_texExtractTotal = 0;
    for (int t = 0; t < 512; t++) g_texExtractTotal += g_texUsedTile[t];
    g_texExtract = 1;
    return 1;
}

static void InstallTextures(const char* ini) {
    static const unsigned char e[5] = { 0x8b,0x46,0x24, 0x8b,0x08 };
    unsigned char* p = (unsigned char*)TEX_HOOK;
    char base[MAX_PATH], v[MAX_PATH], *q;
    g_texReplace = GetPrivateProfileIntA("Textures", "Replace", 1, ini);
    g_texMaxScale = GetPrivateProfileIntA("Textures", "MaxScale", 2, ini);
    g_texDynamic = GetPrivateProfileIntA("Textures", "Dynamic", 0, ini);
    { char v[8]; if (GetEnvironmentVariableA("RB_TEXDYN", v, sizeof v)) g_texDynamic = v[0] == '1'; }
    if (g_texMaxScale < 1) g_texMaxScale = 1;
    if (g_texMaxScale > 2) g_texMaxScale = 2;
    GetModuleFileNameA(NULL, base, MAX_PATH);
    q = strrchr(base, '\\'); if (q) q[1] = 0; else base[0] = 0;
    if (!TexMapAlloc()) return;
    wsprintfA(v, "%stexture_map.bin", base);
    TexMapLoadFile(v);                                     /* what this PC collected adds to the built-in map */
    if (GetEnvironmentVariableA("RB_TEXMAP", v, sizeof v)) { lstrcpyA(g_texMapFile, v); TexMapLoadFile(v); }
    else if (GetPrivateProfileIntA("Textures", "MapLog", 0, ini)) wsprintfA(g_texMapFile, "%stexture_map.bin", base);
    if (g_texMapFile[0]) InstallTexMapLog();
    TexMapDerive();
    static const char* const kRep[4] = { "texture\\sostituzioni", "textures\\replacements", "texture\\replacements", "textures\\sostituzioni" };
    for (int i = 0; i < 4; i++) wsprintfA(g_texRepDir[i], "%s%s", base, kRep[i]);
    g_texRepDirs = 4;
    if (g_texReplace) TexScanReplacements();
    if (!g_texRepN) return;
    {   /* the palettes of the extraction (in the folder of the extracted pictures, or with the replacements) */
        static const char* const kSnap[6] = { "texture\\estratte", "textures\\dump", "texture\\sostituzioni", "textures\\replacements", "texture", "textures" };
        for (int i = 0; i < 6 && !g_texHaveSnap; i++) {
            char path[MAX_PATH + 48]; DWORD r = 0;
            wsprintfA(path, "%s%s\\palettes.bin", base, kSnap[i]);
            HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            if (f == INVALID_HANDLE_VALUE) continue;
            g_texHaveSnap = ReadFile(f, g_texSnap, sizeof g_texSnap, &r, NULL) && r == sizeof g_texSnap;
            CloseHandle(f);
            if (!g_texHaveSnap) continue;
            /* and the palette of each block of the pictures, chosen at the extraction */
            static unsigned char pr[512][256];
            wsprintfA(path, "%s%s\\blocks.bin", base, kSnap[i]);
            f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                if (ReadFile(f, pr, sizeof pr, &r, NULL) && r == sizeof pr) { memcpy(g_texPrim, pr, sizeof pr); TexComputeUni(); }
                CloseHandle(f);
            }
        }
    }                                /* nothing to replace: the game's own code stays */
    InitializeCriticalSection(&g_texLock);
    g_texWake = CreateEventA(NULL, FALSE, FALSE, NULL);
    CreateThread(NULL, 0, TexWorker, NULL, 0, NULL);
    TexCompEarly();
    if (memcmp(p, e, 5)) return;                           /* different exe: leave it alone */
    DWORD old;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9; *(int*)(p + 1) = (int)((unsigned char*)TexStub - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}

/* test: RB_PALLOG=<file> notes when each of the 128 palettes changes */
static void TexPalWatch(void) {
    static HANDLE f = (HANDLE)-2; static unsigned long long last[128]; static unsigned frame;
    if (f == (HANDLE)-2) {
        char p[MAX_PATH]; f = NULL;
        if (GetEnvironmentVariableA("RB_PALLOG", p, sizeof p)) f = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) f = NULL;
    }
    if (!f || (frame++ % 30)) return;
    for (int i = 0; i < 128; i++) {
        unsigned long long h = 1469598103934665603ULL;
        for (int j = 0; j < 256; j++) h = (h ^ TEX_PALS[i * 256 + j]) * 1099511628211ULL;
        if (h != last[i]) {
            char line[64]; DWORD w; int n = wsprintfA(line, "f%u pal %d %08X\r\n", frame, i, (unsigned)h);
            WriteFile(f, line, n, &w, NULL); last[i] = h;
        }
    }
}
