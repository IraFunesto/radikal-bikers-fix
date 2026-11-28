/*
 * PS1 models mod: the riders and scooters of the PlayStation version in place of the arcade ones,
 * chosen per slot in the in-game menu (ssmenu.c) and kept in radikalb_fix.ini ([Mod]).
 *
 * The models are in a converted file (RBM3, made by the converter from the PS1 disc):
 *  - their parts (arcade DSP format) are written in DSP address space the game never uses
 *    (0x600000 up), in both copies the emulator keeps of DSP memory: raw words at
 *    0x75ca560 + a*4 (integer reads) and the same words as IEEE floats at 0x4ab000 + a*4;
 *  - a rider slot's model descriptors (4 per character: normal and fire-boots power-up, near
 *    and far) get their mesh-table link pointed at a table built here: the PS1 parts 0-11 and,
 *    for the boots, the arcade fire boots (parts 12-15). The animations stay the arcade ones:
 *    the PS1 riders have the same 16 parts in the same order. The character's separate face
 *    plates (25 expressions) get an empty mesh.
 *  - a scooter slot's static objects (body, box, wheel, whole scooter) get their object-table
 *    entry pointed at the PS1 parts;
 *  - the texture patches of the chosen models are packed (skyline) into texture-memory tiles
 *    that only hold padding, each face's texture word set to its patch, and uploaded.
 *
 * RBM3: "RBM3", u32 base, u32 nwords, nwords raw DSP words,
 *       u32 nmodels, per model: u32 kind (0 rider, 1 scooter), u32 nparts, nparts x u32 part address,
 *       u32 npatch, per patch: u16 w, h; i16 u0, v0; u32 nref, nref x u32 texture-word address, w*h texels.
 */
#include <math.h>

#define PM_DSPI(a)  ((volatile unsigned*)(0x75ca560u + (unsigned)(a) * 4u))
#define PM_DSPF(a)  ((volatile float*)(0x4ab000u + (unsigned)(a) * 4u))
#define PM_OBJTAB   0x42a000u
#define PM_MAXM     32
#define PM_RSLOTS   4
#define PM_SSLOTS   2                 /* scooter rooms: one per pizzeria */
#define PM_CHOICES  (PM_RSLOTS + 4)   /* riders, then each character's own scooter */

typedef struct { const unsigned char* p; unsigned w, h; int u0, v0; unsigned nref; const unsigned* ref; const unsigned char* px; } PmPatch;
typedef struct { unsigned kind, nparts; const unsigned* part; unsigned np; PmPatch* pt; } PmModel;

static unsigned char* g_pm;
static const unsigned* g_pmWords; static unsigned g_pmBase, g_pmN;
static PmModel g_pmM[PM_MAXM]; static unsigned g_pmNM, g_pmNR, g_pmNS;   /* models; how many riders, scooters */
static int g_pmInit, g_pmReady, g_pmDbg = -1;
static volatile int g_pmMenuOpen;                 /* the menu shows a still frame: nothing changes under it */

/* the arcade characters (Nina, Sofia, Gino, Carlo): their 4 model descriptors (normal near, boots near, normal far, boots far)
   and their face plates */
static const unsigned kPmRider[PM_RSLOTS][4] = { { 2260, 2261, 2287, 2288 }, { 2240, 2241, 2242, 2243 },
                                                 { 2027, 2028, 2054, 2055 }, { 686, 687, 688, 689 } };
static const unsigned kPmFace[PM_RSLOTS][2] = { { 2262, 2286 }, { 2215, 2239 }, { 2029, 2053 }, { 661, 685 } };
/* the two pizzerias' scooters (Freaky Mario: Gino and Sofia; Paolo's Maniak: Nina and Carlo):
   body, pizza box, wheel, whole scooter (static objects) */
static const unsigned kPmScoot[PM_SSLOTS][4] = { { 694, 702, 700, 696 }, { 695, 698, 701, 697 } };
/* and their opening pizza box (turbo power-up): 3-part animated model, box, lid, the thing inside */
static const unsigned kPmABox[PM_SSLOTS] = { 703, 699 };
/* and the turbo power-up rig: 5-part animated model, 4 rocket parts and the pizza box (part 4) */
static const unsigned kPmTurbo[PM_SSLOTS] = { 637, 636 };

static int g_pmWant[PM_CHOICES];                  /* chosen: 0 arcade, 1.. PS1 model of that kind */
static int g_pmHave[PM_CHOICES];                  /* applied */
static volatile int g_pmChanged;                  /* the menu changed g_pmWant */
static volatile int g_pmAtlasDirty; static int g_pmAtlasY0 = 8192, g_pmAtlasY1;
static int g_pmAtlasCleared;
static wchar_t g_pmMsg[96];

/* whole 256x256 texture tiles that only hold padding (x, y, w, h) */
static const int kPmReg[][4] = { { 3072, 5888, 1024, 256 }, { 3584, 1536, 512, 256 }, { 3840, 1792, 256, 256 },
                                 { 768, 3328, 256, 256 }, { 3840, 3840, 256, 256 }, { 2816, 7680, 256, 512 },
                                 { 1792, 7936, 256, 256 } };
#define PM_NREG ((int)(sizeof kPmReg / sizeof kPmReg[0]))

