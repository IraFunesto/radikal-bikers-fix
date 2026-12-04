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

typedef struct { int pal; unsigned w, h; int u0, v0; unsigned nref; const unsigned* ref; const unsigned char* px; } PmPatch;
typedef struct { unsigned kind, nparts; const unsigned* part; unsigned np; PmPatch* pt; } PmModel;

static unsigned char* g_pm;
static const unsigned char* g_pmEnd; static const unsigned short* g_pmPal[8]; static unsigned g_pmPalNo[8], g_pmPalN;   /* palettes of its own */
/* a palette of its own per model: rows added below the game's 128 in the graphics card's copy */
#define PM_MPALS 32
static unsigned short g_pmMPal[PM_MPALS][256]; static int g_pmMPalN, g_pmMPalOf[PM_MAXM];
static const unsigned* g_pmWords; static unsigned g_pmBase, g_pmN;
static PmModel g_pmM[PM_MAXM]; static unsigned g_pmNM, g_pmNR, g_pmNS;   /* models; how many riders, scooters */
static int g_pmInit, g_pmReady, g_pmDbg = -1;
static void PmAniParse(const unsigned char* p, const unsigned char* end);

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
static volatile int g_pmChanged;                  /* the menu changed g_pmWant */
static int g_pmAtlasCleared;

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

static int PmPackAll(void);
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
            g_pmNM = m + 1; g_pmEnd = p;
        }
    }
    if (ok) {                                                 /* optional: "PAL1", u32 n, n x (u32 number, 256 colours) */
        const unsigned char* p = g_pmEnd, *end = b + sz;
        if (p + 8 <= end && !memcmp(p, "PAL1", 4)) {
            unsigned n = *(const unsigned*)(p + 4); p += 8;
            for (; n && p + 516 <= end && g_pmPalN < 8; n--, p += 516)
                if (*(const unsigned*)p < 127) { g_pmPalNo[g_pmPalN] = *(const unsigned*)p; g_pmPal[g_pmPalN++] = (const unsigned short*)(p + 4); }
        }
    }
    if (ok) {                                                 /* optional: "PAL2", u32 n, n x (u32 model, 256 colours) */
        const unsigned char* p = g_pmEnd, *end = b + sz;
        if (p + 8 <= end && !memcmp(p, "PAL1", 4)) p += 8 + *(const unsigned*)(p + 4) * 516;
        if (p >= g_pmEnd && p + 8 <= end && !memcmp(p, "PAL2", 4)) {
            if (*(const unsigned*)(p + 4) <= (unsigned)(end - p - 8) / 516) PmAniParse(p + 8 + *(const unsigned*)(p + 4) * 516, end);
            unsigned n = *(const unsigned*)(p + 4); p += 8;
            for (; n && p + 516 <= end && g_pmMPalN < PM_MPALS; n--, p += 516)
                if (*(const unsigned*)p < PM_MAXM) { memcpy(g_pmMPal[g_pmMPalN++], p + 4, 512); g_pmMPalOf[*(const unsigned*)p] = g_pmMPalN; }
        }
    }
    if (ok && !PmPackAll()) ok = 0;
    if (ok) g_pm = b; else if (b) HeapFree(GetProcessHeap(), 0, b);
}

/* the n-th PS1 model of a kind */
static PmModel* PmModelOf(unsigned kind, int n) {
    for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == kind && --n == 0) return &g_pmM[m];
    return NULL;
}

/* ---- textures: every model's patches, once and for all, in PM_EXT rows added below the game's texture
   memory in the graphics card's copy (native renderer only). A face's texture word is a handle: a texel of
   the game's padding areas, one per patch, that no face of the game uses. ---- */
