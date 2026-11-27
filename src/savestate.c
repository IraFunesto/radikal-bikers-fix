/*
 * Save states. The emulator keeps the whole arcade board in the executable's .data section
 * (0x483000-0xB5CCBC4: 68020 RAM, DSP and its registers, sound CPU, palettes, timers...), so a
 * state is a copy of that section, taken between two frames, and loading copies it back.
 * The texture memory (64 MB) is filled from the ROMs at start and never changes: left out.
 * The external music player's position goes with it (music.c).
 * States are kept in memory and written to "salvataggi\stato_N.rbs" (compressed), so they
 * survive a restart. Included by dsound_proxy.c; the in-game menu is in ssmenu.c.
 */
#define SS_DATA0   0x00483000u
#define SS_DATA1   0x0B5CCBC4u
#define SS_TEX0    0x024EC000u
#define SS_TEX1    0x064EC000u
#define SS_SLOTS   3
#define SS_SIZE    ((SS_TEX0 - SS_DATA0) + (SS_DATA1 - SS_TEX1))
#define SS_MAGIC   0x53534252u               /* "RBSS" */
#define SS_CHUNK   (4u << 20)

typedef struct { unsigned magic, version, size, chunks; SYSTEMTIME when; MusState mus; } SsHeader;

static unsigned char* g_ssSlot[SS_SLOTS];
static int g_ssHave[SS_SLOTS];               /* 1 in memory, 2 only on disk */
static SYSTEMTIME g_ssWhen[SS_SLOTS];
static MusState g_ssMus[SS_SLOTS];
static volatile int g_ssReq = -1;            /* 0..2 save slot n, 10..12 load slot n-10 */
static volatile int g_ssMenuReq;             /* the menu key was pressed (input_launcher.c) */
static volatile LONG g_ssWriting;
static DWORD g_ssMsgT; static wchar_t g_ssMsg[64];
static char g_ssDir[MAX_PATH];

/* What belongs to this run of the program, not to the arcade board, and must not be
   overwritten by a state (found by comparing two runs at the same frame of the attract demo,
   which the emulation plays identically: only these differ). The C runtime's data (its
   security cookie, heap pointers), the emulator's Direct3D / DirectSound objects and timers at
   the end, and a few pointers in between. */
static const unsigned kSsKeep[][2] = {
    { 0x00483000, 0xD000 },                 /* C runtime data */
    { 0x00498038, 4 }, { 0x00498040, 4 }, { 0x0049804C, 4 }, { 0x00498188, 4 }, { 0x00498190, 4 }, { 0x0049819C, 4 }, { 0x00498334, 4 },
    { 0x024EB000, 0x1000 },
    { 0x064EC3D0, 0x10 }, { 0x065648B0, 0x10 }, { 0x06578160, 0x80 }, { 0x0757821C, 4 },
    { 0x0B5CA000, 0x0B5CCBC4 - 0x0B5CA000 }, /* the emulator's host side: devices, window, timers, frame limiter */
};
#define SS_KEEP_N (sizeof kSsKeep / sizeof kSsKeep[0])
static unsigned char g_ssKeepBuf[0xD000 + 0x1000 + 0x3000 + 0x200];

static void SsCopy(unsigned char* buf, int save) {
    unsigned char* a = (unsigned char*)SS_DATA0; unsigned n1 = SS_TEX0 - SS_DATA0, n2 = SS_DATA1 - SS_TEX1;
    if (save) { memcpy(buf, a, n1); memcpy(buf + n1, (void*)SS_TEX1, n2); }
    else {
        unsigned at = 0;
        for (unsigned i = 0; i < SS_KEEP_N; i++) { memcpy(g_ssKeepBuf + at, (void*)kSsKeep[i][0], kSsKeep[i][1]); at += kSsKeep[i][1]; }
        memcpy(a, buf, n1); memcpy((void*)SS_TEX1, buf + n1, n2);
        at = 0;
        for (unsigned i = 0; i < SS_KEEP_N; i++) { memcpy((void*)kSsKeep[i][0], g_ssKeepBuf + at, kSsKeep[i][1]); at += kSsKeep[i][1]; }
    }
}

static void SsMessage(const wchar_t* m) { lstrcpynW(g_ssMsg, m, 64); g_ssMsgT = GetTickCount(); }