static float PmTms(unsigned w) {
    int e = (signed char)(w >> 24);
    if (e == -128) return 0.0f;
    unsigned m = w & 0x7fffff;
    double v = (w & 0x800000) ? -(2.0 - m / 8388608.0) : (1.0 + m / 8388608.0);
    return (float)ldexp(v, e);
}
static void PmWrite(unsigned a, unsigned w) { *PM_DSPI(a) = w; *PM_DSPF(a) = PmTms(w); }

static void PmIniPath(char* ini) {
    GetModuleFileNameA(NULL, ini, MAX_PATH);
    char* q = strrchr(ini, '\\'); strcpy(q ? q + 1 : ini, "radikalb_fix.ini");
}

static void PmSaveChoice(void) {
    char ini[MAX_PATH], k[16], v[8]; PmIniPath(ini);
    for (int s = 0; s < PM_CHOICES; s++) {
        wsprintfA(k, s < PM_RSLOTS ? "Rider%d" : "Scooter%d", s < PM_RSLOTS ? s + 1 : s - PM_RSLOTS + 1);
        wsprintfA(v, "%d", g_pmWant[s]); WritePrivateProfileStringA("Mod", k, v, ini);
    }
}

static LONG CALLBACK PmCrashLog(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode != 0xC0000005) return EXCEPTION_CONTINUE_SEARCH;
    static int n; if (n++ > 8) return EXCEPTION_CONTINUE_SEARCH;
    char b[256]; CONTEXT* c = ep->ContextRecord;
    wsprintfA(b, "AV eip %08x addr %08x eax %08x ebx %08x ecx %08x edx %08x esi %08x edi %08x thread %u\r\n", (unsigned)c->Eip,
              (unsigned)ep->ExceptionRecord->ExceptionInformation[1], (unsigned)c->Eax, (unsigned)c->Ebx, (unsigned)c->Ecx, (unsigned)c->Edx, (unsigned)c->Esi, (unsigned)c->Edi, (unsigned)GetCurrentThreadId());
    { HMODULE mod = NULL; char mn[MAX_PATH] = "?";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)c->Eip, &mod)) GetModuleFileNameA(mod, mn, MAX_PATH);
      wsprintfA(b + lstrlenA(b), "  module %s base %08x\r\n", mn, (unsigned)(UINT_PTR)mod); }
    HANDLE f = CreateFileA("pmcrash.txt", FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, 0, NULL); DWORD w;
    if (f != INVALID_HANDLE_VALUE) { WriteFile(f, b, lstrlenA(b), &w, NULL); CloseHandle(f); }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void PmLoad(void) {
    g_pmInit = 1;
    if (GetEnvironmentVariableA("RB_PMCRASHLOG", NULL, 0)) AddVectoredExceptionHandler(1, PmCrashLog);
    char ini[MAX_PATH], path[MAX_PATH] = "", rel[MAX_PATH]; PmIniPath(ini);
    if (!GetEnvironmentVariableA("RB_PS1MOD", path, sizeof path)) {
        GetPrivateProfileStringA("Mod", "File", "ps1mod\\ps1mod.rbm3", rel, sizeof rel, ini);
        if (rel[1] == ':' || rel[0] == '\\') strcpy(path, rel);
        else { strcpy(path, ini); char* q = strrchr(path, '\\'); strcpy(q ? q + 1 : path, rel); }
    }
    /* Rider1-4: Nina, Sofia, Gino, Carlo; Scooter1-4: their scooters. 0 = the arcade one */
    for (int s = 0; s < PM_CHOICES; s++) {
        char k[16]; wsprintfA(k, s < PM_RSLOTS ? "Rider%d" : "Scooter%d", s < PM_RSLOTS ? s + 1 : s - PM_RSLOTS + 1);
        g_pmWant[s] = GetPrivateProfileIntA("Mod", k, 0, ini);
    }
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD sz = GetFileSize(f, NULL), rd = 0;
    unsigned char* b = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, sz + 16);
    int ok = b && ReadFile(f, b, sz, &rd, NULL) && rd == sz && sz > 16 && !memcmp(b, "RBM3", 4);
    CloseHandle(f);
    if (ok) {
        const unsigned char* p = b + 4, *end = b + sz;
        g_pmBase = ((const unsigned*)p)[0]; g_pmN = ((const unsigned*)p)[1]; p += 8;
        g_pmWords = (const unsigned*)p; p += g_pmN * 4;
        if (p + 4 > end || g_pmBase < 0x600000 || g_pmBase + g_pmN + 0x4000 > 0x800000) ok = 0;
        unsigned nm = ok ? *(const unsigned*)p : 0; p += 4;
        for (unsigned m = 0; ok && m < nm && m < PM_MAXM; m++) {
            PmModel* M = &g_pmM[m];
            if (p + 8 > end) { ok = 0; break; }
            M->kind = ((const unsigned*)p)[0]; M->nparts = ((const unsigned*)p)[1]; p += 8;
            M->part = (const unsigned*)p; p += M->nparts * 4;
            if (p + 4 > end) { ok = 0; break; }
            M->np = *(const unsigned*)p; p += 4;
            M->pt = (PmPatch*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (M->np + 1) * sizeof(PmPatch));
            for (unsigned i = 0; i < M->np; i++) {
                PmPatch* t = &M->pt[i];
                if (p + 12 > end) { ok = 0; break; }
                const unsigned short* h = (const unsigned short*)p;
                t->w = h[0]; t->h = h[1]; t->u0 = (short)h[2]; t->v0 = (short)h[3]; t->nref = *(const unsigned*)(p + 8); p += 12;
                t->ref = (const unsigned*)p; p += t->nref * 4; t->px = p; p += t->w * t->h;
                if (p > end) { ok = 0; break; }
            }
            if (M->kind == 0 && M->nparts == 16) g_pmNR++;
            else if (M->kind == 1 && M->nparts >= 6) g_pmNS++;
            g_pmNM = m + 1;
        }
    }
    if (ok) g_pm = b; else if (b) HeapFree(GetProcessHeap(), 0, b);
}