#define PM_EXT 1536
#define PM_MAXP 16384
static unsigned short* g_pmExt; static int g_pmNP;
static short g_pmRect[PM_MAXP][4]; static unsigned g_pmReal[PM_MAXP]; static PmPatch* g_pmPat[PM_MAXP];
static unsigned PmHandle(int i) { return (unsigned)(kPmReg[0][1] + i / kPmReg[0][2]) << 12 | (unsigned)(kPmReg[0][0] + i % kPmReg[0][2]); }
/* w, h, u0, v0 of the patch, its real address (row 0 = the first added one) and its palette (0: the face's) */
static const short* PmPatchRect(unsigned tex, unsigned* real, unsigned* pal) {
    int x = (int)(tex & 0xfff) - kPmReg[0][0], y = (int)((tex >> 12) & 0x1fff) - kPmReg[0][1];
    if (!g_pmReady || x < 0 || y < 0 || x >= kPmReg[0][2] || y >= kPmReg[0][3]) return NULL;
    int i = y * kPmReg[0][2] + x;
    if (i >= g_pmNP) return NULL;
    *pal = g_pmPat[i]->pal ? 127 + g_pmPat[i]->pal : 0;
    *real = g_pmReal[i]; return g_pmRect[i];
}
static int PmByHeight(const void* a, const void* b) {
    const PmPatch *p = *(PmPatch* const*)a, *q = *(PmPatch* const*)b;
    return p->h != q->h ? (int)q->h - (int)p->h : (int)q->w - (int)p->w;
}
static int PmPackAll(void) {
    int n = 0;
    for (unsigned m = 0; m < g_pmNM; m++) for (unsigned i = 0; i < g_pmM[m].np; i++) {
        if (n >= PM_MAXP) return 0;
        g_pmM[m].pt[i].pal = g_pmMPalOf[m];
        if (g_pmM[m].pt[i].nref) g_pmPat[n++] = &g_pmM[m].pt[i];
    }
    if (!n) return 0;
    qsort(g_pmPat, n, sizeof g_pmPat[0], PmByHeight);
    g_pmExt = (unsigned short*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 4096 * PM_EXT * 2);
    if (!g_pmExt) return 0;
    unsigned x = 0, y = 0, rowh = 0;                               /* shelves, tallest first */
    for (int i = 0; i < n; i++) {
        PmPatch* t = g_pmPat[i];
        if (x + t->w > 4096) { x = 0; y += rowh; rowh = 0; }
        if (!rowh) rowh = t->h;
        if (y + t->h > PM_EXT) return 0;
        for (unsigned k = 0; k < t->h; k++)
            for (unsigned c = 0; c < t->w; c++) g_pmExt[((y + k) << 12) + x + c] = t->px[k * t->w + c];
        g_pmRect[i][0] = (short)t->w; g_pmRect[i][1] = (short)t->h; g_pmRect[i][2] = (short)t->u0; g_pmRect[i][3] = (short)t->v0;
        g_pmReal[i] = ((y - (unsigned)t->v0) * 4096u + (x - (unsigned)t->u0)) & 0x1ffffffu;
        x += t->w;
    }
    g_pmNP = n;
    return 1;
}
/* the parts' words and their faces' texture words */
static void PmWriteModels(void) {
    for (unsigned i = 0; i < g_pmN; i++) PmWrite(g_pmBase + i, g_pmWords[i]);
    for (int i = 0; i < g_pmNP; i++) { unsigned h = PmHandle(i); for (unsigned k = 0; k < g_pmPat[i]->nref; k++) PmWrite(g_pmPat[i]->ref[k], h); }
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
static unsigned g_pmFull[PM_RSLOTS], g_pmFullLen[PM_RSLOTS];          /* the whole scooter of each character */
static unsigned g_pmAniRoom, g_pmAniEntry; static void PmAniOff(void);
static unsigned g_pmEntry[2];                                           /* object table as it was: 703, 699 (borrowed on the biker select) */
#define PM_ROOMS (PM_RSLOTS + PM_SSLOTS + PM_RSLOTS)
static int g_pmEff[PM_ROOMS];          /* what is in the rooms now (riders, pizzerias' scooters, whole scooters): 0 arcade, n model n */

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

static const int kPmTeam[PM_RSLOTS] = { 1, 0, 0, 1 };     /* Freaky Mario 0 (Gino, Sofia), Paolo's Maniak 1 (Nina, Carlo) */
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
    for (int c = 0; c < PM_RSLOTS; c++) {                       /* whole scooters */
        unsigned l = PmPartLen(g_pmArcSPart[kPmTeam[c]][3]);
        for (unsigned m = 0; m < g_pmNM; m++) if (g_pmM[m].kind == 1) { unsigned t = PmPartLen(g_pmM[m].part[3]); if (t > l) l = t; }
        if (!l) return 0;
        g_pmFull[c] = at; g_pmFullLen[c] = l; at += l;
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
    g_pmAniRoom = at; at += 3 + 16 + 16 * 258;                  /* own animations: descriptor, 16 frames (PmAnimate) */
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

static void PmFillFull(int c, PmModel* M) {
    unsigned src = M ? M->part[3] : g_pmArcSPart[kPmTeam[c]][3], n = PmPartLen(src);
    if (n && n <= g_pmFullLen[c]) PmCopy(g_pmFull[c], src, n);
}

/* the tables and links, once */
static void PmLink(void) {
    PmAniOff();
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
        for (int v = 0; v < 3; v++) PmWrite(PM_OBJTAB + kPmScoot[s][v], g_pmSRoom[s][v] - PM_OBJTAB);   /* (the whole ones: PmScooters) */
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

static int PmRiderChar(unsigned o);
static void PmApply(void) {
    int inGame = 1, stay = 0;                                 /* (the demo shows the chosen models too) */
    if (g_pmDbg < 0) { char e[16]; g_pmDbg = GetEnvironmentVariableA("RB_PMDBG", e, sizeof e) ? atoi(e) : 0; }
    /* in a race the game has its own copy of the characters it got ready: the riders wait for the
       next select screen (outside a game the arcade models are there anyway) */
    if (PmInGame() && PM_SCREEN != 1) { stay = 1; for (int s = 0; s < PM_RSLOTS; s++) stay &= g_pmEff[s] >= 0; }
    if (inGame && PM_SCREEN == 1 && PM_CURSOR < 4) { int c = kPmCurSlot[PM_CURSOR]; g_pmTeamChar[kPmTeam[c]] = c; }
    else if (inGame && PM_SCREEN != 1)                       /* in a race: the two riders' own characters (also the CPU's) */
        for (int b = 0; b < 2; b++) { int c = PmRiderChar(b ? 0x1080 : 0x980); if (c >= 0) g_pmTeamChar[kPmTeam[c]] = c; }
    int eff[PM_ROOMS];
    for (int s = 0; s < PM_ROOMS; s++) {
        int ch = s < PM_RSLOTS ? s : s < PM_RSLOTS + PM_SSLOTS ? PM_RSLOTS + g_pmTeamChar[s - PM_RSLOTS] : s - PM_SSLOTS;
        int want = PmWantOf(ch), kind = s >= PM_RSLOTS;
        eff[s] = inGame && want > 0 && PmModelOf(kind, want) ? want : 0;
        if (s < PM_RSLOTS && stay) eff[s] = g_pmEff[s];
        if (eff[s] == g_pmEff[s]) continue;
        PmModel* M = eff[s] ? PmModelOf(kind, eff[s]) : NULL;
        if (s < PM_RSLOTS) PmFillRider(s, M);
        else if (s < PM_RSLOTS + PM_SSLOTS) PmFillScooter(s - PM_RSLOTS, M);
        else PmFillFull(s - PM_RSLOTS - PM_SSLOTS, M);
        g_pmEff[s] = eff[s];
    }
}

/*
 * The game's object list (68k $FE0000, 0x80 bytes each: +0 object number and flags, +2C model).
 * Biker select: the four scooters are entries $FE0A80 Gino, $FE0C00 Sofia (both object 696), $FE0D80
 * Nina, $FE0F00 Carlo (697): Sofia's and Carlo's become 703 and 699 (the opening boxes, never there),
 * pointed at their own whole scooters as long as that screen lasts.
 * Race: bike A is $FE0980 rider, $FE0A00 body, $FE0A80/$FE0B00 front and rear wheel (700, 701, whichever
 * the pizzeria); bike B $FE1080, $FE1100, $FE1180/$FE1200. One bike per pizzeria: each one's wheels
 * become its pizzeria's wheel object when one of the scooters is not the arcade one.
 */
#define PM_68K(a) ((volatile unsigned char*)(0x06578200u + (a)))
static unsigned PmRd(unsigned a) { return ((unsigned)PM_68K(a)[0] << 8) | PM_68K(a)[1]; }
static void PmWr(unsigned a, unsigned v) { if (PmRd(a) != v) { PM_68K(a)[0] = (unsigned char)(v >> 8); PM_68K(a)[1] = (unsigned char)v; } }
static void PmSetId(unsigned o, unsigned id) { PmWr(0xFE0000 + o, (PmRd(0xFE0000 + o) & 0xF000) | id); }
static unsigned PmIdAt(unsigned o) { return PmRd(0xFE0000 + o) & 0xFFF; }
static int PmBikerSelect(void) {
    return PM_SCREEN == 1 && PmIdAt(0xA80) == 696 && PmIdAt(0xD80) == 697 && (PmIdAt(0xC00) == 696 || PmIdAt(0xC00) == 703) && (PmIdAt(0xF00) == 697 || PmIdAt(0xF00) == 699);
}
static int PmRiderChar(unsigned o) {
    unsigned m = PmRd(0xFE002C + o) & 0xFFF;
    for (int s = 0; s < PM_RSLOTS; s++) for (int v = 0; v < 4; v++) if (m == kPmRider[s][v]) return s;
    return -1;
}
static void PmTable(unsigned id, unsigned addr) { unsigned v = addr - PM_OBJTAB; if (*PM_DSPI(PM_OBJTAB + id) != v) PmWrite(PM_OBJTAB + id, v); }
static void PmScooters(void) {
    int inGame = 1;
    if (PmInGame() && PmBikerSelect()) {
        PmTable(696, g_pmFull[2]); PmTable(703, g_pmFull[1]); PmTable(697, g_pmFull[0]); PmTable(699, g_pmFull[3]);
        PmSetId(0xC00, 703); PmSetId(0xF00, 699);
        return;
    }
    PmTable(696, g_pmFull[g_pmTeamChar[0]]); PmTable(697, g_pmFull[g_pmTeamChar[1]]);
    PmTable(703, g_pmEntry[0] + PM_OBJTAB); PmTable(699, g_pmEntry[1] + PM_OBJTAB);
    int mod = inGame && (g_pmEff[PM_RSLOTS] > 0 || g_pmEff[PM_RSLOTS + 1] > 0);
    for (int b = 0; b < 2; b++) {                             /* the wheels */
        unsigned o = b ? 0x1100 : 0xA00, body = PmIdAt(o);
        if (body != 694 && body != 695) continue;
        for (int w = 0; w < 2; w++) {
            unsigned e = o + 0x80 + w * 0x80, id = PmIdAt(e), to = mod ? (body == 694 ? 700 : 701) : (w ? 701 : 700);
            if (id != 700 && id != 701) continue;
            PmSetId(e, to);
            id = PmRd(0xFE002C + e) & 0xFFF;
            if (id == 700 || id == 701) PmWr(0xFE002C + e, to);
        }
    }
}

/* each frame (the emulator is between two frames): once the DSP ROM is in memory, put the models in; then keep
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
        PmWriteModels();
        if (!PmLayout()) { g_pm = NULL; return; }
        g_pmAniEntry = *PM_DSPI(PM_OBJTAB + 637);
        g_pmEntry[0] = *PM_DSPI(PM_OBJTAB + 703); g_pmEntry[1] = *PM_DSPI(PM_OBJTAB + 699);
        for (int s = 0; s < PM_RSLOTS; s++) PmFillRider(s, NULL);
        for (int s = 0; s < PM_SSLOTS; s++) PmFillScooter(s, NULL);
        for (int c = 0; c < PM_RSLOTS; c++) PmFillFull(c, NULL);
        PmLink();
        memset(g_pmEff, 0xff, sizeof g_pmEff);
        g_pmReady = 1;
    }
    /* (a save state from another start may have put the original links back) */
    if (*PM_DSPI(g_pmBase) != g_pmWords[0] || *PM_DSPI(g_pmPat[0]->ref[0]) != PmHandle(0) || *PM_DSPI(g_pmPat[g_pmNP - 1]->ref[0]) != PmHandle(g_pmNP - 1)) {
        PmWriteModels();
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
    g_pmChanged = 0;
    PmApply();
    PmScooters();
}

/* from the native renderer, when it starts: the models' textures go in the rows it has added */
static void PmApplyAtlas(void* ctx, void* atlas) {
    if (!g_pmInit) PmLoad();
    if (!g_pm) return;
    D3D11_BOX box = { 0, 8192, 0, 4096, 8192 + PM_EXT, 1 };
    ID3D11DeviceContext_UpdateSubresource((ID3D11DeviceContext*)ctx, (ID3D11Resource*)atlas, 0, &box, g_pmExt, 4096 * 2, 0);
    g_pmAtlasCleared = 1;
}

/* from the native renderer, each frame after the palettes: the models' own ones, in palettes the game
   leaves empty (all ffff); only in the graphics card's copy */
static void PmPalUpload(void* ctx, void* pal) {
    if (!g_pm) return;
    if (g_pmMPalN) {
        D3D11_BOX bm = { 0, 128, 0, 256, (UINT)(128 + g_pmMPalN), 1 };
        ID3D11DeviceContext_UpdateSubresource((ID3D11DeviceContext*)ctx, (ID3D11Resource*)pal, 0, &bm, g_pmMPal, 512, 0);
    }
    for (unsigned k = 0; k < g_pmPalN; k++) {
        const unsigned short* t = TEX_PALS + g_pmPalNo[k] * 256; int empty = 1;
        for (int i = 0; i < 256 && empty; i++) empty = t[i] == 0xffff;
        if (!empty) continue;
        D3D11_BOX bx = { 0, g_pmPalNo[k], 0, 256, g_pmPalNo[k] + 1, 1 };
        ID3D11DeviceContext_UpdateSubresource((ID3D11DeviceContext*)ctx, (ID3D11Resource*)pal, 0, &bx, g_pmPal[k], 512, 0);
    }
}

/* for the menu */
static int PmAvailable(void) { return g_pm && g_pmReady; }
static void PmChoose(int slot, int value) { g_pmWant[slot] = value; g_pmChanged = 1; }        /* (saved when the choice is over: PmSelectUi) */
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

/*
 * Choosing on the biker select: left/right the character (the game's own), up/down its model, Start
 * confirms it; then up/down its scooter, and Start again lets the game go on. (shown on the name strip: PmLabel)
 */
static volatile int g_pmPhase;                     /* 0 not there, 1 rider, 2 scooter, 3 chosen */
static int SsmInput(void);
static void PmSelectUi(void) {
    static int prev, dirty; static DWORD holdT, seen;
    if (PmAvailable() && PmInGame() && PmBikerSelect()) { seen = GetTickCount(); if (!g_pmPhase) { g_pmPhase = 1; prev = 3; } }
    else if (g_pmPhase && GetTickCount() - seen > 300) g_pmPhase = 0;
    if ((g_pmPhase == 0 || g_pmPhase == 3) && dirty) { PmSaveChoice(); dirty = 0; }
    if (g_pmPhase != 1 && g_pmPhase != 2) return;
    int b = SsmInput() & 3, press = b & ~prev; DWORD now = GetTickCount();
    if (press) holdT = now + 400; else if (b && b == prev && now >= holdT) { press = b; holdT = now + 160; }
    prev = b;
    if (!press || PM_CURSOR > 3) return;
    int c = kPmCurSlot[PM_CURSOR], s = g_pmPhase == 1 ? c : PM_RSLOTS + c, n = (int)(g_pmPhase == 1 ? g_pmNR : g_pmNS) + 1;
    PmChoose(s, (g_pmWant[s] + (press & 1 ? 1 : n - 1)) % n); dirty = 1;
    PmApply(); PmScooters();
}
/* the Start control as the game reads it (input_launcher.c) */
static int g_lkOn;                                /* link.c */
static DWORD g_pmFilmT; static float g_pmFilmLeft; static int g_pmFilmSkip;      /* the short film after the choice, seconds of its animation to go (PmAnimate) */
static int PmStart(int down) {
    static int was, eat;
    int edge = down && !was; was = down;
    if (edge && g_pmPhase == 1) { g_pmPhase = 2; eat = 1; }
    else if (edge && g_pmPhase == 2) { g_pmPhase = 3; eat = 0; }
    else if (edge && g_pmFilmLeft > 0) g_pmFilmSkip = 1;
    if (!down) eat = 0;
    return down && !eat;
}

/*
 * The orange name strips (biker select; demo): drawn with the chosen model's name, in rows of their own
 * below the models' textures (a cell of PM_LW x PM_LH texels per character: up arrow, strip, down arrow).
 * On the biker select the strip under the cursor has the arrows, and names the scooter while that is chosen.
 * From native.c: in = the polygon's palette, texture word and corners; the corners and the mapping are replaced.
 */
#define PM_LW 1024
#define PM_LH 164
#define PM_LA 38                                    /* the arrows' rows */
static int g_pmLabW[PM_RSLOTS];
static void PmLabelName(int slot, int v, wchar_t* out) {       /* slot 0-3 the riders, 4-7 their scooters */
    static const wchar_t* who[] = { L"NINA", L"SOFIA", L"GINO", L"CARLO" };
    /* (1-7 in the PS1 game's order) */
    static const wchar_t* rn[] = { L"SOFIA", L"PAOLO", L"ALBERT", L"GUS", L"MBELLE", L"NOODLES", L"CARLO", L"ALDO", L"GIOVANNI GORILLA", L"GIOVANNI", L"GIOVANNI ESPLORATORE", L"GIACOMO",
        L"GIACOMO GIGI MARIO", L"GIACOMO CICI MARIO", L"GIACOMO LERCIO", L"GIOVANNI TOSTO", L"ALDO VISCIDO", L"GIOVANNI ASSURBANIPAL@POCHEMON CHUPA CHUPA", L"STRUZZO" };   /* @: two lines */
    static const wchar_t* sit[] = { L"VERDE", L"BLU E GIALLO", L"ROSSO", L"GIALLO", L"ROSSO E ARANCIO", L"BLU", L"GRIGIO" };
    static const wchar_t* sen[] = { L"GREEN", L"BLUE AND YELLOW", L"RED", L"YELLOW", L"RED AND ORANGE", L"BLUE", L"GREY" };
    if (slot < PM_RSLOTS) {
        if (v <= 0) lstrcpyW(out, who[slot]);
        else if (v <= 19) lstrcpyW(out, rn[v - 1]);
        else wsprintfW(out, L"EXTRA %d", v - 19);
    } else if (v <= 0) lstrcpyW(out, g_lang ? L"SCOOTER: ARCADE" : L"MOTO: ARCADE");
    else if (v <= 7) wsprintfW(out, g_lang ? L"SCOOTER: %s" : L"MOTO: %s", (g_lang ? sen : sit)[v - 1]);
    else wsprintfW(out, g_lang ? L"SCOOTER: EXTRA %d" : L"MOTO: EXTRA %d", v - 7);
}
static void PmLabelDraw(void* ctx, void* atlas, int c, const wchar_t* t) {
    static unsigned short px[PM_LW * PM_LH];
    static const unsigned char ramp[12] = { 188, 209, 216, 224, 229, 235, 240, 243, 248, 252, 254, 255 };   /* orange to white in palette 63 */
    BITMAPINFO bi; memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = PM_LW; bi.bmiHeader.biHeight = -PM_LH;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = NULL; HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bm) { DeleteDC(dc); return; }
    HGDIOBJ ob = SelectObject(dc, bm);
    int n1 = 0, n = lstrlenW(t); while (n1 < n && t[n1] != L'@') n1++;
    HFONT f = CreateFontW(n1 < n ? -36 : -56, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f); SIZE sz = { 0, 0 };
    SetTextCharacterExtra(dc, n1 < n ? 4 : 7);
    GetTextExtentPoint32W(dc, t, n1, &sz);
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
    if (n1 < n) {
        SIZE s2; GetTextExtentPoint32W(dc, t + n1 + 1, n - n1 - 1, &s2);
        int m = sz.cx > s2.cx ? sz.cx : s2.cx;
        TextOutW(dc, 36 + (m - sz.cx) / 2, PM_LH / 2 - 41 - sz.cy / 2 + 20, t, n1);
        TextOutW(dc, 36 + (m - s2.cx) / 2, PM_LH / 2 + 19 - s2.cy / 2, t + n1 + 1, n - n1 - 1);
    } else TextOutW(dc, 36, (PM_LH - sz.cy) / 2 - 2, t, n);
    GdiFlush();
    /* the strip around the letters as drawn, the same margin on both sides */
    int l = PM_LW, rr = 0, w;
    for (int y = PM_LA; y < PM_LH - PM_LA; y++) for (int x = 0; x < PM_LW; x++)
        if (((const unsigned*)bits)[y * PM_LW + x] & 0xff00) { if (x < l) l = x; if (x > rr) rr = x; }
    if (rr < l) l = rr = 36;
    w = rr - l + 1 + 64; if (w < 248) w = 248; if (w > PM_LW) w = PM_LW;
    int sh = l - (w - (rr - l + 1)) / 2;
    g_pmLabW[c] = w;
    for (int y = 0; y < PM_LH; y++) for (int x = 0; x < PM_LW; x++) {
        unsigned short v = 0x8000 | 251;
        if (y >= PM_LA && y < PM_LH - PM_LA) v = ramp[((x + sh >= 0 && x + sh < PM_LW ? ((const unsigned*)bits)[y * PM_LW + x + sh] >> 8 & 255 : 0) * 11 + 127) / 255];
        else {                                          /* the triangles: yellow with a black edge, the tip away from the strip */
            int k = y < PM_LA ? y : PM_LH - 1 - y, d = abs(2 * x + 1 - w);      /* row from the tip, twice the distance from the middle */
            if (k < PM_LA - 4 && d < 2 * (k + k / 2)) v = k > PM_LA - 9 || d > 2 * (k + k / 2) - 14 ? 0 : 251;
        }
        px[y * PM_LW + x] = v;
    }
    SelectObject(dc, of); DeleteObject(f); SelectObject(dc, ob); DeleteObject(bm); DeleteDC(dc);
    D3D11_BOX box = { (UINT)(c * PM_LW), 8192 + PM_EXT, 0, (UINT)((c + 1) * PM_LW), 8192 + PM_EXT + PM_LH, 1 };
    NatLock();
    ID3D11DeviceContext_UpdateSubresource((ID3D11DeviceContext*)ctx, (ID3D11Resource*)atlas, 0, &box, px, PM_LW * 2, 0);
    NatUnlock();
}
static float PmExtra(int s);
static int PmLabel(void* ctx, void* atlas, const float* F, const unsigned* W, float* vx, float* vy, unsigned k, float xmax, float* a, float* b, float* cc, unsigned* d, float* e) {
    if (!g_pmReady || k != 4 || F[0] >= 0 || (W[10] & 0x7f) != 63) return 0;
    unsigned bx = W[11] & 0xfff, by = W[11] >> 12 & 0x1fff; int c;
    if (bx >= 3225 && bx < 3326 && by >= 3173 && by < 3330) { int m = (int)by - 11; c = m < 3214 ? 3 : m < 3246 ? 1 : m < 3277 ? 0 : 2; }
    else if (bx >= 1320 && bx < 1536 && by >= 7200 && by < 7500) c = by < 7280 ? 2 : by < 7350 ? 0 : by < 7425 ? 3 : 1;
    else return 0;
    int arrows = (g_pmPhase == 1 || g_pmPhase == 2) && PM_CURSOR < 4 && kPmCurSlot[PM_CURSOR] == c;
    int slot = arrows && g_pmPhase == 2 ? PM_RSLOTS + c : c, v = slot < PM_RSLOTS ? (g_pmEff[c] > 0 ? g_pmEff[c] : 0) : g_pmWant[slot];
    if (!v && !arrows) return 0;                         /* (the arcade model: the game's own strip) */
    { static FILE* lf; static int init; if (!init) { char p[MAX_PATH]; init = 1; if (GetEnvironmentVariableA("RB_LABLOG", p, sizeof p)) lf = fopen(p, "w"); }
      if (lf) { fprintf(lf, "%lu c %d v %d phase %d base %u,%u x %.0f %.0f %.0f %.0f y %.0f %.0f\n", GetTickCount(), c, v, (int)g_pmPhase, bx, by, vx[0], vx[1], vx[2], vx[3], vy[0], vy[2]); fflush(lf); } }
    static int shown[PM_RSLOTS]; int key = 1 + slot * 1000 + v;
    if (shown[c] != key) { wchar_t t[64]; PmLabelName(slot, v, t); PmLabelDraw(ctx, atlas, c, t); shown[c] = key; }
    float x0 = vx[0], x1 = vx[0], y0 = vy[0], y1 = vy[0];
    for (unsigned i = 1; i < 4; i++) { if (vx[i] < x0) x0 = vx[i]; if (vx[i] > x1) x1 = vx[i]; if (vy[i] < y0) y0 = vy[i]; if (vy[i] > y1) y1 = vy[i]; }
    /* Sofia's and Carlo's strips are two halves in the demo: the left one gets the whole name, the right one goes */
    int second = 0;
    if (by >= 7200 && (c == 1 || c == 3)) { second = bx > 1400; if (second) x0 = 2 * x0 - x1; else x1 = 2 * x1 - x0; }
    if (x1 - x0 < 1 || y1 - y0 < 1 || !g_pmLabW[c]) return 0;
    float q = (y1 - y0) / (PM_LH - 2 * PM_LA), wd = g_pmLabW[c] * q, mx = (x0 + x1) / 2, my = (y0 + y1) / 2;   /* q: screen units per texel */
    if (!g_pmPhase && wd > (x1 - x0) * 2.4f) { float f = (x1 - x0) * 2.4f / wd; q *= f; wd *= f; }   /* demo: long names smaller */
    float nx0 = g_pmPhase ? x0 : mx - wd / 2;            /* select: it keeps its left edge; demo: centred */
    if (nx0 + wd > xmax - 4) nx0 = xmax - 4 - wd;
    if (nx0 < -xmax + 4) nx0 = -xmax + 4;
    int r0 = arrows ? 0 : PM_LA, r1 = arrows ? PM_LH : PM_LH - PM_LA;
    float dn = g_pmPhase ? 0 : (y1 - y0) * (PmExtra(c) > 10 ? 0.5f : PmExtra(c) / 20);      /* demo: not over a tall one's face */
    float ny1 = my + (r1 - r0) * q / 2 - dn, ny0 = my - (r1 - r0) * q / 2 - dn;
    for (unsigned i = 0; i < 4; i++) { vx[i] = second || vx[i] < mx - 0.25f * (x1 - x0) ? nx0 : nx0 + wd; vy[i] = vy[i] < my ? ny0 : ny1; }
    a[0] = -1 / q; a[1] = a[2] = a[3] = 0; b[0] = 0; b[1] = 1 / q; b[2] = ny1 / q; b[3] = 1; cc[0] = -nx0 / q;
    d[0] = (unsigned)(PM_EXT + r0) << 12 | (unsigned)(c * PM_LW); d[2] |= 2;
    e[0] = 0.5f; e[1] = g_pmLabW[c] - 0.5f; e[2] = 0.5f; e[3] = r1 - r0 - 0.5f;
    return 1;
}


/*
 * Tall characters: the demo's walks and the biker select are framed for the arcade characters (97 units
 * tall), a taller head is cut off. The list the 68k gives the DSP ($FE7032, the one just completed; two
 * of them, $FEA000 and $FECF00) has 16 words per object: flags, 3x3 turn, position from the camera,
 * model, frame, rider model; word 15 of the first (the camera's turn) is how many follow. There the camera
 * is moved up and back, and the biker select's pointer (2195, with its 1UP 2200) raised by the difference.
 */
#define PM_ARCH 97.0f
static float PmExtra(int s) {                          /* how much taller than the arcade ones the slot's model is */
    static float top[PM_MAXM]; static char done[PM_MAXM];
    PmModel* M = s >= 0 && s < PM_RSLOTS && g_pmEff[s] > 0 ? PmModelOf(0, g_pmEff[s]) : NULL;
    if (!M) return 0;
    int m = (int)(M - g_pmM);
    if (!done[m]) {
        unsigned a = M->part[0] - g_pmBase, nv = a + 1 < g_pmN ? g_pmWords[a] : 0; float t = 0;
        for (unsigned i = 0; i < nv && a + 4 + 3 * i < g_pmN; i++) { float y = PmTms(g_pmWords[a + 3 + 3 * i]); if (y > t) t = y; }
        top[m] = t; done[m] = 1;
    }
    float e = top[m] - PM_ARCH;
    return e < 3 ? 0 : e > 40 ? 40 : e;
}
static int PmSlotOfModel(unsigned d) { for (int s = 0; s < PM_RSLOTS; s++) for (int v = 0; v < 4; v++) if (kPmRider[s][v] == d) return s; return -1; }
static int PmS16(unsigned a) { return (short)PmRd(a); }
/*
 * Biker select: own animations (optional "ANI1" section: u32 clips, u32 riders; clips: u32 frames, u32 fps, frames x 16
 * parts x 12 s16 (turn x 16384, shift x 64); riders: i32 model, clip with the cursor on it (left place, right place),
 * clip once chosen (left, right)). The rider's entry of the display list is given an object of our own (a borrowed
 * id, not shown there) whose frames are written here, blended from the game's own pose and back.
 */
#define PM_ANIID 637
#define PM_ANIBUF 4
#define PM_ANIMAX 16
#define PM_ANIFR 258                                 /* words per frame: 2, then 16 per part */
typedef float PmPose[16][12];
typedef struct { unsigned n, fps; const short* d; } PmClip;
static PmClip g_pmClip[PM_ANIMAX]; static int g_pmAniN; static const int* g_pmAni;
static const float kPmPiv[16][3] = { { 0, 88, 1.4f }, { 0, 82, 0 }, { 0, 70, 0 }, { 0, 56.5f, 0 }, { -9.9f, 79, 0 }, { 9.9f, 79, 0 }, { -10, 66.6f, 0 }, { 10, 66.6f, 0 },
    { -9.6f, 50, 0 }, { 9.6f, 50, 0 }, { -4.2f, 56.5f, .6f }, { 4.2f, 56.5f, .6f }, { -4, 26.5f, 0 }, { 4, 26.5f, 0 }, { -3.9f, 5.4f, 1 }, { 3.9f, 5.4f, 1 } };
static const unsigned short kPmSelFr[PM_RSLOTS][2] = { { 953, 1005 }, { 1006, 1046 }, { 1082, 1124 }, { 1047, 1081 } };   /* on its scooter ... come forward */
static void PmAniParse(const unsigned char* p, const unsigned char* end) {
    if (p + 12 > end || memcmp(p, "ANI1", 4)) return;
    unsigned n = *(const unsigned*)(p + 4), m = *(const unsigned*)(p + 8); p += 12;
    if (n > PM_ANIMAX || m > 64) return;
    for (unsigned i = 0; i < n; i++) {
        if (end - p < 8) return;
        unsigned f = *(const unsigned*)p, fps = *(const unsigned*)(p + 4); p += 8;
        if (!f || f > 4000 || !fps || fps > 60 || (unsigned)(end - p) < f * 384) return;
        g_pmClip[i].n = f; g_pmClip[i].fps = fps; g_pmClip[i].d = (const short*)p; p += f * 384;
    }
    if ((unsigned)(end - p) < m * 20) return;
    for (unsigned i = 0; i < m * 5; i++) if (i % 5 && (((const int*)p)[i] < 0 || ((const int*)p)[i] >= (int)n)) return;
    g_pmAni = (const int*)p; g_pmAniN = (int)m;
}
static unsigned PmToTms(float v) {
    if (v == 0 || v != v) return 0x80000000u;
    int e; double m = frexp(v, &e); m *= 2; e--;                 /* 1 <= |m| < 2 */
    if (m == -1) { m = -2; e--; }
    if (e < -127) return 0x80000000u;
    unsigned f = m > 0 ? (unsigned)((m - 1) * 8388608.0) : (0x800000u | (unsigned)((m + 2) * 8388608.0));
    return (unsigned)(e & 255) << 24 | f;
}
static void PmBlend(PmPose o, PmPose a, PmPose b, float w) {
    for (int k = 0; k < 16; k++) {
        float p[3], q[3], m[9]; const float* c = kPmPiv[k];
        for (int j = 0; j < 3; j++) {
            p[j] = a[k][9 + j] + c[0] * a[k][j] + c[1] * a[k][3 + j] + c[2] * a[k][6 + j];
            q[j] = b[k][9 + j] + c[0] * b[k][j] + c[1] * b[k][3 + j] + c[2] * b[k][6 + j];
            p[j] += (q[j] - p[j]) * w;
        }
        for (int j = 0; j < 9; j++) m[j] = a[k][j] + (b[k][j] - a[k][j]) * w;
        float l = sqrtf(m[3] * m[3] + m[4] * m[4] + m[5] * m[5]), d, l2 = 0;      /* y first, then x */
        if (l >= 0.05f) {
            for (int j = 3; j < 6; j++) m[j] /= l;
            d = m[0] * m[3] + m[1] * m[4] + m[2] * m[5]; for (int j = 0; j < 3; j++) m[j] -= d * m[3 + j];
            l2 = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
        }
        if (l2 < 0.05f) memcpy(m, w < 0.5f ? a[k] : b[k], sizeof m);
        else {
            for (int j = 0; j < 3; j++) m[j] /= l2;
            m[6] = m[1] * m[5] - m[2] * m[4]; m[7] = m[2] * m[3] - m[0] * m[5]; m[8] = m[0] * m[4] - m[1] * m[3];
        }
        for (int j = 0; j < 9; j++) o[k][j] = m[j];
        for (int j = 0; j < 3; j++) o[k][9 + j] = p[j] - (c[0] * m[j] + c[1] * m[3 + j] + c[2] * m[6 + j]);
    }
}
static void PmClipGet(PmPose o, const PmClip* c, unsigned f) {
    const short* s = c->d + (f % c->n) * 192;
    for (int i = 0; i < 192; i++) o[i / 12][i % 12] = s[i] / (i % 12 < 9 ? 16384.0f : 64.0f);
}
static void PmClipPose(PmPose o, int ci, float t, int once) {    /* goes round, the last 0.4 s blended into the first frame; or once */
    const PmClip* c = &g_pmClip[ci];
    if (once && t * c->fps >= c->n - 1) { PmClipGet(o, c, c->n - 1); return; }
    unsigned blend = c->fps * 2 / 5, len = c->n + blend;
    float x = fmodf(t * c->fps, (float)len); unsigned f = (unsigned)x;
    PmPose a, b;
    if (f + 1 < c->n) { PmClipGet(a, c, f); PmClipGet(b, c, f + 1); PmBlend(o, a, b, x - f); }
    else { PmClipGet(a, c, c->n - 1); PmClipGet(b, c, 0); float w = (x - (c->n - 1)) / (blend + 1.0f); PmBlend(o, a, b, w > 1 ? 1 : w); }
}
static void PmAniOff(void) {
    if (g_pmAniRoom && *PM_DSPI(PM_OBJTAB + PM_ANIID) == g_pmAniRoom - PM_OBJTAB) PmWrite(PM_OBJTAB + PM_ANIID, g_pmAniEntry);
}
/* one rider of the biker select: e its display list entry (the object of the body animations) */
static struct { int slot, clip; float hx, hz, ys, yc, x, y, z, m[9]; DWORD at; } g_pmFit;     /* the animation the camera has to take in (PmFit) */
static void PmAnimate(int s, unsigned e, int film) {      /* film: confirmed, the short film before the race */
    static struct { int clip, old, eff, buf; float t, ot, x, w; DWORD last; } S[PM_RSLOTS];
    int eff = g_pmEff[s], an = PmS16(e + 28), i;
    DWORD now = GetTickCount(); float dt = S[s].last && now - S[s].last < 200 ? (now - S[s].last) / 1000.0f : 0; S[s].last = now;
    for (i = 0; i < g_pmAniN && g_pmAni[i * 5] != eff; i++) ;
    if (eff <= 0 || i == g_pmAniN) { S[s].w = 0; S[s].eff = 0; return; }
    if (S[s].eff != eff) { S[s].w = 0; S[s].eff = eff; }
    int right = s == 1 || s == 3, here = PM_CURSOR < 4 && kPmCurSlot[PM_CURSOR] == s, on = here && (film || (an > kPmSelFr[s][0] && an <= kPmSelFr[s][1]));
    int want = g_pmAni[i * 5 + 1 + right + (film ? 2 : 0)];
    if (S[s].w <= 0) {
        if (!on) return;
        S[s].clip = S[s].old = want; S[s].t = 0; S[s].x = 1;
    } else if (on && want != S[s].clip) { S[s].old = S[s].clip; S[s].ot = S[s].t; S[s].clip = want; S[s].t = 0; S[s].x = 0; }
    S[s].t += dt; S[s].ot += dt; S[s].x += dt / 0.35f; if (S[s].x > 1) S[s].x = 1;
    S[s].w += on ? dt / 0.35f + 0.001f : -dt / 0.35f - 0.001f; if (S[s].w > 1) S[s].w = 1;
    if (S[s].w <= 0) { S[s].w = 0; return; }
    /* the game's own pose */
    unsigned d = PM_OBJTAB + *PM_DSPI(PM_OBJTAB + 2260), nf = *PM_DSPI(d + 1);
    if (an < 0 || (unsigned)an >= nf || *PM_DSPI(d) != 0x80000010u) return;
    unsigned src = d + 3 + *PM_DSPI(d + 3 + an);
    if (src >= 0x600000 - PM_ANIFR) return;
    PmPose g, c; int at[16];
    for (int k = 0; k < 16; k++) {
        unsigned p = *PM_DSPI(src + 2 + 16 * k + 12); if (p > 15) return;
        at[k] = (int)p; for (int j = 0; j < 12; j++) g[p][j] = *PM_DSPF(src + 2 + 16 * k + j);
    }
    if (film) g_pmFilmLeft = (g_pmClip[S[s].clip].n - 1) / (float)g_pmClip[S[s].clip].fps + 0.4f - S[s].t;
    PmClipPose(c, S[s].clip, S[s].t, film);
    if (S[s].x < 1) { PmPose o, n; float x = S[s].x; memcpy(n, c, sizeof n); PmClipPose(o, S[s].old, S[s].ot, 0); PmBlend(c, o, n, x * x * (3 - 2 * x)); }
    /* placed where the game has it (its last place in the film), turned as it is when come forward */
    float E[1][12]; PmPose q;
    { unsigned es = d + 3 + *PM_DSPI(d + 3 + kPmSelFr[s][1]); int ok = 0;
      for (int k = 0; k < 16; k++) if (*PM_DSPI(es + 2 + 16 * k + 12) == 3) { for (int j = 0; j < 12; j++) E[0][j] = *PM_DSPF(es + 2 + 16 * k + j); ok = 1; }
      if (!ok) return; }
    const float* h = film ? E[0] : g[3]; float hx = 56.5f * h[3] + h[9], hz = 56.5f * h[5] + h[11];
    float yl = sqrtf(E[0][6] * E[0][6] + E[0][8] * E[0][8]), ys = yl > 0.1f ? E[0][6] / yl : 0, yc = yl > 0.1f ? E[0][8] / yl : 1;
    for (int k = 0; k < 16; k++) {
        for (int j = 0; j < 12; j += 3) { q[k][j] = c[k][j] * yc + c[k][j + 2] * ys; q[k][j + 1] = c[k][j + 1]; q[k][j + 2] = c[k][j + 2] * yc - c[k][j] * ys; }
        memcpy(c[k], q[k], sizeof q[k]); c[k][9] += hx; c[k][11] += hz;
    }
    if (here) {
        g_pmFit.slot = s; g_pmFit.clip = S[s].clip; g_pmFit.hx = hx; g_pmFit.hz = hz; g_pmFit.ys = ys; g_pmFit.yc = yc; g_pmFit.at = now;
        g_pmFit.x = (float)PmS16(e + 20); g_pmFit.y = (float)PmS16(e + 22); g_pmFit.z = (float)PmS16(e + 24);
        for (int j = 0; j < 9; j++) g_pmFit.m[j] = PmS16(e + 2 + 2 * j) / 16384.0f;
    }
    PmPose r; float w = S[s].w; PmBlend(r, g, c, w * w * (3 - 2 * w));
    S[s].buf = (S[s].buf + 1) % PM_ANIBUF;
    unsigned fr = (unsigned)(s * PM_ANIBUF + S[s].buf), to = g_pmAniRoom + 3 + PM_RSLOTS * PM_ANIBUF + fr * PM_ANIFR;
    PmCopy(to, src, PM_ANIFR);
    for (int k = 0; k < 16; k++) for (int j = 0; j < 12; j++) PmWrite(to + 2 + 16 * k + j, PmToTms(r[at[k]][j]));
    unsigned D = g_pmAniRoom, mesh = d + 2 + *PM_DSPI(d + 2);
    if (*PM_DSPI(D) != 0x80000010u || *PM_DSPI(D + 2) != mesh - (D + 2) || *PM_DSPI(D + 4) != PM_RSLOTS * PM_ANIBUF + PM_ANIFR) {
        PmWrite(D, 0x80000010u); PmWrite(D + 1, PM_RSLOTS * PM_ANIBUF); PmWrite(D + 2, mesh - (D + 2));
        for (unsigned q = 0; q < PM_RSLOTS * PM_ANIBUF; q++) PmWrite(D + 3 + q, PM_RSLOTS * PM_ANIBUF + q * PM_ANIFR);
    }
    PmTable(PM_ANIID, D);
    PmWr(e + 26, (PmRd(e + 26) & 0xf000) | PM_ANIID); PmWr(e + 28, fr);
}
/* how far back and up the camera (its turn r) has to go for the whole animation to be in the picture */
static void PmFit(const float* r, float up0, float back0, float* back, float* up) {
    static const struct { int k; float x, y, z; } P[] = { { 0, 0, 0, 0 }, { 3, 0, 56, 0 }, { 8, -9.6f, 41, 0 }, { 9, 9.6f, 41, 0 }, { 6, -10, 66, 0 }, { 7, 10, 66, 0 },
        { 12, -4, 26, 0 }, { 13, 4, 26, 0 }, { 14, -4, 0, -6 }, { 14, -4, 0, 10 }, { 15, 4, 0, -6 }, { 15, 4, 0, 10 } };
    const PmClip* c = &g_pmClip[g_pmFit.clip]; float A = -1e9f, B = 1e9f, X = 0, top = PM_ARCH + PmExtra(g_pmFit.slot);
    const float T = 0.44f, TX = 0.62f;
    for (unsigned f = 0; f < c->n; f += 4) {
        PmPose q; PmClipGet(q, c, f);
        for (unsigned i = 0; i < sizeof P / sizeof P[0]; i++) {
            const float* m = q[P[i].k]; float v[3] = { P[i].x, i ? P[i].y : top, P[i].z }, l[3], a[3], w[3];
            for (int j = 0; j < 3; j++) l[j] = v[0] * m[j] + v[1] * m[3 + j] + v[2] * m[6 + j] + m[9 + j];
            a[0] = l[0] * g_pmFit.yc + l[2] * g_pmFit.ys + g_pmFit.hx; a[1] = l[1]; a[2] = l[2] * g_pmFit.yc - l[0] * g_pmFit.ys + g_pmFit.hz;
            for (int j = 0; j < 3; j++) w[j] = a[0] * g_pmFit.m[j] + a[1] * g_pmFit.m[3 + j] + a[2] * g_pmFit.m[6 + j];
            w[0] += g_pmFit.x; w[1] += g_pmFit.y - up0; w[2] += g_pmFit.z;
            float x = r[0] * w[0] + r[1] * w[1] + r[2] * w[2], y = r[3] * w[0] + r[4] * w[1] + r[5] * w[2], d = r[6] * w[0] + r[7] * w[1] + r[8] * w[2] + back0;
            if (y - T * d > A) A = y - T * d;
            if (y + T * d < B) B = y + T * d;
            float n = fabsf(x) / TX - d; if (n > X) X = n;
        }
    }
    float b = (A - B) / (2 * T); if (b < X) b = X; if (b < 0) b = 0; if (b > 220) b = 220;
    float lo = A - T * b, hi = B + T * b, u = lo > 0 ? lo : hi < 0 ? hi : 0;
    if (lo > hi) u = (lo + hi) / 2;
    if (u < -20) u = -20;
    *back = b; *up = u;
}
static void PmCamera(void) {
    static unsigned char last[2][0x1000]; static unsigned lastN[2]; static float selE; static DWORD selT;
    if (!PmAvailable() || !IsCommitted((void*)PM_68K(0xFE7032))) return;
    unsigned L = PmRd(0xFE7032) << 16 | PmRd(0xFE7034);
    if (L != 0xFEA000 && L != 0xFECF00) return;
    int b = L == 0xFECF00;
    unsigned n = PmRd(L + 30), len = (n + 1) * 32;
    if (n < 4 || len > sizeof last[0]) return;
    if (lastN[b] == len && !memcmp(last[b], (void*)PM_68K(L), len)) return;      /* done already */
    float r[9]; for (int i = 0; i < 9; i++) r[i] = PmS16(L + 34 + 2 * i) / 16384.0f;
    int sel = PmInGame() && PmBikerSelect(), walk = !PM_INGAME && (PM_SCREEN == 6 || PM_SCREEN == 40);      /* (the demo: Nina and Gino; Carlo and Sofia) */
    int film = 0;
    { static DWORD seen; DWORD now = GetTickCount();
      if (sel && g_pmPhase == 3) g_pmFilmT = now ? now : 1; else if (sel) g_pmFilmT = 0;
      if (g_pmFilmT && (now - g_pmFilmT > 15000 || !PM_INGAME || (PM_SCREEN != 2 && !sel))) g_pmFilmT = 0;
      film = g_pmFilmT != 0; if (!film) { g_pmFilmLeft = 0; g_pmFilmSkip = 0; }
      if (sel || film) seen = now; else if (now - seen > 500) PmAniOff(); }
    float up = 0, back = 0;
    int rs[8], rx[8], rz[8], nr = 0;
    for (unsigned i = 1; i <= n && nr < 8; i++) {
        unsigned e = L + 32 * i;
        if ((PmRd(e) & 0xf000) != 0x2000 || PmRd(e + 26) != 2260) continue;
        int s = PmSlotOfModel(PmRd(e + 30)); if (s < 0) continue;
        rs[nr] = s; rx[nr] = PmS16(e + 20); rz[nr] = PmS16(e + 24); nr++;
        int an = PmS16(e + 28), y = PmS16(e + 22);
        float ex = PmExtra(s);
        if (sel || (film && PM_CURSOR < 4 && kPmCurSlot[PM_CURSOR] == s)) PmAnimate(s, e, film);
        if (walk && ex > 0 && an >= 1660 && an <= 1730 && fabsf(r[4]) > 0.999f) {
            float D = r[6] * rx[nr - 1] + r[7] * y + r[8] * rz[nr - 1];
            float k = ((PM_ARCH + ex + y) / 0.48f - D) / (ex / 0.48f), q;
            k = k < 0 ? 0 : k > 1 ? 1 : k;
            float u = k * (ex + 3), bk = (PM_ARCH + 6 + ex + y - u) / 0.48f - D;   /* (6: the head bobs) */
            bk = bk < 0 ? 0 : bk > 50 ? 50 : bk;
            q = D < 0 ? 0 : D < 20 ? D / 20 : D > 70 ? 0 : D > 55 ? (70 - D) / 15 : 1;   /* back in close-ups only (further away columns come in between), not when it walks past the camera */
            back = bk * q; up = D < 0 ? 0 : D > 20 ? u : u * D / 20;
        }
    }
    if (sel && nr == 4) {
        float want = 0; DWORD now = GetTickCount();
        for (unsigned i = 1; i <= n; i++) {
            unsigned e = L + 32 * i, id = PmRd(e + 26);
            if ((PmRd(e) & 0xf000) != 0x4000 || (id != 2194 && id != 2195 && id != 2200 && id != 2201)) continue;
            int x = PmS16(e + 20), z = PmS16(e + 24), bi = -1; float bd = 1e9f;
            for (int k = 0; k < nr; k++) { float d = (float)(x - rx[k]) * (x - rx[k]) + (float)(z - rz[k]) * (z - rz[k]); if (d < bd) { bd = d; bi = k; } }
            if (bi < 0 || bd > 90 * 90) continue;
            float ex = PmExtra(rs[bi]);
            PmWr(e + 22, (unsigned)(PmS16(e + 22) + (int)(ex + 0.5f)) & 0xffff);
            if (ex > want) want = ex;
        }
        float dt = selT && now - selT < 200 ? (now - selT) / 1000.0f : 0; selT = now;
        float st = dt * 60; selE += want > selE + st ? st : want < selE - st ? -st : want - selE;      /* no jumps */
        up = selE * 0.5f; back = selE * 1.15f;
    } else { if (!sel) selE = 0; selT = 0; }
    {   /* own animations: taken in whole */
        static float fb, fu; static DWORD ft; DWORD now = GetTickCount(); float b1 = 0, u1 = 0;
        if ((sel || film) && g_pmFit.at && now - g_pmFit.at < 100) PmFit(r, up, back, &b1, &u1);
        if (!sel && !film) fb = fu = 0;
        float dt = ft && now - ft < 200 ? (now - ft) / 1000.0f : 0, k = dt * 5; if (k > 1) k = 1;
        ft = now; fb += (b1 - fb) * k; fu += (u1 - fu) * k; int fit = fb > 0.4f || fabsf(fu) > 0.4f;
        float d[3] = { fb * r[6], fb * r[7] - fu, fb * r[8] };
        if (fit) for (unsigned i = 1; i <= n; i++) {
            unsigned e = L + 32 * i; if ((PmRd(e) & 0xf000) == 0x6000) continue;
            for (int k2 = 0; k2 < 3; k2++) PmWr(e + 20 + 2 * k2, (unsigned)(PmS16(e + 20 + 2 * k2) + (int)floorf(d[k2] + 0.5f)) & 0xffff);
        }
    }
    if (back > 0.4f || up > 0.4f) {
        /* the camera goes up (world) and back (its own look direction): everything else the other way */
        float d[3] = { back * r[6], back * r[7] - up, back * r[8] };
        for (unsigned i = 1; i <= n; i++) {
            unsigned e = L + 32 * i, f = PmRd(e) & 0xf000, id = PmRd(e + 26);
            if (f == 0x6000 || (f == 0x4000 && id != 2194 && id != 2195 && id != 2200 && id != 2201)) continue;
            for (int k = 0; k < 3; k++) PmWr(e + 20 + 2 * k, (unsigned)(PmS16(e + 20 + 2 * k) + (int)floorf(d[k] + 0.5f)) & 0xffff);
        }
    }
    memcpy(last[b], (void*)PM_68K(L), len); lastN[b] = len;
}

static void PmSelectFrame(void) {
    if (g_pmSelFreeze < 0) {
        char ini[MAX_PATH], v[16]; GetModuleFileNameA(NULL, ini, MAX_PATH);
        char* q = strrchr(ini, '\\'); strcpy(q ? q + 1 : ini, "radikalb_fix.ini");
        if (!g_pmInit) PmLoad();
        /* (default: on with the PS1 models mod installed, off without it) */
        g_pmSelFreeze = GetPrivateProfileIntA("Mod", "FreezeSelectTimer", g_pm ? 1 : 0, ini) != 0;
        if (GetEnvironmentVariableA("RB_SELFREEZE", v, sizeof v)) g_pmSelFreeze = atoi(v) != 0;
    }
    PmTick();
    PmSelectUi();
    PmCamera();
    /* the film ends when its clock reaches 3 s: not before the rider's own animation is over (Start: at once; not when linked) */
    if (g_pmFilmT && PM_SCREEN == 2 && g_pmFilmLeft > 0 && !g_pmFilmSkip && !g_lkOn) {
        volatile unsigned char* k = PM_CLOCK;
        unsigned t = ((unsigned)k[0] << 24) | ((unsigned)k[1] << 16) | ((unsigned)k[2] << 8) | k[3];
        if (t > 2900 && t < 4000) { k[2] = 2900 >> 8; k[3] = 2900 & 255; }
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