/* ---- files (LZNT1 from ntdll, in 4 MB chunks) */
typedef LONG (NTAPI* RtlCompress_t)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, ULONG, PULONG, PVOID);
typedef LONG (NTAPI* RtlDecompress_t)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG);
typedef LONG (NTAPI* RtlWorkSpace_t)(USHORT, PULONG, PULONG);
static void SsPath(int slot, char* p) { wsprintfA(p, "%s\\stato_%d.rbs", g_ssDir, slot + 1); }

static DWORD WINAPI SsWriteThread(LPVOID pv) {
    int slot = (int)(INT_PTR)pv;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    RtlCompress_t comp = (RtlCompress_t)GetProcAddress(nt, "RtlCompressBuffer");
    RtlWorkSpace_t ws = (RtlWorkSpace_t)GetProcAddress(nt, "RtlGetCompressionWorkSpaceSize");
    ULONG wsz = 0, fsz = 0; if (ws) ws(2 /* LZNT1 */, &wsz, &fsz);
    void* work = wsz ? HeapAlloc(GetProcessHeap(), 0, wsz) : NULL;
    unsigned char* out = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, SS_CHUNK + SS_CHUNK / 8 + 4096);
    char p[MAX_PATH], tmp[MAX_PATH + 8]; SsPath(slot, p); wsprintfA(tmp, "%s.tmp", p);
    CreateDirectoryA(g_ssDir, NULL);
    HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    int ok = comp && work && out && f != INVALID_HANDLE_VALUE;
    if (ok) {
        SsHeader h; memset(&h, 0, sizeof h);
        h.magic = SS_MAGIC; h.version = 1; h.size = SS_SIZE; h.chunks = (SS_SIZE + SS_CHUNK - 1) / SS_CHUNK;
        h.when = g_ssWhen[slot]; h.mus = g_ssMus[slot];
        DWORD w; ok = WriteFile(f, &h, sizeof h, &w, NULL);
        for (unsigned c = 0; c < h.chunks && ok; c++) {
            ULONG n = SS_SIZE - c * SS_CHUNK; if (n > SS_CHUNK) n = SS_CHUNK;
            ULONG got = 0;
            if (comp(2, g_ssSlot[slot] + c * SS_CHUNK, n, out, SS_CHUNK + SS_CHUNK / 8 + 4096, 4096, &got, work) != 0) got = 0;
            unsigned rec[2] = { got ? got : n, got ? 1u : 0u };       /* compressed, or stored */
            ok = WriteFile(f, rec, sizeof rec, &w, NULL) && WriteFile(f, got ? out : g_ssSlot[slot] + c * SS_CHUNK, rec[0], &w, NULL);
        }
    }
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (ok) MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING); else DeleteFileA(tmp);
    if (work) HeapFree(GetProcessHeap(), 0, work);
    if (out) HeapFree(GetProcessHeap(), 0, out);
    InterlockedDecrement(&g_ssWriting);
    return 0;
}