/* the n-th PS1 model of a kind */
static PmModel* PmModelOf(unsigned kind, int n) {
    for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == kind && --n == 0) return &g_pmM[m];
    return NULL;
}

/* ---- texture packing: skyline per padding area ---- */
typedef struct { int x, w, h; } PmSeg;
static PmSeg g_pmSky[PM_NREG][64]; static int g_pmSkyN[PM_NREG];
static void PmSkyReset(void) { for (int r = 0; r < PM_NREG; r++) { g_pmSky[r][0].x = 0; g_pmSky[r][0].w = kPmReg[r][2]; g_pmSky[r][0].h = 0; g_pmSkyN[r] = 1; } }
static int PmSkyPlace(int w, int h, int* ox, int* oy) {
    int best = 0x7fffffff, br = -1, bx = 0;
    for (int r = 0; r < PM_NREG; r++) {
        PmSeg* s = g_pmSky[r]; int n = g_pmSkyN[r], rw = kPmReg[r][2], rh = kPmReg[r][3];
        for (int i = 0; i < n; i++) {
            int x = s[i].x; if (x + w > rw) break;
            int top = 0, cov = 0;
            for (int k = i; k < n && cov < w; k++) { if (s[k].h > top) top = s[k].h; cov += s[k].w; }
            if (top + h <= rh && top < best) { best = top; br = r; bx = x; }
        }
    }
    if (br < 0) return 0;
    PmSeg* s = g_pmSky[br]; int n = g_pmSkyN[br]; PmSeg t[64]; int m = 0;
    for (int i = 0; i < n; i++) {
        int a = s[i].x, b = s[i].x + s[i].w;
        if (b <= bx || a >= bx + w) { t[m++] = s[i]; continue; }
        if (a < bx && m < 63) { t[m].x = a; t[m].w = bx - a; t[m].h = s[i].h; m++; }
        if (b > bx + w && m < 63) { t[m].x = bx + w; t[m].w = b - bx - w; t[m].h = s[i].h; m++; }
    }
    if (m >= 63) return 0;
    t[m].x = bx; t[m].w = w; t[m].h = best + h; m++;
    for (int i = 1; i < m; i++) { PmSeg v = t[i]; int j = i - 1; while (j >= 0 && t[j].x > v.x) { t[j + 1] = t[j]; j--; } t[j + 1] = v; }
    memcpy(s, t, m * sizeof(PmSeg)); g_pmSkyN[br] = m;
    *ox = kPmReg[br][0] + bx; *oy = kPmReg[br][1] + best;
    return 1;
}

/* place the patches of the chosen models (tallest first over all of them), fill the texels and
   the texture words; 0 = they do not fit */
static int PmPlace(PmModel** act, int na) {
    int idx[PM_MAXM]; for (int k = 0; k < na; k++) idx[k] = 0;      /* each model's patches are already tallest first */
    static unsigned short px[8192], py[8192]; static unsigned char pm[8192]; static unsigned short pi[8192]; int np = 0;
    PmSkyReset();
    for (;;) {                                                    /* merge: next tallest patch of any model */
        int bk = -1;
        for (int k = 0; k < na; k++) if (idx[k] < (int)act[k]->np) {
            PmPatch* t = &act[k]->pt[idx[k]];
            if (bk < 0 || t->h > act[bk]->pt[idx[bk]].h || (t->h == act[bk]->pt[idx[bk]].h && t->w > act[bk]->pt[idx[bk]].w)) bk = k;
        }
        if (bk < 0) break;
        PmPatch* t = &act[bk]->pt[idx[bk]]; int x, y;
        if (np >= 8192 || !PmSkyPlace(t->w, t->h, &x, &y)) return 0;
        px[np] = (unsigned short)x; py[np] = (unsigned short)y; pm[np] = (unsigned char)bk; pi[np] = (unsigned short)idx[bk]; np++;
        idx[bk]++;
    }
    unsigned short* A = (unsigned short*)TEX_ATLAS;
    for (int r = 0; r < PM_NREG; r++)                              /* the areas start clean (index 0) */
        for (int y = 0; y < kPmReg[r][3]; y++) {
            unsigned short* row = A + ((kPmReg[r][1] + y) << 12) + kPmReg[r][0];
            for (int x = 0; x < kPmReg[r][2]; x++) row[x] &= 0xff00;
        }
    for (int i = 0; i < np; i++) {
        PmPatch* t = &act[pm[i]]->pt[pi[i]];
        for (unsigned y = 0; y < t->h; y++) {
            unsigned short* row = A + ((py[i] + y) << 12) + px[i];
            const unsigned char* s = t->px + y * t->w;
            for (unsigned x = 0; x < t->w; x++) row[x] = (unsigned short)((row[x] & 0xff00) | s[x]);
        }
        unsigned tex = ((unsigned)(py[i] - t->v0) * 4096u + (unsigned)(px[i] - t->u0)) & 0x1ffffffu;
        for (unsigned k = 0; k < t->nref; k++) PmWrite(t->ref[k], tex);
    }
    for (int r = 0; r < PM_NREG; r++) {
        if (kPmReg[r][1] < g_pmAtlasY0) g_pmAtlasY0 = kPmReg[r][1];
        if (kPmReg[r][1] + kPmReg[r][3] > g_pmAtlasY1) g_pmAtlasY1 = kPmReg[r][1] + kPmReg[r][3];
    }
    g_pmAtlasDirty = 1;
    return 1;
}

/*
 * The game notes where each part of a character is when it gets the character ready, and keeps
 * drawing from there: so a slot's parts live at fixed places (one area per slot, a fixed room
 * per part, big enough for every model), and a change copies the chosen model's parts in. The
 * descriptors point at the slot's tables once and for all. Layout of a rider slot:
 *   normal table [16] + room for part 0, boots table [16] + room for part 0, rooms for parts 1-15.
 * The boots table links parts 1-11 to the same rooms and 12-15 to the arcade fire boots (ROM).
 */
static unsigned g_pmRoom[PM_RSLOTS][16], g_pmRoomLen[PM_RSLOTS][16], g_pmTab[PM_RSLOTS][2];
static unsigned g_pmSRoom[PM_SSLOTS][4], g_pmSRoomLen[PM_SSLOTS][4];
static unsigned g_pmABTab[PM_SSLOTS], g_pmABLid[PM_SSLOTS], g_pmABLen[PM_SSLOTS][2], g_pmArcAB[PM_SSLOTS][3];
static unsigned g_pmTBTab[PM_SSLOTS], g_pmTBBox[PM_SSLOTS], g_pmTBLen[PM_SSLOTS][2], g_pmArcTB[PM_SSLOTS][5];
static unsigned g_pmArcPart[PM_RSLOTS][16], g_pmBootPart[PM_RSLOTS][4], g_pmArcSPart[PM_SSLOTS][4];
static unsigned g_pmFaceNf[PM_RSLOTS][25], g_pmFaceNv[PM_RSLOTS][25], g_pmFaceAt[PM_RSLOTS][25];
static int g_pmEff[PM_RSLOTS + PM_SSLOTS];          /* what is in the rooms now: 0 arcade, n PS1 model n */

/* length of a part (DSP words): [nv, nf], nv x 3 coordinates, nf faces of 9 + corners words */
static unsigned PmPartLen(unsigned a) {
    unsigned nv = *PM_DSPI(a), nf = *PM_DSPI(a + 1), p = a + 2 + 3 * nv;
    if (nv > 4096 || nf > 4096) return 0;
    for (unsigned i = 0; i < nf; i++) { unsigned m = *PM_DSPI(p) & 0xff; if (m > 8) return 0; p += 9 + m; }
    return p - a;
}
/* copy a part while the game may be drawing it: no faces first (it skips the part), then the
   coordinates and faces, then the counts, faces last */
static void PmCopy(unsigned dst, unsigned src, unsigned n) {
    if (n < 2) return;
    PmWrite(dst + 1, 0); PmWrite(dst, 0);
    for (unsigned i = 2; i < n; i++) PmWrite(dst + i, *PM_DSPI(src + i));
    PmWrite(dst, *PM_DSPI(src)); PmWrite(dst + 1, *PM_DSPI(src + 1));
}

/* the slots' rooms, sized for the arcade parts and every PS1 model; 0 = does not fit */
static int PmLayout(void) {
    unsigned at = (g_pmBase + g_pmN + 63) & ~63u;
    for (int s = 0; s < PM_RSLOTS; s++) {
        unsigned len[16];
        for (int k = 0; k < 16; k++) len[k] = PmPartLen(g_pmArcPart[s][k]);
        for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == 0)
            for (int k = 0; k < 16; k++) { unsigned l = PmPartLen(g_pmM[m].part[k]); if (l > len[k]) len[k] = l; }
        for (int k = 0; k < 16; k++) if (!len[k]) return 0;
        g_pmTab[s][0] = at; at += 16 + len[0];
        g_pmTab[s][1] = at; at += 16 + len[0];
        g_pmRoom[s][0] = g_pmTab[s][0] + 16;
        for (int k = 1; k < 16; k++) { g_pmRoom[s][k] = at; at += len[k]; }
        for (int k = 0; k < 16; k++) g_pmRoomLen[s][k] = len[k];
    }
    for (int s = 0; s < PM_SSLOTS; s++)
        for (int v = 0; v < 4; v++) {
            unsigned l = PmPartLen(g_pmArcSPart[s][v]);
            for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == 1) { unsigned t = PmPartLen(g_pmM[m].part[v]); if (t > l) l = t; }
            if (!l) return 0;
            g_pmSRoom[s][v] = at; g_pmSRoomLen[s][v] = l; at += l;
        }
    for (int s = 0; s < PM_SSLOTS; s++) {                       /* opening box: [3, lid, inside] + box, then the lid */
        for (int k = 0; k < 2; k++) {
            unsigned l = PmPartLen(g_pmArcAB[s][k]);
            for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == 1 && g_pmM[m].nparts >= 6) { unsigned t = PmPartLen(g_pmM[m].part[4 + k]); if (t > l) l = t; }
            if (!l) return 0;
            g_pmABLen[s][k] = l;
        }
        g_pmABTab[s] = at; at += 3 + g_pmABLen[s][0];
        g_pmABLid[s] = at; at += g_pmABLen[s][1];
    }
    for (int s = 0; s < PM_SSLOTS; s++) {                       /* turbo rig: [5, rockets, box] + rocket 0, then the box */
        g_pmTBLen[s][0] = PmPartLen(g_pmArcTB[s][0]);
        unsigned l = PmPartLen(g_pmArcTB[s][4]);
        for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == 1) { unsigned t = PmPartLen(g_pmM[m].part[1]); if (t > l) l = t; }
        if (!l || !g_pmTBLen[s][0]) return 0;
        g_pmTBLen[s][1] = l;
        g_pmTBTab[s] = at; at += 5 + g_pmTBLen[s][0];
        g_pmTBBox[s] = at; at += l;
    }
    return at < 0x7f0000;
}