static int SsReadFile(int slot, int headerOnly) {
    char p[MAX_PATH]; SsPath(slot, p);
    HANDLE f = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    SsHeader h; DWORD r; int ok = ReadFile(f, &h, sizeof h, &r, NULL) && r == sizeof h && h.magic == SS_MAGIC && h.version == 1 && h.size == SS_SIZE;
    if (ok) { g_ssWhen[slot] = h.when; g_ssMus[slot] = h.mus; }
    if (ok && !headerOnly) {
        RtlDecompress_t dec = (RtlDecompress_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlDecompressBuffer");
        if (!g_ssSlot[slot]) g_ssSlot[slot] = (unsigned char*)VirtualAlloc(NULL, SS_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        unsigned char* in = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, SS_CHUNK + SS_CHUNK / 8 + 4096);
        ok = dec && g_ssSlot[slot] && in;
        for (unsigned c = 0; c < h.chunks && ok; c++) {
            unsigned rec[2]; ULONG n = SS_SIZE - c * SS_CHUNK; if (n > SS_CHUNK) n = SS_CHUNK;
            ok = ReadFile(f, rec, sizeof rec, &r, NULL) && r == sizeof rec && rec[0] <= SS_CHUNK + SS_CHUNK / 8 + 4096 && ReadFile(f, in, rec[0], &r, NULL) && r == rec[0];
            if (!ok) break;
            if (rec[1]) { ULONG got = 0; ok = dec(2, g_ssSlot[slot] + c * SS_CHUNK, n, in, rec[0], &got) == 0 && got == n; }
            else { ok = rec[0] == n; if (ok) memcpy(g_ssSlot[slot] + c * SS_CHUNK, in, n); }
        }
        if (in) HeapFree(GetProcessHeap(), 0, in);
        if (ok) g_ssHave[slot] = 1;
    } else if (ok) g_ssHave[slot] = 2;
    CloseHandle(f);
    return ok;
}

static void SsInit(void) {
    static int done; if (done) return; done = 1;
    char* q; GetModuleFileNameA(NULL, g_ssDir, MAX_PATH); q = strrchr(g_ssDir, '\\'); if (q) *q = 0;
    lstrcatA(g_ssDir, g_lang ? "\\savestates" : "\\salvataggi");
    for (int s = 0; s < SS_SLOTS; s++) SsReadFile(s, 1);
}

/* save or load now (between two frames) */
static void SsSave(int slot) {
    if (!g_ssSlot[slot]) g_ssSlot[slot] = (unsigned char*)VirtualAlloc(NULL, SS_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_ssSlot[slot]) { SsMessage(L"memoria insufficiente / out of memory"); return; }
    while (g_ssWriting) Sleep(5);                        /* (a previous write of the same buffer) */
    SsCopy(g_ssSlot[slot], 1); MusStateSave(&g_ssMus[slot]);
    GetLocalTime(&g_ssWhen[slot]); g_ssHave[slot] = 1;
    InterlockedIncrement(&g_ssWriting);
    CreateThread(NULL, 0, SsWriteThread, (LPVOID)(INT_PTR)slot, 0, NULL);
    wchar_t m[64]; wsprintfW(m, g_lang ? L"State %d saved" : L"Stato %d salvato", slot + 1); SsMessage(m);
}
static void SsLoad(int slot) {
    if (g_ssHave[slot] == 2) { while (g_ssWriting) Sleep(5); if (!SsReadFile(slot, 0)) { SsMessage(g_lang ? L"Cannot read the state" : L"Impossibile leggere lo stato"); return; } }
    if (g_ssHave[slot] != 1) return;
    SsCopy(g_ssSlot[slot], 0); MusStateLoad(&g_ssMus[slot]);
    wchar_t m[64]; wsprintfW(m, g_lang ? L"State %d loaded" : L"Stato %d caricato", slot + 1); SsMessage(m);
}

static void SsTick(void) {
    SsInit();
    {   /* test (RB_SSTEST=<save frame>,<load frame>) */
        static int t0 = -2, t1, fr; if (t0 == -2) { char e[32]; t0 = -1; if (GetEnvironmentVariableA("RB_SSTEST", e, sizeof e)) { t0 = atoi(e); char* c = strchr(e, ','); t1 = c ? atoi(c + 1) : 0; } }
        fr++; if (fr == t0) g_ssReq = 0; if (fr == t1) g_ssReq = 10;
        static int dumpAt = -2; static char dumpTo[MAX_PATH];
        if (dumpAt == -2) { char e[MAX_PATH + 16]; dumpAt = -1; if (GetEnvironmentVariableA("RB_DATADUMP", e, sizeof e)) { char* c = strrchr(e, ','); if (c) { *c = 0; dumpAt = atoi(c + 1); lstrcpynA(dumpTo, e, MAX_PATH); } } }
        if (fr == dumpAt) {
            HANDLE f = CreateFileA(dumpTo, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); DWORD w;
            if (f != INVALID_HANDLE_VALUE) { WriteFile(f, (void*)SS_DATA0, SS_TEX0 - SS_DATA0, &w, NULL); WriteFile(f, (void*)SS_TEX1, SS_DATA1 - SS_TEX1, &w, NULL); CloseHandle(f); }
        }
        static int mt = -2; if (mt == -2) { char e[16]; mt = GetEnvironmentVariableA("RB_SSMENUTEST", e, sizeof e) ? atoi(e) : -1; }
        if (fr == mt) g_ssMenuReq = 1;
    }
    int r = g_ssReq; if (r < 0) return;
    g_ssReq = -1;
    int slot = r % 10;
    if (slot < 0 || slot >= SS_SLOTS) return;
    if (r < 10) SsSave(slot); else SsLoad(slot);
}