/* fill a rider slot's rooms with a model's parts (the arcade's when M is NULL) */
static void PmFillRider(int s, PmModel* M) {
    for (int k = 0; k < 16; k++) {
        unsigned src = M ? M->part[k] : g_pmArcPart[s][k], n = PmPartLen(src);
        if (n > g_pmRoomLen[s][k]) n = 0;
        if (n) PmCopy(g_pmRoom[s][k], src, n);
        else { PmWrite(g_pmRoom[s][k] + 1, 0); PmWrite(g_pmRoom[s][k], 0); }
    }
    unsigned n0 = PmPartLen(g_pmRoom[s][0]);
    PmCopy(g_pmTab[s][1] + 16, g_pmRoom[s][0], n0);                 /* the boots table's own part 0 */
    for (unsigned i = 0; i < 25; i++)                                /* the arcade face: hidden under a PS1 head */
        if (g_pmFaceAt[s][i] && !(g_pmDbg & 4)) {
            /* no vertices and no faces (nf = 0 alone makes the DSP run away); back in the other order */
            unsigned nf = g_pmFaceAt[s][i], nv = nf - 1;
            if (M) { PmWrite(nf, 0); PmWrite(nv, 0); }
            else { PmWrite(nv, g_pmFaceNv[s][i]); PmWrite(nf, g_pmFaceNf[s][i]); }
        }
}
static void PmFillScooter(int s, PmModel* M) {
    for (int v = 0; v < 4; v++) {
        unsigned src = M ? M->part[v] : g_pmArcSPart[s][v], n = PmPartLen(src);
        if (n && n <= g_pmSRoomLen[s][v]) PmCopy(g_pmSRoom[s][v], src, n);
    }
    for (int k = 0; k < 2; k++) {
        unsigned src = M && M->nparts >= 6 ? M->part[4 + k] : g_pmArcAB[s][k], n = PmPartLen(src);
        if (n && n <= g_pmABLen[s][k]) PmCopy(k ? g_pmABLid[s] : g_pmABTab[s] + 3, src, n);
    }
    {   unsigned src = M ? M->part[1] : g_pmArcTB[s][4], n = PmPartLen(src);   /* the box on the rockets */
        if (n && n <= g_pmTBLen[s][1]) PmCopy(g_pmTBBox[s], src, n); }
}

/* the tables and links, once */
static void PmLink(void) {
    for (int s = 0; s < PM_RSLOTS; s++) {
        for (int t = 0; t < 2; t++) {
            unsigned tab = g_pmTab[s][t];
            PmWrite(tab, 16);
            for (int k = 1; k < 16; k++) {
                unsigned part = (t && k >= 12) ? g_pmBootPart[s][k - 12] : g_pmRoom[s][k];
                PmWrite(tab + k, (part - tab) & 0xffffffffu);
            }
        }
        for (int v = 0; v < 4; v++) {
            unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmRider[s][v]);
            PmWrite(d + 2, (g_pmTab[s][v & 1] - (d + 2)) & 0xffffffffu);
        }
    }
    for (int s = 0; s < PM_SSLOTS; s++)
        for (int v = 0; v < 4; v++) PmWrite(PM_OBJTAB + kPmScoot[s][v], g_pmSRoom[s][v] - PM_OBJTAB);
    for (int s = 0; s < PM_SSLOTS; s++) {
        unsigned tab = g_pmABTab[s];
        PmWrite(tab, 3); PmWrite(tab + 1, (g_pmABLid[s] - tab) & 0xffffffffu); PmWrite(tab + 2, (g_pmArcAB[s][2] - tab) & 0xffffffffu);
        unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmABox[s]);
        PmWrite(d + 2, (tab - (d + 2)) & 0xffffffffu);
    }
    for (int s = 0; s < PM_SSLOTS; s++) {
        unsigned tab = g_pmTBTab[s];
        PmWrite(tab, 5);
        for (int k = 1; k < 4; k++) PmWrite(tab + k, (g_pmArcTB[s][k] - tab) & 0xffffffffu);
        PmWrite(tab + 4, (g_pmTBBox[s] - tab) & 0xffffffffu);
        PmCopy(tab + 5, g_pmArcTB[s][0], g_pmTBLen[s][0]);
        unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmTurbo[s]);
        PmWrite(d + 2, (tab - (d + 2)) & 0xffffffffu);
    }
}

static void PmChoose(int slot, int value);

/* game in progress (from the character select to the end of the game): $FE4360 */
#define PM_INGAME (*(volatile unsigned char*)(0x06578200u + 0xFE4360u))

/* the game's screen (68k word $FE42DC): 1 on the pizza and biker select screens */
#define PM_SCREEN (((*(volatile unsigned char*)(0x06578200u + 0xFE42DCu)) << 8) | *(volatile unsigned char*)(0x06578200u + 0xFE42DDu))

/* a game goes on from the first select screen to the end: between races (finish line, results)
   the flag drops for a while, so it counts as over only after a minute without it */
static int PmInGame(void) {
    static DWORD lastSeen; static int was;
    if (PM_INGAME) { lastSeen = GetTickCount(); was = 1; return 1; }
    if (was && GetTickCount() - lastSeen < 60000) return 1;
    was = 0; return 0;
}

/* which character's scooter each pizzeria's scooter shows: on the select screen the one the
   cursor is on (68k byte $FE6463: 0 Gino, 1 Sofia, 2 Nina, 3 Carlo), in a race the chosen one;
   the other pizzeria keeps the last of its two that was shown (Gino / Nina at first) */
static const int kPmCurSlot[4] = { 2, 1, 0, 3 };          /* cursor value -> Nina 0, Sofia 1, Gino 2, Carlo 3 */
static const int kPmTeam[PM_RSLOTS] = { 1, 0, 0, 1 };     /* Freaky Mario 0 (Gino, Sofia), Paolo's Maniak 1 (Nina, Carlo) */
static int g_pmTeamChar[PM_SSLOTS] = { 2, 0 };
#define PM_CURSOR (*(volatile unsigned char*)(0x06578200u + 0xFE6463u))

/* linked game: the other cabinet's choices (link.c fills them, from its packets or the shared
   memory of a second copy on this PC). Both screens show the same models: a character set on one
   side only takes that side's choice; set on both, cabinet 1's (the host's) wins. */
static volatile unsigned char g_pmRemote[PM_CHOICES];
static volatile DWORD g_pmRemoteT;
static int g_pmLinkId;
static int PmWantOf(int s) {
    int l = g_pmWant[s];
    if (!g_pmRemoteT || GetTickCount() - g_pmRemoteT > 5000) return l;
    int r = g_pmRemote[s];
    if (!l) return r;
    if (!r) return l;
    return g_pmLinkId == 2 ? r : l;
}

static void PmApply(void) {
    if (g_pmDbg < 0) { char e[16]; g_pmDbg = GetEnvironmentVariableA("RB_PMDBG", e, sizeof e) ? atoi(e) : 0; }
    int inGame = PmInGame();
    /* in a race the game has its own copy of the characters it got ready: a change waits for the
       next select screen (outside a game the arcade models are there anyway) */
    if (inGame && PM_SCREEN != 1) {
        int same = 1;
        for (int s = 0; s < PM_RSLOTS + PM_SSLOTS; s++) same &= g_pmEff[s] >= 0;
        if (same) return;
    }
    if (inGame && PM_SCREEN == 1 && PM_CURSOR < 4) { int c = kPmCurSlot[PM_CURSOR]; g_pmTeamChar[kPmTeam[c]] = c; }
    int eff[PM_RSLOTS + PM_SSLOTS];
    PmModel* act[PM_RSLOTS + PM_SSLOTS]; int na = 0;
    for (int s = 0; s < PM_RSLOTS + PM_SSLOTS; s++) {
        int want = s < PM_RSLOTS ? PmWantOf(s) : PmWantOf(PM_RSLOTS + g_pmTeamChar[s - PM_RSLOTS]);
        PmModel* M = inGame && want > 0 ? PmModelOf(s < PM_RSLOTS ? 0 : 1, want) : NULL;
        eff[s] = M ? want : 0;
        int dup = 0; for (int k = 0; k < na; k++) dup |= act[k] == M;
        if (M && !dup) act[na++] = M;
    }
    if (!memcmp(eff, g_pmEff, sizeof eff)) return;
    if (!(g_pmDbg & 1) && !PmPlace(act, na)) {
        lstrcpyW(g_pmMsg, g_lang ? L"Too many different models: not enough texture memory" : L"Troppi modelli diversi: memoria texture insufficiente");
        for (int s = 0; s < PM_CHOICES; s++) g_pmWant[s] = g_pmHave[s];
        memset(g_pmEff, 0xff, sizeof g_pmEff);
        return;
    }
    if (!(g_pmDbg & 2)) for (int s = 0; s < PM_RSLOTS; s++) PmFillRider(s, eff[s] ? PmModelOf(0, eff[s]) : NULL);
    for (int s = 0; s < PM_SSLOTS; s++) PmFillScooter(s, eff[PM_RSLOTS + s] ? PmModelOf(1, eff[PM_RSLOTS + s]) : NULL);
    memcpy(g_pmEff, eff, sizeof eff);
    if (inGame) for (int s = 0; s < PM_CHOICES; s++) g_pmHave[s] = g_pmWant[s];
}

/* from FixThread (4 times a second): once the DSP ROM is in memory, put the models in; then keep
   the rooms holding the arcade models outside a game and the chosen ones during it */
static void PmTick(void) {
    if (!g_pmInit) PmLoad();
    if (!g_pm || !g_pmAtlasCleared) return;                       /* (the texture memory first: PmApplyAtlas) */
    if (!IsCommitted((void*)PM_DSPI(0x7f0000)) || !IsCommitted((void*)PM_DSPF(0x7f0000))) return;
    if (!g_pmReady) {
        /* the expected ROM: the characters' descriptors are 16-part animated models, their face
           plates 1-part ones, the scooter parts static ones; note the arcade parts */
        for (int s = 0; s < PM_RSLOTS; s++) {
            for (int v = 0; v < 4; v++) {
                unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmRider[s][v]);
                if (d >= 0x600000 || *PM_DSPI(d) != 0x80000010u) return;
                unsigned tab = d + 2 + *PM_DSPI(d + 2);
                if (*PM_DSPI(tab) != 16) return;
                for (int k = 0; k < 16; k++) {
                    unsigned pa = k ? tab + *PM_DSPI(tab + k) : tab + 16;
                    if (v == 0) g_pmArcPart[s][k] = pa;
                    if (v == 1 && k >= 12) g_pmBootPart[s][k - 12] = pa;
                }
            }
            for (unsigned o = kPmFace[s][0]; o <= kPmFace[s][1] && o - kPmFace[s][0] < 25; o++) {
                unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + o);
                if (d >= 0x600000 || *PM_DSPI(d) != 0x80000001u) return;
                unsigned tab = d + 2 + *PM_DSPI(d + 2);                  /* [1], part 0 at tab + 1: [nv, nf, ...] */
                g_pmFaceAt[s][o - kPmFace[s][0]] = tab + 2;
                g_pmFaceNf[s][o - kPmFace[s][0]] = *PM_DSPI(tab + 2);
                g_pmFaceNv[s][o - kPmFace[s][0]] = *PM_DSPI(tab + 1);
            }
        }
        for (int s = 0; s < PM_SSLOTS; s++)
            for (int v = 0; v < 4; v++) {
                unsigned e = *PM_DSPI(PM_OBJTAB + kPmScoot[s][v]);
                if (PM_OBJTAB + e >= 0x600000 || (*PM_DSPI(PM_OBJTAB + e) & 0x80000000u)) return;
                g_pmArcSPart[s][v] = PM_OBJTAB + e;
            }
        for (int s = 0; s < PM_SSLOTS; s++) {
            unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmABox[s]);
            if (d >= 0x600000 || *PM_DSPI(d) != 0x80000003u) return;
            unsigned tab = d + 2 + *PM_DSPI(d + 2);
            if (*PM_DSPI(tab) != 3) return;
            for (int k = 0; k < 3; k++) g_pmArcAB[s][k] = k ? tab + *PM_DSPI(tab + k) : tab + 3;
        }
        for (int s = 0; s < PM_SSLOTS; s++) {
            unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmTurbo[s]);
            if (d >= 0x600000 || *PM_DSPI(d) != 0x80000005u) return;
            unsigned tab = d + 2 + *PM_DSPI(d + 2);
            if (*PM_DSPI(tab) != 5) return;
            for (int k = 0; k < 5; k++) g_pmArcTB[s][k] = k ? tab + *PM_DSPI(tab + k) : tab + 5;
        }
        for (unsigned i = 0; i < g_pmN; i++) PmWrite(g_pmBase + i, g_pmWords[i]);
        if (!PmLayout()) { g_pm = NULL; return; }
        for (int s = 0; s < PM_RSLOTS; s++) PmFillRider(s, NULL);
        for (int s = 0; s < PM_SSLOTS; s++) PmFillScooter(s, NULL);
        PmLink();
        memset(g_pmEff, 0, sizeof g_pmEff);
        g_pmReady = 1;
    }
    /* (a save state from another start may have put the original links back) */
    if (*PM_DSPI(g_pmBase) != g_pmWords[0]) {
        for (unsigned i = 0; i < g_pmN; i++) PmWrite(g_pmBase + i, g_pmWords[i]);
        memset(g_pmEff, 0xff, sizeof g_pmEff);
    }
    { unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + kPmRider[0][0]);
      if (*PM_DSPI(d + 2) != ((g_pmTab[0][0] - (d + 2)) & 0xffffffffu)) { PmLink(); memset(g_pmEff, 0xff, sizeof g_pmEff); } }
    {   /* test: RB_PMTEST="<seconds>:<slot>:<value>,..." changes the choice at those times */
        static int init, n; static DWORD t0; static int at[16], sl[16], va[16], done[16];
        if (!init) { char e[256]; init = 1; t0 = GetTickCount();
            if (GetEnvironmentVariableA("RB_PMTEST", e, sizeof e)) { char* p = e;
                while (*p && n < 16) { at[n] = atoi(p); while (*p && *p != ':') p++; if (*p) p++; sl[n] = atoi(p); while (*p && *p != ':') p++; if (*p) p++; va[n] = atoi(p); while (*p && *p != ',') p++; if (*p) p++; n++; } } }
        for (int i = 0; i < n; i++) if (!done[i] && GetTickCount() - t0 >= (DWORD)at[i] * 1000) { done[i] = 1; PmChoose(sl[i], va[i]); }
    }
    if (g_pmMenuOpen) return;
    g_pmChanged = 0;
    PmApply();
}

/* from the native renderer, right before it uploads the texture memory for the first time: the
   padding tiles are cleared, so the enlarged-texture set does not take them for the originals */
static void PmApplyAtlas(void) {
    if (!g_pmInit) PmLoad();
    if (!g_pm || g_pmAtlasCleared) return;
    unsigned short* A = (unsigned short*)TEX_ATLAS;
    for (int r = 0; r < PM_NREG; r++)
        for (int y = 0; y < kPmReg[r][3]; y++) {
            unsigned short* row = A + ((kPmReg[r][1] + y) << 12) + kPmReg[r][0];
            for (int x = 0; x < kPmReg[r][2]; x++) row[x] &= 0xff00;
        }
    g_pmAtlasCleared = 1;
}

/* from the native renderer, each frame: the rows of the texture memory the models changed */
static void PmAtlasUpload(void* ctx, void* atlas) {
    if (!g_pmAtlasDirty) return;
    g_pmAtlasDirty = 0;
    D3D11_BOX box = { 0, (UINT)g_pmAtlasY0, 0, 4096, (UINT)g_pmAtlasY1, 1 };
    ID3D11DeviceContext_UpdateSubresource((ID3D11DeviceContext*)ctx, (ID3D11Resource*)atlas, 0, &box, TEX_ATLAS + (g_pmAtlasY0 << 12), 4096 * 2, 0);
}

/* for the menu */
static int PmAvailable(void) { return g_pm && g_pmReady; }
static void PmChoose(int slot, int value) { g_pmWant[slot] = value; g_pmChanged = 1; PmSaveChoice(); }
/*
 * Select screens (pizza and biker: game mode 1, 68k word $FE42DC): their TIME is 10 s minus the
 * race clock ($FE4350, ms), and the game moves on when the clock reaches 10000. With
 * [Mod] FreezeSelectTimer=1 (default when the mod's data is installed) the clock is not let past 5 s, so there is all the time to
 * choose, and the TIME box (label, the number pictures 00-10 and the
 * little box next to them) is not drawn.
 */
#define PM_MODE   ((volatile unsigned char*)(0x06578200u + 0xFE42DCu))
#define PM_CLOCK  ((volatile unsigned char*)(0x06578200u + 0xFE4350u))
static int g_pmSelFreeze = -1;
static void PmSelectFrame(void) {
    if (g_pmSelFreeze < 0) {
        char ini[MAX_PATH], v[16]; GetModuleFileNameA(NULL, ini, MAX_PATH);
        char* q = strrchr(ini, '\\'); strcpy(q ? q + 1 : ini, "radikalb_fix.ini");
        if (!g_pmInit) PmLoad();
        /* (default: on with the PS1 models mod installed, off without it) */
        g_pmSelFreeze = GetPrivateProfileIntA("Mod", "FreezeSelectTimer", g_pm ? 1 : 0, ini) != 0;
        if (GetEnvironmentVariableA("RB_SELFREEZE", v, sizeof v)) g_pmSelFreeze = atoi(v) != 0;
    }
    static int held; static unsigned hold;
    if (!g_pmSelFreeze || !IsCommitted((void*)PM_CLOCK)) return;
    if (((PM_MODE[0] << 8) | PM_MODE[1]) != 1) { held = 0; return; }
    volatile unsigned char* c = PM_CLOCK;
    unsigned cur = ((unsigned)c[0] << 24) | ((unsigned)c[1] << 16) | ((unsigned)c[2] << 8) | c[3];
    /* the clock runs as usual (the screen's own timings, e.g. when Start is taken, need it)
       but never past 5 s: the 10 s timeout never comes */
    (void)held; (void)hold;
    if (cur > 5000 && cur < 10000) { c[0] = 0; c[1] = 0; c[2] = (unsigned char)(5000 >> 8); c[3] = (unsigned char)(5000 & 255); }
    /* the TIME box: collapse its polygons to a point */
    unsigned n = *POLY_COUNT, i = 0; unsigned* L = POLY_LIST; const float* F = (const float*)L;
    if (n > POLY_CAP) return;
    while (i + 13 < n) {
        unsigned j = i + 13;
        while (j < n) { unsigned w = L[j]; j += 2; if (((w >> 1) ^ w) & 0x4000) break; }
        if (F[i] < 0.0f && F[i] > -1.0e6f) {
            unsigned b = L[i + 11] & 0x1ffffff, bx = b & 0xfff, by = b >> 12, pal = L[i + 10] & 0x7f;
            int hide = (pal == 63 && bx == 3075 && by == 3179)                 /* "TIME" */
                    || (pal == 0 && by == 305 && bx >= 2990 && bx <= 3640)       /* 00 .. 10 */
                    || (pal == 0 && bx == 3540 && by == 337);                    /* the box beside */
            if (hide) for (unsigned k = i + 13; k < j; k += 2) L[k] = (L[k] & 0xC000u) | (L[i + 13] & ~0xC000u);
        }
        i = j;
    }
}
